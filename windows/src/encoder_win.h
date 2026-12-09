#ifndef NEX_ENCODER_WIN_H
#define NEX_ENCODER_WIN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nex_win_encoder nex_win_encoder_t;

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
    int      is_idr;
} nex_win_au_t;

nex_win_encoder_t *nex_win_encoder_create(int width, int height, int max_fps, uint32_t bitrate_bps);
void nex_win_encoder_destroy(nex_win_encoder_t *enc);

int nex_win_encoder_set_bitrate(nex_win_encoder_t *enc, uint32_t bitrate_bps);
int nex_win_encoder_set_fps(nex_win_encoder_t *enc, int max_fps);
int nex_win_encoder_reconfigure(nex_win_encoder_t *enc, int width, int height, int max_fps, uint32_t bitrate_bps);

/* Encode top-down BGRA32 framebuffer into H.264 Annex-B AU.
 * Returns 1 if an AU was written to `out`, 0 if skipped, <0 on error. */
int nex_win_encoder_encode_bgra(
    nex_win_encoder_t *enc,
    const uint8_t *bgra,
    int stride_bytes,
    int width,
    int height,
    uint64_t pts_us,
    int force_idr,
    nex_win_au_t *out);

void nex_win_au_free(nex_win_au_t *buf);

uint8_t *nex_win_encode_bgra_to_png(
    const uint8_t *bgra,
    int src_stride,
    int src_w,
    int src_h,
    int max_w,
    int max_h,
    int *out_img_w,
    int *out_img_h,
    size_t *out_len);

void nex_win_free_buf(void *p);

#ifdef __cplusplus
}
#endif

#endif /* NEX_ENCODER_WIN_H */
