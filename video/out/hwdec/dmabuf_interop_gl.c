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

#include "dmabuf_interop.h"

#include <stdio.h>

#include <drm_fourcc.h>
#include <EGL/egl.h>
#include "video/out/opengl/ra_gl.h"

typedef void* GLeglImageOES;
typedef void *EGLImageKHR;

// Any EGL_EXT_image_dma_buf_import definitions used in this source file.
#define EGL_LINUX_DMA_BUF_EXT             0x3270
#define EGL_LINUX_DRM_FOURCC_EXT          0x3271
#define EGL_DMA_BUF_PLANE0_FD_EXT         0x3272
#define EGL_DMA_BUF_PLANE0_OFFSET_EXT     0x3273
#define EGL_DMA_BUF_PLANE0_PITCH_EXT      0x3274
#define EGL_DMA_BUF_PLANE1_FD_EXT         0x3275
#define EGL_DMA_BUF_PLANE1_OFFSET_EXT     0x3276
#define EGL_DMA_BUF_PLANE1_PITCH_EXT      0x3277
#define EGL_DMA_BUF_PLANE2_FD_EXT         0x3278
#define EGL_DMA_BUF_PLANE2_OFFSET_EXT     0x3279
#define EGL_DMA_BUF_PLANE2_PITCH_EXT      0x327A


// Any EGL_EXT_image_dma_buf_import definitions used in this source file.
#define EGL_DMA_BUF_PLANE3_FD_EXT         0x3440
#define EGL_DMA_BUF_PLANE3_OFFSET_EXT     0x3441
#define EGL_DMA_BUF_PLANE3_PITCH_EXT      0x3442
#define EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT 0x3443
#define EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT 0x3444
#define EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT 0x3445
#define EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT 0x3446
#define EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT 0x3447
#define EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT 0x3448
#define EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT 0x3449
#define EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT 0x344A

struct vaapi_gl_mapper_priv {
    GLuint gl_textures[AV_DRM_MAX_PLANES];
    EGLImageKHR images[AV_DRM_MAX_PLANES];

    const struct ra_format *planes[AV_DRM_MAX_PLANES];

    EGLImageKHR (EGLAPIENTRY *CreateImageKHR)(EGLDisplay, EGLContext,
                                              EGLenum, EGLClientBuffer,
                                              const EGLint *);
    EGLBoolean (EGLAPIENTRY *DestroyImageKHR)(EGLDisplay, EGLImageKHR);
    void (EGLAPIENTRY *EGLImageTargetTexture2DOES)(GLenum, GLeglImageOES);
    void (EGLAPIENTRY *EGLImageTargetTexStorageEXT)(GLenum, GLeglImageOES,
                                                    const GLint *);

    // NV15 unpacking: the packed planes are imported as R8 textures
    // (nv15_src, per frame) and a shader writes P010 planes (nv15_dst).
    GLuint nv15_src[2];
    GLuint nv15_dst[2];
    GLuint nv15_fbo, nv15_vao, nv15_prog;
    GLint nv15_loc_src, nv15_loc_chroma;
};

#ifdef DRM_FORMAT_NV15
/*
 * DRM_FORMAT_NV15 stores 10-bit samples packed little-endian, four samples
 * in five bytes, with an interleaved Cb/Cr plane at half resolution. Each
 * output texel reads the two bytes that hold its sample. The result is
 * written the way P010 stores it (10 bits in the top of 16).
 */
static const char nv15_vs_body[] =
    "void main() {\n"
    "    int id = gl_VertexID;\n"
    "    vec2 v = vec2(float((id << 1) & 2), float(id & 2));\n"
    "    gl_Position = vec4(v * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char nv15_fs_body[] =
    "uniform sampler2D src;\n"
    "uniform int chroma;\n"
    "out vec4 color;\n"
    "uint byte_at(int x, int y) {\n"
    "    return uint(texelFetch(src, ivec2(x, y), 0).r * 255.0 + 0.5);\n"
    "}\n"
    "uint sample10(int i, int y) {\n"
    "    int bit = i * 10;\n"
    "    int b = bit >> 3;\n"
    "    uint v = byte_at(b, y) | (byte_at(b + 1, y) << 8u);\n"
    "    return (v >> uint(bit & 7)) & 1023u;\n"
    "}\n"
    "float p010(uint v) {\n"
    "    return float(v << 6u) / 65535.0;\n"
    "}\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    if (chroma != 0) {\n"
    "        color = vec4(p010(sample10(2 * p.x, p.y)),\n"
    "                     p010(sample10(2 * p.x + 1, p.y)), 0.0, 1.0);\n"
    "    } else {\n"
    "        color = vec4(p010(sample10(p.x, p.y)), 0.0, 0.0, 1.0);\n"
    "    }\n"
    "}\n";

static GLuint nv15_compile(struct ra_hwdec_mapper *mapper, GLenum type,
                           const char *body)
{
    GL *gl = ra_gl_get(mapper->ra);
    char header[128];
    if (gl->es) {
        snprintf(header, sizeof(header), "#version 300 es\n"
                 "precision highp float;\nprecision highp int;\n"
                 "precision highp sampler2D;\n");
    } else {
        snprintf(header, sizeof(header), "#version %d\n",
                 MPMAX(gl->glsl_version, 130));
    }
    const char *src[2] = {header, body};
    GLuint shader = gl->CreateShader(type);
    gl->ShaderSource(shader, 2, src, NULL);
    gl->CompileShader(shader);
    GLint ok = 0;
    gl->GetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = {0};
        gl->GetShaderInfoLog(shader, sizeof(log), NULL, log);
        MP_ERR(mapper, "NV15 unpack shader failed to compile: %s\n", log);
        gl->DeleteShader(shader);
        return 0;
    }
    return shader;
}

static bool nv15_init(struct ra_hwdec_mapper *mapper)
{
    struct dmabuf_interop_priv *p_mapper = mapper->priv;
    struct vaapi_gl_mapper_priv *p = p_mapper->interop_mapper_priv;
    GL *gl = ra_gl_get(mapper->ra);

    GLuint vs = nv15_compile(mapper, GL_VERTEX_SHADER, nv15_vs_body);
    GLuint fs = nv15_compile(mapper, GL_FRAGMENT_SHADER, nv15_fs_body);
    if (!vs || !fs) {
        if (vs)
            gl->DeleteShader(vs);
        if (fs)
            gl->DeleteShader(fs);
        return false;
    }
    p->nv15_prog = gl->CreateProgram();
    gl->AttachShader(p->nv15_prog, vs);
    gl->AttachShader(p->nv15_prog, fs);
    gl->LinkProgram(p->nv15_prog);
    gl->DeleteShader(vs);
    gl->DeleteShader(fs);
    GLint ok = 0;
    gl->GetProgramiv(p->nv15_prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = {0};
        gl->GetProgramInfoLog(p->nv15_prog, sizeof(log), NULL, log);
        MP_ERR(mapper, "NV15 unpack shader failed to link: %s\n", log);
        return false;
    }
    p->nv15_loc_src = gl->GetUniformLocation(p->nv15_prog, "src");
    p->nv15_loc_chroma = gl->GetUniformLocation(p->nv15_prog, "chroma");

    gl->GenFramebuffers(1, &p->nv15_fbo);
    gl->GenVertexArrays(1, &p->nv15_vao);

    // P010 output planes: R16 (luma) and RG16 (chroma at half size).
    gl->GenTextures(2, p->nv15_dst);
    for (int n = 0; n < 2; n++) {
        GLint internal_format;
        GLenum format, type;
        ra_gl_get_format(p->planes[n], &internal_format, &format, &type);
        int w = mp_image_plane_w(&p_mapper->layout, n);
        int h = mp_image_plane_h(&p_mapper->layout, n);
        gl->BindTexture(GL_TEXTURE_2D, p->nv15_dst[n]);
        gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gl->TexImage2D(GL_TEXTURE_2D, 0, internal_format, w, h, 0, format,
                       type, NULL);

        gl->BindFramebuffer(GL_FRAMEBUFFER, p->nv15_fbo);
        gl->FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                 GL_TEXTURE_2D, p->nv15_dst[n], 0);
        GLenum status = gl->CheckFramebufferStatus(GL_FRAMEBUFFER);
        gl->BindFramebuffer(GL_FRAMEBUFFER, 0);
        gl->BindTexture(GL_TEXTURE_2D, 0);
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            MP_ERR(mapper, "NV15 unpack: %s is not renderable (0x%x)\n",
                   p->planes[n]->name, status);
            return false;
        }

        struct ra_tex_params params = {
            .dimensions = 2,
            .w = w,
            .h = h,
            .d = 1,
            .format = p->planes[n],
            .render_src = true,
            .src_linear = true,
        };
        p_mapper->tex[n] = ra_create_wrapped_tex(mapper->ra, &params,
                                                 p->nv15_dst[n]);
        if (!p_mapper->tex[n])
            return false;
    }

    MP_VERBOSE(mapper, "Unpacking NV15 to P010 on the GPU\n");
    return true;
}

static void nv15_uninit(const struct ra_hwdec_mapper *mapper)
{
    struct dmabuf_interop_priv *p_mapper = mapper->priv;
    struct vaapi_gl_mapper_priv *p = p_mapper->interop_mapper_priv;
    GL *gl = ra_gl_get(mapper->ra);

    for (int n = 0; n < 2; n++)
        ra_tex_free(mapper->ra, &p_mapper->tex[n]);
    gl->DeleteTextures(2, p->nv15_dst);
    if (p->nv15_fbo)
        gl->DeleteFramebuffers(1, &p->nv15_fbo);
    if (p->nv15_vao)
        gl->DeleteVertexArrays(1, &p->nv15_vao);
    if (p->nv15_prog)
        gl->DeleteProgram(p->nv15_prog);
}
#endif

static bool gl_create_textures(struct ra_hwdec_mapper *mapper)
{
    struct dmabuf_interop_priv *p_mapper = mapper->priv;
    struct vaapi_gl_mapper_priv *p = p_mapper->interop_mapper_priv;

    GL *gl = ra_gl_get(mapper->ra);
    gl->GenTextures(AV_DRM_MAX_PLANES, p->gl_textures);
    for (int n = 0; n < p_mapper->num_planes; n++) {
        gl->BindTexture(GL_TEXTURE_2D, p->gl_textures[n]);
        gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gl->BindTexture(GL_TEXTURE_2D, 0);

        struct ra_tex_params params = {
            .dimensions = 2,
            .w = mp_image_plane_w(&p_mapper->layout, n),
            .h = mp_image_plane_h(&p_mapper->layout, n),
            .d = 1,
            .format = p->planes[n],
            .render_src = true,
            .src_linear = true,
        };

        if (params.format->ctype != RA_CTYPE_UNORM)
            return false;

        p_mapper->tex[n] = ra_create_wrapped_tex(mapper->ra, &params,
                                                 p->gl_textures[n]);
        if (!p_mapper->tex[n])
            return false;
    }

    return true;
}

static void gl_delete_textures(const struct ra_hwdec_mapper *mapper)
{
    struct dmabuf_interop_priv *p_mapper = mapper->priv;
    struct vaapi_gl_mapper_priv *p = p_mapper->interop_mapper_priv;

    GL *gl = ra_gl_get(mapper->ra);
    gl->DeleteTextures(AV_DRM_MAX_PLANES, p->gl_textures);
    for (int n = 0; n < AV_DRM_MAX_PLANES; n++) {
        p->gl_textures[n] = 0;
        ra_tex_free(mapper->ra, &p_mapper->tex[n]);
    }
}

static bool vaapi_gl_mapper_init(struct ra_hwdec_mapper *mapper,
                                 const struct ra_imgfmt_desc *desc)
{
    struct dmabuf_interop_priv *p_mapper = mapper->priv;
    struct vaapi_gl_mapper_priv *p = talloc_ptrtype(NULL, p);
    p_mapper->interop_mapper_priv = p;

    *p = (struct vaapi_gl_mapper_priv) {
        // EGL_KHR_image_base
        .CreateImageKHR = (void *)eglGetProcAddress("eglCreateImageKHR"),
        .DestroyImageKHR = (void *)eglGetProcAddress("eglDestroyImageKHR"),
    };
    if (ra_gl_get(mapper->ra)->es) {
        // GL_OES_EGL_image
        p->EGLImageTargetTexture2DOES =
            (void *)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    } else {
        // GL_EXT_EGL_image_storage
        p->EGLImageTargetTexStorageEXT =
            (void *)eglGetProcAddress("glEGLImageTargetTexStorageEXT");
    }

    if (!p->CreateImageKHR || !p->DestroyImageKHR ||
        (!p->EGLImageTargetTexture2DOES && !p->EGLImageTargetTexStorageEXT)) {
        return false;
    }

    static_assert(MP_ARRAY_SIZE(desc->planes) == AV_DRM_MAX_PLANES, "");
    static_assert(MP_ARRAY_SIZE(mapper->tex) == AV_DRM_MAX_PLANES, "");

    // remember format to allow texture recreation
    for (int n = 0; n < desc->num_planes; n++) {
        p->planes[n] = desc->planes[n];
    }
#ifdef DRM_FORMAT_NV15
    if (p_mapper->nv15)
        return nv15_init(mapper);
#endif

    if (p->EGLImageTargetTexture2DOES) {
        // created only once
        if (!gl_create_textures(mapper))
            return false;
    }

    return true;
}

static void vaapi_gl_mapper_uninit(const struct ra_hwdec_mapper *mapper)
{
    struct dmabuf_interop_priv *p_mapper = mapper->priv;
    struct vaapi_gl_mapper_priv *p = p_mapper->interop_mapper_priv;

    if (p) {
        if (p_mapper->nv15) {
#ifdef DRM_FORMAT_NV15
            nv15_uninit(mapper);
#endif
        } else {
            gl_delete_textures(mapper);
        }
        talloc_free(p);
        p_mapper->interop_mapper_priv = NULL;
    }
}

#define ADD_ATTRIB(name, value) \
    do { \
    mp_assert(num_attribs + 3 < MP_ARRAY_SIZE(attribs)); \
    attribs[num_attribs++] = (name); \
    attribs[num_attribs++] = (value); \
    attribs[num_attribs] = EGL_NONE; \
    } while(0)

#define ADD_PLANE_ATTRIBS(nplane) \
    do { \
    const AVDRMPlaneDescriptor *plane = &p_mapper->desc.layers[i].planes[j]; \
    const AVDRMObjectDescriptor *object = \
        &p_mapper->desc.objects[plane->object_index]; \
    ADD_ATTRIB(EGL_DMA_BUF_PLANE ## nplane ## _FD_EXT, object->fd); \
    ADD_ATTRIB(EGL_DMA_BUF_PLANE ## nplane ## _OFFSET_EXT, plane->offset); \
    ADD_ATTRIB(EGL_DMA_BUF_PLANE ## nplane ## _PITCH_EXT, plane->pitch); \
    uint64_t drm_format_modifier = object->format_modifier; \
    if (dmabuf_interop->use_modifiers && \
        drm_format_modifier != DRM_FORMAT_MOD_INVALID) { \
        ADD_ATTRIB(EGL_DMA_BUF_PLANE ## nplane ## _MODIFIER_LO_EXT, \
            drm_format_modifier & 0xfffffffful); \
        ADD_ATTRIB(EGL_DMA_BUF_PLANE ## nplane ## _MODIFIER_HI_EXT, \
            drm_format_modifier >> 32); \
    } \
    } while (0)

#ifdef DRM_FORMAT_NV15
static bool nv15_map(struct ra_hwdec_mapper *mapper,
                     struct dmabuf_interop *dmabuf_interop,
                     bool probing)
{
    struct dmabuf_interop_priv *p_mapper = mapper->priv;
    struct vaapi_gl_mapper_priv *p = p_mapper->interop_mapper_priv;
    GL *gl = ra_gl_get(mapper->ra);

    const AVDRMLayerDescriptor *layer = &p_mapper->desc.layers[0];
    if (p_mapper->desc.nb_layers != 1 || layer->format != DRM_FORMAT_NV15 ||
        layer->nb_planes != 2)
    {
        mp_msg(mapper->log, probing ? MSGL_DEBUG : MSGL_ERR,
               "Expected a single-layer NV15 frame, got format 0x%08X\n",
               layer->format);
        return false;
    }

    // Both planes hold w samples per row (Y, or Cb/Cr pairs) of 10 bits.
    int row_bytes = (p_mapper->layout.w * 10 + 7) / 8;
    gl->GenTextures(2, p->nv15_src);
    for (int j = 0; j < 2; j++) {
        int i = 0; // layer index, for ADD_PLANE_ATTRIBS
        int attribs[48] = {EGL_NONE};
        int num_attribs = 0;
        ADD_ATTRIB(EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_R8);
        ADD_ATTRIB(EGL_WIDTH, row_bytes);
        ADD_ATTRIB(EGL_HEIGHT, mp_image_plane_h(&p_mapper->layout, j));
        ADD_PLANE_ATTRIBS(0);

        p->images[j] = p->CreateImageKHR(eglGetCurrentDisplay(),
            EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attribs);
        if (!p->images[j]) {
            mp_msg(mapper->log, probing ? MSGL_DEBUG : MSGL_ERR,
                   "Failed to import NV15 plane in EGL: %u\n", eglGetError());
            gl->DeleteTextures(2, p->nv15_src);
            return false;
        }
        gl->BindTexture(GL_TEXTURE_2D, p->nv15_src[j]);
        if (p->EGLImageTargetTexStorageEXT) {
            p->EGLImageTargetTexStorageEXT(GL_TEXTURE_2D, p->images[j], NULL);
        } else {
            p->EGLImageTargetTexture2DOES(GL_TEXTURE_2D, p->images[j]);
        }
        gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }

    gl->BindFramebuffer(GL_FRAMEBUFFER, p->nv15_fbo);
    gl->UseProgram(p->nv15_prog);
    gl->BindVertexArray(p->nv15_vao);
    gl->Disable(GL_BLEND);
    gl->Disable(GL_SCISSOR_TEST);
    gl->ActiveTexture(GL_TEXTURE0);
    gl->Uniform1i(p->nv15_loc_src, 0);
    for (int n = 0; n < 2; n++) {
        gl->FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                 GL_TEXTURE_2D, p->nv15_dst[n], 0);
        gl->Viewport(0, 0, mp_image_plane_w(&p_mapper->layout, n),
                     mp_image_plane_h(&p_mapper->layout, n));
        gl->BindTexture(GL_TEXTURE_2D, p->nv15_src[n]);
        gl->Uniform1i(p->nv15_loc_chroma, n);
        gl->DrawArrays(GL_TRIANGLES, 0, 3);
        mapper->tex[n] = p_mapper->tex[n];
    }
    gl->BindTexture(GL_TEXTURE_2D, 0);
    gl->BindVertexArray(0);
    gl->UseProgram(0);
    gl->BindFramebuffer(GL_FRAMEBUFFER, 0);

    // The draws keep the sources alive; the EGL images go in unmap.
    gl->DeleteTextures(2, p->nv15_src);
    return true;
}
#endif

static bool vaapi_gl_map(struct ra_hwdec_mapper *mapper,
                         struct dmabuf_interop *dmabuf_interop,
                         bool probing)
{
    struct dmabuf_interop_priv *p_mapper = mapper->priv;
    struct vaapi_gl_mapper_priv *p = p_mapper->interop_mapper_priv;

#ifdef DRM_FORMAT_NV15
    if (p_mapper->nv15)
        return nv15_map(mapper, dmabuf_interop, probing);
#endif

    GL *gl = ra_gl_get(mapper->ra);

    if (p->EGLImageTargetTexStorageEXT) {
        if (!gl_create_textures(mapper))
            return false;
    }

    for (int i = 0, n = 0; i < p_mapper->desc.nb_layers; i++) {
        /*
         * As we must map surfaces as one texture per plane, we can only support
         * a subset of possible multi-plane layer formats. This is due to having
         * to manually establish what DRM format each synthetic layer should
         * have.
         */
        uint32_t format[AV_DRM_MAX_PLANES] = {
            p_mapper->desc.layers[i].format,
        };

        if (p_mapper->desc.layers[i].nb_planes > 1) {
            switch (p_mapper->desc.layers[i].format) {
            case DRM_FORMAT_NV12:
            case DRM_FORMAT_NV16:
                format[0] = DRM_FORMAT_R8;
                format[1] = DRM_FORMAT_GR88;
                break;
            case DRM_FORMAT_YUV420:
                format[0] = DRM_FORMAT_R8;
                format[1] = DRM_FORMAT_R8;
                format[2] = DRM_FORMAT_R8;
                break;
            case DRM_FORMAT_P010:
            case DRM_FORMAT_P210:
#ifdef DRM_FORMAT_P030 /* Format added in a newer libdrm version than minimum */
            case DRM_FORMAT_P030:
#endif
                format[0] = DRM_FORMAT_R16;
                format[1] = DRM_FORMAT_GR1616;
                break;
            default:
                mp_msg(mapper->log, probing ? MSGL_DEBUG : MSGL_ERR,
                       "Cannot map unknown multi-plane format: 0x%08X\n",
                       p_mapper->desc.layers[i].format);
                return false;
            }
        } else {
            /*
             * As OpenGL only has one guaranteed rgba format (rgba8), drivers
             * that support importing dmabuf formats with different channel
             * orders do implicit swizzling to get to rgba. However, we look at
             * the original imgfmt to decide channel order, and we then swizzle
             * based on that. So, we can get into a situation where we swizzle
             * twice and end up with a mess.
             *
             * The simplest way to avoid that is to lie to OpenGL and say that
             * the surface we are importing is in the natural channel order, so
             * that our swizzling does the right thing.
             *
             * DRM ABGR corresponds to OpenGL RGBA due to different naming
             * conventions.
             */
            switch (format[0]) {
            case DRM_FORMAT_ARGB8888:
            case DRM_FORMAT_RGBA8888:
            case DRM_FORMAT_BGRA8888:
                format[0] = DRM_FORMAT_ABGR8888;
                break;
            case DRM_FORMAT_XRGB8888:
                format[0] = DRM_FORMAT_XBGR8888;
                break;
            case DRM_FORMAT_RGBX8888:
            case DRM_FORMAT_BGRX8888:
                // Logically, these two formats should be handled as above,
                // but there appear to be additional problems that make the
                // format change here insufficient or incorrect, so we're
                // doing nothing for now.
                break;
            }
        }

        for (int j = 0; j < p_mapper->desc.layers[i].nb_planes; j++, n++) {
            int attribs[48] = {EGL_NONE};
            int num_attribs = 0;

            ADD_ATTRIB(EGL_LINUX_DRM_FOURCC_EXT, format[j]);
            ADD_ATTRIB(EGL_WIDTH,  p_mapper->tex[n]->params.w);
            ADD_ATTRIB(EGL_HEIGHT, p_mapper->tex[n]->params.h);
            ADD_PLANE_ATTRIBS(0);

            p->images[n] = p->CreateImageKHR(eglGetCurrentDisplay(),
                EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attribs);
            if (!p->images[n]) {
                mp_msg(mapper->log, probing ? MSGL_DEBUG : MSGL_ERR,
                    "Failed to import surface in EGL: %u\n", eglGetError());
                return false;
            }

            gl->BindTexture(GL_TEXTURE_2D, p->gl_textures[n]);
            if (p->EGLImageTargetTexStorageEXT) {
                p->EGLImageTargetTexStorageEXT(GL_TEXTURE_2D, p->images[n], NULL);
            } else {
                p->EGLImageTargetTexture2DOES(GL_TEXTURE_2D, p->images[n]);
            }

            mapper->tex[n] = p_mapper->tex[n];
        }
    }

    gl->BindTexture(GL_TEXTURE_2D, 0);
    return true;
}

static void vaapi_gl_unmap(struct ra_hwdec_mapper *mapper)
{
    struct dmabuf_interop_priv *p_mapper = mapper->priv;
    struct vaapi_gl_mapper_priv *p = p_mapper->interop_mapper_priv;

    if (!p)
        return;

    // NV15 keeps its P010 output textures across frames.
    if (p->EGLImageTargetTexStorageEXT && !p_mapper->nv15) {
        // textures are immutable, can't reuse
        gl_delete_textures(mapper);
    }

    for (int n = 0; n < AV_DRM_MAX_PLANES; n++) {
        if (p->images[n])
            p->DestroyImageKHR(eglGetCurrentDisplay(), p->images[n]);
        p->images[n] = 0;
    }
}

bool dmabuf_interop_gl_init(const struct ra_hwdec *hw,
                            struct dmabuf_interop *dmabuf_interop)
{
    if (!ra_is_gl(hw->ra_ctx->ra)) {
        // This is not an OpenGL RA.
        return false;
    }

    if (!eglGetCurrentContext())
        return false;

    const char *exts = eglQueryString(eglGetCurrentDisplay(), EGL_EXTENSIONS);
    if (!exts)
        return false;

    GL *gl = ra_gl_get(hw->ra_ctx->ra);
    const char *imageext = gl->es ? "GL_OES_EGL_image" : "GL_EXT_EGL_image_storage";
    if (!gl_check_extension(exts, "EGL_EXT_image_dma_buf_import") ||
        !gl_check_extension(exts, "EGL_KHR_image_base") ||
        !gl_check_extension(gl->extensions, imageext) ||
        !(gl->mpgl_caps & MPGL_CAP_TEX_RG)) {
        return false;
    }

    dmabuf_interop->use_modifiers =
        gl_check_extension(exts, "EGL_EXT_image_dma_buf_import_modifiers");

#ifdef DRM_FORMAT_NV15
    // texelFetch, integer ops and gl_VertexID need GLSL 1.30 / ES 3.00.
    dmabuf_interop->nv15_unpack = gl->es ? gl->es >= 300
                                         : gl->glsl_version >= 130;
#endif

    MP_VERBOSE(hw, "Using EGL dmabuf interop via %s\n", imageext);

    dmabuf_interop->interop_init = vaapi_gl_mapper_init;
    dmabuf_interop->interop_uninit = vaapi_gl_mapper_uninit;
    dmabuf_interop->interop_map = vaapi_gl_map;
    dmabuf_interop->interop_unmap = vaapi_gl_unmap;

    return true;
}
