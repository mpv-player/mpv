/*
 * P5 colour reconstruction to a new PQ pixel buffer.
 * This does not implement Dolby target-display processing or a display tone curve.
 * AVSampleBufferDisplayLayer performs the native PQ display adaptation.
 */
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Metal/Metal.h>
#include <libplacebo/renderer.h>
#include <libplacebo/vulkan.h>
#include <libplacebo/utils/libav.h>
#include "config.h"
#include "avfoundation_pq.h"

struct avfoundation_pq {
    pl_log log;
    pl_vulkan vk;
    pl_renderer renderer;
    CVMetalTextureCacheRef cache;
    CVPixelBufferPoolRef pool;
    size_t width, height;
};

void avfoundation_pq_destroy(struct avfoundation_pq **context)
{
    struct avfoundation_pq *p = *context;
    if (!p) return;
    if (p->vk) pl_gpu_finish(p->vk->gpu);
    if (p->pool) CFRelease(p->pool);
    if (p->cache) CFRelease(p->cache);
    pl_renderer_destroy(&p->renderer);
    pl_vulkan_destroy(&p->vk);
    free(p);
    *context = NULL;
}

struct avfoundation_pq *avfoundation_pq_create(pl_log log)
{
    struct avfoundation_pq *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->log = log;
    p->vk = pl_vulkan_create(log, NULL);
    if (!p->vk || !(p->vk->gpu->import_caps.tex & PL_HANDLE_MTL_TEX))
        goto fail;
    p->renderer = pl_renderer_create(log, p->vk->gpu);
    if (!p->renderer) goto fail;

    id<MTLDevice> device = nil;
#ifdef VK_EXT_METAL_OBJECTS_SPEC_VERSION
    PFN_vkExportMetalObjectsEXT export = (PFN_vkExportMetalObjectsEXT)
        p->vk->get_proc_addr(p->vk->instance, "vkExportMetalObjectsEXT");
    if (export) {
        VkExportMetalDeviceInfoEXT info = {
            .sType = VK_STRUCTURE_TYPE_EXPORT_METAL_DEVICE_INFO_EXT,
        };
        VkExportMetalObjectsInfoEXT objects = {
            .sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT,
            .pNext = &info,
        };
        export(p->vk->device, &objects);
        device = info.mtlDevice;
        [device retain];
    }
#endif
    if (!device) device = MTLCreateSystemDefaultDevice();
    if (!device) goto fail;
    CVReturn result = CVMetalTextureCacheCreate(NULL, NULL, device, NULL, &p->cache);
    [device release];
    if (result != kCVReturnSuccess) goto fail;
    return p;
fail:
    avfoundation_pq_destroy(&p);
    return NULL;
}

static bool configure_pool(struct avfoundation_pq *p, size_t width, size_t height)
{
    if (p->pool && p->width == width && p->height == height) return true;
    if (p->pool) { CFRelease(p->pool); p->pool = NULL; }
    NSDictionary *attributes = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
        (id)kCVPixelBufferWidthKey: @(width),
        (id)kCVPixelBufferHeightKey: @(height),
        (id)kCVPixelBufferMetalCompatibilityKey: @YES,
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    NSDictionary *options = @{(id)kCVPixelBufferPoolMinimumBufferCountKey: @3};
    if (CVPixelBufferPoolCreate(NULL, (CFDictionaryRef)options,
                               (CFDictionaryRef)attributes, &p->pool) != kCVReturnSuccess)
        return false;
    p->width = width;
    p->height = height;
    return true;
}

static pl_tex import_plane(struct avfoundation_pq *p, CVPixelBufferRef buffer,
                           int plane, bool output, CVMetalTextureRef *cvtexture)
{
    const int width = (int)CVPixelBufferGetWidthOfPlane(buffer, plane);
    const int height = (int)CVPixelBufferGetHeightOfPlane(buffer, plane);
    MTLPixelFormat mformat = plane ? MTLPixelFormatRG16Unorm : MTLPixelFormatR16Unorm;
    NSDictionary *usage = @{(id)kCVMetalTextureUsage: @(MTLTextureUsageShaderRead |
        (output ? MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite : 0))};
    if (CVMetalTextureCacheCreateTextureFromImage(NULL, p->cache, buffer,
        (CFDictionaryRef)usage, mformat, width, height, plane, cvtexture) != kCVReturnSuccess)
        return NULL;
    pl_fmt format = pl_find_named_fmt(p->vk->gpu, plane ? "rg16" : "r16");
    if (!format) return NULL;
    return pl_tex_create(p->vk->gpu, pl_tex_params(
        .w = width, .h = height, .format = format,
        .sampleable = !output, .renderable = output,
        .import_handle = PL_HANDLE_MTL_TEX,
        .shared_mem = {.handle = {.handle = CVMetalTextureGetTexture(*cvtexture)}},
    ));
}

CFTypeRef avfoundation_copy_attachment(CVBufferRef buffer, CFStringRef key)
{
#if HAVE_MACOS_12_FEATURES
    if (@available(macOS 12.0, *))
        return CVBufferCopyAttachment(buffer, key, NULL);
#endif
    CFTypeRef value = CVBufferGetAttachment(buffer, key, NULL);
    return value ? CFRetain(value) : NULL;
}

static void tag_output(CVPixelBufferRef source, CVPixelBufferRef output)
{
    // A pooled buffer must not keep attachments from a previous frame.
    CVBufferRemoveAllAttachments(output);
    // Spatial description only. In particular, never propagate the source RPU,
    // CGColorSpace or P5 colour labels to this already reconstructed signal.
    CFStringRef spatial[] = {kCVImageBufferPixelAspectRatioKey,
                            kCVImageBufferCleanApertureKey};
    for (int i = 0; i < sizeof(spatial) / sizeof(spatial[0]); i++) {
        CFTypeRef value = avfoundation_copy_attachment(source, spatial[i]);
        if (value) {
            CVBufferSetAttachment(output, spatial[i], value, kCVAttachmentMode_ShouldPropagate);
            CFRelease(value);
        }
    }
    CVBufferSetAttachment(output, kCVImageBufferColorPrimariesKey,
        kCVImageBufferColorPrimaries_ITU_R_2020, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(output, kCVImageBufferTransferFunctionKey,
        kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(output, kCVImageBufferYCbCrMatrixKey,
        kCVImageBufferYCbCrMatrix_ITU_R_2020, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(output, kCVImageBufferChromaLocationTopFieldKey,
        kCVImageBufferChromaLocation_Left, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(output, kCVImageBufferChromaLocationBottomFieldKey,
        kCVImageBufferChromaLocation_Left, kCVAttachmentMode_ShouldPropagate);
#if HAVE_MACOS_11_FEATURES
    if (@available(macOS 11.0, *)) {
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceITUR_2100_PQ);
        if (space) {
            CVBufferSetAttachment(output, kCVImageBufferCGColorSpaceKey, space,
                                  kCVAttachmentMode_ShouldPropagate);
            CGColorSpaceRelease(space);
        }
    }
#endif
}

CVPixelBufferRef avfoundation_pq_render(struct avfoundation_pq *p,
    CVPixelBufferRef source, const AVDOVIMetadata *metadata,
    enum pl_chroma_location chroma, CVReturn *status)
{
    @autoreleasepool {
    if (status) *status = kCVReturnError;
    if (!p || !source || !metadata) return NULL;
    const AVDOVIRpuDataHeader *header = av_dovi_get_header(metadata);
    // Same P5 header classification used by FFmpeg; reject residual/other bases.
    if (header->vdr_rpu_profile != 0 || !header->bl_video_full_range_flag ||
        !header->disable_residual_flag || header->bl_bit_depth != 10)
        return NULL;
    // This exact native decoder format has been verified through GPU readback.
    // Do not reinterpret an unvalidated compressed surface as flat P010 memory.
    if (CVPixelBufferGetPixelFormatType(source) != kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ||
        CVPixelBufferGetPlaneCount(source) != 2)
        return NULL;
    size_t width = CVPixelBufferGetWidth(source), height = CVPixelBufferGetHeight(source);
    if (!width || !height || (width & 1) || (height & 1) ||
        !configure_pool(p, width, height))
        return NULL;
    CVPixelBufferRef output = NULL;
    NSDictionary *limit = @{(id)kCVPixelBufferPoolAllocationThresholdKey: @6};
    CVReturn allocation = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(
        NULL, p->pool, (CFDictionaryRef)limit, &output);
    if (allocation != kCVReturnSuccess) {
        if (status) *status = allocation;
        return NULL;
    }

    pl_tex textures[4] = {0};
    CVMetalTextureRef cvtextures[4] = {0};
    bool success = false;
    struct pl_dovi_metadata dovi = {0};
    struct pl_frame input = {.num_planes = 2, .color = pl_color_space_hdr10};
    pl_map_avdovi_metadata(&input.color, &input.repr, &dovi, metadata);
    if (input.repr.sys != PL_COLOR_SYSTEM_DOLBYVISION || !input.repr.dovi)
        goto done;
    input.repr.bits = (struct pl_bit_encoding){.sample_depth=16,.color_depth=10,.bit_shift=6};
    struct pl_frame destination = {
        .num_planes = 2, .color = pl_color_space_hdr10,
        .repr = {.sys=PL_COLOR_SYSTEM_BT_2020_NC, .levels=PL_COLOR_LEVELS_LIMITED,
                 .bits={.sample_depth=16,.color_depth=10,.bit_shift=6}},
    };
    destination.color.hdr.max_luma = 10000;
    destination.color.hdr.min_luma = 0;
    for (int i = 0; i < 4; i++) {
        textures[i] = import_plane(p, i < 2 ? source : output, i % 2, i >= 2, &cvtextures[i]);
        if (!textures[i]) goto done;
        struct pl_plane plane = {.texture=textures[i], .components=(i%2) ? 2 : 1,
            .component_mapping={(i%2) ? 1 : 0, (i%2) ? 2 : -1, -1, -1}};
        if (i < 2) input.planes[i] = plane;
        else destination.planes[i-2] = plane;
    }
    pl_frame_set_chroma_location(&input, chroma);
    pl_frame_set_chroma_location(&destination, PL_CHROMA_LEFT);
    struct pl_color_map_params color = pl_color_map_default_params;
    color.tone_mapping_function = &pl_tone_map_clip;
    color.gamut_mapping = &pl_gamut_map_clip;
    color.inverse_tone_mapping = false;
    color.contrast_recovery = 0;
    struct pl_render_params params = pl_render_default_params;
    params.color_map_params = &color;
    params.peak_detect_params = NULL;
    params.dither_params = NULL;
    params.sigmoid_params = NULL;
    success = pl_render_image(p->renderer, &input, &destination, &params);
    // Completion, not merely command submission: the native presenter may now
    // consume the IOSurface. No CPU map, copy, readback or encoder is involved.
    pl_gpu_finish(p->vk->gpu);
    if (success) tag_output(source, output);
done:
    for (int i = 0; i < 4; i++) {
        pl_tex_destroy(p->vk->gpu, &textures[i]);
        if (cvtextures[i]) CFRelease(cvtextures[i]);
    }
    CVMetalTextureCacheFlush(p->cache, 0);
    if (!success) { CVPixelBufferRelease(output); return NULL; }
    if (status) *status = kCVReturnSuccess;
    return output;
    }
}
