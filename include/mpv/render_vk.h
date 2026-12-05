/* Copyright (C) 2026 the mpv developers
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#ifndef MPV_CLIENT_API_RENDER_VK_H_
#define MPV_CLIENT_API_RENDER_VK_H_

#include <vulkan/vulkan.h>

#include "render.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Vulkan backend
 * --------------
 *
 * This header contains definitions for using Vulkan with the render.h API.
 *
 * API use
 * -------
 *
 * The mpv_render_* API is used. That API supports multiple backends, and this
 * section documents specifics for the Vulkan backend.
 *
 * Use mpv_render_context_create() with MPV_RENDER_PARAM_API_TYPE set to
 * MPV_RENDER_API_TYPE_VULKAN, and MPV_RENDER_PARAM_VULKAN_INIT_PARAMS
 * provided.
 *
 * Call mpv_render_context_render() with MPV_RENDER_PARAM_VULKAN_FBO to render
 * the video frame to a VkImage. The API user owns the image, and presents it
 * or uses it in its own rendering.
 *
 * Device ownership
 * ----------------
 *
 * A Vulkan device is created with a fixed set of extensions, features and
 * queues, which everything that uses the device has to agree on.
 *
 * MPV_RENDER_PARAM_VULKAN_INIT_PARAMS: mpv creates the VkDevice, and the
 * VkInstance unless the API user provides one, with everything mpv and its
 * hardware decoders can use, like the vulkan video output does. The API user
 * retrieves the objects with MPV_RENDER_PARAM_VULKAN_DEVICE_INFO and creates
 * its swapchain and the rest of its rendering on them. The "vulkan-*" options
 * apply.
 *
 * Vulkan 1.2 is required. A VkInstance of the API user must have been created
 * with a VkApplicationInfo.apiVersion of at least VK_API_VERSION_1_2.
 *
 * Queues and threading
 * --------------------
 *
 * Access to a VkQueue has to be synchronized externally. mpv submits to its
 * queues from the thread that calls mpv_render_context_render(), and with
 * hardware decoding also from its decoder threads. The API user calls the
 * lock_queue() and unlock_queue() callbacks returned in mpv_vulkan_device_info
 * around every submission, wait or present on any queue of the device.
 *
 * With VK_KHR_internally_synchronized_queues enabled on the device and the
 * queues created with VK_DEVICE_QUEUE_CREATE_INTERNALLY_SYNCHRONIZED_BIT_KHR,
 * no locking is needed. mpv enables the extension on the devices it creates
 * when it is supported. The flags in mpv_vulkan_queue are the flags to pass to
 * vkGetDeviceQueue2() to retrieve such queues.
 *
 * Apart from that, any thread may call the mpv_render_* functions, subject to
 * the general restrictions described in render.h.
 *
 * Synchronizing the render target
 * -------------------------------
 *
 * mpv_render_context_render() submits its rendering before it returns, while
 * the GPU may still be working on it. The rendering waits for the
 * wait_semaphore of mpv_vulkan_fbo before it accesses the image, and signals
 * the signal_semaphore once the frame is complete and the image is in
 * final_layout. Both are optional.
 *
 * - Without wait_semaphore, the image must be free for use when the function
 *   is called. With one, its signal must not depend on the function
 *   returning, since the function can wait for the GPU.
 * - Without signal_semaphore, the function blocks until the rendering has
 *   finished on the GPU, so the image can be presented or read right after it
 *   returns.
 *
 * Binary and timeline semaphores are accepted, the value fields are used with
 * timeline semaphores. The image and the semaphores must stay valid until the
 * rendering has completed.
 *
 * A typical presentation loop acquires a swapchain image with an acquire
 * semaphore, renders with layout VK_IMAGE_LAYOUT_UNDEFINED, final_layout
 * VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, the acquire semaphore as wait_semaphore and
 * a second semaphore as signal_semaphore, and then presents with
 * vkQueuePresentKHR() waiting on the second semaphore. Call
 * mpv_render_context_report_swap() when the frame is shown.
 *
 * Hardware decoding
 * -----------------
 *
 * Hardware decoding needs no further setup. Vulkan video decoding ("vulkan"
 * hwdec) uses the video decode queues and extensions of the device, and VAAPI,
 * CUDA and DRM PRIME frames are imported through external memory.
 *
 * As with the other backends, VAAPI needs the native display passed with
 * MPV_RENDER_PARAM_X11_DISPLAY, MPV_RENDER_PARAM_WL_DISPLAY or
 * MPV_RENDER_PARAM_DRM_DISPLAY_V2.
 */

/**
 * A queue family and the queues of it that mpv uses.
 */
typedef struct mpv_vulkan_queue {
    /**
     * Queue family index.
     */
    uint32_t family;
    /**
     * Number of queues mpv uses, which are the first ones of the family. 0
     * means the family is not used.
     */
    uint32_t count;
    /**
     * Flags the queues were created with (VkDeviceQueueCreateFlags), needed to
     * retrieve them with vkGetDeviceQueue2().
     */
    VkDeviceQueueCreateFlags flags;
} mpv_vulkan_queue;

/**
 * For creating a Vulkan device owned by mpv via
 * MPV_RENDER_PARAM_VULKAN_INIT_PARAMS. All fields are optional.
 */
typedef struct mpv_vulkan_init_params {
    /**
     * The instance to create the device on. If VK_NULL_HANDLE, mpv creates an
     * instance with instance_extensions enabled, and the validation layers if
     * the "gpu-debug" option is set. A provided instance must stay valid for
     * the lifetime of the render context.
     *
     * mpv enables the swapchain extensions of the device. A provided instance
     * needs the instance extensions these depend on, as far as the system has
     * them: VK_KHR_surface, VK_KHR_get_surface_capabilities2 and
     * VK_KHR_surface_maintenance1.
     */
    VkInstance instance;
    /**
     * vkGetInstanceProcAddr to load Vulkan functions with. If NULL, the
     * Vulkan loader libmpv is linked against is used.
     */
    PFN_vkGetInstanceProcAddr get_proc_addr;
    /**
     * Instance extensions. With a provided instance, the extensions it was
     * created with. Without one, the extensions to enable on the instance mpv
     * creates, such as VK_KHR_surface and the platform surface extension the
     * API user presents with. Instance creation fails if one of them is not
     * supported.
     */
    const char *const *instance_extensions;
    int num_instance_extensions;
    /**
     * The physical device to use. If VK_NULL_HANDLE, the "vulkan-device"
     * option selects it, or the best available device is used.
     */
    VkPhysicalDevice physical_device;
    /**
     * A surface the API user will present to. If set, the device is created
     * on a physical device and graphics queue family that can present to it,
     * and VK_KHR_swapchain is enabled. Requires a provided instance, since the
     * surface belongs to one. Without a surface, request VK_KHR_swapchain in
     * extensions and check the presentation support of
     * mpv_vulkan_device_info.queue_graphics yourself.
     */
    VkSurfaceKHR surface;
    /**
     * Device extensions to enable in addition to the ones mpv enables itself,
     * for example VK_EXT_hdr_metadata. Device creation fails if one of them is
     * not supported.
     */
    const char *const *extensions;
    int num_extensions;
    /**
     * Device features to enable in addition to the ones mpv enables itself, as
     * a VkPhysicalDeviceFeatures2 chain. Features the physical device does not
     * support are left disabled.
     */
    const VkPhysicalDeviceFeatures2 *features;
} mpv_vulkan_init_params;

/**
 * For MPV_RENDER_PARAM_VULKAN_FBO.
 */
typedef struct mpv_vulkan_fbo {
    /**
     * The image to render into. It must be a 2D image with one mip level and
     * one array layer, without multisampling, created on the device of the
     * render context.
     *
     * Every queue family mpv uses must be able to access it, which are
     * queue_graphics, queue_compute and queue_transfer of
     * mpv_vulkan_device_info. If these are more than one family, the image
     * needs VK_SHARING_MODE_CONCURRENT with all of them. With
     * VK_SHARING_MODE_EXCLUSIVE it must be owned by that one family, and mpv
     * leaves the ownership with it. mpv uses one family only if the
     * "vulkan-async-compute" and "vulkan-async-transfer" options are disabled.
     *
     * mpv keeps no reference to the image once the rendering has completed.
     */
    VkImage image;
    /**
     * The format the image was created with. Formats like
     * VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
     * VK_FORMAT_A2B10G10R10_UNORM_PACK32 and VK_FORMAT_R16G16B16A16_SFLOAT are
     * supported. sRGB formats are not supported.
     */
    VkFormat format;
    /**
     * The usage flags the image was created with. Must include
     * VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT and VK_IMAGE_USAGE_TRANSFER_DST_BIT.
     */
    VkImageUsageFlags usage;
    /**
     * The image dimensions in pixels. mpv renders to the whole image.
     */
    uint32_t width, height;
    /**
     * The layout of the image when the rendering starts, which is when
     * wait_semaphore is signaled. VK_IMAGE_LAYOUT_UNDEFINED discards the
     * previous contents. That is fine unless the "border-background" option is
     * "none", with which mpv leaves the area outside the video untouched.
     */
    VkImageLayout layout;
    /**
     * The layout to transition the image to once the rendering is done, such
     * as VK_IMAGE_LAYOUT_PRESENT_SRC_KHR for presenting it, or
     * VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL for sampling it.
     */
    VkImageLayout final_layout;
    /**
     * Semaphore the rendering waits on before it accesses the image, such as
     * the one signaled by vkAcquireNextImageKHR(). VK_NULL_HANDLE to not wait.
     */
    VkSemaphore wait_semaphore;
    /**
     * Value to wait for if wait_semaphore is a timeline semaphore.
     */
    uint64_t wait_value;
    /**
     * Semaphore signaled when the rendering has completed and the image is in
     * final_layout. VK_NULL_HANDLE to block mpv_render_context_render() until
     * the rendering has completed instead.
     */
    VkSemaphore signal_semaphore;
    /**
     * Value to signal if signal_semaphore is a timeline semaphore.
     */
    uint64_t signal_value;
} mpv_vulkan_fbo;

/**
 * For MPV_RENDER_PARAM_VULKAN_DEVICE_INFO. The pointers are owned by mpv and
 * stay valid for the lifetime of the render context.
 */
typedef struct mpv_vulkan_device_info {
    VkInstance instance;
    PFN_vkGetInstanceProcAddr get_proc_addr;
    VkPhysicalDevice physical_device;
    VkDevice device;
    /**
     * The Vulkan API version the device is used with.
     */
    uint32_t api_version;
    /**
     * The device extensions enabled on the device.
     */
    const char *const *extensions;
    int num_extensions;
    /**
     * The features enabled on the device, as a VkPhysicalDeviceFeatures2 chain.
     */
    const VkPhysicalDeviceFeatures2 *features;
    /**
     * The queue families mpv uses. queue_graphics is the family it renders
     * with, and the family that can present to the surface passed in
     * mpv_vulkan_init_params. queue_compute and queue_transfer can be the same
     * family as queue_graphics.
     */
    mpv_vulkan_queue queue_graphics;
    mpv_vulkan_queue queue_compute;
    mpv_vulkan_queue queue_transfer;
    /**
     * Lock and unlock a queue, identified by its family and index. The API
     * user calls these around its own queue operations on the device, see
     * "Queues and threading".
     */
    void (*lock_queue)(void *queue_ctx, uint32_t family, uint32_t index);
    void (*unlock_queue)(void *queue_ctx, uint32_t family, uint32_t index);
    /**
     * Value to pass as queue_ctx parameter to lock_queue() and unlock_queue().
     */
    void *queue_ctx;
} mpv_vulkan_device_info;

#ifdef __cplusplus
}
#endif

#endif
