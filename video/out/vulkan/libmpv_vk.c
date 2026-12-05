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

#include "common/msg.h"
#include "mpv/render_vk.h"
#include "options/m_config.h"
#include "video/out/gpu/libmpv_gpu.h"
#include "video/out/placebo/ra_pl.h"
#include "video/out/placebo/utils.h"

#include "context.h"
#include "utils.h"

extern const struct m_sub_options vulkan_conf;

struct priv {
    struct mpvk_ctx vk;
    // Signaled for targets without a signal_semaphore.
    VkSemaphore done_sem;
    uint64_t done_value;

    // The target of the frame that is being rendered.
    mpv_vulkan_fbo fbo;
    pl_tex tex;
    struct ra_tex proxy_tex;
};

static const char **dup_strings(void *ta_parent, const char *const *strings, int num)
{
    const char **res = talloc_array(ta_parent, const char *, num);
    for (int n = 0; n < num; n++)
        res[n] = talloc_strdup(res, strings[n]);
    return res;
}

static int create_device(struct libmpv_gpu_context *ctx, const mpv_vulkan_init_params *params)
{
    if (params->surface && !params->instance)
        return MPV_ERROR_INVALID_PARAMETER;

    struct priv *p = ctx->priv;
    struct mpvk_ctx *vk = &p->vk;
    void *tmp = talloc_new(NULL);
    struct ra_ctx_opts *ctx_opts = mp_get_config_group(tmp, ctx->global, &ra_ctx_conf);
    struct vulkan_opts *vk_opts = mp_get_config_group(tmp, ctx->global, &vulkan_conf);
    int err = MPV_ERROR_UNSUPPORTED;

    // libplacebo keeps the strings it is given.
    const char **inst_extensions = dup_strings(p, params->instance_extensions,
                                               params->num_instance_extensions);
    struct mppl_vulkan_params device_params = {
        .instance = params->instance,
        .get_proc_addr = params->get_proc_addr,
        .surface = params->surface,
        .device = params->physical_device,
        .extensions = dup_strings(p, params->extensions, params->num_extensions),
        .num_extensions = params->num_extensions,
        .features = params->features,
        .allow_software = ctx_opts->allow_sw,
    };

    if (params->instance) {
        vk->inst_extensions = inst_extensions;
        vk->num_inst_extensions = params->num_instance_extensions;
    } else {
        vk->vkinst = pl_vk_inst_create(vk->pllog, &(struct pl_vk_inst_params) {
            .debug = ctx_opts->debug,
            .debug_extra = ctx_opts->debug,
            .get_proc_addr = params->get_proc_addr,
            .extensions = inst_extensions,
            .num_extensions = params->num_instance_extensions,
        });
        if (!vk->vkinst)
            goto done;

        device_params.instance = vk->vkinst->instance;
        device_params.get_proc_addr = vk->vkinst->get_proc_addr;
        vk->inst_extensions = vk->vkinst->extensions;
        vk->num_inst_extensions = vk->vkinst->num_extensions;
    }

    if (mppl_create_vulkan(vk, vk_opts, &device_params))
        err = 0;

done:
    talloc_free(tmp);
    return err;
}

static int init(struct libmpv_gpu_context *ctx, mpv_render_param *params)
{
    struct priv *p = ctx->priv = talloc_zero(NULL, struct priv);
    struct mpvk_ctx *vk = &p->vk;

    mpv_vulkan_init_params *init_params =
        get_mpv_render_param(params, MPV_RENDER_PARAM_VULKAN_INIT_PARAMS, NULL);
    if (!init_params)
        return MPV_ERROR_INVALID_PARAMETER;

    vk->pllog = mppl_log_create(p, ctx->log);
    if (!vk->pllog)
        return MPV_ERROR_UNSUPPORTED;

    int err = create_device(ctx, init_params);
    if (err < 0)
        return err;

    p->done_sem = pl_vulkan_sem_create(vk->gpu, pl_vulkan_sem_params(
        .type = VK_SEMAPHORE_TYPE_TIMELINE,
    ));
    if (!p->done_sem)
        return MPV_ERROR_UNSUPPORTED;

    struct ra_ctx *ra_ctx = talloc_zero(p, struct ra_ctx);
    ra_ctx->log = ctx->log;
    ra_ctx->global = ctx->global;
    ra_ctx->ra = ra_create_pl(vk->gpu, ctx->log);
    ra_add_native_resource(ra_ctx->ra, "mpvk_ctx", vk);

    ctx->ra_ctx = ra_ctx;
    return 0;
}

static int get_target_size(struct libmpv_gpu_context *ctx, mpv_render_param *params,
                           int *out_w, int *out_h)
{
    mpv_vulkan_fbo *fbo = get_mpv_render_param(params, MPV_RENDER_PARAM_VULKAN_FBO, NULL);
    if (!fbo)
        return MPV_ERROR_INVALID_PARAMETER;

    *out_w = fbo->width;
    *out_h = fbo->height;
    return 0;
}

static int wrap_fbo(struct libmpv_gpu_context *ctx, mpv_render_param *params,
                    struct ra_tex **out)
{
    struct priv *p = ctx->priv;
    pl_gpu gpu = p->vk.gpu;

    mpv_vulkan_fbo *fbo = get_mpv_render_param(params, MPV_RENDER_PARAM_VULKAN_FBO, NULL);
    if (!fbo || !fbo->image)
        return MPV_ERROR_INVALID_PARAMETER;

    p->tex = pl_vulkan_wrap(gpu, pl_vulkan_wrap_params(
        .image = fbo->image,
        .width = fbo->width,
        .height = fbo->height,
        .format = fbo->format,
        .usage = fbo->usage,
    ));
    if (!p->tex)
        return MPV_ERROR_UNSUPPORTED;

    if (!mppl_wrap_tex(ctx->ra_ctx->ra, p->tex, &p->proxy_tex)) {
        pl_tex_destroy(gpu, &p->tex);
        return MPV_ERROR_UNSUPPORTED;
    }

    if (!p->proxy_tex.params.render_dst || !p->proxy_tex.params.blit_dst) {
        MP_ERR(ctx, "The image cannot be used as color attachment and transfer destination\n");
        pl_tex_destroy(gpu, &p->tex);
        return MPV_ERROR_INVALID_PARAMETER;
    }

    pl_vulkan_release_ex(gpu, pl_vulkan_release_params(
        .tex = p->tex,
        .layout = fbo->layout,
        .qf = VK_QUEUE_FAMILY_IGNORED,
        .semaphore = {fbo->wait_semaphore, fbo->wait_value},
    ));

    p->fbo = *fbo;
    *out = &p->proxy_tex;
    return 0;
}

static void done_frame(struct libmpv_gpu_context *ctx, bool ds)
{
    struct priv *p = ctx->priv;
    pl_gpu gpu = p->vk.gpu;

    pl_vulkan_sem sem = {p->fbo.signal_semaphore, p->fbo.signal_value};
    if (!sem.sem)
        sem = (pl_vulkan_sem){p->done_sem, ++p->done_value};

    pl_vulkan_hold_ex(gpu, pl_vulkan_hold_params(
        .tex = p->tex,
        .layout = p->fbo.final_layout,
        .qf = VK_QUEUE_FAMILY_IGNORED,
        .semaphore = sem,
    ));

    // The image has to be ready on return if the API user gets no signal.
    if (p->fbo.signal_semaphore) {
        pl_gpu_flush(gpu);
    } else {
        pl_gpu_finish(gpu);
    }

    pl_tex_destroy(gpu, &p->tex);
}

static void lock_queue(void *queue_ctx, uint32_t family, uint32_t index)
{
    pl_vulkan vulkan = queue_ctx;
    vulkan->lock_queue(vulkan, family, index);
}

static void unlock_queue(void *queue_ctx, uint32_t family, uint32_t index)
{
    pl_vulkan vulkan = queue_ctx;
    vulkan->unlock_queue(vulkan, family, index);
}

static mpv_vulkan_queue export_queue(struct pl_vulkan_queue queue)
{
    return (mpv_vulkan_queue){queue.index, queue.count, queue.flags};
}

static int get_info(struct libmpv_gpu_context *ctx, mpv_render_param param)
{
    struct priv *p = ctx->priv;
    pl_vulkan vulkan = p->vk.vulkan;

    if (param.type != MPV_RENDER_PARAM_VULKAN_DEVICE_INFO)
        return MPV_ERROR_NOT_IMPLEMENTED;

    *(mpv_vulkan_device_info *)param.data = (mpv_vulkan_device_info){
        .instance = vulkan->instance,
        .get_proc_addr = vulkan->get_proc_addr,
        .physical_device = vulkan->phys_device,
        .device = vulkan->device,
        .api_version = vulkan->api_version,
        .extensions = vulkan->extensions,
        .num_extensions = vulkan->num_extensions,
        .features = vulkan->features,
        .queue_graphics = export_queue(vulkan->queue_graphics),
        .queue_compute = export_queue(vulkan->queue_compute),
        .queue_transfer = export_queue(vulkan->queue_transfer),
        .lock_queue = lock_queue,
        .unlock_queue = unlock_queue,
        .queue_ctx = (void *)vulkan,
    };
    return 0;
}

static void destroy(struct libmpv_gpu_context *ctx)
{
    struct priv *p = ctx->priv;
    struct mpvk_ctx *vk = &p->vk;

    if (ctx->ra_ctx)
        ctx->ra_ctx->ra->fns->destroy(ctx->ra_ctx->ra);
    if (vk->gpu)
        pl_vulkan_sem_destroy(vk->gpu, &p->done_sem);

    pl_vulkan_destroy(&vk->vulkan);
    mpvk_uninit(vk);
}

const struct libmpv_gpu_context_fns libmpv_gpu_context_vk = {
    .api_name = MPV_RENDER_API_TYPE_VULKAN,
    .init = init,
    .get_target_size = get_target_size,
    .wrap_fbo = wrap_fbo,
    .done_frame = done_frame,
    .get_info = get_info,
    .destroy = destroy,
};
