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

#include "config.h"

#include <libavutil/uuid.h>

#include "options/m_config.h"
#include "osdep/timer.h"
#include "video/out/placebo/ra_pl.h"
#include "video/out/placebo/utils.h"
#include "video/out/present_sync.h"

#include "context.h"

struct vulkan_opts {
    char *device; // force a specific GPU
    int swap_mode;
    int queue_count;
    bool async_transfer;
    bool async_compute;
};

static inline OPT_STRING_VALIDATE_FUNC(vk_validate_dev)
{
    int ret = M_OPT_EXIT;
    void *ta_ctx = talloc_new(NULL);
    pl_log pllog = mppl_log_create(ta_ctx, log);
    if (!pllog)
        goto done;

    // Create a dummy instance to validate/list the devices
    mppl_log_set_probing(pllog, true);
    pl_vk_inst inst = pl_vk_inst_create(pllog, pl_vk_inst_params());
    mppl_log_set_probing(pllog, false);
    if (!inst) {
        mp_info(log, "Failed to create Vulkan instance\n");
        goto done;
    }

    uint32_t num = 0;
    VkResult res = vkEnumeratePhysicalDevices(inst->instance, &num, NULL);
    if (res != VK_SUCCESS) {
        mp_info(log, "Failed to enumerate Vulkan devices\n");
        goto done;
    }

    VkPhysicalDevice *devices = talloc_array(ta_ctx, VkPhysicalDevice, num);
    res = vkEnumeratePhysicalDevices(inst->instance, &num, devices);
    if (res != VK_SUCCESS)
        goto done;

    struct bstr param = bstr0(*value);
    if (!param.len) {
        mp_err(log, "No Vulkan device specified.\n");
        ret = M_OPT_INVALID;
        goto done;
    }
    bool help = bstr_equals0(param, "help");
    if (help)
        mp_info(log, "Available vulkan devices:\n");

    AVUUID param_uuid;
    bool is_uuid = av_uuid_parse(*value, param_uuid) == 0;

    for (int i = 0; i < num; i++) {
        VkPhysicalDeviceDriverProperties driver_prop = { 0 };
        driver_prop.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;

        VkPhysicalDeviceIDPropertiesKHR id_prop = { 0 };
        id_prop.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES_KHR;
        id_prop.pNext = &driver_prop;

        VkPhysicalDeviceProperties2KHR prop2 = { 0 };
        prop2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2_KHR;
        prop2.pNext = &id_prop;

        vkGetPhysicalDeviceProperties2(devices[i], &prop2);

        const VkPhysicalDeviceProperties *prop = &prop2.properties;

        if (help) {
            char device_uuid[37];
            av_uuid_unparse(id_prop.deviceUUID, device_uuid);
            mp_info(log, "  '%s' (GPU %d, PCI ID %x:%x, UUID %s, Driver %s)\n",
                    prop->deviceName, i, (unsigned)prop->vendorID,
                    (unsigned)prop->deviceID, device_uuid,
                    driver_prop.driverName);
        } else if (bstr_equals0(param, prop->deviceName)) {
            ret = 0;
            goto done;
        } else if (is_uuid && av_uuid_equal(param_uuid, id_prop.deviceUUID)) {
            ret = 0;
            goto done;
        }
    }

    if (!help)
        mp_err(log, "No device with %s '%.*s'!\n", is_uuid ? "UUID" : "name",
               BSTR_P(param));

done:
    pl_vk_inst_destroy(&inst);
    pl_log_destroy(&pllog);
    talloc_free(ta_ctx);
    return ret;
}

#define OPT_BASE_STRUCT struct vulkan_opts
const struct m_sub_options vulkan_conf = {
    .opts = (const struct m_option[]) {
        {"vulkan-device", OPT_STRING_VALIDATE(device, vk_validate_dev)},
        {"vulkan-swap-mode", OPT_CHOICE(swap_mode,
            {"auto",        -1},
            {"fifo",         VK_PRESENT_MODE_FIFO_KHR},
            {"fifo-relaxed", VK_PRESENT_MODE_FIFO_RELAXED_KHR},
            {"mailbox",      VK_PRESENT_MODE_MAILBOX_KHR},
            {"immediate",    VK_PRESENT_MODE_IMMEDIATE_KHR})},
        {"vulkan-queue-count", OPT_INT(queue_count), M_RANGE(1, 8)},
        {"vulkan-async-transfer", OPT_BOOL(async_transfer)},
        {"vulkan-async-compute", OPT_BOOL(async_compute)},
        {0}
    },
    .size = sizeof(struct vulkan_opts),
    .defaults = &(struct vulkan_opts) {
        .swap_mode = -1,
        .queue_count = 1,
        .async_transfer = true,
        .async_compute = true,
    },
    .change_flags = UPDATE_VO,
};

struct priv {
    struct mpvk_ctx *vk;
    struct vulkan_opts *opts;
    struct ra_ctx_params params;
    struct ra_tex proxy_tex;
    struct mp_present *present;
    uint64_t frames;            // number of presented frames at the last swap
    uint64_t shown;             // last frame passed to present_sync
    int64_t frame_swaps[VO_MAX_SWAPCHAIN_DEPTH + 2];
};

static const struct ra_swapchain_fns vulkan_swapchain;

struct mpvk_ctx *ra_vk_ctx_get(struct ra_ctx *ctx)
{
    return ra_get_native_resource(ctx->ra, "mpvk_ctx");
}

void ra_vk_ctx_uninit(struct ra_ctx *ctx)
{
    if (!ctx->swapchain)
        return;

    struct priv *p = ctx->swapchain->priv;
    struct mpvk_ctx *vk = p->vk;

    if (ctx->ra) {
        pl_gpu_finish(vk->gpu);
        pl_swapchain_destroy(&vk->swapchain);
        ctx->ra->fns->destroy(ctx->ra);
        ctx->ra = NULL;
    }

    vk->gpu = NULL;
    pl_vulkan_destroy(&vk->vulkan);
    TA_FREEP(&ctx->swapchain);
}

bool mppl_create_vulkan(struct mpvk_ctx *vk, struct vulkan_opts *opts,
                        const struct mppl_vulkan_params *params)
{
    VkPhysicalDeviceFeatures2 features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
    };

    /*
     * Request the additional extensions and features required to make full use
     * of the ffmpeg Vulkan hwcontext and video decoding capability.
     */
    const char *opt_extensions[] = {
#if LIBAVUTIL_VERSION_INT < AV_VERSION_INT(60, 26, 0)
        VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME,
#endif
        VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME,
        VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME,
        VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME,
        VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME,
        VK_KHR_SHADER_EXPECT_ASSUME_EXTENSION_NAME,
        VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME,
        VK_KHR_SHADER_RELAXED_EXTENDED_INSTRUCTION_EXTENSION_NAME,
        VK_KHR_SHADER_SUBGROUP_ROTATE_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME,
        VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME,
        VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
        VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME,
        VK_KHR_ZERO_INITIALIZE_WORKGROUP_MEMORY_EXTENSION_NAME,
        VK_NV_OPTICAL_FLOW_EXTENSION_NAME,
        /*
         * Extensions below this point are newer than our minimum required Vulkan
         * headers and so we only activate them if the build time headers contain
         * them.
         */
#ifdef VK_EXT_zero_initialize_device_memory
        VK_EXT_ZERO_INITIALIZE_DEVICE_MEMORY_EXTENSION_NAME, /* 1.4.315 */
#endif
#ifdef VK_KHR_video_decode_vp9
        VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME, /* 1.4.317 */
#endif
#ifdef VK_KHR_maintenance9
        VK_KHR_MAINTENANCE_9_EXTENSION_NAME, /* 1.4.317 */
#endif
#ifdef VK_KHR_unified_image_layouts
        VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME, /* 1.4.317 */
#endif
#ifdef VK_EXT_shader_long_vector
        VK_EXT_SHADER_LONG_VECTOR_EXTENSION_NAME, /* 1.4.337 */
#endif
#ifdef VK_KHR_maintenance11
        VK_KHR_MAINTENANCE_11_EXTENSION_NAME, /* 1.4.350 */
#endif
#if defined(VK_KHR_internally_synchronized_queues) && PL_API_VER >= 365 && \
    LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(60, 32, 100)
        VK_KHR_INTERNALLY_SYNCHRONIZED_QUEUES_EXTENSION_NAME,
#endif
    };

    /*
     * The following chain of conditional extension features must be constructed
     * in descending vulkan version order. This ensures that if one is present,
     * the next extension that chains on to it will also be present.
     */

#ifdef VK_KHR_maintenance11
    VkPhysicalDeviceMaintenance11FeaturesKHR maintenance_11_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_11_FEATURES_KHR,
        .maintenance11 = true,
    };
#endif

#ifdef VK_EXT_shader_long_vector
    VkPhysicalDeviceShaderLongVectorFeaturesEXT long_vector_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_LONG_VECTOR_FEATURES_EXT,
#ifdef VK_KHR_maintenance11
        .pNext = &maintenance_11_feature,
#endif
        .longVector = true,
    };
#endif

#ifdef VK_KHR_unified_image_layouts
    VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR unified_image_layouts_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFIED_IMAGE_LAYOUTS_FEATURES_KHR,
#ifdef VK_EXT_shader_long_vector
        .pNext = &long_vector_feature,
#endif
        .unifiedImageLayouts = true,
        .unifiedImageLayoutsVideo = true,
    };
#endif

#ifdef VK_KHR_maintenance9
    VkPhysicalDeviceMaintenance9FeaturesKHR maintenance_9_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_9_FEATURES_KHR,
#ifdef VK_KHR_unified_image_layouts
        .pNext = &unified_image_layouts_feature,
#endif
        .maintenance9 = true,
    };
#endif

#ifdef VK_KHR_video_decode_vp9
     VkPhysicalDeviceVideoDecodeVP9FeaturesKHR video_decode_vp9_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR,
#ifdef VK_KHR_maintenance9
        .pNext = &maintenance_9_feature,
#endif
        .videoDecodeVP9 = true,
    };
#endif

#ifdef VK_EXT_zero_initialize_device_memory
    VkPhysicalDeviceZeroInitializeDeviceMemoryFeaturesEXT zero_init_device_memory_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ZERO_INITIALIZE_DEVICE_MEMORY_FEATURES_EXT,
#ifdef VK_KHR_video_decode_vp9
        .pNext = &video_decode_vp9_feature,
#endif
        .zeroInitializeDeviceMemory = true,
    };
#endif

    /*
     * Newer libplacebo enables the video maintenance features itself, but
     * our minimum accepted version 7.360.1 does not.
     */
    VkPhysicalDeviceVideoMaintenance2FeaturesKHR video_maintenance_2_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_2_FEATURES_KHR,
#ifdef VK_EXT_zero_initialize_device_memory
        .pNext = &zero_init_device_memory_feature,
#endif
        .videoMaintenance2 = true,
    };

    VkPhysicalDeviceShaderRelaxedExtendedInstructionFeaturesKHR shader_relaxed_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_RELAXED_EXTENDED_INSTRUCTION_FEATURES_KHR,
        .pNext = &video_maintenance_2_feature,
        .shaderRelaxedExtendedInstruction = true,
    };

    VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT replicated_composites_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_REPLICATED_COMPOSITES_FEATURES_EXT,
        .pNext = &shader_relaxed_feature,
        .shaderReplicatedComposites = true,
    };

    VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR maximal_reconvergence_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MAXIMAL_RECONVERGENCE_FEATURES_KHR,
        .pNext = &replicated_composites_feature,
        .shaderMaximalReconvergence = true,
    };

    VkPhysicalDeviceShaderSubgroupRotateFeaturesKHR shader_subgroup_rotate_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_ROTATE_FEATURES_KHR,
        .pNext = &maximal_reconvergence_feature,
       .shaderSubgroupRotate = true,
    };

    VkPhysicalDeviceShaderExpectAssumeFeaturesKHR shader_expect_assume_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_EXPECT_ASSUME_FEATURES_KHR,
        .pNext = &shader_subgroup_rotate_feature,
       .shaderExpectAssume = true,
    };

    /*
     * Newer libplacebo enables the video maintenance features itself, but
     * our minimum accepted version 7.360.1 does not.
     */
    VkPhysicalDeviceVideoMaintenance1FeaturesKHR video_maintenance_1_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR,
        .pNext = &shader_expect_assume_feature,
        .videoMaintenance1 = true,
    };

     VkPhysicalDeviceCooperativeMatrixFeaturesKHR cooperative_matrix_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR,
        .pNext = &video_maintenance_1_feature,
        .cooperativeMatrix = true,
    };

    VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR explicit_mem_layout_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR,
        .pNext = &cooperative_matrix_feature,
        .workgroupMemoryExplicitLayout = true,
        .workgroupMemoryExplicitLayoutScalarBlockLayout = true,
        .workgroupMemoryExplicitLayout8BitAccess = true,
        .workgroupMemoryExplicitLayout16BitAccess = true,
    };

    VkPhysicalDeviceOpticalFlowFeaturesNV optical_flow_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_FEATURES_NV,
        .pNext = &explicit_mem_layout_feature,
        .opticalFlow = true,
    };

#if LIBAVUTIL_VERSION_INT < AV_VERSION_INT(60, 26, 0)
    VkPhysicalDeviceDescriptorBufferFeaturesEXT descriptor_buffer_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT,
        .pNext = &optical_flow_feature,
        .descriptorBuffer = true,
        .descriptorBufferPushDescriptors = true,
    };
#endif

    VkPhysicalDeviceShaderAtomicFloatFeaturesEXT atomic_float_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT,
#if LIBAVUTIL_VERSION_INT < AV_VERSION_INT(60, 26, 0)
        .pNext = &descriptor_buffer_feature,
#else
        .pNext = &optical_flow_feature,
#endif
        .shaderBufferFloat32Atomics = true,
        .shaderBufferFloat32AtomicAdd = true,
    };

    /*
     * Features that libplacebo does not request on its own. The core 1.1-1.3
     * features it already enables (directly or through its required/recommended
     * feature chains) are not repeated here.
     */
    VkPhysicalDeviceVulkan13Features recommended_vk13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .pNext = &atomic_float_feature,
        .dynamicRendering = true,
        .subgroupSizeControl = true,
    };

    VkPhysicalDeviceVulkan12Features recommended_vk12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &recommended_vk13,
        .scalarBlockLayout = true,
        .vulkanMemoryModelAvailabilityVisibilityChains = true,
        .shaderSubgroupExtendedTypes = true,
        .shaderUniformBufferArrayNonUniformIndexing = true,
        .shaderSampledImageArrayNonUniformIndexing = true,
        .shaderStorageBufferArrayNonUniformIndexing = true,
        .shaderStorageImageArrayNonUniformIndexing = true,
        .runtimeDescriptorArray = true,
        .shaderBufferInt64Atomics = true,
        .uniformBufferStandardLayout = true,
    };

    VkPhysicalDeviceVulkan11Features recommended_vk11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &recommended_vk12,
        .storageBuffer16BitAccess = true,
        .uniformAndStorageBuffer16BitAccess = true,
    };

    VkPhysicalDeviceFeatures2 recommended_features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &recommended_vk11,
        .features = {
            .shaderInt16 = true,
            .shaderFloat64 = true,
        },
    };

    features.pNext = &recommended_features;

#if defined(VK_KHR_internally_synchronized_queues) && PL_API_VER >= 365 && \
    LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(60, 32, 100)
    /*
     * libplacebo creates every queue with
     * VK_DEVICE_QUEUE_CREATE_INTERNALLY_SYNCHRONIZED_BIT_KHR when this is
     * requested, and hwdec_vulkan passes the flag on through
     * AVVulkanDeviceContext.queue_flags. Older lavu retrieves queues with
     * flags 0 and gets VK_NULL_HANDLE, so only request it from lavu that
     * knows the flags, and from libplacebo that will use it too.
     */
    VkPhysicalDeviceInternallySynchronizedQueuesFeaturesKHR synchronized_queues_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INTERNALLY_SYNCHRONIZED_QUEUES_FEATURES_KHR,
        .pNext = features.pNext,
        .internallySynchronizedQueues = true,
    };
    features.pNext = &synchronized_queues_feature;
#endif

    // libplacebo takes the union of all structures, also of the same type.
    VkBaseOutStructure *last = (void *)&features;
    while (last->pNext)
        last = last->pNext;
    last->pNext = (void *)params->features;

    AVUUID param_uuid = { 0 };
    bool is_uuid = opts->device &&
                   av_uuid_parse(opts->device, param_uuid) == 0;

    /*
     * Request extra queue families opportunistically. These will only be
     * enabled if present.
     */
    VkQueueFlags extra_queues = VK_QUEUE_VIDEO_DECODE_BIT_KHR |
                                VK_QUEUE_OPTICAL_FLOW_BIT_NV;

    struct pl_vulkan_params device_params = {
        .instance = params->instance,
        .get_proc_addr = params->get_proc_addr,
        .surface = params->surface,
        .device = params->device,
        .allow_software = params->allow_software,
        .extensions = params->extensions,
        .num_extensions = params->num_extensions,
        .async_transfer = opts->async_transfer,
        .async_compute = opts->async_compute,
        .queue_count = opts->queue_count,
        .extra_queues = extra_queues,
        .opt_extensions = opt_extensions,
        .num_opt_extensions = MP_ARRAY_SIZE(opt_extensions),
        .features = &features,
        .device_name = is_uuid ? NULL : opts->device,
    };
    if (is_uuid)
        av_uuid_copy(device_params.device_uuid, param_uuid);

    vk->vulkan = pl_vulkan_create(vk->pllog, &device_params);
    if (!vk->vulkan)
        return false;

    vk->gpu = vk->vulkan->gpu;

    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_qf_props =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)
        vk->vulkan->get_proc_addr(vk->vulkan->instance, "vkGetPhysicalDeviceQueueFamilyProperties");

    uint32_t num_qf = 0;
    get_qf_props(vk->vulkan->phys_device, &num_qf, NULL);
    VkQueueFamilyProperties *qf = talloc_array(NULL, VkQueueFamilyProperties, num_qf);
    get_qf_props(vk->vulkan->phys_device, &num_qf, qf);

    // libplacebo enables all queues of every family that has one of the flags.
    for (uint32_t i = 0; i < num_qf; i++) {
        if (!(qf[i].queueFlags & extra_queues))
            continue;
        struct pl_vulkan_queue queue = {i, qf[i].queueCount, vk->vulkan->queue_graphics.flags};
        MP_TARRAY_APPEND(NULL, vk->extra_queues, vk->num_extra_queues, queue);
    }
    talloc_free(qf);
    return true;
}

bool ra_vk_ctx_init(struct ra_ctx *ctx, struct mpvk_ctx *vk,
                    struct ra_ctx_params params,
                    VkPresentModeKHR preferred_mode)
{
    struct ra_swapchain *sw = ctx->swapchain = talloc_zero(NULL, struct ra_swapchain);
    sw->ctx = ctx;
    sw->fns = &vulkan_swapchain;

    struct priv *p = sw->priv = talloc_zero(sw, struct priv);
    p->vk = vk;
    p->params = params;
    p->opts = mp_get_config_group(p, ctx->global, &vulkan_conf);
    p->present = mp_present_initialize(p);

    struct mppl_vulkan_params device_params = {
        .instance = vk->vkinst->instance,
        .get_proc_addr = vk->vkinst->get_proc_addr,
        .surface = vk->surface,
        .allow_software = ctx->opts.allow_sw,
    };
    if (!mppl_create_vulkan(vk, p->opts, &device_params))
        goto error;

    ctx->ra = ra_create_pl(vk->gpu, ctx->log);
    if (!ctx->ra)
        goto error;
    ra_add_native_resource(ctx->ra, "mpvk_ctx", vk);

    // Create the swapchain
    struct pl_vulkan_swapchain_params pl_params = {
        .surface = vk->surface,
        .present_mode = preferred_mode,
        .swapchain_depth = ctx->vo->opts->swapchain_depth,
        .alpha_bits = ctx->opts.want_alpha ? 8 : 0,
    };

    if (p->opts->swap_mode >= 0) // user override
        pl_params.present_mode = p->opts->swap_mode;

    vk->swapchain = pl_vulkan_create_swapchain(vk->vulkan, &pl_params);
    if (!vk->swapchain)
        goto error;

    return true;

error:
    ra_vk_ctx_uninit(ctx);
    return false;
}

bool ra_vk_ctx_resize(struct ra_ctx *ctx, int width, int height)
{
    struct priv *p = ctx->swapchain->priv;

    bool ok = pl_swapchain_resize(p->vk->swapchain, &width, &height);
    ctx->vo->dwidth = width;
    ctx->vo->dheight = height;

    return ok;
}

char *ra_vk_ctx_get_device_name(struct ra_ctx *ctx)
{
    /*
     * This implementation is a bit odd because it has to work even if the
     * ctx hasn't been initialised yet. A context implementation may need access
     * to the device name before it can fully initialise the ctx.
     */
    struct vulkan_opts *opts = mp_get_config_group(NULL, ctx->global,
                                                   &vulkan_conf);
    char *device_name = talloc_strdup(NULL, opts->device);
    talloc_free(opts);
    return device_name;
}

static int color_depth(struct ra_swapchain *sw)
{
    struct priv *p = sw->priv;
    if (p->params.color_depth)
        return p->params.color_depth(sw->ctx);

    return -1;
}

static bool start_frame(struct ra_swapchain *sw, struct ra_fbo *out_fbo)
{
    struct priv *p = sw->priv;
    struct pl_swapchain_frame frame;

    bool visible = true;
    if (p->params.check_visible)
        visible = p->params.check_visible(sw->ctx);

    // If out_fbo is NULL, this was called from vo_gpu_next. Bail out.
    if (out_fbo == NULL || !visible)
        return visible;

    if (!pl_swapchain_start_frame(p->vk->swapchain, &frame))
        return false;
    if (!mppl_wrap_tex(sw->ctx->ra, frame.fbo, &p->proxy_tex))
        return false;

    *out_fbo = (struct ra_fbo) {
        .tex = &p->proxy_tex,
        .flip = frame.flipped,
    };

    return true;
}

static bool submit_frame(struct ra_swapchain *sw, const struct vo_frame *frame)
{
    struct priv *p = sw->priv;
    return pl_swapchain_submit_frame(p->vk->swapchain);
}

static void update_present_sync(struct priv *p)
{
#if PL_API_VER >= 417
    present_sync_swap(p->present);

    struct pl_swapchain_timing t;
    if (!pl_swapchain_get_timing(p->vk->swapchain, &t))
        return;

    if (t.frames_submitted != p->frames) {
        p->frames = t.frames_submitted;
        p->frame_swaps[p->frames % MP_ARRAY_SIZE(p->frame_swaps)] = p->present->swaps;
    }

    if (t.last_presented <= p->shown ||
        t.frames_submitted - t.last_presented >= MP_ARRAY_SIZE(p->frame_swaps))
        return;
    p->shown = t.last_presented;

    enum vo_refresh_kind kind = VO_REFRESH_UNKNOWN;
    if (t.refresh_interval == UINT64_MAX) {
        kind = VO_REFRESH_VARIABLE;
    } else if (t.refresh_interval && t.refresh_interval == t.refresh_duration) {
        kind = VO_REFRESH_FIXED;
    }

    // libplacebo reports on the clock that matches our mp_raw_time_ns() in
    // practice, so use it directly for the timing calculations.
    present_sync_update_values(p->present, mp_time_ns_from_raw_time(t.last_vsync), 0,
                               t.refresh_duration,
                               p->frame_swaps[p->shown % MP_ARRAY_SIZE(p->frame_swaps)], kind);
#endif
}

static void swap_buffers(struct ra_swapchain *sw)
{
    struct priv *p = sw->priv;
    pl_swapchain_swap_buffers(p->vk->swapchain);
    if (p->params.swap_buffers)
        p->params.swap_buffers(sw->ctx);
    update_present_sync(p);
}

static void get_vsync(struct ra_swapchain *sw,
                      struct vo_vsync_info *info)
{
    struct priv *p = sw->priv;
    if (p->params.get_vsync)
        p->params.get_vsync(sw->ctx, info);
    // Use Vulkan feedback only as a fallback.
    if (info->displayed_time <= 0)
        present_sync_get_info(p->present, info);
}

static bool set_color(struct ra_swapchain *sw, struct mp_image_params *params)
{
    struct priv *p = sw->priv;

    // Vulkan Wayland needs special handling to avoid duplicated color surface.
    bool waylandvk = strcmp(sw->ctx->fns->name, "waylandvk") == 0;
    if (p->params.set_color) {
        if (waylandvk && params) {
          // Request VK_COLOR_SPACE_PASS_THROUGH_EXT, and also force immediate
          // cleanup of swapchain retired by pl_swapchain_colorspace_hint,
          // otherwise there's a possibility the Wayland color surface will be
          // held while we try to create a new one.
          pl_swapchain_colorspace_hint(p->vk->swapchain,
                                       &(struct pl_color_space){0});
        }
        bool ret = p->params.set_color(sw->ctx, params);
        // To avoid ping-pong between VK_COLOR_SPACE_PASS_THROUGH_EXT and others,
        // we assume that internal Wayland set_color always work, and update
        // params to fallback values if needed.
        mp_assert(ret || !waylandvk);
        return ret;
    }
    // Technically we could call pl_swapchain_colorspace_hint() here directly,
    // but we want to know when parameters are set "externally".
    return false;
}

static pl_color_space_t target_csp(struct ra_swapchain *sw)
{
    struct priv *p = sw->priv;
    if (p->params.preferred_csp)
        return p->params.preferred_csp(sw->ctx);
    return (pl_color_space_t){0};
}

static float target_ref_luma(struct ra_swapchain *sw)
{
    struct priv *p = sw->priv;
    if (p->params.preferred_ref_luma)
        return p->params.preferred_ref_luma(sw->ctx);
    return 0;
}

static const struct ra_swapchain_fns vulkan_swapchain = {
    .color_depth   = color_depth,
    .set_color     = set_color,
    .target_csp    = target_csp,
    .target_ref_luma = target_ref_luma,
    .start_frame   = start_frame,
    .submit_frame  = submit_frame,
    .swap_buffers  = swap_buffers,
    .get_vsync     = get_vsync,
};
