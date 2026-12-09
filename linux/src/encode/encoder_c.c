#define _GNU_SOURCE
#include "encoder_c.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <wels/codec_api.h>
#define KVZ_STATIC_LIB 1
#include <kvazaar.h>
#include <svt-av1/EbSvtAv1Enc.h>
#include <libyuv.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

/* ============================================================================
 * Buffer helpers
 * ========================================================================== */

static int au_ensure(nex_au_buffer_t *buf, size_t need) {
    if (buf->cap >= need) return 0;
    size_t ncap = buf->cap ? buf->cap * 2 : 65536;
    while (ncap < need) ncap *= 2;
    uint8_t *p = (uint8_t *)realloc(buf->data, ncap);
    if (!p) return -1;
    buf->data = p;
    buf->cap = ncap;
    return 0;
}

static int au_append(nex_au_buffer_t *buf, const uint8_t *src, size_t n) {
    if (n == 0) return 0;
    if (au_ensure(buf, buf->len + n) != 0) return -1;
    memcpy(buf->data + buf->len, src, n);
    buf->len += n;
    return 0;
}

void nex_au_buffer_free(nex_au_buffer_t *buf) {
    if (!buf) return;
    free(buf->data);
    buf->data = NULL;
    buf->len = 0;
    buf->cap = 0;
}

void nex_free_buf(void *p) {
    free(p);
}

/* ============================================================================
 * Runtime dlopen GPU capability probe (VA-API / NVENC)
 * ========================================================================== */

typedef void *VADisplay;
typedef int VAStatus;
typedef int VAProfile;
typedef int VAEntrypoint;

enum {
    VAProfileH264ConstrainedBaseline = 13,
    VAProfileH264Main                = 6,
    VAProfileH264High                = 7,
    VAProfileHEVCMain                = 17,
    VAProfileAV1Profile0             = 32,
    VAEntrypointEncSlice             = 6,
    VAEntrypointEncSliceLP           = 8
};

static int va_has_encode_profile(
    void *libva,
    VADisplay dpy,
    const VAProfile *profiles,
    int num_profiles)
{
    typedef int (*fn_max_eps)(VADisplay);
    typedef VAStatus (*fn_query_eps)(VADisplay, VAProfile, VAEntrypoint *, int *);
    fn_max_eps max_eps_fn = (fn_max_eps)dlsym(libva, "vaMaxNumEntrypoints");
    fn_query_eps query_fn = (fn_query_eps)dlsym(libva, "vaQueryConfigEntrypoints");
    if (!max_eps_fn || !query_fn) return 0;

    int max_eps = max_eps_fn(dpy);
    if (max_eps <= 0 || max_eps > 64) max_eps = 32;
    VAEntrypoint eps[64];
    for (int i = 0; i < num_profiles; i++) {
        int n = 0;
        if (query_fn(dpy, profiles[i], eps, &n) == 0) {
            for (int j = 0; j < n && j < max_eps; j++) {
                if (eps[j] == VAEntrypointEncSlice || eps[j] == VAEntrypointEncSliceLP) {
                    return 1;
                }
            }
        }
    }
    return 0;
}

void nex_probe_gpu(nex_gpu_probe_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));

    int drm_fd = -1;
    for (int i = 128; i < 136; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
            drm_fd = fd;
            snprintf(out->render_node, sizeof(out->render_node), "%s", path);
            break;
        }
    }

    /* Probe VA-API via runtime dlopen (zero link-time dependency on libva.so.2) */
    if (drm_fd >= 0) {
        void *libva = dlopen("libva.so.2", RTLD_LAZY | RTLD_LOCAL);
        void *libva_drm = dlopen("libva-drm.so.2", RTLD_LAZY | RTLD_LOCAL);
        if (libva && libva_drm) {
            typedef VADisplay (*fn_get_dpy)(int);
            typedef VAStatus (*fn_init)(VADisplay, int *, int *);
            typedef VAStatus (*fn_term)(VADisplay);
            fn_get_dpy get_dpy = (fn_get_dpy)dlsym(libva_drm, "vaGetDisplayDRM");
            fn_init va_init = (fn_init)dlsym(libva, "vaInitialize");
            fn_term va_term = (fn_term)dlsym(libva, "vaTerminate");
            if (get_dpy && va_init && va_term) {
                VADisplay dpy = get_dpy(drm_fd);
                int maj = 0, min = 0;
                if (dpy && va_init(dpy, &maj, &min) == 0) {
                    const VAProfile h264_p[] = { VAProfileH264ConstrainedBaseline, VAProfileH264Main, VAProfileH264High };
                    const VAProfile h265_p[] = { VAProfileHEVCMain };
                    const VAProfile av1_p[]  = { VAProfileAV1Profile0 };
                    out->vaapi_h264 = va_has_encode_profile(libva, dpy, h264_p, 3);
                    out->vaapi_h265 = va_has_encode_profile(libva, dpy, h265_p, 1);
                    out->vaapi_av1  = va_has_encode_profile(libva, dpy, av1_p, 1);
                    va_term(dpy);
                }
            }
        }
        if (libva_drm) dlclose(libva_drm);
        if (libva) dlclose(libva);
        close(drm_fd);
    }

    /* Probe NVIDIA NVENC via runtime dlopen (zero link-time dependency) */
    void *libnv = dlopen("libnvidia-encode.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (libnv) {
        if (dlsym(libnv, "NvEncodeAPICreateInstance") != NULL) {
            out->nvenc_h264 = 1;
            out->nvenc_h265 = 1;
        }
        dlclose(libnv);
    }

    out->has_gpu = (out->vaapi_h264 || out->vaapi_h265 || out->vaapi_av1 ||
                    out->nvenc_h264 || out->nvenc_h265 || out->nvenc_av1) ? 1 : 0;
}

/* ============================================================================
 * Encoder implementation (OpenH264 / kvazaar / SVT-AV1)
 * ========================================================================== */

struct nex_encoder {
    int      codec_id;
    int      is_hw;
    int      width;
    int      height;
    int      max_fps;
    uint32_t bitrate_bps;
    uint64_t frame_index;

    /* Scratch I420 planar buffer (libyuv ARGB -> I420) */
    uint8_t *i420_buf;
    size_t   i420_cap;

    /* OpenH264 (H.264) */
    ISVCEncoder *oh264;

    /* kvazaar (H.265 / HEVC) */
    const kvz_api *kvz;
    kvz_config    *kvz_cfg;
    kvz_encoder   *kvz_enc;
    uint8_t       *kvz_hdr;
    size_t         kvz_hdr_len;

    /* SVT-AV1 (AV1) */
    EbComponentType         *svt_handle;
    EbSvtAv1EncConfiguration svt_cfg;
    EbBufferHeaderType       svt_in_hdr;
    EbSvtIOFormat            svt_in_pic;
    uint8_t                 *svt_hdr;
    size_t                   svt_hdr_len;
};

static int ensure_i420_buf(nex_encoder_t *e, int w, int h) {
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

/* ---- OpenH264 ---- */

static int init_openh264(nex_encoder_t *e) {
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
    param.uiIntraPeriod = 0; /* IDR on demand (FORCE_IDR / first frame) */
    param.bEnableFrameSkip = false;
    param.bEnableDenoise = false;
    param.bEnableBackgroundDetection = true;
    param.bEnableAdaptiveQuant = true;
    param.bEnableSceneChangeDetect = true;
    param.bEnableLongTermReference = false;
    param.eSpsPpsIdStrategy = CONSTANT_ID;
    param.bPrefixNalAddingCtrl = false;
    param.iMultipleThreadIdc = 0; /* auto threads */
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

static void destroy_openh264(nex_encoder_t *e) {
    if (e->oh264) {
        (*e->oh264)->Uninitialize(e->oh264);
        WelsDestroySVCEncoder(e->oh264);
        e->oh264 = NULL;
    }
}

static int encode_openh264(nex_encoder_t *e, uint64_t pts_us, int force_idr, nex_au_buffer_t *out) {
    if (force_idr || e->frame_index == 0) {
        (*e->oh264)->ForceIntraFrame(e->oh264, true);
    }

    int w = e->width;
    int h = e->height;
    uint8_t *y = e->i420_buf;
    uint8_t *u = y + (size_t)w * (size_t)h;
    uint8_t *v = u + (size_t)(w / 2) * (size_t)(h / 2);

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
    int rc = (*e->oh264)->EncodeFrame(e->oh264, &pic, &bs);
    if (rc != cmResultSuccess) return -1;
    if (bs.eFrameType == videoFrameTypeSkip || bs.iLayerNum <= 0) return 0;

    out->len = 0;
    out->codec_id = NEX_CODEC_H264;
    out->is_hw = 0;
    out->is_idr = (bs.eFrameType == videoFrameTypeIDR) ? 1 : 0;

    /* Ensure SPS/PPS parameter sets are prepended in-band on every IDR */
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
        for (int n = 0; n < layer->iNalCount; n++) {
            lbytes += (size_t)layer->pNalLengthInByte[n];
        }
        if (au_append(out, layer->pBsBuf, lbytes) != 0) return -1;
    }
    return out->len > 0 ? 1 : 0;
}

/* ---- kvazaar (H.265 / HEVC) ---- */

static int init_kvazaar(nex_encoder_t *e) {
    e->kvz = kvz_api_get(8);
    if (!e->kvz) return -1;
    e->kvz_cfg = e->kvz->config_alloc();
    if (!e->kvz_cfg) return -1;
    e->kvz->config_init(e->kvz_cfg);

    e->kvz->config_parse(e->kvz_cfg, "preset", "ultrafast");
    e->kvz_cfg->width = e->width;
    e->kvz_cfg->height = e->height;
    e->kvz_cfg->framerate_num = e->max_fps > 0 ? e->max_fps : 30;
    e->kvz_cfg->framerate_denom = 1;
    e->kvz_cfg->target_bitrate = (int32_t)e->bitrate_bps;
    e->kvz_cfg->rc_algorithm = KVZ_LAMBDA;
    e->kvz_cfg->gop_len = 0;           /* low-delay P */
    e->kvz_cfg->owf = 0;               /* zero frame pipeline latency */
    e->kvz_cfg->wpp = 1;
    e->kvz_cfg->intra_period = 0;      /* IDR on demand */
    e->kvz_cfg->threads = 4;
    e->kvz_cfg->hash = KVZ_HASH_NONE;

    e->kvz_enc = e->kvz->encoder_open(e->kvz_cfg);
    if (!e->kvz_enc) {
        e->kvz->config_destroy(e->kvz_cfg);
        e->kvz_cfg = NULL;
        return -1;
    }

    kvz_data_chunk *hdr = NULL;
    uint32_t hdr_len = 0;
    if (e->kvz->encoder_headers(e->kvz_enc, &hdr, &hdr_len) && hdr && hdr_len > 0) {
        e->kvz_hdr = (uint8_t *)malloc(hdr_len);
        if (e->kvz_hdr) {
            size_t off = 0;
            for (kvz_data_chunk *c = hdr; c != NULL; c = c->next) {
                if (off + c->len <= hdr_len) {
                    memcpy(e->kvz_hdr + off, c->data, c->len);
                    off += c->len;
                }
            }
            e->kvz_hdr_len = off;
        }
        e->kvz->chunk_free(hdr);
    }
    return 0;
}

static void destroy_kvazaar(nex_encoder_t *e) {
    if (e->kvz_enc && e->kvz) {
        e->kvz->encoder_close(e->kvz_enc);
        e->kvz_enc = NULL;
    }
    if (e->kvz_cfg && e->kvz) {
        e->kvz->config_destroy(e->kvz_cfg);
        e->kvz_cfg = NULL;
    }
    free(e->kvz_hdr);
    e->kvz_hdr = NULL;
    e->kvz_hdr_len = 0;
}

static int encode_kvazaar(nex_encoder_t *e, uint64_t pts_us, int force_idr, nex_au_buffer_t *out) {
    /* On explicit FORCE_IDR after frame 0, cleanly reopen kvazaar for an instant IRAP keyframe */
    if (force_idr && e->frame_index > 0) {
        destroy_kvazaar(e);
        if (init_kvazaar(e) != 0) return -1;
    }

    int w = e->width;
    int h = e->height;
    kvz_picture *pic = e->kvz->picture_alloc(w, h);
    if (!pic) return -1;

    size_t y_size = (size_t)w * (size_t)h;
    size_t uv_size = (size_t)(w / 2) * (size_t)(h / 2);
    memcpy(pic->y, e->i420_buf, y_size);
    memcpy(pic->u, e->i420_buf + y_size, uv_size);
    memcpy(pic->v, e->i420_buf + y_size + uv_size, uv_size);
    pic->pts = (int64_t)pts_us;

    kvz_data_chunk *chunks = NULL;
    uint32_t len_out = 0;
    kvz_frame_info info;
    memset(&info, 0, sizeof(info));

    int ok = e->kvz->encoder_encode(e->kvz_enc, pic, &chunks, &len_out, NULL, NULL, &info);
    e->kvz->picture_free(pic);
    if (!ok) return -1;
    if (!chunks || len_out == 0) return 0;

    out->len = 0;
    out->codec_id = NEX_CODEC_H265;
    out->is_hw = 0;
    out->is_idr = (info.nal_unit_type >= KVZ_NAL_BLA_W_LP && info.nal_unit_type <= KVZ_NAL_CRA_NUT) ||
                  (force_idr || e->frame_index == 0) ? 1 : 0;

    /* Prepend VPS/SPS/PPS in-band on every keyframe */
    if (out->is_idr && e->kvz_hdr && e->kvz_hdr_len > 0) {
        if (au_append(out, e->kvz_hdr, e->kvz_hdr_len) != 0) {
            e->kvz->chunk_free(chunks);
            return -1;
        }
    }

    for (kvz_data_chunk *c = chunks; c != NULL; c = c->next) {
        if (au_append(out, c->data, c->len) != 0) {
            e->kvz->chunk_free(chunks);
            return -1;
        }
    }
    e->kvz->chunk_free(chunks);
    return out->len > 0 ? 1 : 0;
}

/* ---- SVT-AV1 (AV1) ---- */

static int init_svt_av1(nex_encoder_t *e) {
    memset(&e->svt_cfg, 0, sizeof(e->svt_cfg));
    EbErrorType err = svt_av1_enc_init_handle(&e->svt_handle, NULL, &e->svt_cfg);
    if (err != EB_ErrorNone || !e->svt_handle) return -1;

    e->svt_cfg.source_width = (uint32_t)e->width;
    e->svt_cfg.source_height = (uint32_t)e->height;
    e->svt_cfg.encoder_bit_depth = 8;
    e->svt_cfg.encoder_color_format = EB_YUV420;
    e->svt_cfg.enc_mode = 12; /* ultra low latency real-time preset */
    e->svt_cfg.pred_structure = SVT_AV1_PRED_LOW_DELAY_B; /* pred_structure = 1 low-delay */
    e->svt_cfg.screen_content_mode = 2; /* SCC enabled for crisp UI/code text */
    e->svt_cfg.rate_control_mode = 2;   /* CBR */
    e->svt_cfg.target_bit_rate = e->bitrate_bps;
    e->svt_cfg.frame_rate_numerator = (uint32_t)(e->max_fps > 0 ? e->max_fps : 30);
    e->svt_cfg.frame_rate_denominator = 1;
    e->svt_cfg.intra_period_length = -1; /* infinite GOP, keyframes via FORCE_IDR */
    e->svt_cfg.look_ahead_distance = 0;
    e->svt_cfg.enable_tpl_la = 0;
    e->svt_cfg.hierarchical_levels = 0;
    e->svt_cfg.logical_processors = 4;

    if (svt_av1_enc_set_parameter(e->svt_handle, &e->svt_cfg) != EB_ErrorNone) {
        svt_av1_enc_deinit_handle(e->svt_handle);
        e->svt_handle = NULL;
        return -1;
    }
    if (svt_av1_enc_init(e->svt_handle) != EB_ErrorNone) {
        svt_av1_enc_deinit_handle(e->svt_handle);
        e->svt_handle = NULL;
        return -1;
    }

    EbBufferHeaderType *hdr = NULL;
    if (svt_av1_enc_stream_header(e->svt_handle, &hdr) == EB_ErrorNone && hdr) {
        if (hdr->p_buffer && hdr->n_filled_len > 0) {
            e->svt_hdr = (uint8_t *)malloc(hdr->n_filled_len);
            if (e->svt_hdr) {
                memcpy(e->svt_hdr, hdr->p_buffer, hdr->n_filled_len);
                e->svt_hdr_len = hdr->n_filled_len;
            }
        }
        svt_av1_enc_stream_header_release(hdr);
    }
    return 0;
}

static void destroy_svt_av1(nex_encoder_t *e) {
    if (e->svt_handle) {
        svt_av1_enc_deinit(e->svt_handle);
        svt_av1_enc_deinit_handle(e->svt_handle);
        e->svt_handle = NULL;
    }
    free(e->svt_hdr);
    e->svt_hdr = NULL;
    e->svt_hdr_len = 0;
}

static int encode_svt_av1(nex_encoder_t *e, uint64_t pts_us, int force_idr, nex_au_buffer_t *out) {
    int w = e->width;
    int h = e->height;
    size_t y_size = (size_t)w * (size_t)h;
    size_t uv_size = (size_t)(w / 2) * (size_t)(h / 2);

    memset(&e->svt_in_pic, 0, sizeof(e->svt_in_pic));
    e->svt_in_pic.luma = e->i420_buf;
    e->svt_in_pic.cb = e->i420_buf + y_size;
    e->svt_in_pic.cr = e->i420_buf + y_size + uv_size;
    e->svt_in_pic.y_stride = (uint32_t)w;
    e->svt_in_pic.cb_stride = (uint32_t)(w / 2);
    e->svt_in_pic.cr_stride = (uint32_t)(w / 2);

    memset(&e->svt_in_hdr, 0, sizeof(e->svt_in_hdr));
    e->svt_in_hdr.size = sizeof(EbBufferHeaderType);
    e->svt_in_hdr.p_buffer = (uint8_t *)&e->svt_in_pic;
    e->svt_in_hdr.n_filled_len = (uint32_t)(y_size + 2 * uv_size);
    e->svt_in_hdr.pts = (int64_t)pts_us;
    e->svt_in_hdr.pic_type = (force_idr || e->frame_index == 0) ? EB_AV1_KEY_PICTURE : EB_AV1_INVALID_PICTURE;

    if (svt_av1_enc_send_picture(e->svt_handle, &e->svt_in_hdr) != EB_ErrorNone) {
        return -1;
    }

    EbBufferHeaderType *pkt = NULL;
    EbErrorType rc = svt_av1_enc_get_packet(e->svt_handle, &pkt, 0);
    if (rc == EB_NoErrorEmptyQueue || !pkt) {
        return 0;
    }
    if (rc != EB_ErrorNone) {
        return -1;
    }

    out->len = 0;
    out->codec_id = NEX_CODEC_AV1;
    out->is_hw = 0;
    out->is_idr = (pkt->pic_type == EB_AV1_KEY_PICTURE || force_idr || e->frame_index == 0) ? 1 : 0;

    if (pkt->p_buffer && pkt->n_filled_len > 0) {
        if (au_append(out, pkt->p_buffer, pkt->n_filled_len) != 0) {
            svt_av1_enc_release_out_buffer(&pkt);
            return -1;
        }
    }
    svt_av1_enc_release_out_buffer(&pkt);
    return out->len > 0 ? 1 : 0;
}

/* ============================================================================
 * Public encoder API
 * ========================================================================== */

static int even_dim(int v) {
    if (v < 64) v = 64;
    return v & ~1;
}

nex_encoder_t *nex_encoder_create(
    int codec_id,
    int prefer_hw,
    int width,
    int height,
    int max_fps,
    uint32_t bitrate_bps,
    char *out_name,
    size_t out_name_len,
    int *out_is_hw)
{
    (void)prefer_hw;
    nex_encoder_t *e = (nex_encoder_t *)calloc(1, sizeof(*e));
    if (!e) return NULL;

    e->codec_id = codec_id;
    e->width = even_dim(width);
    e->height = even_dim(height);
    e->max_fps = max_fps > 0 ? max_fps : 30;
    e->bitrate_bps = bitrate_bps > 0 ? bitrate_bps : 3000000u;

    if (ensure_i420_buf(e, e->width, e->height) != 0) {
        free(e);
        return NULL;
    }

    int rc = -1;
    const char *name = "openh264";
    if (codec_id == NEX_CODEC_H265) {
        rc = init_kvazaar(e);
        name = "kvazaar_hevc";
    } else if (codec_id == NEX_CODEC_AV1) {
        rc = init_svt_av1(e);
        name = "svt_av1";
    } else {
        e->codec_id = NEX_CODEC_H264;
        rc = init_openh264(e);
        name = "openh264";
    }

    if (rc != 0 && e->codec_id != NEX_CODEC_H264) {
        /* Guaranteed fallback to OpenH264 */
        e->codec_id = NEX_CODEC_H264;
        rc = init_openh264(e);
        name = "openh264";
    }
    if (rc != 0) {
        nex_encoder_destroy(e);
        return NULL;
    }

    if (out_name && out_name_len > 0) {
        snprintf(out_name, out_name_len, "%s", name);
    }
    if (out_is_hw) *out_is_hw = e->is_hw;
    return e;
}

void nex_encoder_destroy(nex_encoder_t *e) {
    if (!e) return;
    destroy_openh264(e);
    destroy_kvazaar(e);
    destroy_svt_av1(e);
    free(e->i420_buf);
    free(e);
}

int nex_encoder_set_bitrate(nex_encoder_t *e, uint32_t bitrate_bps) {
    if (!e || bitrate_bps == 0) return -1;
    e->bitrate_bps = bitrate_bps;
    if (e->codec_id == NEX_CODEC_H264 && e->oh264) {
        SBitrateInfo info;
        info.iLayer = SPATIAL_LAYER_ALL;
        info.iBitrate = (int)bitrate_bps;
        return (*e->oh264)->SetOption(e->oh264, ENCODER_OPTION_BITRATE, &info) == cmResultSuccess ? 0 : -1;
    }
    return 0;
}

int nex_encoder_set_fps(nex_encoder_t *e, int max_fps) {
    if (!e || max_fps <= 0) return -1;
    e->max_fps = max_fps;
    if (e->codec_id == NEX_CODEC_H264 && e->oh264) {
        float fps = (float)max_fps;
        return (*e->oh264)->SetOption(e->oh264, ENCODER_OPTION_FRAME_RATE, &fps) == cmResultSuccess ? 0 : -1;
    }
    return 0;
}

int nex_encoder_reconfigure(nex_encoder_t *e, int width, int height, int max_fps, uint32_t bitrate_bps) {
    if (!e) return -1;
    int ew = even_dim(width);
    int eh = even_dim(height);
    if (max_fps > 0) e->max_fps = max_fps;
    if (bitrate_bps > 0) e->bitrate_bps = bitrate_bps;
    if (ew == e->width && eh == e->height) {
        return nex_encoder_set_bitrate(e, e->bitrate_bps);
    }

    e->width = ew;
    e->height = eh;
    e->frame_index = 0;
    if (ensure_i420_buf(e, ew, eh) != 0) return -1;

    if (e->codec_id == NEX_CODEC_H264) {
        destroy_openh264(e);
        return init_openh264(e);
    } else if (e->codec_id == NEX_CODEC_H265) {
        destroy_kvazaar(e);
        return init_kvazaar(e);
    } else if (e->codec_id == NEX_CODEC_AV1) {
        destroy_svt_av1(e);
        return init_svt_av1(e);
    }
    return -1;
}

int nex_encoder_encode_argb(
    nex_encoder_t *e,
    const uint8_t *argb,
    int stride_bytes,
    int width,
    int height,
    uint64_t pts_us,
    int force_idr,
    nex_au_buffer_t *out)
{
    if (!e || !argb || !out) return -1;
    int ew = even_dim(width);
    int eh = even_dim(height);
    if (ew != e->width || eh != e->height) {
        if (nex_encoder_reconfigure(e, ew, eh, e->max_fps, e->bitrate_bps) != 0) {
            return -1;
        }
        force_idr = 1;
    }

    /* Convert Wayland ARGB8888/XRGB8888 (BGRA bytes on LE) to I420 via libyuv SIMD */
    uint8_t *dst_y = e->i420_buf;
    uint8_t *dst_u = dst_y + (size_t)ew * (size_t)eh;
    uint8_t *dst_v = dst_u + (size_t)(ew / 2) * (size_t)(eh / 2);
    if (ARGBToI420(argb, stride_bytes,
                   dst_y, ew,
                   dst_u, ew / 2,
                   dst_v, ew / 2,
                   ew, eh) != 0) {
        return -1;
    }

    int rc = -1;
    if (e->codec_id == NEX_CODEC_H264) {
        rc = encode_openh264(e, pts_us, force_idr, out);
    } else if (e->codec_id == NEX_CODEC_H265) {
        rc = encode_kvazaar(e, pts_us, force_idr, out);
    } else if (e->codec_id == NEX_CODEC_AV1) {
        rc = encode_svt_av1(e, pts_us, force_idr, out);
    }
    if (rc > 0) {
        e->frame_index++;
    }
    return rc;
}

/* ============================================================================
 * Lossless PNG snapshot encoding (libyuv scaling + stb_image_write)
 * ========================================================================== */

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
        if (!p) {
            v->err = 1;
            return;
        }
        v->data = p;
        v->cap = ncap;
    }
    memcpy(v->data + v->len, data, (size_t)size);
    v->len += (size_t)size;
}

uint8_t *nex_encode_argb_to_png(
    const uint8_t *argb,
    int src_stride,
    int src_w,
    int src_h,
    int max_w,
    int max_h,
    int *out_img_w,
    int *out_img_h,
    size_t *out_len)
{
    if (!argb || src_w <= 0 || src_h <= 0 || !out_len) return NULL;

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
    const uint8_t *src_for_rgba = argb;
    int stride_for_rgba = src_stride;

    if (dst_w != src_w || dst_h != src_h) {
        scaled = (uint8_t *)malloc((size_t)dst_w * (size_t)dst_h * 4);
        if (!scaled) return NULL;
        ARGBScale(argb, src_stride, src_w, src_h,
                  scaled, dst_w * 4, dst_w, dst_h,
                  kFilterBilinear);
        src_for_rgba = scaled;
        stride_for_rgba = dst_w * 4;
    }

    /* Convert BGRA (Wayland ARGB8888 LE) to packed RGB24 for compact PNG */
    uint8_t *rgb = (uint8_t *)malloc((size_t)dst_w * (size_t)dst_h * 3);
    if (!rgb) {
        free(scaled);
        return NULL;
    }
    for (int y = 0; y < dst_h; y++) {
        const uint8_t *row = src_for_rgba + (size_t)y * (size_t)stride_for_rgba;
        uint8_t *drow = rgb + (size_t)y * (size_t)dst_w * 3;
        for (int x = 0; x < dst_w; x++) {
            drow[x * 3 + 0] = row[x * 4 + 2]; /* R */
            drow[x * 3 + 1] = row[x * 4 + 1]; /* G */
            drow[x * 3 + 2] = row[x * 4 + 0]; /* B */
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
