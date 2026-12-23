/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <string.h>

#include <windows.h>

#include "common/common.h"
#include "filters/f_autoconvert.h"
#include "filters/filter.h"
#include "filters/filter_internal.h"
#include "filters/user_filters.h"
#include "options/m_option.h"
#include "options/path.h"
#include "osdep/io.h"
#include "video/fmt-conversion.h"
#include "video/img_format.h"
#include "video/mp_image.h"

#define K7SENGINE_ABI_VERSION 1

enum {
    K7SENGINE_OK = 0,
    K7SENGINE_BACKEND_DML = 1,
    K7SENGINE_BACKEND_CUDA = 2,
    K7SENGINE_BACKEND_TENSORRT = 3,
    K7SENGINE_PIXEL_FORMAT_RGB24 = 1,
    K7SENGINE_PIXEL_FORMAT_RGB48 = 2,
    K7SENGINE_PIXEL_FORMAT_RGBA32 = 3,
    K7SENGINE_PIXEL_FORMAT_RGBA64 = 4,
    K7SENGINE_PIXEL_FORMAT_YUVA32 = 5,
    K7SENGINE_PIXEL_FORMAT_YUV420P8 = 6,
    K7SENGINE_PIXEL_FORMAT_YUV420P10 = 7,
    K7SENGINE_PIXEL_FORMAT_YUV420P16 = 8,
    K7SENGINE_PIXEL_FORMAT_YUV422P8 = 9,
    K7SENGINE_PIXEL_FORMAT_YUV422P10 = 10,
    K7SENGINE_PIXEL_FORMAT_YUV422P16 = 11,
    K7SENGINE_PIXEL_FORMAT_YUV444P8 = 12,
    K7SENGINE_PIXEL_FORMAT_YUV444P10 = 13,
    K7SENGINE_PIXEL_FORMAT_YUV444P16 = 14,
    K7SENGINE_PIXEL_FORMAT_YUVA444P8 = 15,
    K7SENGINE_PIXEL_FORMAT_YUVA444P16 = 16,
    K7SENGINE_QUALITY_AUTO = 0,
    K7SENGINE_QUALITY_STANDARD = 1,
    K7SENGINE_QUALITY_HIGH = 2,
    K7SENGINE_COLOR_RANGE_UNKNOWN = 0,
    K7SENGINE_COLOR_RANGE_FULL = 1,
    K7SENGINE_COLOR_RANGE_LIMITED = 2,
};

typedef struct K7sEngine_Session K7sEngine_Session;

typedef struct K7sEngine_CreateOptions {
    uint32_t struct_size;
    const char *model_path;
    const char *runtime_path;
    int32_t backend;
    int32_t device_id;
    int32_t thread_count;
    uint32_t reserved[2];
} K7sEngine_CreateOptions;

typedef struct K7sEngine_ModelInfo {
    uint32_t struct_size;
    int32_t input_channels;
    int32_t output_channels;
    int32_t temporal_frames;
    int32_t input_tensor_type;
    int32_t output_tensor_type;
    int64_t static_input_width;
    int64_t static_input_height;
    int64_t static_output_width;
    int64_t static_output_height;
} K7sEngine_ModelInfo;

typedef struct K7sEngine_Frame {
    uint32_t struct_size;
    int32_t pixel_format;
    uint32_t width;
    uint32_t height;
    const uint8_t *planes[4];
    int32_t strides[4];
    int32_t color_range;
} K7sEngine_Frame;

typedef struct K7sEngine_OutputOptions {
    uint32_t struct_size;
    int32_t pixel_format;
    int32_t quality_mode;
    int32_t color_range;
} K7sEngine_OutputOptions;

typedef struct K7sEngine_ProcessedImage {
    uint32_t struct_size;
    int32_t pixel_format;
    uint32_t width;
    uint32_t height;
    uint8_t *allocation;
    uint8_t *planes[4];
    int32_t strides[4];
} K7sEngine_ProcessedImage;

struct k7s_api {
    uint32_t (*get_abi_version)(void);
    const char *(*get_last_error)(void);
    int (*create)(const K7sEngine_CreateOptions *, K7sEngine_Session **);
    void (*destroy)(K7sEngine_Session *);
    int (*get_model_info)(const K7sEngine_Session *, K7sEngine_ModelInfo *);
    int (*process)(K7sEngine_Session *, const K7sEngine_Frame *,
                   uint32_t, const K7sEngine_OutputOptions *,
                   K7sEngine_ProcessedImage *);
    void (*free_image)(K7sEngine_ProcessedImage *);
};

struct vf_k7e_opts {
    char *model;
    char *library;
    char *runtime;
    int backend;
    int device;
    int threads;
    int output_format;
    int quality;
};

struct priv {
    struct vf_k7e_opts *opts;
    struct mp_autoconvert *convert;
    struct mp_autoconvert *convert_alpha;
    struct mp_autoconvert *convert_opaque;
    void *library_handle;
    struct k7s_api api;
    K7sEngine_Session *session;
    K7sEngine_ModelInfo model;
    int radius;
    int input_imgfmt;
    int engine_input_format;
    int output_engine_format;
    int quality;

    struct mp_image **frames;
    int num_frames;
    int64_t base_index;
    int64_t next_output;
    bool eof;
};

static void close_library(void *handle)
{
    if (handle)
        FreeLibrary((HMODULE)handle);
}

static const char *engine_error(struct priv *p)
{
    const char *error = p->api.get_last_error ? p->api.get_last_error() : NULL;
    return error && error[0] ? error : "unknown K7sEngine error";
}

static bool load_api_symbol(void *library, const char *name, void **symbol)
{
    *symbol = dlsym(library, name);
    return *symbol != NULL;
}

static bool load_engine(struct mp_filter *f)
{
    struct priv *p = f->priv;
    const char *library =
        p->opts->library && p->opts->library[0]
            ? p->opts->library
            : "K7sEngine.dll";
    char *resolved_library = NULL;
    if (strchr(library, '/') || strchr(library, '\\') ||
        (library[0] == '~'))
    {
        resolved_library =
            mp_get_user_path(f, f->global, library);
        library = resolved_library;
    }

    p->library_handle = dlopen(library, RTLD_NOW | RTLD_LOCAL);
    if (!p->library_handle) {
        MP_FATAL(f, "Could not load K7sEngine library '%s': %s\n",
                 library, dlerror());
        return false;
    }

#define LOAD_SYMBOL(field, name) \
    if (!load_api_symbol(p->library_handle, (name), \
                         (void **)&p->api.field)) \
    { \
        MP_FATAL(f, "K7sEngine is missing symbol '%s'.\n", (name)); \
        return false; \
    }

    LOAD_SYMBOL(get_abi_version, "K7sEngine_GetAbiVersion");
    LOAD_SYMBOL(get_last_error, "K7sEngine_GetLastError");
    LOAD_SYMBOL(create, "K7sEngine_Create");
    LOAD_SYMBOL(destroy, "K7sEngine_Destroy");
    LOAD_SYMBOL(get_model_info, "K7sEngine_GetModelInfo");
    LOAD_SYMBOL(process, "K7sEngine_Process");
    LOAD_SYMBOL(free_image, "K7sEngine_FreeProcessedImage");

#undef LOAD_SYMBOL

    if (p->api.get_abi_version() != K7SENGINE_ABI_VERSION) {
        MP_FATAL(f, "K7sEngine ABI mismatch; expected version %d.\n",
                 K7SENGINE_ABI_VERSION);
        return false;
    }
    return true;
}

static bool create_session(struct mp_filter *f)
{
    struct priv *p = f->priv;
    char *model_path = mp_get_user_path(f, f->global, p->opts->model);
    char *runtime_path = NULL;
    if (p->opts->runtime && p->opts->runtime[0])
        runtime_path = mp_get_user_path(f, f->global, p->opts->runtime);

    K7sEngine_CreateOptions options = {
        .struct_size = sizeof(K7sEngine_CreateOptions),
        .model_path = model_path,
        .runtime_path = runtime_path,
        .backend = p->opts->backend,
        .device_id = p->opts->device,
        .thread_count = p->opts->threads,
    };
    if (p->api.create(&options, &p->session) != K7SENGINE_OK) {
        MP_FATAL(f, "Could not create K7sEngine session: %s\n",
                 engine_error(p));
        return false;
    }

    p->model.struct_size = sizeof(p->model);
    if (p->api.get_model_info(p->session, &p->model) != K7SENGINE_OK) {
        MP_FATAL(f, "Could not read K7sEngine model metadata: %s\n",
                 engine_error(p));
        return false;
    }
    if (p->model.temporal_frames < 1 || p->model.temporal_frames > 1024 ||
        (p->model.temporal_frames & 1) == 0)
    {
        MP_FATAL(f, "K7sEngine model has an invalid temporal window: %d.\n",
                 p->model.temporal_frames);
        return false;
    }
    p->radius = (p->model.temporal_frames - 1) / 2;
    MP_INFO(f, "K7sEngine model: %d -> %d channels, %d-frame window.\n",
            p->model.input_channels, p->model.output_channels,
            p->model.temporal_frames);
    return true;
}

static void clear_frames(struct priv *p)
{
    for (int n = 0; n < p->num_frames; n++)
        mp_image_unrefp(&p->frames[n]);
    p->num_frames = 0;
    p->base_index = 0;
    p->next_output = 0;
}

static bool can_output(struct priv *p)
{
    if (!p->num_frames)
        return false;
    const int64_t last_index =
        p->base_index + p->num_frames - 1;
    return p->next_output <= last_index &&
           (p->eof || last_index >= p->next_output + p->radius);
}

static int64_t clamp_index(struct priv *p, int64_t index)
{
    const int64_t last_index =
        p->base_index + p->num_frames - 1;
    return MPMAX(p->base_index, MPMIN(last_index, index));
}

static bool configure_input_format(struct mp_filter *f,
                                   struct mp_image *source)
{
    struct priv *p = f->priv;
    const bool has_alpha =
        source->params.repr.alpha != PL_ALPHA_NONE ||
        (source->fmt.flags & MP_IMGFLAG_ALPHA);
    const bool high = p->quality == K7SENGINE_QUALITY_HIGH;
    int input_imgfmt = 0;
    int engine_input_format = 0;

    if (p->model.output_channels == 1) {
        if (high) {
            input_imgfmt = pixfmt2imgfmt(
                has_alpha ? AV_PIX_FMT_YUVA444P16LE
                          : AV_PIX_FMT_YUV444P16LE);
            engine_input_format =
                has_alpha
                    ? K7SENGINE_PIXEL_FORMAT_YUVA444P16
                    : K7SENGINE_PIXEL_FORMAT_YUV444P16;
        } else {
            input_imgfmt = pixfmt2imgfmt(
                has_alpha ? AV_PIX_FMT_YUVA444P
                          : AV_PIX_FMT_YUV444P);
            engine_input_format =
                has_alpha
                    ? K7SENGINE_PIXEL_FORMAT_YUVA444P8
                    : K7SENGINE_PIXEL_FORMAT_YUV444P8;
        }
    } else if (high) {
        input_imgfmt = pixfmt2imgfmt(
            has_alpha ? AV_PIX_FMT_RGBA64LE : AV_PIX_FMT_RGB48LE);
        engine_input_format =
            has_alpha
                ? K7SENGINE_PIXEL_FORMAT_RGBA64
                : K7SENGINE_PIXEL_FORMAT_RGB48;
    } else {
        input_imgfmt =
            has_alpha ? IMGFMT_RGBA : IMGFMT_RGB24;
        engine_input_format =
            has_alpha
                ? K7SENGINE_PIXEL_FORMAT_RGBA32
                : K7SENGINE_PIXEL_FORMAT_RGB24;
    }
    if (!input_imgfmt) {
        MP_ERR(f, "Could not select a K7sEngine input format.\n");
        return false;
    }
    struct mp_autoconvert *selected =
        has_alpha ? p->convert_alpha : p->convert_opaque;
    if (!selected) {
        MP_ERR(f, "K7sEngine converter is not initialized.\n");
        return false;
    }
    if (p->convert &&
        (p->input_imgfmt != input_imgfmt ||
         p->engine_input_format != engine_input_format)) {
        MP_ERR(f, "Source pixel format or alpha changed in the K7sEngine chain.\n");
        return false;
    }
    p->convert = selected;
    p->input_imgfmt = input_imgfmt;
    p->engine_input_format = engine_input_format;
    return true;
}

static struct mp_image *convert_output(struct mp_filter *f,
                                       const K7sEngine_ProcessedImage *source,
                                       struct mp_image *reference)
{
    int imgfmt = 0;
    int plane_count = 1;
    uint32_t bytes_per_pixel = 0;
    switch (source->pixel_format) {
    case K7SENGINE_PIXEL_FORMAT_RGB24:
        imgfmt = IMGFMT_RGB24;
        bytes_per_pixel = 3;
        break;
    case K7SENGINE_PIXEL_FORMAT_RGBA32:
        imgfmt = IMGFMT_RGBA;
        bytes_per_pixel = 4;
        break;
    case K7SENGINE_PIXEL_FORMAT_YUVA444P8:
        imgfmt = pixfmt2imgfmt(AV_PIX_FMT_YUVA444P);
        plane_count = 4;
        bytes_per_pixel = 1;
        break;
    case K7SENGINE_PIXEL_FORMAT_RGBA64:
        imgfmt = IMGFMT_RGBA64;
        bytes_per_pixel = 8;
        break;
    case K7SENGINE_PIXEL_FORMAT_RGB48:
        imgfmt = pixfmt2imgfmt(AV_PIX_FMT_RGB48LE);
        bytes_per_pixel = 6;
        break;
    case K7SENGINE_PIXEL_FORMAT_YUV444P8:
        imgfmt = pixfmt2imgfmt(AV_PIX_FMT_YUV444P);
        plane_count = 3;
        bytes_per_pixel = 1;
        break;
    case K7SENGINE_PIXEL_FORMAT_YUV444P16:
        imgfmt = pixfmt2imgfmt(AV_PIX_FMT_YUV444P16LE);
        plane_count = 3;
        bytes_per_pixel = 2;
        break;
    case K7SENGINE_PIXEL_FORMAT_YUVA444P16:
        imgfmt = pixfmt2imgfmt(AV_PIX_FMT_YUVA444P16LE);
        plane_count = 4;
        bytes_per_pixel = 2;
        break;
    default:
        MP_ERR(f, "K7sEngine returned an unsupported output format.\n");
        return NULL;
    }

    const size_t row_size = (size_t)source->width * bytes_per_pixel;
    if (!source->width || !source->height ||
        source->width > INT_MAX || source->height > INT_MAX ||
        !source->allocation || !imgfmt || row_size > INT32_MAX)
    {
        MP_ERR(f, "K7sEngine returned an invalid image.\n");
        return NULL;
    }

    struct mp_image *output = mp_image_alloc(
        imgfmt, source->width, source->height);
    if (!output) {
        MP_ERR(f, "Could not allocate K7sEngine output image.\n");
        return NULL;
    }
    mp_image_copy_attributes(output, reference);

    const double scale_x =
        (double)output->w / reference->w;
    const double scale_y =
        (double)output->h / reference->h;
    output->params.crop.x0 = lrint(scale_x * reference->params.crop.x0);
    output->params.crop.x1 = lrint(scale_x * reference->params.crop.x1);
    output->params.crop.y0 = lrint(scale_y * reference->params.crop.y0);
    output->params.crop.y1 = lrint(scale_y * reference->params.crop.y1);

    for (int plane = 0; plane < plane_count; plane++) {
        if (!source->planes[plane] || !output->planes[plane] ||
            source->strides[plane] < (int32_t)row_size)
        {
            talloc_free(output);
            MP_ERR(f, "K7sEngine returned invalid output plane %d.\n",
                   plane);
            return NULL;
        }
        for (uint32_t y = 0; y < source->height; y++) {
            memcpy(output->planes[plane] +
                       (size_t)y * output->stride[plane],
                   source->planes[plane] +
                       (size_t)y * source->strides[plane],
                   row_size);
        }
    }
    return output;
}

static struct mp_frame process_output(struct mp_filter *f)
{
    struct priv *p = f->priv;
    K7sEngine_Frame *inputs = talloc_array(
        NULL, K7sEngine_Frame, p->model.temporal_frames);
    if (!inputs)
        return MAKE_FRAME(MP_FRAME_NONE, NULL);

    for (int n = 0; n < p->model.temporal_frames; n++) {
        const int64_t absolute_index =
            clamp_index(p, p->next_output + n - p->radius);
        struct mp_image *image =
            p->frames[absolute_index - p->base_index];
        const int plane_count =
            p->engine_input_format ==
                        K7SENGINE_PIXEL_FORMAT_YUVA444P8 ||
                    p->engine_input_format ==
                        K7SENGINE_PIXEL_FORMAT_YUVA444P16
                ? 4
                : (p->engine_input_format ==
                               K7SENGINE_PIXEL_FORMAT_YUV444P16 ||
                           p->engine_input_format ==
                               K7SENGINE_PIXEL_FORMAT_YUV444P8
                       ? 3
                       : 1);
        const uint32_t bytes_per_pixel =
            p->engine_input_format ==
                        K7SENGINE_PIXEL_FORMAT_YUVA444P8 ||
                    p->engine_input_format ==
                        K7SENGINE_PIXEL_FORMAT_YUV444P8
                ? 1
                : (p->engine_input_format ==
                           K7SENGINE_PIXEL_FORMAT_YUVA444P16
                       ? 2
                       : (p->engine_input_format ==
                                  K7SENGINE_PIXEL_FORMAT_YUV444P16
                              ? 2
                              : (p->engine_input_format ==
                                         K7SENGINE_PIXEL_FORMAT_RGBA64
                                     ? 8
                                     : (p->engine_input_format ==
                                                K7SENGINE_PIXEL_FORMAT_RGB48
                                            ? 6
                                            : (p->engine_input_format ==
                                                       K7SENGINE_PIXEL_FORMAT_RGB24
                                                   ? 3
                                                   : 4)))));
        const size_t row_size = (size_t)image->w * bytes_per_pixel;
        if (image->imgfmt != p->input_imgfmt ||
            image->num_planes < plane_count ||
            row_size > INT32_MAX)
        {
            MP_ERR(f, "K7sEngine received an unsupported input frame.\n");
            talloc_free(inputs);
            return MAKE_FRAME(MP_FRAME_NONE, NULL);
        }
        inputs[n] = (K7sEngine_Frame){
            .struct_size = sizeof(K7sEngine_Frame),
            .pixel_format = p->engine_input_format,
            .width = image->w,
            .height = image->h,
        };
        for (int plane = 0; plane < plane_count; plane++) {
            if (!image->planes[plane] || image->stride[plane] < 0 ||
                (size_t)image->stride[plane] < row_size)
            {
                MP_ERR(f,
                       "K7sEngine received invalid input plane %d "
                       "(format=%s w=%d stride=%d required=%zu).\n",
                       plane, mp_imgfmt_to_name(image->imgfmt),
                       image->w, image->stride[plane], row_size);
                talloc_free(inputs);
                return MAKE_FRAME(MP_FRAME_NONE, NULL);
            }
            inputs[n].planes[plane] = image->planes[plane];
            inputs[n].strides[plane] = image->stride[plane];
        }
        inputs[n].color_range =
            image->params.repr.levels == PL_COLOR_LEVELS_LIMITED
                ? K7SENGINE_COLOR_RANGE_LIMITED
                : K7SENGINE_COLOR_RANGE_FULL;
    }

    const bool input_has_alpha =
        p->engine_input_format == K7SENGINE_PIXEL_FORMAT_RGBA32 ||
        p->engine_input_format == K7SENGINE_PIXEL_FORMAT_RGBA64 ||
        p->engine_input_format == K7SENGINE_PIXEL_FORMAT_YUVA444P8 ||
        p->engine_input_format == K7SENGINE_PIXEL_FORMAT_YUVA444P16 ||
        p->engine_input_format == K7SENGINE_PIXEL_FORMAT_YUVA32;
    if (p->opts->output_format) {
        p->output_engine_format = p->opts->output_format;
    } else if (p->quality == K7SENGINE_QUALITY_HIGH) {
        if (p->model.output_channels == 1) {
            p->output_engine_format =
                input_has_alpha
                    ? K7SENGINE_PIXEL_FORMAT_YUVA444P16
                    : K7SENGINE_PIXEL_FORMAT_YUV444P16;
        } else {
            p->output_engine_format =
                input_has_alpha
                    ? K7SENGINE_PIXEL_FORMAT_RGBA64
                    : K7SENGINE_PIXEL_FORMAT_RGB48;
        }
    } else if (p->model.output_channels == 1) {
        p->output_engine_format =
            input_has_alpha
                ? K7SENGINE_PIXEL_FORMAT_YUVA444P8
                : K7SENGINE_PIXEL_FORMAT_YUV444P8;
    } else {
        p->output_engine_format =
            input_has_alpha
                ? K7SENGINE_PIXEL_FORMAT_RGBA32
                : K7SENGINE_PIXEL_FORMAT_RGB24;
    }

    const K7sEngine_OutputOptions output_options = {
        .struct_size = sizeof(K7sEngine_OutputOptions),
        .pixel_format = p->output_engine_format,
        .quality_mode = p->quality,
        .color_range =
            p->frames[clamp_index(
                p, p->next_output) - p->base_index]
                    ->params.repr.levels == PL_COLOR_LEVELS_LIMITED
                ? K7SENGINE_COLOR_RANGE_LIMITED
                : K7SENGINE_COLOR_RANGE_FULL,
    };
    K7sEngine_ProcessedImage image = {
        .struct_size = sizeof(K7sEngine_ProcessedImage),
    };
    const int result = p->api.process(
        p->session, inputs, p->model.temporal_frames,
        &output_options, &image);
    talloc_free(inputs);
    if (result != K7SENGINE_OK) {
        MP_ERR(f, "K7sEngine inference failed: %s\n", engine_error(p));
        return MAKE_FRAME(MP_FRAME_NONE, NULL);
    }

    const int64_t center = clamp_index(p, p->next_output);
    struct mp_image *output =
        convert_output(f, &image, p->frames[center - p->base_index]);
    p->api.free_image(&image);
    if (!output)
        return MAKE_FRAME(MP_FRAME_NONE, NULL);

    p->next_output += 1;
    const int64_t keep_from = MPMAX(
        p->base_index, p->next_output - p->radius);
    while (p->num_frames && p->base_index < keep_from) {
        mp_image_unrefp(&p->frames[0]);
        MP_TARRAY_REMOVE_AT(p->frames, p->num_frames, 0);
        p->base_index += 1;
    }
    return MAKE_FRAME(MP_FRAME_VIDEO, output);
}

static void k7e_process(struct mp_filter *f)
{
    struct priv *p = f->priv;
    if (!mp_pin_in_needs_data(f->ppins[1]))
        return;

    if (can_output(p)) {
        struct mp_frame output = process_output(f);
        if (output.type == MP_FRAME_NONE) {
            mp_filter_internal_mark_failed(f);
            return;
        }
        mp_pin_in_write(f->ppins[1], output);
        return;
    }

    if (p->eof) {
        clear_frames(p);
        mp_pin_in_write(f->ppins[1], MAKE_FRAME(MP_FRAME_EOF, NULL));
        return;
    }

    if (!p->convert) {
        if (!mp_pin_out_request_data(f->ppins[0]))
            return;
        struct mp_frame frame = mp_pin_out_read(f->ppins[0]);
        if (frame.type == MP_FRAME_VIDEO) {
            if (!configure_input_format(f, frame.data)) {
                mp_frame_unref(&frame);
                mp_filter_internal_mark_failed(f);
                return;
            }
        } else if (frame.type == MP_FRAME_EOF) {
            mp_pin_in_write(
                f->ppins[1], MAKE_FRAME(MP_FRAME_EOF, NULL));
            return;
        } else {
            MP_ERR(f, "K7sEngine received frame type %d.\n", frame.type);
            mp_frame_unref(&frame);
            mp_filter_internal_mark_failed(f);
            return;
        }
        mp_pin_out_unread(f->ppins[0], frame);
    }
    if (mp_pin_can_transfer_data(
            p->convert->f->pins[0], f->ppins[0])) {
        struct mp_frame frame = mp_pin_out_read(f->ppins[0]);
        mp_pin_in_write(p->convert->f->pins[0], frame);
    }

    if (!mp_pin_out_request_data(p->convert->f->pins[1]))
        return;

    struct mp_frame frame = mp_pin_out_read(p->convert->f->pins[1]);
    if (frame.type == MP_FRAME_EOF) {
        p->eof = true;
        if (can_output(p)) {
            struct mp_frame output = process_output(f);
            if (output.type == MP_FRAME_NONE) {
                mp_filter_internal_mark_failed(f);
                return;
            }
            mp_pin_in_write(f->ppins[1], output);
        } else {
            clear_frames(p);
            mp_pin_in_write(f->ppins[1], MAKE_FRAME(MP_FRAME_EOF, NULL));
        }
        return;
    }
    if (frame.type != MP_FRAME_VIDEO) {
        MP_ERR(f, "K7sEngine received frame type %d.\n", frame.type);
        mp_frame_unref(&frame);
        mp_filter_internal_mark_failed(f);
        return;
    }

    struct mp_image *image = frame.data;
    if (p->num_frames &&
        (image->w != p->frames[0]->w || image->h != p->frames[0]->h))
    {
        MP_ERR(f, "Input dimensions changed inside the K7sEngine temporal window.\n");
        mp_frame_unref(&frame);
        mp_filter_internal_mark_failed(f);
        return;
    }
    MP_TARRAY_APPEND(p, p->frames, p->num_frames, image);
    if (can_output(p)) {
        struct mp_frame output = process_output(f);
        if (output.type == MP_FRAME_NONE) {
            mp_filter_internal_mark_failed(f);
            return;
        }
        mp_pin_in_write(f->ppins[1], output);
    } else {
        mp_pin_out_request_data(p->convert->f->pins[1]);
    }
}

static void k7e_reset(struct mp_filter *f)
{
    struct priv *p = f->priv;
    clear_frames(p);
    p->eof = false;
}

static void k7e_destroy(struct mp_filter *f)
{
    struct priv *p = f->priv;
    clear_frames(p);
    if (p->session && p->api.destroy)
        p->api.destroy(p->session);
    close_library(p->library_handle);
    mp_filter_free_children(f);
}

static const struct mp_filter_info k7e_filter = {
    .name = "k7e",
    .process = k7e_process,
    .reset = k7e_reset,
    .destroy = k7e_destroy,
    .priv_size = sizeof(struct priv),
};

static struct mp_filter *k7e_create(struct mp_filter *parent, void *options)
{
    struct mp_filter *f = mp_filter_create(parent, &k7e_filter);
    if (!f) {
        talloc_free(options);
        return NULL;
    }

    struct priv *p = f->priv;
    p->opts = talloc_steal(p, options);
    if (!p->opts->model || !p->opts->model[0]) {
        MP_FATAL(f, "The 'model' parameter is required.\n");
        goto error;
    }

    mp_filter_add_pin(f, MP_PIN_IN, "in");
    mp_filter_add_pin(f, MP_PIN_OUT, "out");
    if (!load_engine(f) || !create_session(f))
        goto error;
    const bool high_quality =
        p->opts->quality == K7SENGINE_QUALITY_HIGH ||
        p->opts->output_format == K7SENGINE_PIXEL_FORMAT_RGBA64 ||
        p->opts->output_format == K7SENGINE_PIXEL_FORMAT_RGB48 ||
        p->opts->output_format == K7SENGINE_PIXEL_FORMAT_YUV444P16 ||
        p->opts->output_format == K7SENGINE_PIXEL_FORMAT_YUVA444P16;
    p->quality =
        high_quality ? K7SENGINE_QUALITY_HIGH : K7SENGINE_QUALITY_STANDARD;
    p->convert_opaque = mp_autoconvert_create(f);
    p->convert_alpha = mp_autoconvert_create(f);
    if (!p->convert_opaque || !p->convert_alpha)
        goto error;
    if (p->model.output_channels == 1) {
        mp_autoconvert_add_imgfmt(
            p->convert_opaque,
            pixfmt2imgfmt(
                high_quality
                    ? AV_PIX_FMT_YUV444P16LE
                    : AV_PIX_FMT_YUV444P),
            0);
        mp_autoconvert_add_imgfmt(
            p->convert_alpha,
            pixfmt2imgfmt(
                high_quality
                    ? AV_PIX_FMT_YUVA444P16LE
                    : AV_PIX_FMT_YUVA444P),
            0);
    } else {
        mp_autoconvert_add_imgfmt(
            p->convert_opaque,
            high_quality
                ? pixfmt2imgfmt(AV_PIX_FMT_RGB48LE)
                : IMGFMT_RGB24,
            0);
        mp_autoconvert_add_imgfmt(
            p->convert_alpha,
            high_quality ? IMGFMT_RGBA64 : IMGFMT_RGBA,
            0);
    }
    return f;

error:
    talloc_free(f);
    return NULL;
}

#define OPT_BASE_STRUCT struct vf_k7e_opts
static const struct m_opt_choice_alternatives backend_names[] = {
    {"dml", K7SENGINE_BACKEND_DML},
    {"cuda", K7SENGINE_BACKEND_CUDA},
    {"trt", K7SENGINE_BACKEND_TENSORRT},
    {0}
};

static const struct m_opt_choice_alternatives output_format_names[] = {
    {"auto", 0},
    {"rgb24", K7SENGINE_PIXEL_FORMAT_RGB24},
    {"rgb48", K7SENGINE_PIXEL_FORMAT_RGB48},
    {"rgba", K7SENGINE_PIXEL_FORMAT_RGBA32},
    {"rgba32", K7SENGINE_PIXEL_FORMAT_RGBA32},
    {"yuva", K7SENGINE_PIXEL_FORMAT_YUVA444P8},
    {"yuva444p", K7SENGINE_PIXEL_FORMAT_YUVA444P8},
    {"yuv444p", K7SENGINE_PIXEL_FORMAT_YUV444P8},
    {"rgba64", K7SENGINE_PIXEL_FORMAT_RGBA64},
    {"yuv444p16", K7SENGINE_PIXEL_FORMAT_YUV444P16},
    {"yuva444p16", K7SENGINE_PIXEL_FORMAT_YUVA444P16},
    {0}
};

static const struct m_opt_choice_alternatives quality_names[] = {
    {"standard", K7SENGINE_QUALITY_STANDARD},
    {"high", K7SENGINE_QUALITY_HIGH},
    {0}
};

static const m_option_t k7e_opts_fields[] = {
    {"model", OPT_STRING(model), .flags = M_OPT_FILE},
    {"library", OPT_STRING(library), .flags = M_OPT_FILE},
    {"runtime", OPT_STRING(runtime), .flags = M_OPT_FILE},
    {"backend", OPT_CHOICE_C(backend, backend_names)},
    {"device", OPT_INT(device), M_RANGE(0, 31)},
    {"threads", OPT_INT(threads), M_RANGE(1, 64)},
    {"output-format", OPT_CHOICE_C(output_format, output_format_names)},
    {"quality", OPT_CHOICE_C(quality, quality_names)},
    {0}
};

const struct mp_user_filter_entry vf_k7e = {
    .desc = {
        .description = "K7sEngine ONNX super-resolution",
        .name = "k7e",
        .priv_size = sizeof(OPT_BASE_STRUCT),
        .priv_defaults = &(const OPT_BASE_STRUCT){
            .backend = K7SENGINE_BACKEND_DML,
            .device = 0,
            .threads = 1,
            .output_format = 0,
            .quality = K7SENGINE_QUALITY_STANDARD,
        },
        .options = k7e_opts_fields,
    },
    .create = k7e_create,
};

