/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#import <CoreVideo/CoreVideo.h>
#import <CoreMedia/CoreMedia.h>

#include <sys/sysctl.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/hwcontext.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/intreadwrite.h>

#include "config.h"
#include "common/msg.h"
#include "osdep/timer.h"
#include "osdep/mac/swift.h"
#include "video/hwdec.h"
#include "video/mp_image.h"
#include "vo.h"
#if HAVE_VIDEOTOOLBOX_PL
#include "avfoundation_pq.h"
#include "placebo/utils.h"
#endif

struct priv {
    AVFoundationCommon *common;
    CMSampleBufferRef next;
    bool display_synced;
    struct mp_hwdec_ctx hwctx;
#if HAVE_VIDEOTOOLBOX_PL
    struct avfoundation_pq *pq;
    pl_log pq_log;
    bool pq_tested_model, pq_active, pq_failed;
    unsigned pq_frames, pq_reused_frames;
    double pq_total_ms, pq_max_ms, pq_interval_max_ms;
    struct mp_image *pq_cached_input;
    CVPixelBufferRef pq_cached_image;
#endif
};

#if HAVE_VIDEOTOOLBOX_PL
static void clear_pq_cache(struct priv *p)
{
    mp_image_unrefp(&p->pq_cached_input);
    if (p->pq_cached_image) CVPixelBufferRelease(p->pq_cached_image);
    p->pq_cached_image = NULL;
}

static bool same_frame_metadata(struct mp_image *a, struct mp_image *b)
{
    if (a->num_ff_side_data != b->num_ff_side_data) return false;
    for (int i = 0; i < a->num_ff_side_data; i++) {
        struct mp_ff_side_data *x = &a->ff_side_data[i], *y = &b->ff_side_data[i];
        if (x->type != y->type || x->buf->data != y->buf->data ||
            x->buf->size != y->buf->size)
            return false;
    }
    return true;
}
#endif

static int preinit(struct vo *vo)
{
    struct priv *p = vo->priv;
    if (!NSApp)
        return -1;

    vo->hwdec_devs = hwdec_devices_create();
    p->hwctx = (struct mp_hwdec_ctx) {
        .driver_name = "avfoundation",
        .hw_imgfmt = IMGFMT_VIDEOTOOLBOX,
    };
    if (av_hwdevice_ctx_create(&p->hwctx.av_device_ref,
                              AV_HWDEVICE_TYPE_VIDEOTOOLBOX, NULL, NULL, 0) < 0) {
        hwdec_devices_destroy(vo->hwdec_devs);
        vo->hwdec_devs = NULL;
        return -1;
    }
    hwdec_devices_add(vo->hwdec_devs, &p->hwctx);
    p->common = [[AVFoundationCommon alloc] init:vo];
#if HAVE_VIDEOTOOLBOX_PL
    // Scope this display-policy change to the hardware that was actually tested.
    char model[64] = {0};
    size_t size = sizeof(model);
    p->pq_tested_model = sysctlbyname("hw.model", model, &size, NULL, 0) == 0 &&
                         strcmp(model, "Mac17,4") == 0;
#endif
    return 0;
}

static int reconfig(struct vo *vo, struct mp_image_params *params)
{
    struct priv *p = vo->priv;
#if HAVE_VIDEOTOOLBOX_PL
    clear_pq_cache(p);
    if (p->pq_active) {
        [p->common reset];
        p->pq_active = false;
    }
    p->pq_failed = false;
#endif
    return [p->common config:vo] ? 0 : -1;
}

static int query_format(struct vo *vo, int format)
{
    return format == IMGFMT_VIDEOTOOLBOX;
}

static void set_data(CVPixelBufferRef image, CFStringRef key,
                     const uint8_t *bytes, size_t size)
{
    CFDataRef data = CFDataCreate(NULL, bytes, size);
    CVBufferSetAttachment(image, key, data, kCVAttachmentMode_ShouldPropagate);
    CFRelease(data);
}

static void attach_metadata(CVPixelBufferRef image, struct mp_image *mpi)
{
    for (int n = 0; n < mpi->num_ff_side_data; n++) {
        struct mp_ff_side_data *sd = &mpi->ff_side_data[n];
        if (sd->type == AV_FRAME_DATA_MASTERING_DISPLAY_METADATA) {
            AVMasteringDisplayMetadata *md = (void *)sd->buf->data;
            if (!md->has_primaries || !md->has_luminance)
                continue;
            uint8_t data[24];
            for (int c = 0; c < 3; c++) {
                int rgb = (c + 1) % 3;
                for (int xy = 0; xy < 2; xy++)
                    AV_WB16(data + c * 4 + xy * 2,
                            lrint(av_q2d(md->display_primaries[rgb][xy]) * 50000));
            }
            for (int xy = 0; xy < 2; xy++)
                AV_WB16(data + 12 + xy * 2, lrint(av_q2d(md->white_point[xy]) * 50000));
            AV_WB32(data + 16, lrint(av_q2d(md->max_luminance) * 10000));
            AV_WB32(data + 20, lrint(av_q2d(md->min_luminance) * 10000));
            set_data(image, kCVImageBufferMasteringDisplayColorVolumeKey, data, sizeof(data));
        } else if (sd->type == AV_FRAME_DATA_CONTENT_LIGHT_LEVEL) {
            AVContentLightMetadata *md = (void *)sd->buf->data;
            uint8_t data[4];
            AV_WB16(data, md->MaxCLL);
            AV_WB16(data + 2, md->MaxFALL);
            set_data(image, kCVImageBufferContentLightLevelInfoKey, data, sizeof(data));
        }
    }
}

#if HAVE_VIDEOTOOLBOX_PL
static const AVDOVIMetadata *profile5_metadata(struct mp_image *mpi)
{
    if (mpi->enhancement_layer || mpi->params.no_dovi)
        return NULL;
    for (int i = 0; i < mpi->num_ff_side_data; i++) {
        struct mp_ff_side_data *sd = &mpi->ff_side_data[i];
        if (sd->type != AV_FRAME_DATA_DOVI_METADATA ||
            sd->buf->size < sizeof(AVDOVIMetadata))
            continue;
        const AVDOVIMetadata *metadata = (void *)sd->buf->data;
        const AVDOVIRpuDataHeader *header = av_dovi_get_header(metadata);
        if (header->vdr_rpu_profile == 0 && header->bl_video_full_range_flag &&
            header->disable_residual_flag && header->bl_bit_depth == 10)
            return metadata;
    }
    return NULL;
}

static CVPixelBufferRef reconstruct_pq(struct vo *vo, struct mp_image *mpi,
                                      CVPixelBufferRef source)
{
    struct priv *p = vo->priv;
    const AVDOVIMetadata *metadata = profile5_metadata(mpi);
    if (p->pq_active && !metadata) {
        MP_WARN(vo, "Dolby reconstruction metadata disappeared; retaining native source presentation until reconfiguration\n");
        p->pq_failed = true;
    }
    if (!p->pq_tested_model || p->pq_failed || !metadata ||
        ![p->common prefersPQForDolby5])
        return NULL;
    // With no truthful static mastering primaries, native PQ presentation uses
    // a 1000-nit default. Its higher test steps clip, so do not extrapolate this
    // policy to unknown/different mastering bounds. Keep their full native DV.
    if (av_dovi_get_color(metadata)->source_max_pq != 3079) {
        MP_VERBOSE(vo, "P5 mastering bounds outside validated 1000-nit PQ policy; retaining native Dolby until reconfiguration\n");
        p->pq_failed = true;
        return NULL;
    }
    // The installed decoder only establishes this native Dolby hand-off for
    // HEVC P5. Missing/unsupported native attachment contracts fail closed.
    CFTypeRef rpu = avfoundation_copy_attachment(source, CFSTR("DolbyVisionRPUData"));
    bool native_p5 = rpu && CFGetTypeID(rpu) == CFDataGetTypeID();
    if (rpu) CFRelease(rpu);
    if (!native_p5) {
        MP_WARN(vo, "Native P5 attachment contract unavailable; retaining source presentation until reconfiguration\n");
        p->pq_failed = true;
        return NULL;
    }
    // Retain both the input frame (including its metadata) and converted output.
    // Pointer equality is then safe against decoder-pool/address reuse, and
    // display repeats or OSD redraws need no second GPU reconstruction.
    if (p->pq_cached_input && p->pq_cached_image &&
        source == (CVPixelBufferRef)p->pq_cached_input->planes[3] &&
        metadata == profile5_metadata(p->pq_cached_input) &&
        same_frame_metadata(mpi, p->pq_cached_input) &&
        mpi->params.chroma_location == p->pq_cached_input->params.chroma_location) {
        p->pq_reused_frames++;
        return CVPixelBufferRetain(p->pq_cached_image);
    }
    clear_pq_cache(p);
    if (!p->pq_log) p->pq_log = mppl_log_create(vo, vo->log);
    if (!p->pq) p->pq = avfoundation_pq_create(p->pq_log);
    int64_t start = mp_time_ns();
    CVReturn status = kCVReturnError;
    CVPixelBufferRef image = p->pq ? avfoundation_pq_render(p->pq, source,
        metadata, mpi->params.chroma_location, &status) : NULL;
    if (!image) {
        if (status == kCVReturnWouldExceedAllocationThreshold) {
            // The presenter may still retain the bounded pool's outputs.
            // Keep the native source fallback for this frame, but allow the
            // existing converter to recover when those references are released.
            MP_VERBOSE(vo, "PQ output pool busy; retaining native source for this frame\n");
            return NULL;
        }
        MP_WARN(vo, "Native PQ reconstruction unavailable; retaining direct native Dolby until reconfiguration\n");
        p->pq_failed = true;
        avfoundation_pq_destroy(&p->pq);
        return NULL;
    }
    attach_metadata(image, mpi);
    p->pq_cached_input = mp_image_new_ref(mpi);
    if (p->pq_cached_input) p->pq_cached_image = CVPixelBufferRetain(image);
    double elapsed = (mp_time_ns() - start) / 1e6;
    p->pq_frames++;
    p->pq_total_ms += elapsed;
    p->pq_max_ms = MPMAX(p->pq_max_ms, elapsed);
    p->pq_interval_max_ms = MPMAX(p->pq_interval_max_ms, elapsed);
    if (p->pq_frames % 120 == 0) {
        MP_VERBOSE(vo, "PQ GPU completion: %u frames, mean %.3f ms, max %.3f ms, interval max %.3f ms, reused %u\n",
            p->pq_frames, p->pq_total_ms / p->pq_frames, p->pq_max_ms,
            p->pq_interval_max_ms, p->pq_reused_frames);
        p->pq_interval_max_ms = 0;
    }
    return image;
}
#endif

static bool draw_frame(struct vo *vo, struct vo_frame *frame)
{
    struct priv *p = vo->priv;
    [p->common drawOSD:vo pts:frame->current ? frame->current->pts : 0];
    p->display_synced = frame->display_synced;
    if (p->next) {
        CFRelease(p->next);
        p->next = NULL;
    }
    if (!frame->current)
        return true;

    CVPixelBufferRef source = (CVPixelBufferRef)frame->current->planes[3];
    CVPixelBufferRef image = NULL;
#if HAVE_VIDEOTOOLBOX_PL
    image = reconstruct_pq(vo, frame->current, source);
    bool pq_active = image != NULL;
    if (pq_active != p->pq_active) {
        // Never leave samples from the old display policy queued across a
        // stream/display transition or a latched conversion failure.
        [p->common reset];
        p->pq_active = pq_active;
        if (pq_active)
            MP_INFO(vo, "P5 colour reconstruction -> native PQ display mapping; Dolby display trims are not applied\n");
        else {
            clear_pq_cache(p);
            MP_INFO(vo, "Using direct native source presentation\n");
        }
    }
#endif
    if (!image) {
        IOSurfaceRef surface = CVPixelBufferGetIOSurface(source);
        if (!surface) {
            MP_ERR(vo, "VideoToolbox frame has no IOSurface\n");
            return false;
        }
        CVReturn result = CVPixelBufferCreateWithIOSurface(NULL, surface, NULL, &image);
        if (result != kCVReturnSuccess) {
            MP_ERR(vo, "Could not wrap VideoToolbox frame: %d\n", result);
            return false;
        }
        CVBufferPropagateAttachments(source, image);
        // Keep the decoder's pool buffer alive while the renderer uses its surface.
        CVBufferSetAttachment(image, CFSTR("mpvSourceBuffer"), source,
                              kCVAttachmentMode_ShouldNotPropagate);
        attach_metadata(image, frame->current);
    }
    CMVideoFormatDescriptionRef format = NULL;
    OSStatus status = CMVideoFormatDescriptionCreateForImageBuffer(
        kCFAllocatorDefault, image, &format);
    if (status != noErr) {
        MP_ERR(vo, "Could not describe video frame: %d\n", (int)status);
        CVPixelBufferRelease(image);
        return false;
    }

    CMSampleTimingInfo timing = {
        .duration = kCMTimeInvalid,
        .presentationTimeStamp = kCMTimeInvalid,
        .decodeTimeStamp = kCMTimeInvalid,
    };
    status = CMSampleBufferCreateReadyWithImageBuffer(kCFAllocatorDefault,
        image, format, &timing, &p->next);
    CFRelease(format);
    CVPixelBufferRelease(image);
    if (status != noErr) {
        MP_ERR(vo, "Could not create video sample: %d\n", (int)status);
        return false;
    }

    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(p->next, true);
    CFMutableDictionaryRef attachment = (void *)CFArrayGetValueAtIndex(attachments, 0);
    CFDictionarySetValue(attachment, kCMSampleAttachmentKey_DisplayImmediately,
                         kCFBooleanTrue);
    return true;
}

static void flip_page(struct vo *vo)
{
    struct priv *p = vo->priv;
    [p->common present:p->next displaySynced:p->display_synced];
    if (p->next)
        CFRelease(p->next);
    p->next = NULL;
}

static int control(struct vo *vo, uint32_t request, void *data)
{
    struct priv *p = vo->priv;
    if (request == VOCTRL_RESET) {
        [p->common reset];
#if HAVE_VIDEOTOOLBOX_PL
        clear_pq_cache(p);
#endif
        if (p->next)
            CFRelease(p->next);
        p->next = NULL;
        return VO_TRUE;
    }
    if (request == VOCTRL_SET_PANSCAN) {
        [p->common resize:vo];
        return VO_TRUE;
    }
    int events = 0;
    int ret = [p->common control:vo events:&events request:request data:data];
    if (events & VO_EVENT_RESIZE)
        [p->common resize:vo];
    if (events & VO_EVENT_EXPOSE)
        vo->want_redraw = true;
    vo_event(vo, events);
    return ret;
}

static void uninit(struct vo *vo)
{
    struct priv *p = vo->priv;
    if (p->next)
        CFRelease(p->next);
    [p->common uninit:vo];
    [p->common release];
#if HAVE_VIDEOTOOLBOX_PL
    clear_pq_cache(p);
    if (p->pq_frames)
        MP_VERBOSE(vo, "PQ GPU completion total: %u frames, mean %.3f ms, max %.3f ms, reused %u\n",
            p->pq_frames, p->pq_total_ms / p->pq_frames, p->pq_max_ms, p->pq_reused_frames);
    avfoundation_pq_destroy(&p->pq);
    pl_log_destroy(&p->pq_log);
#endif
    if (p->hwctx.av_device_ref) {
        hwdec_devices_remove(vo->hwdec_devs, &p->hwctx);
        av_buffer_unref(&p->hwctx.av_device_ref);
    }
    hwdec_devices_destroy(vo->hwdec_devs);
}

const struct vo_driver video_out_avfoundation = {
    .description = "macOS (AVSampleBufferDisplayLayer)",
    .name = "avfoundation",
    .caps = VO_CAP_ROTATE90,
    .preinit = preinit,
    .reconfig = reconfig,
    .query_format = query_format,
    .draw_frame = draw_frame,
    .flip_page = flip_page,
    .control = control,
    .uninit = uninit,
    .priv_size = sizeof(struct priv),
};
