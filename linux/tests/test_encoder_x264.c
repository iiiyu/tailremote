#ifdef NDEBUG
#undef NDEBUG
#endif
#include "tr_encoder.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void *tr_x264_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
extern int tr_x264_encode(void *ctx, const tr_frame_t *frame, bool force_idr);
extern int tr_x264_set_bitrate(void *ctx, uint32_t bitrate_bps);
extern const char *tr_x264_backend_name(const void *ctx);
extern void tr_x264_destroy(void *ctx);
extern bool tr_x264_probe(bool *has_h264, char *vendor_out, size_t vendor_cap);

typedef struct {
    int count;
    int keyframes;
    size_t last_size;
    bool saw_sps;
    bool saw_pps;
    bool saw_idr;
    double total_ms;
} pkt_capture_t;

static void inspect_annexb(const uint8_t *buf, size_t len, pkt_capture_t *st) {
    for (size_t i = 0; i + 4 < len; ++i) {
        size_t sc_len = 0;
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            sc_len = 3;
        } else if (i + 4 < len && buf[i] == 0 && buf[i + 1] == 0 &&
                   buf[i + 2] == 0 && buf[i + 3] == 1) {
            sc_len = 4;
        }
        if (sc_len > 0 && i + sc_len < len) {
            uint8_t nal_type = buf[i + sc_len] & 0x1FU;
            if (nal_type == 7U) st->saw_sps = true;
            if (nal_type == 8U) st->saw_pps = true;
            if (nal_type == 5U) st->saw_idr = true;
            i += sc_len;
        }
    }
}

static void on_pkt(const tr_encoded_pkt_t *pkt, void *userdata) {
    pkt_capture_t *st = (pkt_capture_t *)userdata;
    assert(pkt != NULL);
    assert(pkt->data != NULL);
    assert(pkt->size > 0);
    st->count++;
    if (pkt->is_keyframe) st->keyframes++;
    st->last_size = pkt->size;
    st->total_ms += pkt->encode_ms;
    inspect_annexb(pkt->data, pkt->size, st);
}

int main(void) {
    bool has_h264 = false;
    char vendor[64] = {0};
    if (!tr_x264_probe(&has_h264, vendor, sizeof(vendor))) {
        printf("[test_encoder_x264] libx264 not installed at runtime, skipping\n");
        return 0;
    }
    assert(has_h264);
    assert(strstr(vendor, "x264") != NULL);

    const uint32_t w = 1280;
    const uint32_t h = 800;
    const uint32_t stride = w * 4U;
    uint8_t *pixels = (uint8_t *)malloc((size_t)stride * h);
    assert(pixels != NULL);

    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t *p = pixels + (size_t)y * stride + (size_t)x * 4U;
            p[0] = (uint8_t)(x & 0xFFU);
            p[1] = (uint8_t)(y & 0xFFU);
            p[2] = (uint8_t)((x ^ y) & 0xFFU);
            p[3] = 0xFFU;
        }
    }

    tr_encoder_cfg_t cfg = {
        .codec = TR_CODEC_H264,
        .width = w,
        .height = h,
        .fps = 60,
        .bitrate_bps = 8000000U,
        .h264_profile_idc = 100,
        .h264_profile_iop = 0,
    };

    pkt_capture_t cap;
    memset(&cap, 0, sizeof(cap));
    void *enc = tr_x264_create(&cfg, on_pkt, &cap);
    assert(enc != NULL);
    assert(strcmp(tr_x264_backend_name(enc), "x264_h264") == 0);

    tr_frame_t f;
    memset(&f, 0, sizeof(f));
    f.width      = w;
    f.height     = h;
    f.stride     = stride;
    f.drm_format = ((uint32_t)'X' | ((uint32_t)'R' << 8) | ((uint32_t)'2' << 16) | ((uint32_t)'4' << 24));
    f.shm_data   = pixels;
    f.shm_size   = (size_t)stride * h;
    f.dmabuf_fd  = -1;

    /* Frame 0: initial IDR with SPS + PPS */
    f.pts_us = 1000;
    int rc0 = tr_x264_encode(enc, &f, true);
    assert(rc0 == 0);
    assert(cap.count == 1);
    assert(cap.keyframes == 1);
    assert(cap.saw_sps && cap.saw_pps && cap.saw_idr);

    /* Frames 1..15: P-frames + dynamic bitrate reconfiguration + settle frame */
    for (int i = 1; i <= 15; ++i) {
        if (i == 5) {
            int rcb = tr_x264_set_bitrate(enc, 4000000U);
            assert(rcb == 0);
        }
        pixels[(i * 97) % ((size_t)stride * h)] ^= 0x5AU;
        f.pts_us = 1000 + (int64_t)i * 16666;
        f.is_settle = (i == 15);
        int rci = tr_x264_encode(enc, &f, false);
        assert(rci == 0);
    }
    assert(cap.count == 16);
    assert(cap.keyframes == 1);

    /* Frame 16: explicit PLI force_idr */
    f.pts_us = 1000 + 16 * 16666;
    f.is_settle = false;
    int rc16 = tr_x264_encode(enc, &f, true);
    assert(rc16 == 0);
    assert(cap.count == 17);
    assert(cap.keyframes == 2);

    printf("[test_encoder_x264] PASS 17 frames @ 1280x800 (avg %.2f ms/frame, last=%zu B)\n",
           cap.total_ms / 17.0, cap.last_size);

    tr_x264_destroy(enc);
    free(pixels);
    return 0;
}
