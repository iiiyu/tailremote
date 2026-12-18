#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_encoder.h"

#include <dlfcn.h>
#include <linux/dma-buf.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <x264.h>

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')

#define TR_STR_HELPER(x) #x
#define TR_STR(x)        TR_STR_HELPER(x)

typedef int (*PFN_x264_param_default_preset)(x264_param_t *, const char *preset, const char *tune);
typedef int (*PFN_x264_param_apply_profile)(x264_param_t *, const char *profile);
typedef void (*PFN_x264_picture_init)(x264_picture_t *);
typedef x264_t *(*PFN_x264_encoder_open)(x264_param_t *);
typedef int (*PFN_x264_encoder_reconfig)(x264_t *, x264_param_t *);
typedef int (*PFN_x264_encoder_encode)(x264_t *, x264_nal_t **, int *, x264_picture_t *, x264_picture_t *);
typedef void (*PFN_x264_encoder_close)(x264_t *);

typedef struct {
    void *so;
    PFN_x264_param_default_preset param_default_preset;
    PFN_x264_param_apply_profile  param_apply_profile;
    PFN_x264_picture_init         picture_init;
    PFN_x264_encoder_open         encoder_open;
    PFN_x264_encoder_reconfig     encoder_reconfig;
    PFN_x264_encoder_encode       encoder_encode;
    PFN_x264_encoder_close        encoder_close;
} tr_x264_libs_t;

typedef struct {
    pthread_mutex_t lock;
    tr_x264_libs_t  libs;
    x264_t         *handle;
    x264_param_t    param;

    uint32_t        enc_w;
    uint32_t        enc_h;
    uint32_t        fps;
    uint32_t        bitrate_bps;
    bool            bitrate_dirty;
    bool            first_frame;
    int64_t         frame_idx;

    uint8_t        *i420_buf;
    size_t          i420_cap;

    tr_packet_cb    on_pkt;
    void           *userdata;
} tr_x264_ctx_t;

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static bool load_sym(void *so, void *out_fn, const char *name) {
    void *sym = dlsym(so, name);
    if (!sym) {
        return false;
    }
    memcpy(out_fn, &sym, sizeof(sym));
    return true;
}

static void x264_unload_libs(tr_x264_libs_t *l) {
    if (l && l->so) {
        dlclose(l->so);
    }
    if (l) {
        memset(l, 0, sizeof(*l));
    }
}

static bool x264_load_libs(tr_x264_libs_t *l) {
    memset(l, 0, sizeof(*l));

    const char *candidates[] = {
        "libx264.so." TR_STR(X264_BUILD),
        "libx264.so",
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i) {
        l->so = dlopen(candidates[i], RTLD_LAZY | RTLD_LOCAL);
        if (l->so) {
            break;
        }
    }
    if (!l->so) {
        return false;
    }

    bool ok = true;
    ok &= load_sym(l->so, &l->param_default_preset, "x264_param_default_preset");
    ok &= load_sym(l->so, &l->param_apply_profile,  "x264_param_apply_profile");
    ok &= load_sym(l->so, &l->picture_init,         "x264_picture_init");
    ok &= load_sym(l->so, &l->encoder_open,         "x264_encoder_open_" TR_STR(X264_BUILD));
    ok &= load_sym(l->so, &l->encoder_reconfig,     "x264_encoder_reconfig");
    ok &= load_sym(l->so, &l->encoder_encode,       "x264_encoder_encode");
    ok &= load_sym(l->so, &l->encoder_close,        "x264_encoder_close");

    if (!ok) {
        x264_unload_libs(l);
        return false;
    }
    return true;
}

static inline uint8_t clamp_u8(int v, int lo, int hi) {
    if (v < lo) return (uint8_t)lo;
    if (v > hi) return (uint8_t)hi;
    return (uint8_t)v;
}

#if defined(__GNUC__) && !defined(__clang__)
#define TR_HOT_VEC __attribute__((optimize("O3")))
#else
#define TR_HOT_VEC
#endif

static TR_HOT_VEC void rgb32_to_i420_bt709(const uint8_t *restrict src, uint32_t src_stride,
                                           uint32_t width, uint32_t height,
                                           uint32_t drm_format, bool y_invert,
                                           uint8_t *restrict dst_y, uint32_t y_stride,
                                           uint8_t *restrict dst_u, uint32_t uv_stride,
                                           uint8_t *restrict dst_v) {
    const bool is_rgbx = (drm_format == TR_DRM_FORMAT_ABGR8888 ||
                          drm_format == TR_DRM_FORMAT_XBGR8888);
    const int r_off = is_rgbx ? 0 : 2;
    const int g_off = 1;
    const int b_off = is_rgbx ? 2 : 0;

    for (uint32_t y = 0; y < height; y += 2U) {
        const uint32_t sy0 = y_invert ? (height - 1U - y) : y;
        const uint32_t sy1 = (y + 1U < height)
                                 ? (y_invert ? (height - 2U - y) : (y + 1U))
                                 : sy0;
        const uint8_t *restrict row0 = src + (size_t)sy0 * src_stride;
        const uint8_t *restrict row1 = src + (size_t)sy1 * src_stride;
        uint8_t *restrict y0 = dst_y + (size_t)y * y_stride;
        uint8_t *restrict y1 = dst_y + (size_t)(y + 1U) * y_stride;
        uint8_t *restrict u_row = dst_u + (size_t)(y >> 1) * uv_stride;
        uint8_t *restrict v_row = dst_v + (size_t)(y >> 1) * uv_stride;

        for (uint32_t x = 0; x < width; x += 2U) {
            const uint8_t *p00 = row0 + (size_t)x * 4U;
            const uint8_t *p01 = p00 + 4U;
            const uint8_t *p10 = row1 + (size_t)x * 4U;
            const uint8_t *p11 = p10 + 4U;

            const int r00 = p00[r_off], g00 = p00[g_off], b00 = p00[b_off];
            const int r01 = p01[r_off], g01 = p01[g_off], b01 = p01[b_off];
            const int r10 = p10[r_off], g10 = p10[g_off], b10 = p10[b_off];
            const int r11 = p11[r_off], g11 = p11[g_off], b11 = p11[b_off];

            y0[x]      = clamp_u8(((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16, 16, 235);
            y0[x + 1U] = clamp_u8(((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16, 16, 235);
            y1[x]      = clamp_u8(((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16, 16, 235);
            y1[x + 1U] = clamp_u8(((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16, 16, 235);

            const int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
            const int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
            const int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;

            u_row[x >> 1] = clamp_u8(((-26 * r_avg - 86 * g_avg + 112 * b_avg + 128) >> 8) + 128, 16, 240);
            v_row[x >> 1] = clamp_u8(((112 * r_avg - 102 * g_avg - 10 * b_avg + 128) >> 8) + 128, 16, 240);
        }
    }
}

static TR_HOT_VEC void rgb32_to_i420_bt709_scaled(const uint8_t *restrict src, uint32_t src_stride,
                                                  uint32_t src_w, uint32_t src_h,
                                                  uint32_t dst_w, uint32_t dst_h,
                                                  uint32_t drm_format, bool y_invert,
                                                  uint8_t *restrict dst_y, uint32_t y_stride,
                                                  uint8_t *restrict dst_u, uint32_t uv_stride,
                                                  uint8_t *restrict dst_v) {
    const bool is_rgbx = (drm_format == TR_DRM_FORMAT_ABGR8888 ||
                          drm_format == TR_DRM_FORMAT_XBGR8888);
    const int r_off = is_rgbx ? 0 : 2;
    const int g_off = 1;
    const int b_off = is_rgbx ? 2 : 0;

    for (uint32_t dy = 0; dy < dst_h; dy += 2U) {
        uint32_t sy0 = (uint32_t)(((uint64_t)dy * src_h) / dst_h);
        uint32_t sy1 = (uint32_t)(((uint64_t)(dy + 1U) * src_h) / dst_h);
        if (sy0 >= src_h) sy0 = src_h - 1U;
        if (sy1 >= src_h) sy1 = src_h - 1U;
        if (y_invert) {
            sy0 = src_h - 1U - sy0;
            sy1 = src_h - 1U - sy1;
        }

        const uint8_t *restrict row0 = src + (size_t)sy0 * src_stride;
        const uint8_t *restrict row1 = src + (size_t)sy1 * src_stride;
        uint8_t *restrict y0 = dst_y + (size_t)dy * y_stride;
        uint8_t *restrict y1 = dst_y + (size_t)(dy + 1U) * y_stride;
        uint8_t *restrict u_row = dst_u + (size_t)(dy >> 1) * uv_stride;
        uint8_t *restrict v_row = dst_v + (size_t)(dy >> 1) * uv_stride;

        for (uint32_t dx = 0; dx < dst_w; dx += 2U) {
            uint32_t sx0 = (uint32_t)(((uint64_t)dx * src_w) / dst_w);
            uint32_t sx1 = (uint32_t)(((uint64_t)(dx + 1U) * src_w) / dst_w);
            if (sx0 >= src_w) sx0 = src_w - 1U;
            if (sx1 >= src_w) sx1 = src_w - 1U;

            const uint8_t *p00 = row0 + (size_t)sx0 * 4U;
            const uint8_t *p01 = row0 + (size_t)sx1 * 4U;
            const uint8_t *p10 = row1 + (size_t)sx0 * 4U;
            const uint8_t *p11 = row1 + (size_t)sx1 * 4U;

            const int r00 = p00[r_off], g00 = p00[g_off], b00 = p00[b_off];
            const int r01 = p01[r_off], g01 = p01[g_off], b01 = p01[b_off];
            const int r10 = p10[r_off], g10 = p10[g_off], b10 = p10[b_off];
            const int r11 = p11[r_off], g11 = p11[g_off], b11 = p11[b_off];

            y0[dx]      = clamp_u8(((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16, 16, 235);
            y0[dx + 1U] = clamp_u8(((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16, 16, 235);
            y1[dx]      = clamp_u8(((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16, 16, 235);
            y1[dx + 1U] = clamp_u8(((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16, 16, 235);

            const int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
            const int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
            const int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;

            u_row[dx >> 1] = clamp_u8(((-26 * r_avg - 86 * g_avg + 112 * b_avg + 128) >> 8) + 128, 16, 240);
            v_row[dx >> 1] = clamp_u8(((112 * r_avg - 102 * g_avg - 10 * b_avg + 128) >> 8) + 128, 16, 240);
        }
    }
}

static void apply_rate_control_params(x264_param_t *p, uint32_t bitrate_bps, uint32_t fps) {
    uint32_t kbps = bitrate_bps / 1000U;
    if (kbps < 300U) kbps = 300U;
    if (kbps > 80000U) kbps = 80000U;

    /* VBV-capped CRF: razor-sharp static desktop text without overshooting BWE target */
    p->rc.i_rc_method       = X264_RC_CRF;
    p->rc.f_rf_constant     = 21.0f;
    p->rc.f_rf_constant_max = 38.0f;
    p->rc.i_vbv_max_bitrate = (int)kbps;
    /* ~350 ms VBV buffer (min 150 kbit) keeps frame bursts bounded on congested links */
    uint32_t buf_kbit = (kbps * 35U) / 100U;
    uint32_t min_buf  = (fps > 0) ? ((kbps * 2U) / fps) : 150U;
    if (min_buf < 150U) min_buf = 150U;
    if (buf_kbit < min_buf) buf_kbit = min_buf;
    p->rc.i_vbv_buffer_size = (int)buf_kbit;
    p->rc.i_qp_min          = 14;
    p->rc.i_qp_max          = 45;
}

void tr_x264_destroy(void *ctx_ptr) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx_ptr;
    if (!enc) {
        return;
    }
    if (enc->handle && enc->libs.encoder_close) {
        enc->libs.encoder_close(enc->handle);
        enc->handle = NULL;
    }
    x264_unload_libs(&enc->libs);
    free(enc->i420_buf);
    pthread_mutex_destroy(&enc->lock);
    free(enc);
}

void *tr_x264_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata) {
    if (!cfg || !on_pkt || cfg->codec != TR_CODEC_H264 ||
        cfg->width < 16U || cfg->height < 16U ||
        cfg->width > 8192U || cfg->height > 8192U) {
        return NULL;
    }

    tr_x264_libs_t libs;
    if (!x264_load_libs(&libs)) {
        return NULL;
    }

    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)calloc(1, sizeof(*enc));
    if (!enc) {
        x264_unload_libs(&libs);
        return NULL;
    }
    pthread_mutex_init(&enc->lock, NULL);
    enc->libs        = libs;
    enc->enc_w       = cfg->width & ~1U;
    enc->enc_h       = cfg->height & ~1U;
    enc->fps         = (cfg->fps > 0U && cfg->fps <= 240U) ? cfg->fps : 60U;
    enc->bitrate_bps = (cfg->bitrate_bps > 0U) ? cfg->bitrate_bps : 8000000U;
    enc->first_frame = true;
    enc->on_pkt      = on_pkt;
    enc->userdata    = userdata;

    size_t y_bytes  = (size_t)enc->enc_w * (size_t)enc->enc_h;
    size_t uv_bytes = (size_t)(enc->enc_w >> 1) * (size_t)(enc->enc_h >> 1);
    enc->i420_cap   = y_bytes + uv_bytes * 2U + 64U;
    enc->i420_buf   = (uint8_t *)malloc(enc->i420_cap);
    if (!enc->i420_buf) {
        tr_x264_destroy(enc);
        return NULL;
    }

    if (enc->libs.param_default_preset(&enc->param, "ultrafast", "zerolatency") < 0) {
        tr_x264_destroy(enc);
        return NULL;
    }

    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int threads = (ncpu > 1) ? (int)ncpu : 1;
    if (threads > 6) threads = 6;

    enc->param.i_threads          = threads;
    enc->param.b_sliced_threads   = 1;
    enc->param.i_lookahead_threads = 1;
    enc->param.i_sync_lookahead   = 0;
    enc->param.i_width            = (int)enc->enc_w;
    enc->param.i_height           = (int)enc->enc_h;
    enc->param.i_csp              = X264_CSP_I420;
    enc->param.i_bitdepth         = 8;
    enc->param.i_fps_num          = enc->fps;
    enc->param.i_fps_den          = 1;
    enc->param.i_timebase_num     = 1;
    enc->param.i_timebase_den     = enc->fps;
    enc->param.b_vfr_input        = 0;
    enc->param.i_bframe           = 0;
    enc->param.i_scenecut_threshold = 0;
    enc->param.i_keyint_max       = X264_KEYINT_MAX_INFINITE;
    enc->param.b_intra_refresh    = 0;
    enc->param.b_repeat_headers   = 1;
    enc->param.b_annexb           = 1;
    enc->param.b_aud              = 0;
    enc->param.i_nal_hrd          = X264_NAL_HRD_NONE;
    enc->param.i_log_level        = X264_LOG_ERROR;

    /* BT.709 colorimetry matching rgb32_to_i420_bt709 */
    enc->param.vui.b_fullrange    = 0;
    enc->param.vui.i_colorprim    = 1;
    enc->param.vui.i_transfer     = 1;
    enc->param.vui.i_colmatrix    = 1;

    apply_rate_control_params(&enc->param, enc->bitrate_bps, enc->fps);

    const char *prof = "high";
    if (cfg->h264_profile_idc == 66U) {
        prof = "baseline";
    } else if (cfg->h264_profile_idc == 77U) {
        prof = "main";
    }
    if (enc->libs.param_apply_profile(&enc->param, prof) < 0) {
        tr_x264_destroy(enc);
        return NULL;
    }

    enc->handle = enc->libs.encoder_open(&enc->param);
    if (!enc->handle) {
        tr_x264_destroy(enc);
        return NULL;
    }

    return enc;
}

int tr_x264_encode(void *ctx_ptr, const tr_frame_t *frame, bool force_idr) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx_ptr;
    if (!enc || !enc->handle || !frame || frame->width < 2U || frame->height < 2U) {
        return -1;
    }

    const uint8_t *pixels = NULL;
    void *dmabuf_map = MAP_FAILED;
    size_t dmabuf_map_len = 0;
    bool dmabuf_synced = false;

    uint32_t src_stride = frame->stride ? frame->stride : (frame->width * 4U);
    if (src_stride < frame->width * 4U) {
        return -1;
    }

    if (frame->is_dmabuf) {
        /* Only linear (modifier == 0) DMA-BUFs can be read directly via mmap;
         * tiled buffers return -1 so tr_host_media cleanly falls back to SHM capture. */
        if (frame->dmabuf_fd < 0 || frame->drm_modifier != 0ULL) {
            return -1;
        }
        dmabuf_map_len = (size_t)src_stride * (size_t)frame->height;
        dmabuf_map = mmap(NULL, dmabuf_map_len, PROT_READ, MAP_SHARED, frame->dmabuf_fd, 0);
        if (dmabuf_map == MAP_FAILED) {
            return -1;
        }
        struct dma_buf_sync sync_start = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
        if (ioctl(frame->dmabuf_fd, DMA_BUF_IOCTL_SYNC, &sync_start) == 0) {
            dmabuf_synced = true;
        }
        pixels = (const uint8_t *)dmabuf_map;
    } else {
        if (!frame->shm_data) {
            return -1;
        }
        size_t min_bytes = (size_t)src_stride * (size_t)(frame->height - 1U) + (size_t)frame->width * 4U;
        if (frame->shm_size > 0 && frame->shm_size < min_bytes) {
            return -1;
        }
        pixels = frame->shm_data;
    }

    pthread_mutex_lock(&enc->lock);
    double t0 = mono_ms();
    int rc = -1;

    if (enc->bitrate_dirty) {
        apply_rate_control_params(&enc->param, enc->bitrate_bps, enc->fps);
        (void)enc->libs.encoder_reconfig(enc->handle, &enc->param);
        enc->bitrate_dirty = false;
    }

    uint32_t y_stride  = enc->enc_w;
    uint32_t uv_stride = enc->enc_w >> 1;
    size_t y_bytes     = (size_t)y_stride * (size_t)enc->enc_h;
    size_t uv_bytes    = (size_t)uv_stride * (size_t)(enc->enc_h >> 1);
    uint8_t *dst_y     = enc->i420_buf;
    uint8_t *dst_u     = dst_y + y_bytes;
    uint8_t *dst_v     = dst_u + uv_bytes;

    if (frame->width == enc->enc_w && frame->height == enc->enc_h) {
        rgb32_to_i420_bt709(pixels, src_stride, enc->enc_w, enc->enc_h,
                            frame->drm_format, frame->y_invert,
                            dst_y, y_stride, dst_u, uv_stride, dst_v);
    } else {
        rgb32_to_i420_bt709_scaled(pixels, src_stride,
                                   frame->width, frame->height,
                                   enc->enc_w, enc->enc_h,
                                   frame->drm_format, frame->y_invert,
                                   dst_y, y_stride, dst_u, uv_stride, dst_v);
    }

    if (dmabuf_map != MAP_FAILED) {
        if (dmabuf_synced) {
            struct dma_buf_sync sync_end = { .flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ };
            (void)ioctl(frame->dmabuf_fd, DMA_BUF_IOCTL_SYNC, &sync_end);
        }
        munmap(dmabuf_map, dmabuf_map_len);
        dmabuf_map = MAP_FAILED;
    }

    bool want_idr = force_idr || enc->first_frame;

    x264_picture_t pic_in;
    x264_picture_t pic_out;
    enc->libs.picture_init(&pic_in);
    enc->libs.picture_init(&pic_out);

    pic_in.img.i_csp       = X264_CSP_I420;
    pic_in.img.i_plane     = 3;
    pic_in.img.i_stride[0] = (int)y_stride;
    pic_in.img.i_stride[1] = (int)uv_stride;
    pic_in.img.i_stride[2] = (int)uv_stride;
    pic_in.img.plane[0]    = dst_y;
    pic_in.img.plane[1]    = dst_u;
    pic_in.img.plane[2]    = dst_v;
    pic_in.i_pts           = enc->frame_idx++;
    pic_in.i_type          = want_idr ? X264_TYPE_IDR : X264_TYPE_AUTO;

    if (frame->is_settle && !want_idr) {
        /* Post-motion static refinement: sharpen text cleanly */
        pic_in.i_qpplus1 = 17 + 1;
    }

    x264_nal_t *nals = NULL;
    int i_nal = 0;
    int bytes = enc->libs.encoder_encode(enc->handle, &nals, &i_nal, &pic_in, &pic_out);
    if (bytes > 0 && i_nal > 0 && nals && nals[0].p_payload) {
        double encode_ms = mono_ms() - t0;
        bool is_kf = want_idr || (pic_out.b_keyframe != 0);
        for (int i = 0; !is_kf && i < i_nal; ++i) {
            if (nals[i].i_type == NAL_SLICE_IDR) {
                is_kf = true;
            }
        }
        tr_encoded_pkt_t pkt;
        pkt.data        = nals[0].p_payload;
        pkt.size        = (size_t)bytes;
        pkt.pts_us      = frame->pts_us;
        pkt.is_keyframe = is_kf;
        pkt.encode_ms   = encode_ms;
        enc->on_pkt(&pkt, enc->userdata);
        enc->first_frame = false;
        rc = 0;
    } else if (bytes == 0) {
        rc = 0;
    }

    pthread_mutex_unlock(&enc->lock);

    if (dmabuf_map != MAP_FAILED) {
        munmap(dmabuf_map, dmabuf_map_len);
    }
    return rc;
}

int tr_x264_set_bitrate(void *ctx_ptr, uint32_t bitrate_bps) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx_ptr;
    if (!enc || bitrate_bps == 0U) {
        return -1;
    }
    pthread_mutex_lock(&enc->lock);
    if (enc->bitrate_bps != bitrate_bps) {
        enc->bitrate_bps   = bitrate_bps;
        enc->bitrate_dirty = true;
    }
    pthread_mutex_unlock(&enc->lock);
    return 0;
}

const char *tr_x264_backend_name(const void *ctx_ptr) {
    (void)ctx_ptr;
    return "x264_h264";
}

bool tr_x264_supports_hevc(void) {
    return false;
}

bool tr_x264_probe(bool *has_h264, char *vendor_out, size_t vendor_cap) {
    if (has_h264) *has_h264 = false;
    if (vendor_out && vendor_cap > 0) vendor_out[0] = '\0';

    tr_x264_libs_t libs;
    if (!x264_load_libs(&libs)) {
        return false;
    }
    x264_unload_libs(&libs);
    if (has_h264) *has_h264 = true;
    if (vendor_out && vendor_cap > 0) {
        snprintf(vendor_out, vendor_cap, "software/libx264");
    }
    return true;
}
