#include "encoder_win.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <wels/codec_api.h>
#include <libyuv.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

struct nex_win_encoder {
    int width;
    int height;
    int max_fps;
    uint32_t bitrate_bps;
    uint64_t frame_index;

    uint8_t *i420_buf;
    size_t   i420_cap;
    uint8_t *scaled_buf;
    size_t   scaled_cap;

    ISVCEncoder *oh264;
};

static int au_ensure(nex_win_au_t *buf, size_t need) {
    if (buf->cap >= need) return 0;
    size_t ncap = buf->cap ? buf->cap * 2 : 65536;
    while (ncap < need) ncap *= 2;
    uint8_t *p = (uint8_t *)realloc(buf->data, ncap);
    if (!p) return -1;
    buf->data = p;
    buf->cap = ncap;
    return 0;
}

static int au_append(nex_win_au_t *buf, const uint8_t *src, size_t n) {
    if (n == 0) return 0;
    if (au_ensure(buf, buf->len + n) != 0) return -1;
    memcpy(buf->data + buf->len, src, n);
    buf->len += n;
    return 0;
}

void nex_win_au_free(nex_win_au_t *buf) {
    if (!buf) return;
    free(buf->data);
    buf->data = NULL;
    buf->len = 0;
    buf->cap = 0;
}

void nex_win_free_buf(void *p) {
    free(p);
}

static int ensure_i420_buf(nex_win_encoder_t *e, int w, int h) {
    size_t y_size = (size_t)w * (size_t)h;
    size_t uv_size = (size_t)((w + 1) / 2) * (size_t)((h + 1) / 2);
    size_t total = y_size + 2 * uv_size;
    if (e->i420_cap >= total) return 0;
    uint8_t *p = (uint8_t *)realloc(e->i420_buf, total);
    if (!p) return -1;
    e->i420_buf = p;
    e->i420_cap = total;
    return 0;
}

static int init_openh264(nex_win_encoder_t *e) {
    if (WelsCreateSVCEncoder(&e->oh264) != 0 || !e->oh264) {
        return -1;
    }
    SEncParamExt param;
    memset(&param, 0, sizeof(param));
    (*e->oh264)->GetDefaultParams(e->oh264, &param);

    param.iUsageType = SCREEN_CONTENT_REAL_TIME;
    param.iPicWidth = e->width;
    param.iPicHeight = e->height;
    param.iTargetBitrate = (int)e->bitrate_bps;
    param.iMaxBitrate = (int)(e->bitrate_bps + e->bitrate_bps / 2);
    param.iRCMode = RC_BITRATE_MODE;
    param.fMaxFrameRate = (float)(e->max_fps > 0 ? e->max_fps : 30);
    param.iComplexityMode = LOW_COMPLEXITY;
    param.uiIntraPeriod = 0;
    param.bEnableFrameSkip = false;
    param.bEnableDenoise = false;
    param.bEnableBackgroundDetection = true;
    param.bEnableAdaptiveQuant = true;
    param.bEnableSceneChangeDetect = true;
    param.bEnableLongTermReference = false;
    param.eSpsPpsIdStrategy = CONSTANT_ID;
    param.bPrefixNalAddingCtrl = false;
    param.iMultipleThreadIdc = 0;
    param.iSpatialLayerNum = 1;
    param.sSpatialLayers[0].iVideoWidth = e->width;
    param.sSpatialLayers[0].iVideoHeight = e->height;
    param.sSpatialLayers[0].fFrameRate = param.fMaxFrameRate;
    param.sSpatialLayers[0].iSpatialBitrate = param.iTargetBitrate;
    param.sSpatialLayers[0].iMaxSpatialBitrate = param.iMaxBitrate;
    param.sSpatialLayers[0].uiProfileIdc = PRO_BASELINE;
    param.sSpatialLayers[0].sSliceArgument.uiSliceMode = SM_SINGLE_SLICE;

    int trace_level = WELS_LOG_QUIET;
    (*e->oh264)->SetOption(e->oh264, ENCODER_OPTION_TRACE_LEVEL, &trace_level);

    if ((*e->oh264)->InitializeExt(e->oh264, &param) != cmResultSuccess) {
        WelsDestroySVCEncoder(e->oh264);
        e->oh264 = NULL;
        return -1;
    }
    int fmt = videoFormatI420;
    (*e->oh264)->SetOption(e->oh264, ENCODER_OPTION_DATAFORMAT, &fmt);
    return 0;
}

static void destroy_openh264(nex_win_encoder_t *e) {
    if (e->oh264) {
        (*e->oh264)->Uninitialize(e->oh264);
        WelsDestroySVCEncoder(e->oh264);
        e->oh264 = NULL;
    }
}

nex_win_encoder_t *nex_win_encoder_create(int width, int height, int max_fps, uint32_t bitrate_bps) {
    if (width <= 0) width = 1280;
    if (height <= 0) height = 720;
    if (width & 1) width++;
    if (height & 1) height++;
    if (max_fps <= 0) max_fps = 30;
    if (bitrate_bps == 0) bitrate_bps = 4000000;

    nex_win_encoder_t *e = (nex_win_encoder_t *)calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->width = width;
    e->height = height;
    e->max_fps = max_fps;
    e->bitrate_bps = bitrate_bps;

    if (ensure_i420_buf(e, width, height) != 0 || init_openh264(e) != 0) {
        nex_win_encoder_destroy(e);
        return NULL;
    }
    return e;
}

void nex_win_encoder_destroy(nex_win_encoder_t *e) {
    if (!e) return;
    destroy_openh264(e);
    free(e->i420_buf);
    free(e->scaled_buf);
    free(e);
}

int nex_win_encoder_set_bitrate(nex_win_encoder_t *e, uint32_t bitrate_bps) {
    if (!e || bitrate_bps == 0) return -1;
    e->bitrate_bps = bitrate_bps;
    if (e->oh264) {
        SBitrateInfo bi;
        memset(&bi, 0, sizeof(bi));
        bi.iLayer = SPATIAL_LAYER_ALL;
        bi.iBitrate = (int)bitrate_bps;
        (*e->oh264)->SetOption(e->oh264, ENCODER_OPTION_BITRATE, &bi);
    }
    return 0;
}

int nex_win_encoder_set_fps(nex_win_encoder_t *e, int max_fps) {
    if (!e || max_fps <= 0) return -1;
    e->max_fps = max_fps;
    if (e->oh264) {
        float fps = (float)max_fps;
        (*e->oh264)->SetOption(e->oh264, ENCODER_OPTION_FRAME_RATE, &fps);
    }
    return 0;
}

int nex_win_encoder_reconfigure(nex_win_encoder_t *e, int width, int height, int max_fps, uint32_t bitrate_bps) {
    if (!e) return -1;
    if (width & 1) width++;
    if (height & 1) height++;
    if (width <= 0 || height <= 0) return -1;
    if (max_fps > 0) e->max_fps = max_fps;
    if (bitrate_bps > 0) e->bitrate_bps = bitrate_bps;
    if (e->width == width && e->height == height && e->oh264) {
        nex_win_encoder_set_fps(e, e->max_fps);
        nex_win_encoder_set_bitrate(e, e->bitrate_bps);
        return 0;
    }
    destroy_openh264(e);
    e->width = width;
    e->height = height;
    e->frame_index = 0;
    if (ensure_i420_buf(e, width, height) != 0) return -1;
    return init_openh264(e);
}

int nex_win_encoder_encode_bgra(
    nex_win_encoder_t *e,
    const uint8_t *bgra,
    int stride_bytes,
    int width,
    int height,
    uint64_t pts_us,
    int force_idr,
    nex_win_au_t *out)
{
    if (!e || !e->oh264 || !bgra || !out || width <= 0 || height <= 0) return -1;

    const uint8_t *src = bgra;
    int src_stride = stride_bytes;

    if (width != e->width || height != e->height) {
        size_t need = (size_t)e->width * (size_t)e->height * 4;
        if (need > e->scaled_cap) {
            uint8_t *nb = (uint8_t *)realloc(e->scaled_buf, need);
            if (!nb) return -1;
            e->scaled_buf = nb;
            e->scaled_cap = need;
        }
        ARGBScale(bgra, stride_bytes, width, height,
                  e->scaled_buf, e->width * 4, e->width, e->height,
                  kFilterBilinear);
        src = e->scaled_buf;
        src_stride = e->width * 4;
    }

    int w = e->width;
    int h = e->height;
    uint8_t *y = e->i420_buf;
    uint8_t *u = y + (size_t)w * (size_t)h;
    uint8_t *v = u + (size_t)(w / 2) * (size_t)(h / 2);

    if (ARGBToI420(src, src_stride, y, w, u, w / 2, v, w / 2, w, h) != 0) {
        return -1;
    }

    if (force_idr || e->frame_index == 0) {
        (*e->oh264)->ForceIntraFrame(e->oh264, true);
    }

    SSourcePicture pic;
    memset(&pic, 0, sizeof(pic));
    pic.iPicWidth = w;
    pic.iPicHeight = h;
    pic.iColorFormat = videoFormatI420;
    pic.uiTimeStamp = (long long)(pts_us / 1000);
    pic.iStride[0] = w;
    pic.iStride[1] = w / 2;
    pic.iStride[2] = w / 2;
    pic.pData[0] = y;
    pic.pData[1] = u;
    pic.pData[2] = v;

    SFrameBSInfo bs;
    memset(&bs, 0, sizeof(bs));
    if ((*e->oh264)->EncodeFrame(e->oh264, &pic, &bs) != cmResultSuccess) return -1;
    if (bs.eFrameType == videoFrameTypeSkip || bs.iLayerNum <= 0) return 0;

    out->len = 0;
    out->is_idr = (bs.eFrameType == videoFrameTypeIDR) ? 1 : 0;

    int has_sps = 0;
    for (int l = 0; l < bs.iLayerNum; l++) {
        SLayerBSInfo *layer = &bs.sLayerInfo[l];
        uint8_t *ptr = layer->pBsBuf;
        for (int n = 0; n < layer->iNalCount; n++) {
            int nlen = layer->pNalLengthInByte[n];
            if (nlen >= 5) {
                uint8_t nal_hdr = (ptr[0] == 0 && ptr[1] == 0 && ptr[2] == 0 && ptr[3] == 1)
                    ? ptr[4] : ((ptr[0] == 0 && ptr[1] == 0 && ptr[2] == 1) ? ptr[3] : 0);
                if ((nal_hdr & 0x1F) == 7) has_sps = 1;
            }
            ptr += nlen;
        }
    }
    if (out->is_idr && !has_sps) {
        SFrameBSInfo ps;
        memset(&ps, 0, sizeof(ps));
        if ((*e->oh264)->EncodeParameterSets(e->oh264, &ps) == cmResultSuccess) {
            for (int l = 0; l < ps.iLayerNum; l++) {
                SLayerBSInfo *layer = &ps.sLayerInfo[l];
                size_t lbytes = 0;
                for (int n = 0; n < layer->iNalCount; n++) lbytes += (size_t)layer->pNalLengthInByte[n];
                if (au_append(out, layer->pBsBuf, lbytes) != 0) return -1;
            }
        }
    }

    for (int l = 0; l < bs.iLayerNum; l++) {
        SLayerBSInfo *layer = &bs.sLayerInfo[l];
        size_t lbytes = 0;
        for (int n = 0; n < layer->iNalCount; n++) lbytes += (size_t)layer->pNalLengthInByte[n];
        if (au_append(out, layer->pBsBuf, lbytes) != 0) return -1;
    }

    if (out->len > 0) {
        e->frame_index++;
        return 1;
    }
    return 0;
}

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
    int      err;
} png_vec_t;

static void png_write_cb(void *ctx, void *data, int size) {
    png_vec_t *v = (png_vec_t *)ctx;
    if (v->err || size <= 0) return;
    size_t need = v->len + (size_t)size;
    if (need > v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 65536;
        while (ncap < need) ncap *= 2;
        uint8_t *p = (uint8_t *)realloc(v->data, ncap);
        if (!p) { v->err = 1; return; }
        v->data = p;
        v->cap = ncap;
    }
    memcpy(v->data + v->len, data, (size_t)size);
    v->len += (size_t)size;
}

uint8_t *nex_win_encode_bgra_to_png(
    const uint8_t *bgra,
    int src_stride,
    int src_w,
    int src_h,
    int max_w,
    int max_h,
    int *out_img_w,
    int *out_img_h,
    size_t *out_len)
{
    if (!bgra || src_w <= 0 || src_h <= 0 || !out_len) return NULL;
    int dst_w = src_w;
    int dst_h = src_h;
    if (max_w > 0 && dst_w > max_w) {
        dst_h = (int)((int64_t)dst_h * max_w / dst_w);
        dst_w = max_w;
    }
    if (max_h > 0 && dst_h > max_h) {
        dst_w = (int)((int64_t)dst_w * max_h / dst_h);
        dst_h = max_h;
    }
    if (dst_w < 1) dst_w = 1;
    if (dst_h < 1) dst_h = 1;

    uint8_t *scaled = NULL;
    const uint8_t *src_rgba = bgra;
    int stride_rgba = src_stride;
    if (dst_w != src_w || dst_h != src_h) {
        scaled = (uint8_t *)malloc((size_t)dst_w * (size_t)dst_h * 4);
        if (!scaled) return NULL;
        ARGBScale(bgra, src_stride, src_w, src_h,
                  scaled, dst_w * 4, dst_w, dst_h,
                  kFilterBilinear);
        src_rgba = scaled;
        stride_rgba = dst_w * 4;
    }

    uint8_t *rgb = (uint8_t *)malloc((size_t)dst_w * (size_t)dst_h * 3);
    if (!rgb) {
        free(scaled);
        return NULL;
    }
    for (int y = 0; y < dst_h; y++) {
        const uint8_t *row = src_rgba + (size_t)y * (size_t)stride_rgba;
        uint8_t *drow = rgb + (size_t)y * (size_t)dst_w * 3;
        for (int x = 0; x < dst_w; x++) {
            drow[x * 3 + 0] = row[x * 4 + 2];
            drow[x * 3 + 1] = row[x * 4 + 1];
            drow[x * 3 + 2] = row[x * 4 + 0];
        }
    }
    free(scaled);

    png_vec_t vec = { NULL, 0, 0, 0 };
    stbi_write_png_compression_level = 6;
    int ok = stbi_write_png_to_func(png_write_cb, &vec, dst_w, dst_h, 3, rgb, dst_w * 3);
    free(rgb);
    if (!ok || vec.err || !vec.data) {
        free(vec.data);
        return NULL;
    }
    if (out_img_w) *out_img_w = dst_w;
    if (out_img_h) *out_img_h = dst_h;
    *out_len = vec.len;
    return vec.data;
}
