#ifndef NEX_ENCODER_C_H
#define NEX_ENCODER_C_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NEX_CODEC_H264 = 1,
    NEX_CODEC_H265 = 2,
    NEX_CODEC_AV1  = 3
} nex_codec_id_t;

typedef struct nex_encoder nex_encoder_t;

typedef struct {
    int  has_gpu;
    char render_node[128];
    int  vaapi_h264;
    int  vaapi_h265;
    int  vaapi_av1;
    int  nvenc_h264;
    int  nvenc_h265;
    int  nvenc_av1;
} nex_gpu_probe_t;

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
    int      is_idr;
    int      is_hw;
    uint16_t codec_id;
} nex_au_buffer_t;

/* Probe /dev/dri/renderD* and runtime dlopen libva / libnvidia-encode */
void nex_probe_gpu(nex_gpu_probe_t *out);

/* Create an in-process encoder (OpenH264 / kvazaar / SVT-AV1, or dlopen VA-API / NVENC) */
nex_encoder_t *nex_encoder_create(
    int codec_id,
    int prefer_hw,
    int width,
    int height,
    int max_fps,
    uint32_t bitrate_bps,
    char *out_name,
    size_t out_name_len,
    int *out_is_hw);

void nex_encoder_destroy(nex_encoder_t *enc);

int nex_encoder_set_bitrate(nex_encoder_t *enc, uint32_t bitrate_bps);
int nex_encoder_set_fps(nex_encoder_t *enc, int max_fps);
int nex_encoder_reconfigure(nex_encoder_t *enc, int width, int height, int max_fps, uint32_t bitrate_bps);

/* Encode an ARGB8888/XRGB8888 (BGRA byte-order on LE) framebuffer into Annex-B / OBU Access Unit.
 * Returns 1 if an AU was written to `out`, 0 if buffered/skipped, <0 on error. */
int nex_encoder_encode_argb(
    nex_encoder_t *enc,
    const uint8_t *argb,
    int stride_bytes,
    int width,
    int height,
    uint64_t pts_us,
    int force_idr,
    nex_au_buffer_t *out);

void nex_au_buffer_free(nex_au_buffer_t *buf);

/* Lossless PNG snapshot encoding (optionally scaled to fit max_w x max_h via libyuv) */
uint8_t *nex_encode_argb_to_png(
    const uint8_t *argb,
    int src_stride,
    int src_w,
    int src_h,
    int max_w,
    int max_h,
    int *out_img_w,
    int *out_img_h,
    size_t *out_len);

void nex_free_buf(void *p);

#ifdef __cplusplus
}
#endif

#endif /* NEX_ENCODER_C_H */
