#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_capture_internal.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#ifdef TAILREMOTE_HAS_PIPEWIRE

#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')

#define TR_PW_SETTLE_STEPS 6
static const int k_pw_settle_ms[TR_PW_SETTLE_STEPS] = {35, 50, 70, 95, 120, 150};

static int64_t pw_mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000LL;
}

static uint32_t spa_video_to_drm_format(enum spa_video_format fmt) {
    switch (fmt) {
    case SPA_VIDEO_FORMAT_BGRx: return TR_DRM_FORMAT_XRGB8888;
    case SPA_VIDEO_FORMAT_BGRA: return TR_DRM_FORMAT_ARGB8888;
    case SPA_VIDEO_FORMAT_RGBx: return TR_DRM_FORMAT_XBGR8888;
    case SPA_VIDEO_FORMAT_RGBA: return TR_DRM_FORMAT_ABGR8888;
    default:                    return 0;
    }
}

typedef struct {
    tr_capture_t          *cap;
    struct pw_thread_loop *loop;
    struct pw_context     *context;
    struct pw_core        *core;
    struct pw_stream      *stream;
    struct spa_hook        stream_listener;

    struct spa_video_info_raw vinfo;
    bool                      has_format;
    uint32_t                  drm_format;

    /* Base clean desktop frame (without cursor) for instant cursor overlay / toggle */
    pthread_mutex_t frame_mu;
    uint8_t        *base_pixels;
    size_t          base_cap;
    uint32_t        base_w;
    uint32_t        base_h;
    uint32_t        base_stride;
    uint32_t        base_drm_fmt;
    bool            have_base;
    int64_t         last_push_us;

    /* Cached SPA_META_Cursor bitmap */
    uint8_t        *cursor_bmp;
    size_t          cursor_cap;
    uint32_t        cursor_w;
    uint32_t        cursor_h;
    uint32_t        cursor_fmt;
    int32_t         cursor_x;
    int32_t         cursor_y;
    int32_t         cursor_hot_x;
    int32_t         cursor_hot_y;
    bool            cursor_visible;

    /* Triple-buffer slots shared with encode worker */
    uint8_t        *slot_data[TR_BUF_SLOTS];
    size_t          slot_cap[TR_BUF_SLOTS];
    uint32_t        slot_w[TR_BUF_SLOTS];
    uint32_t        slot_h[TR_BUF_SLOTS];
    uint32_t        slot_stride[TR_BUF_SLOTS];
    uint32_t        slot_fmt[TR_BUF_SLOTS];
    bool            stream_error;
} pw_cap_state_t;

static void overlay_cursor_rgba(uint8_t *dst, uint32_t dst_w, uint32_t dst_h,
                                uint32_t dst_stride, uint32_t dst_drm_fmt,
                                const pw_cap_state_t *st) {
    if (!st->cursor_visible || !st->cursor_bmp || st->cursor_w == 0 || st->cursor_h == 0) {
        return;
    }

    const bool dst_rgb = (dst_drm_fmt == TR_DRM_FORMAT_ABGR8888 ||
                          dst_drm_fmt == TR_DRM_FORMAT_XBGR8888);
    const bool src_rgb = (st->cursor_fmt == SPA_VIDEO_FORMAT_RGBA ||
                          st->cursor_fmt == SPA_VIDEO_FORMAT_RGBx);

    const int dr = dst_rgb ? 0 : 2;
    const int dg = 1;
    const int db = dst_rgb ? 2 : 0;

    const int sr = src_rgb ? 0 : 2;
    const int sg = 1;
    const int sb = src_rgb ? 2 : 0;

    int32_t ox = st->cursor_x - st->cursor_hot_x;
    int32_t oy = st->cursor_y - st->cursor_hot_y;

    for (uint32_t cy = 0; cy < st->cursor_h; ++cy) {
        int32_t dy = oy + (int32_t)cy;
        if (dy < 0 || (uint32_t)dy >= dst_h) continue;
        const uint8_t *srow = st->cursor_bmp + (size_t)cy * st->cursor_w * 4U;
        uint8_t *drow = dst + (size_t)dy * dst_stride;

        for (uint32_t cx = 0; cx < st->cursor_w; ++cx) {
            int32_t dx = ox + (int32_t)cx;
            if (dx < 0 || (uint32_t)dx >= dst_w) continue;
            const uint8_t *sp = srow + (size_t)cx * 4U;
            uint8_t a = sp[3];
            if (a == 0) continue;
            uint8_t *dp = drow + (size_t)dx * 4U;
            if (a == 255) {
                dp[dr] = sp[sr];
                dp[dg] = sp[sg];
                dp[db] = sp[sb];
                dp[3]  = 255;
            } else {
                /* Premultiplied-safe over blend */
                uint32_t inv = 255U - (uint32_t)a;
                uint32_t r = (uint32_t)sp[sr] + (((uint32_t)dp[dr] * inv + 127U) / 255U);
                uint32_t g = (uint32_t)sp[sg] + (((uint32_t)dp[dg] * inv + 127U) / 255U);
                uint32_t b = (uint32_t)sp[sb] + (((uint32_t)dp[db] * inv + 127U) / 255U);
                dp[dr] = (uint8_t)(r > 255U ? 255U : r);
                dp[dg] = (uint8_t)(g > 255U ? 255U : g);
                dp[db] = (uint8_t)(b > 255U ? 255U : b);
                dp[3]  = 255;
            }
        }
    }
}

static void publish_base_to_mailbox_locked(pw_cap_state_t *st, int64_t now_us) {
    tr_capture_t *cap = st->cap;
    if (!st->have_base || !st->base_pixels || st->base_w == 0 || st->base_h == 0) {
        return;
    }

    size_t frame_bytes = (size_t)st->base_stride * (size_t)st->base_h;

    pthread_mutex_lock(&cap->mb_mu);
    int slot = 0;
    for (int i = 0; i < TR_BUF_SLOTS; ++i) {
        if (i != cap->mb_idx && i != cap->worker_idx) {
            slot = i;
            break;
        }
    }
    pthread_mutex_unlock(&cap->mb_mu);

    if (st->slot_cap[slot] < frame_bytes) {
        uint8_t *nb = (uint8_t *)realloc(st->slot_data[slot], frame_bytes);
        if (!nb) return;
        st->slot_data[slot] = nb;
        st->slot_cap[slot] = frame_bytes;
    }

    memcpy(st->slot_data[slot], st->base_pixels, frame_bytes);
    if (atomic_load(&cap->show_cursor)) {
        overlay_cursor_rgba(st->slot_data[slot], st->base_w, st->base_h,
                            st->base_stride, st->base_drm_fmt, st);
    }

    st->slot_w[slot]      = st->base_w;
    st->slot_h[slot]      = st->base_h;
    st->slot_stride[slot] = st->base_stride;
    st->slot_fmt[slot]    = st->base_drm_fmt;
    st->last_push_us      = now_us;

    pthread_mutex_lock(&cap->mb_mu);
    cap->mb_idx       = slot;
    cap->mb_pts_us    = now_us;
    cap->mb_has_frame = true;
    cap->mb_has_new   = true;
    cap->mb_is_settle = false;
    pthread_cond_signal(&cap->mb_cv);
    pthread_mutex_unlock(&cap->mb_mu);

    if (cap->wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t wr = write(cap->wake_fd, &one, sizeof(one));
        (void)wr;
    }
}

static void *pw_encode_worker_main(void *arg) {
    pw_cap_state_t *st = (pw_cap_state_t *)arg;
    tr_capture_t *cap = st->cap;

    pthread_mutex_lock(&cap->mb_mu);
    for (;;) {
        while (!cap->mb_stop && !cap->mb_has_new) {
            pthread_cond_wait(&cap->mb_cv, &cap->mb_mu);
        }
        if (cap->mb_stop) break;

        int slot       = cap->mb_idx;
        bool is_settle = cap->mb_is_settle;
        int64_t pts_us = cap->mb_pts_us;
        cap->mb_has_new = false;
        cap->worker_idx = slot;
        pthread_mutex_unlock(&cap->mb_mu);

        if (slot >= 0 && slot < TR_BUF_SLOTS && st->slot_data[slot] && cap->on_frame) {
            tr_frame_t f;
            memset(&f, 0, sizeof(f));
            f.width      = st->slot_w[slot];
            f.height     = st->slot_h[slot];
            f.stride     = st->slot_stride[slot];
            f.drm_format = st->slot_fmt[slot];
            f.dmabuf_fd  = -1;
            f.shm_data   = st->slot_data[slot];
            f.shm_size   = (size_t)f.stride * (size_t)f.height;
            f.pts_us     = pts_us;
            f.is_dmabuf  = false;
            f.is_settle  = is_settle;
            f.y_invert   = false;
            cap->on_frame(&f, cap->userdata);
        }

        pthread_mutex_lock(&cap->mb_mu);
        cap->worker_idx = -1;
        pthread_cond_broadcast(&cap->mb_cv);
    }
    cap->worker_idx = -1;
    pthread_mutex_unlock(&cap->mb_mu);
    return NULL;
}

static void on_pw_stream_state_changed(void *userdata,
                                       enum pw_stream_state old_state,
                                       enum pw_stream_state state,
                                       const char *error) {
    (void)old_state;
    pw_cap_state_t *st = (pw_cap_state_t *)userdata;
    if (state == PW_STREAM_STATE_ERROR) {
        fprintf(stderr, "[capture-pw] stream error: %s\n", error ? error : "unknown");
        st->stream_error = true;
        if (st->cap && st->cap->wake_fd >= 0) {
            uint64_t one = 1;
            ssize_t wr = write(st->cap->wake_fd, &one, sizeof(one));
            (void)wr;
        }
    }
}

static void on_pw_stream_param_changed(void *userdata, uint32_t id,
                                       const struct spa_pod *param) {
    pw_cap_state_t *st = (pw_cap_state_t *)userdata;
    if (!param || id != SPA_PARAM_Format) return;

    struct spa_video_info_raw info;
    memset(&info, 0, sizeof(info));
    if (spa_format_video_raw_parse(param, &info) < 0) {
        return;
    }
    uint32_t drm_fmt = spa_video_to_drm_format(info.format);
    if (drm_fmt == 0 || info.size.width == 0 || info.size.height == 0) {
        return;
    }

    st->vinfo = info;
    st->drm_format = drm_fmt;
    st->has_format = true;

    uint8_t pod_buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    const struct spa_pod *params[3];
    uint32_t n_params = 0;

    params[n_params++] = (const struct spa_pod *)spa_pod_builder_add_object(
        &b,
        SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
        SPA_PARAM_BUFFERS_blocks,  SPA_POD_Int(1),
        SPA_PARAM_BUFFERS_dataType,
            SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));

    params[n_params++] = (const struct spa_pod *)spa_pod_builder_add_object(
        &b,
        SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
        SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));

    params[n_params++] = (const struct spa_pod *)spa_pod_builder_add_object(
        &b,
        SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor),
        SPA_PARAM_META_size, SPA_POD_Int((int)(sizeof(struct spa_meta_cursor) +
                                               sizeof(struct spa_meta_bitmap) +
                                               128U * 128U * 4U)));

    pw_stream_update_params(st->stream, params, n_params);
}

static void update_cursor_meta_locked(pw_cap_state_t *st, const struct spa_buffer *buf,
                                      bool *out_cursor_moved) {
    if (out_cursor_moved) *out_cursor_moved = false;
    struct spa_meta *mc = spa_buffer_find_meta(buf, SPA_META_Cursor);
    if (!mc || !mc->data || mc->size < sizeof(struct spa_meta_cursor)) {
        return;
    }
    const struct spa_meta_cursor *cur = (const struct spa_meta_cursor *)mc->data;
    if (!spa_meta_cursor_is_valid(cur)) {
        return;
    }

    if (st->cursor_x != cur->position.x || st->cursor_y != cur->position.y) {
        st->cursor_x = cur->position.x;
        st->cursor_y = cur->position.y;
        if (out_cursor_moved) *out_cursor_moved = true;
    }

    if (cur->bitmap_offset >= sizeof(struct spa_meta_cursor) &&
        (size_t)cur->bitmap_offset + sizeof(struct spa_meta_bitmap) <= mc->size) {
        const struct spa_meta_bitmap *bmp =
            SPA_PTROFF(cur, cur->bitmap_offset, const struct spa_meta_bitmap);
        if (bmp->offset == 0 || bmp->format == 0 ||
            bmp->size.width == 0 || bmp->size.height == 0) {
            if (st->cursor_visible && out_cursor_moved) *out_cursor_moved = true;
            st->cursor_visible = false;
            return;
        }
        if (bmp->size.width <= 256U && bmp->size.height <= 256U && bmp->stride > 0) {
            size_t bmp_end = (size_t)cur->bitmap_offset + (size_t)bmp->offset +
                             (size_t)bmp->stride * (size_t)(bmp->size.height - 1U) +
                             (size_t)bmp->size.width * 4U;
            if (bmp_end <= mc->size) {
                size_t tight_bytes = (size_t)bmp->size.width * (size_t)bmp->size.height * 4U;
                if (st->cursor_cap < tight_bytes) {
                    uint8_t *nb = (uint8_t *)realloc(st->cursor_bmp, tight_bytes);
                    if (nb) {
                        st->cursor_bmp = nb;
                        st->cursor_cap = tight_bytes;
                    }
                }
                if (st->cursor_bmp && st->cursor_cap >= tight_bytes) {
                    const uint8_t *bsrc = SPA_PTROFF(bmp, bmp->offset, const uint8_t);
                    for (uint32_t r = 0; r < bmp->size.height; ++r) {
                        memcpy(st->cursor_bmp + (size_t)r * bmp->size.width * 4U,
                               bsrc + (size_t)r * (uint32_t)bmp->stride,
                               (size_t)bmp->size.width * 4U);
                    }
                    st->cursor_w       = bmp->size.width;
                    st->cursor_h       = bmp->size.height;
                    st->cursor_fmt     = bmp->format;
                    st->cursor_hot_x   = cur->hotspot.x;
                    st->cursor_hot_y   = cur->hotspot.y;
                    st->cursor_visible = true;
                    if (out_cursor_moved) *out_cursor_moved = true;
                }
            }
        }
    }
}

static void on_pw_stream_process(void *userdata) {
    pw_cap_state_t *st = (pw_cap_state_t *)userdata;
    if (!st || !st->stream || !st->has_format) return;

    /* Drain to latest buffer so zero stale frames accumulate */
    struct pw_buffer *b = NULL;
    struct pw_buffer *next = NULL;
    while ((next = pw_stream_dequeue_buffer(st->stream)) != NULL) {
        if (b) pw_stream_queue_buffer(st->stream, b);
        b = next;
    }
    if (!b) return;

    struct spa_buffer *buf = b->buffer;
    if (!buf || buf->n_datas < 1) {
        pw_stream_queue_buffer(st->stream, b);
        return;
    }

    const struct spa_meta_header *hdr = (const struct spa_meta_header *)
        spa_buffer_find_meta_data(buf, SPA_META_Header, sizeof(*hdr));
    if (hdr && (hdr->flags & SPA_META_HEADER_FLAG_CORRUPTED)) {
        pw_stream_queue_buffer(st->stream, b);
        return;
    }

    int64_t now = pw_mono_us();
    int fps = st->cap->target_fps > 0 ? st->cap->target_fps : 60;
    int64_t min_interval_us = (1000000LL / (int64_t)fps) - 1500LL;

    pthread_mutex_lock(&st->frame_mu);

    bool cursor_moved = false;
    update_cursor_meta_locked(st, buf, &cursor_moved);

    struct spa_data *d = &buf->datas[0];
    bool has_video_chunk = d->chunk &&
                           d->chunk->size > 0 &&
                           !(d->chunk->flags & (SPA_CHUNK_FLAG_CORRUPTED | SPA_CHUNK_FLAG_EMPTY)) &&
                           !(hdr && (hdr->flags & SPA_META_HEADER_FLAG_GAP));

    if (has_video_chunk) {
        uint32_t w = st->vinfo.size.width;
        uint32_t h = st->vinfo.size.height;
        uint32_t stride = (d->chunk->stride > 0) ? (uint32_t)d->chunk->stride : (w * 4U);
        size_t need_bytes = (size_t)stride * (size_t)h;

        void *manual_map = MAP_FAILED;
        size_t manual_len = 0;
        const uint8_t *raw_base = (const uint8_t *)d->data;

        if (!raw_base && d->type == SPA_DATA_MemFd && d->fd >= 0 && d->maxsize > 0) {
            manual_len = (size_t)d->maxsize;
            manual_map = mmap(NULL, manual_len, PROT_READ, MAP_SHARED, (int)d->fd, (off_t)d->mapoffset);
            if (manual_map != MAP_FAILED) {
                raw_base = (const uint8_t *)manual_map;
            }
        }

        if (raw_base && stride >= w * 4U) {
            uint32_t off = (d->maxsize > 0) ? (d->chunk->offset % d->maxsize) : d->chunk->offset;
            size_t avail = (d->maxsize > off) ? (size_t)(d->maxsize - off) : (size_t)d->chunk->size;
            if (avail >= (size_t)stride * (size_t)(h - 1U) + (size_t)w * 4U) {
                if (st->base_cap < need_bytes) {
                    uint8_t *nb = (uint8_t *)realloc(st->base_pixels, need_bytes);
                    if (nb) {
                        st->base_pixels = nb;
                        st->base_cap = need_bytes;
                    }
                }
                if (st->base_pixels && st->base_cap >= need_bytes) {
                    memcpy(st->base_pixels, raw_base + off,
                           avail < need_bytes ? avail : need_bytes);
                    st->base_w       = w;
                    st->base_h       = h;
                    st->base_stride  = stride;
                    st->base_drm_fmt = st->drm_format;
                    st->have_base    = true;

                    if (st->last_push_us == 0 || (now - st->last_push_us) >= min_interval_us) {
                        publish_base_to_mailbox_locked(st, now);
                    }
                }
            }
        }

        if (manual_map != MAP_FAILED) {
            munmap(manual_map, manual_len);
        }
    } else if (cursor_moved && st->have_base && atomic_load(&st->cap->show_cursor)) {
        if (st->last_push_us == 0 || (now - st->last_push_us) >= min_interval_us) {
            publish_base_to_mailbox_locked(st, now);
        }
    }

    pthread_mutex_unlock(&st->frame_mu);
    pw_stream_queue_buffer(st->stream, b);
}

static const struct pw_stream_events k_pw_cap_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_pw_stream_state_changed,
    .param_changed = on_pw_stream_param_changed,
    .process       = on_pw_stream_process,
};

static pthread_once_t g_pw_cap_once = PTHREAD_ONCE_INIT;
static void init_pw_cap_once(void) {
    pw_init(NULL, NULL);
}

static const struct spa_pod *build_virtual_format_pod(struct spa_pod_builder *fb,
                                                      uint32_t w, uint32_t h, int fps) {
    struct spa_rectangle vrect = SPA_RECTANGLE(w, h);
    struct spa_fraction fps_zero = SPA_FRACTION(0, 1);
    struct spa_fraction fps_max  = SPA_FRACTION((uint32_t)fps, 1);
    struct spa_fraction fps_min  = SPA_FRACTION(1, 1);
    return (const struct spa_pod *)spa_pod_builder_add_object(
        fb,
        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType,      SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype,   SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format,   SPA_POD_CHOICE_ENUM_Id(5,
                                       SPA_VIDEO_FORMAT_BGRx,
                                       SPA_VIDEO_FORMAT_BGRx,
                                       SPA_VIDEO_FORMAT_BGRA,
                                       SPA_VIDEO_FORMAT_RGBx,
                                       SPA_VIDEO_FORMAT_RGBA),
        SPA_FORMAT_VIDEO_size,     SPA_POD_Rectangle(&vrect),
        SPA_FORMAT_VIDEO_framerate,
            SPA_POD_CHOICE_RANGE_Fraction(&fps_zero, &fps_zero, &fps_max),
        SPA_FORMAT_VIDEO_maxFramerate,
            SPA_POD_CHOICE_RANGE_Fraction(&fps_max, &fps_min, &fps_max));
}

void tr_capture_run_pipewire(tr_capture_t *cap) {
    if (!cap || cap->portal_pw_fd < 0 || cap->portal_stream.pw_node_id == 0) {
        return;
    }

    pthread_once(&g_pw_cap_once, init_pw_cap_once);

    pw_cap_state_t st;
    memset(&st, 0, sizeof(st));
    st.cap = cap;
    pthread_mutex_init(&st.frame_mu, NULL);

    pthread_mutex_lock(&cap->mb_mu);
    cap->mb_stop        = false;
    cap->mb_has_frame   = false;
    cap->mb_has_new     = false;
    cap->mb_is_settle   = false;
    cap->mb_idx         = -1;
    cap->worker_idx     = -1;
    cap->mb_pts_us      = 0;
    pthread_mutex_unlock(&cap->mb_mu);

    pthread_t worker_tid;
    if (pthread_create(&worker_tid, NULL, pw_encode_worker_main, &st) != 0) {
        pthread_mutex_destroy(&st.frame_mu);
        return;
    }
    bool worker_running = true;

    st.loop = pw_thread_loop_new("tr-pw-screen", NULL);
    if (!st.loop) {
        goto teardown;
    }
    pw_thread_loop_lock(st.loop);

    st.context = pw_context_new(pw_thread_loop_get_loop(st.loop), NULL, 0);
    if (!st.context) {
        pw_thread_loop_unlock(st.loop);
        goto teardown;
    }

    int pw_fd = cap->portal_pw_fd;
    cap->portal_pw_fd = -1; /* ownership transferred to pw_context_connect_fd */
    st.core = pw_context_connect_fd(st.context, pw_fd, NULL, 0);
    if (!st.core) {
        pw_thread_loop_unlock(st.loop);
        goto teardown;
    }

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE,     "Video",
        PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE,     "Screen",
        NULL);
    st.stream = pw_stream_new(st.core, "tailremote-screencast", props);
    if (!st.stream) {
        pw_thread_loop_unlock(st.loop);
        goto teardown;
    }
    pw_stream_add_listener(st.stream, &st.stream_listener, &k_pw_cap_events, &st);

    int fps = cap->target_fps > 0 ? cap->target_fps : 60;
    uint32_t def_w = (cap->portal_stream.pixel_w >= 64) ? (uint32_t)cap->portal_stream.pixel_w : 1920U;
    uint32_t def_h = (cap->portal_stream.pixel_h >= 64) ? (uint32_t)cap->portal_stream.pixel_h : 1080U;

    uint8_t fmt_buf[1024];
    struct spa_pod_builder fb = SPA_POD_BUILDER_INIT(fmt_buf, sizeof(fmt_buf));
    const struct spa_pod *fmt_params[1];

    bool is_virt_stream = (cap->portal_stream.source_type == 4U) ||
                          atomic_load(&cap->is_headless);
    uint32_t cur_virt_w = def_w;
    uint32_t cur_virt_h = def_h;

    if (is_virt_stream &&
        cap->portal_stream.pixel_w >= 320 && cap->portal_stream.pixel_h >= 240) {
        /* Virtual headless monitor: fixate exact requested pixel size */
        fmt_params[0] = build_virtual_format_pod(&fb, def_w, def_h, fps);
    } else {
        struct spa_rectangle r_def = SPA_RECTANGLE(def_w, def_h);
        struct spa_rectangle r_min = SPA_RECTANGLE(64, 64);
        struct spa_rectangle r_max = SPA_RECTANGLE(8192, 8192);
        struct spa_fraction fps_zero = SPA_FRACTION(0, 1);
        struct spa_fraction fps_max  = SPA_FRACTION((uint32_t)fps, 1);
        struct spa_fraction fps_min  = SPA_FRACTION(1, 1);
        fmt_params[0] = (const struct spa_pod *)spa_pod_builder_add_object(
            &fb,
            SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType,      SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype,   SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format,   SPA_POD_CHOICE_ENUM_Id(5,
                                           SPA_VIDEO_FORMAT_BGRx,
                                           SPA_VIDEO_FORMAT_BGRx,
                                           SPA_VIDEO_FORMAT_BGRA,
                                           SPA_VIDEO_FORMAT_RGBx,
                                           SPA_VIDEO_FORMAT_RGBA),
            SPA_FORMAT_VIDEO_size,
                SPA_POD_CHOICE_RANGE_Rectangle(&r_def, &r_min, &r_max),
            SPA_FORMAT_VIDEO_framerate,
                SPA_POD_CHOICE_RANGE_Fraction(&fps_zero, &fps_zero, &fps_max),
            SPA_FORMAT_VIDEO_maxFramerate,
                SPA_POD_CHOICE_RANGE_Fraction(&fps_max, &fps_min, &fps_max));
    }

    int crc = pw_stream_connect(
        st.stream,
        PW_DIRECTION_INPUT,
        cap->portal_stream.pw_node_id,
        (enum pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
        fmt_params,
        1);

    if (crc < 0 || pw_thread_loop_start(st.loop) < 0) {
        pw_thread_loop_unlock(st.loop);
        goto teardown;
    }
    pw_thread_loop_unlock(st.loop);

    /* Main control loop: monitor stop_req, cursor_dirty, and static settle refinement */
    int settle_remaining = 0;
    int64_t last_activity_us = 0;
    int64_t last_seen_push_us = 0;

    while (!atomic_load(&cap->stop_req) && !st.stream_error) {
        int timeout_ms = 200;
        int64_t now = pw_mono_us();

        if (settle_remaining > 0) {
            int idx = TR_PW_SETTLE_STEPS - settle_remaining;
            if (idx < 0) idx = 0;
            if (idx >= TR_PW_SETTLE_STEPS) idx = TR_PW_SETTLE_STEPS - 1;
            int64_t due = last_activity_us + (int64_t)k_pw_settle_ms[idx] * 1000LL;
            if (due <= now) {
                timeout_ms = 0;
            } else {
                int64_t dms = (due - now + 999LL) / 1000LL;
                if (dms < timeout_ms) timeout_ms = (int)dms;
            }
        }

        if (timeout_ms > 0 && cap->wake_fd >= 0) {
            struct pollfd pfd = { .fd = cap->wake_fd, .events = POLLIN, .revents = 0 };
            int pr = poll(&pfd, 1, timeout_ms);
            if (pr > 0 && (pfd.revents & POLLIN)) {
                uint64_t v = 0;
                ssize_t rd = read(cap->wake_fd, &v, sizeof(v));
                (void)rd;
            }
        }

        if (atomic_load(&cap->stop_req) || st.stream_error) {
            break;
        }

        if (is_virt_stream) {
            tr_display_t vdisp;
            if (tr_portal_has_headless(&vdisp) &&
                vdisp.width >= 320 && vdisp.height >= 240 &&
                ((uint32_t)vdisp.width != cur_virt_w ||
                 (uint32_t)vdisp.height != cur_virt_h)) {
                cur_virt_w = (uint32_t)vdisp.width;
                cur_virt_h = (uint32_t)vdisp.height;
                cap->portal_stream.pixel_w = vdisp.width;
                cap->portal_stream.pixel_h = vdisp.height;
                uint8_t rbuf[512];
                struct spa_pod_builder rfb = SPA_POD_BUILDER_INIT(rbuf, sizeof(rbuf));
                const struct spa_pod *rparams[1] = {
                    build_virtual_format_pod(&rfb, cur_virt_w, cur_virt_h, fps)
                };
                pw_thread_loop_lock(st.loop);
                if (st.stream) {
                    pw_stream_update_params(st.stream, rparams, 1);
                }
                pw_thread_loop_unlock(st.loop);
            }
        }

        now = pw_mono_us();

        pthread_mutex_lock(&st.frame_mu);
        bool have_base = st.have_base;
        if (st.last_push_us != last_seen_push_us) {
            last_seen_push_us = st.last_push_us;
            last_activity_us  = now;
            settle_remaining  = TR_PW_SETTLE_STEPS;
        }
        if (atomic_exchange(&cap->cursor_dirty, false) && have_base) {
            publish_base_to_mailbox_locked(&st, now);
            last_seen_push_us = st.last_push_us;
            last_activity_us  = now;
            settle_remaining  = TR_PW_SETTLE_STEPS;
        }
        pthread_mutex_unlock(&st.frame_mu);

        if (atomic_exchange(&cap->settle_req, false) && have_base) {
            settle_remaining = TR_PW_SETTLE_STEPS;
            last_activity_us = now - (int64_t)k_pw_settle_ms[0] * 1000LL;
        }

        if (settle_remaining > 0 && have_base) {
            int idx = TR_PW_SETTLE_STEPS - settle_remaining;
            if (idx < 0) idx = 0;
            if (idx >= TR_PW_SETTLE_STEPS) idx = TR_PW_SETTLE_STEPS - 1;
            if (now >= last_activity_us + (int64_t)k_pw_settle_ms[idx] * 1000LL) {
                pthread_mutex_lock(&cap->mb_mu);
                if (cap->mb_has_frame && !cap->mb_has_new && cap->worker_idx < 0) {
                    cap->mb_is_settle = true;
                    cap->mb_pts_us    = now;
                    cap->mb_has_new   = true;
                    pthread_cond_signal(&cap->mb_cv);
                }
                pthread_mutex_unlock(&cap->mb_mu);
                settle_remaining--;
                last_activity_us = now;
            }
        }
    }

teardown:
    if (st.loop) {
        pw_thread_loop_stop(st.loop);
        pw_thread_loop_lock(st.loop);
        if (st.stream) {
            pw_stream_disconnect(st.stream);
            pw_stream_destroy(st.stream);
            st.stream = NULL;
        }
        if (st.core) {
            pw_core_disconnect(st.core);
            st.core = NULL;
        }
        if (st.context) {
            pw_context_destroy(st.context);
            st.context = NULL;
        }
        pw_thread_loop_unlock(st.loop);
        pw_thread_loop_destroy(st.loop);
        st.loop = NULL;
    }

    if (worker_running) {
        pthread_mutex_lock(&cap->mb_mu);
        cap->mb_stop = true;
        pthread_cond_broadcast(&cap->mb_cv);
        pthread_mutex_unlock(&cap->mb_mu);
        pthread_join(worker_tid, NULL);
    }

    free(st.base_pixels);
    free(st.cursor_bmp);
    for (int i = 0; i < TR_BUF_SLOTS; ++i) {
        free(st.slot_data[i]);
    }
    pthread_mutex_destroy(&st.frame_mu);
}

#else /* !TAILREMOTE_HAS_PIPEWIRE */

void tr_capture_run_pipewire(tr_capture_t *cap) {
    (void)cap;
}

#endif /* TAILREMOTE_HAS_PIPEWIRE */
