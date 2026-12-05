#pragma once

#include "video/out/gpu/context.h"
#include "common.h"

// Helpers for ra_ctx based on ra_vk. These initialize ctx->ra and ctx->swchain.
void ra_vk_ctx_uninit(struct ra_ctx *ctx);
bool ra_vk_ctx_init(struct ra_ctx *ctx, struct mpvk_ctx *vk,
                    struct ra_ctx_params params,
                    VkPresentModeKHR preferred_mode);

struct mppl_vulkan_params {
    VkInstance instance;
    PFN_vkGetInstanceProcAddr get_proc_addr;
    VkSurfaceKHR surface;
    VkPhysicalDevice device;
    bool allow_software;
    const char *const *extensions;
    int num_extensions;
    const VkPhysicalDeviceFeatures2 *features;
};

// Helper for initializing mpvk_ctx->vulkan and mpvk_ctx->gpu.
bool mppl_create_vulkan(struct mpvk_ctx *vk, struct vulkan_opts *opts,
                        const struct mppl_vulkan_params *params);

// Handles a resize request, and updates ctx->vo->dwidth/dheight
bool ra_vk_ctx_resize(struct ra_ctx *ctx, int width, int height);

// May be called on a ra_ctx of any type.
struct mpvk_ctx *ra_vk_ctx_get(struct ra_ctx *ctx);

// Get the user requested Vulkan device name.
char *ra_vk_ctx_get_device_name(struct ra_ctx *ctx);
