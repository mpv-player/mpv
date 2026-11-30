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

#include <stdio.h>
#include <stdlib.h>
#include <assert.h>

#include <libavutil/common.h>

#include "common/common.h"

#include "stream/stream.h"

#include "osdep/timer.h"

#include "mpv_talloc.h"
#include "misc/thread_pool.h"
#include "options/m_config.h"
#include "options/options.h"
#include "common/global.h"
#include "common/msg.h"
#include "common/stats.h"
#include "player/client.h"
#include "player/command.h"
#include "osd.h"
#include "osd_state.h"
#include "dec_sub.h"
#include "img_convert.h"
#include "draw_bmp.h"
#include "video/mp_image.h"
#include "video/mp_image_pool.h"

#define OPT_BASE_STRUCT struct osd_style_opts
static const m_option_t style_opts[] = {
    {"font", OPT_STRING(font)},
    {"font-size", OPT_FLOAT(font_size), M_RANGE(1, 9000)},
    {"color", OPT_COLOR(color)},
    {"outline-color", OPT_COLOR(outline_color)},
    {"back-color", OPT_COLOR(back_color)},
    {"outline-size", OPT_FLOAT(outline_size)},
    {"border-color", OPT_ALIAS("outline-color"), .alias_use_prefix = true},
    {"shadow-color", OPT_ALIAS("back-color"), .alias_use_prefix = true},
    {"border-style", OPT_CHOICE(border_style,
        {"outline-and-shadow", 1}, {"opaque-box", 3}, {"background-box", 4})},
    {"border-size", OPT_ALIAS("outline-size"), .alias_use_prefix = true},
    {"shadow-offset", OPT_FLOAT(shadow_offset)},
    {"spacing", OPT_FLOAT(spacing), M_RANGE(-10, 10)},
    {"margin-x", OPT_INT(margin_x), M_RANGE(0, INT_MAX)},
    {"margin-y", OPT_INT(margin_y), M_RANGE(0, INT_MAX)},
    {"margin-y-offset", OPT_INT(margin_y_offset)},
    {"align-x", OPT_CHOICE(align_x,
        {"left", -1}, {"center", 0}, {"right", +1})},
    {"align-y", OPT_CHOICE(align_y,
        {"top", -1}, {"center", 0}, {"bottom", +1})},
    {"blur", OPT_FLOAT(blur), M_RANGE(0, 20)},
    {"bold", OPT_BOOL(bold)},
    {"italic", OPT_BOOL(italic)},
    {"justify", OPT_CHOICE(justify,
        {"auto", 0}, {"left", 1}, {"center", 2}, {"right", 3})},
    {"font-provider", OPT_CHOICE(font_provider,
        {"auto", 0}, {"none", 1}, {"fontconfig", 2}), .flags = UPDATE_SUB_HARD},
    {"fonts-dir", OPT_STRING(fonts_dir),
        .flags = M_OPT_FILE | UPDATE_SUB_HARD},
    {0}
};

const struct m_sub_options osd_style_conf = {
    .opts = style_opts,
    .size = sizeof(struct osd_style_opts),
    .defaults = &(const struct osd_style_opts){
        .font = "sans-serif",
        .font_size = 30,
        .color = {255, 255, 255, 255},
        .outline_color = {0, 0, 0, 255},
        .back_color = {0, 0, 0, 175},
        .border_style = 1,
        .outline_size = 1.65,
        .shadow_offset = 0,
        .margin_x = 16,
        .margin_y = 16,
        .align_x = -1,
        .align_y = -1,
    },
    .change_flags = UPDATE_OSD,
};

const struct m_sub_options sub_style_conf = {
    .opts = style_opts,
    .size = sizeof(struct osd_style_opts),
    .defaults = &(const struct osd_style_opts){
        .font = "sans-serif",
        .font_size = 38,
        .color = {255, 255, 255, 255},
        .outline_color = {0, 0, 0, 255},
        .back_color = {0, 0, 0, 175},
        .border_style = 1,
        .outline_size = 1.65,
        .shadow_offset = 0,
        .margin_x = 19,
        .margin_y = 34,
        .align_x = 0,
        .align_y = 1,
    },
    .change_flags = UPDATE_OSD,
};

#undef OPT_BASE_STRUCT
#define OPT_BASE_STRUCT struct osd_bar_style_opts
static const m_option_t bar_style_opts[] = {
    {"align-x", OPT_FLOAT(align_x), M_RANGE(-1.0, +1.0)},
    {"align-y", OPT_FLOAT(align_y), M_RANGE(-1.0, +1.0)},
    {"w", OPT_FLOAT(w), M_RANGE(1, 100)},
    {"h", OPT_FLOAT(h), M_RANGE(0.1, 50)},
    {"outline-size", OPT_FLOAT(outline_size), M_RANGE(0, 1000.0)},
    {"border-size", OPT_ALIAS("osd-bar-outline-size")},
    {"marker-scale", OPT_FLOAT(marker_scale), M_RANGE(0, 100.0)},
    {"marker-min-size", OPT_FLOAT(marker_min_size), M_RANGE(0, 1000.0)},
    {"marker-style", OPT_CHOICE(marker_style,
        {"none", 0}, {"triangle", 1}, {"line", 2})},
    {0}
};

const struct m_sub_options osd_bar_style_conf = {
    .opts = bar_style_opts,
    .size = sizeof(struct osd_bar_style_opts),
    .defaults = &(const struct osd_bar_style_opts){
        .align_y = 0.5,
        .w = 75.0,
        .h = 3.125,
        .outline_size = 0.5,
        .marker_scale = 1.3,
        .marker_min_size = 1.6,
        .marker_style = 1,
    },
    .change_flags = UPDATE_OSD,
};

bool osd_res_equals(struct mp_osd_res a, struct mp_osd_res b)
{
    return a.w == b.w && a.h == b.h && a.ml == b.ml && a.mt == b.mt
        && a.mr == b.mr && a.mb == b.mb
        && a.display_par == b.display_par;
}

struct osd_state *osd_create(struct mpv_global *global)
{
    static_assert(MAX_OSD_PARTS >= OSDTYPE_COUNT, "");

    struct osd_state *osd = talloc_zero(NULL, struct osd_state);
    *osd = (struct osd_state) {
        .opts_cache = m_config_cache_alloc(osd, global, &mp_osd_render_sub_opts),
        .global = global,
        .log = mp_log_new(osd, global->log, "osd"),
        .force_video_pts = MP_NOPTS_VALUE,
        .stats = stats_ctx_create(osd, global, "osd"),
    };
    mp_mutex_init(&osd->lock);
    mp_cond_init(&osd->wakeup);
    osd->opts = osd->opts_cache->opts;
    // The two subtitle tracks, the OSD and the script overlays have one job
    // each at most.
    osd->pool = mp_thread_pool_create(osd, 0, 0, 4);

    for (int n = 0; n < MAX_OSD_PARTS; n++) {
        struct osd_object *obj = talloc(osd, struct osd_object);
        *obj = (struct osd_object) {
            .osd = osd,
            .type = n,
            .text = talloc_strdup(obj, ""),
            .progbar_state = {.type = -1},
            .state_id = 1,
            .vo_change_id = 1,
        };
        osd->objs[n] = obj;
    }

    osd->objs[OSDTYPE_SUB]->is_sub = true;
    osd->objs[OSDTYPE_SUB2]->is_sub = true;
    osd->objs[OSDTYPE_OSD]->shown_id = 1;

    return osd;
}

void osd_free(struct osd_state *osd)
{
    if (!osd)
        return;
    talloc_free(osd->pool);
    osd_destroy_backend(osd);
    talloc_free(osd->objs[OSDTYPE_OSD]->result.imgs);
    talloc_free(osd->objs[OSDTYPE_OSD]->next_result.imgs);
    talloc_free(osd->objs[OSDTYPE_EXTERNAL]->result.imgs);
    talloc_free(osd->objs[OSDTYPE_EXTERNAL]->next_result.imgs);
    talloc_free(osd->objs[OSDTYPE_EXTERNAL2]->image_overlay);
    talloc_free(osd->objs[OSDTYPE_DISC_MENU]->image_overlay);
    mp_cond_destroy(&osd->wakeup);
    mp_mutex_destroy(&osd->lock);
    talloc_free(osd);
}

// What was rendered ahead is what the frame of the VO shows now.
static void take_next_result(struct osd_object *obj)
{
    if (obj->next_result.id > obj->result.id) {
        talloc_free(obj->result.imgs);
        obj->result = obj->next_result;
        obj->next_result = (struct osd_result){0};
    }
}

void osd_take_staged(struct osd_state *osd)
{
    mp_mutex_lock(&osd->lock);
    struct osd_object *obj = osd->objs[OSDTYPE_OSD];
    if (obj->staged_text) {
        talloc_free(obj->text);
        obj->text = obj->staged_text;
        obj->staged_text = NULL;
    }
    if (obj->staged_progbar) {
        MPSWAP(struct osd_progbar_state, obj->progbar_state, obj->staged_progbar_state);
        obj->staged_progbar = false;
    }
    obj->shown_id = obj->state_id;
    take_next_result(obj);
    struct osd_object *ext = osd->objs[OSDTYPE_EXTERNAL];
    ext->shown_id = 0;
    take_next_result(ext);
    mp_mutex_unlock(&osd->lock);
}

void osd_set_text(struct osd_state *osd, const char *text)
{
    mp_mutex_lock(&osd->lock);
    struct osd_object *osd_obj = osd->objs[OSDTYPE_OSD];
    if (!text)
        text = "";
    if (strcmp(osd_obj->staged_text ? osd_obj->staged_text : osd_obj->text, text) != 0) {
        talloc_free(osd_obj->staged_text);
        osd_obj->staged_text = talloc_strdup(osd_obj, text);
        osd_obj->state_id += 1;
        osd->want_redraw_notification = true;
    }
    mp_mutex_unlock(&osd->lock);
}

void osd_set_sub(struct osd_state *osd, int index, struct dec_sub *dec_sub)
{
    mp_mutex_lock(&osd->lock);
    if (index >= 0 && index < 2) {
        struct osd_object *obj = osd->objs[OSDTYPE_SUB + index];
        while (obj->rendering)
            mp_cond_wait(&osd->wakeup, &osd->lock);
        obj->sub = dec_sub;
        obj->vo_change_id += 1;
    }
    osd->want_redraw_notification = true;
    mp_mutex_unlock(&osd->lock);
}

bool osd_get_render_subs_in_filter(struct osd_state *osd)
{
    mp_mutex_lock(&osd->lock);
    bool r = osd->render_subs_in_filter;
    mp_mutex_unlock(&osd->lock);
    return r;
}

void osd_set_render_subs_in_filter(struct osd_state *osd, bool s)
{
    mp_mutex_lock(&osd->lock);
    if (osd->render_subs_in_filter != s) {
        osd->render_subs_in_filter = s;

        int change_id = 0;
        for (int n = 0; n < MAX_OSD_PARTS; n++)
            change_id = MPMAX(change_id, osd->objs[n]->vo_change_id);
        for (int n = 0; n < MAX_OSD_PARTS; n++)
            osd->objs[n]->vo_change_id = change_id + 1;
    }
    mp_mutex_unlock(&osd->lock);
}

void osd_set_force_video_pts(struct osd_state *osd, double video_pts)
{
    atomic_store(&osd->force_video_pts, video_pts);
}

double osd_get_force_video_pts(struct osd_state *osd)
{
    return atomic_load(&osd->force_video_pts);
}

void osd_set_progbar(struct osd_state *osd, struct osd_progbar_state *s)
{
    mp_mutex_lock(&osd->lock);
    struct osd_object *osd_obj = osd->objs[OSDTYPE_OSD];
    struct osd_progbar_state *bar = &osd_obj->staged_progbar_state;
    bar->type = s->type;
    bar->value = s->value;
    bar->num_stops = s->num_stops;
    MP_TARRAY_GROW(osd_obj, bar->stops, s->num_stops);
    if (s->num_stops)
        memcpy(bar->stops, s->stops, sizeof(bar->stops[0]) * s->num_stops);
    osd_obj->staged_progbar = true;
    osd_obj->state_id += 1;
    osd->want_redraw_notification = true;
    mp_mutex_unlock(&osd->lock);
}

void osd_set_bitmaps(struct osd_state *osd, int type, struct sub_bitmaps *imgs)
{
    mp_mutex_lock(&osd->lock);
    struct osd_object *obj = osd->objs[type];
    talloc_free(obj->image_overlay);
    obj->image_overlay = sub_bitmaps_copy(NULL, imgs);
    obj->vo_change_id += 1;
    osd->want_redraw_notification = true;
    mp_mutex_unlock(&osd->lock);
}

static void check_obj_resize(struct osd_state *osd, struct mp_osd_res res,
                             struct osd_object *obj)
{
    if (!osd_res_equals(res, obj->vo_res)) {
        obj->vo_res = res;
        mp_client_broadcast_event_external(osd->global->client_api,
                                           MP_EVENT_WIN_RESIZE, NULL);
    }
}

// Optional. Can be called for faster reaction of OSD-generating scripts like
// osc.lua. This can achieve that the resize happens first, so that the OSD is
// generated at the correct resolution the first time the resized frame is
// rendered. Since the OSD doesn't (and can't) wait for the script, this
// increases the time in which the script can react, and also gets rid of the
// unavoidable redraw delay (though it will still be racy).
// Unnecessary for anything else.
void osd_resize(struct osd_state *osd, struct mp_osd_res res)
{
    mp_mutex_lock(&osd->lock);
    int types[] = {OSDTYPE_OSD, OSDTYPE_EXTERNAL, OSDTYPE_EXTERNAL2,
                   OSDTYPE_DISC_MENU, -1};
    for (int n = 0; types[n] >= 0; n++)
        check_obj_resize(osd, res, osd->objs[types[n]]);
    mp_mutex_unlock(&osd->lock);
}

static int shown_state(struct osd_object *obj)
{
    return obj->shown_id ? obj->shown_id : obj->state_id;
}

static struct osd_result *result_of(struct osd_object *obj, int id)
{
    return id <= shown_state(obj) ? &obj->result : &obj->next_result;
}

// Called locked. Whether what the request asks for is rendered.
static bool has_result(struct osd_object *obj, struct osd_request *req)
{
    // A render without a time is not kept.
    if (obj->is_sub) {
        return !obj->sub || req->pts == MP_NOPTS_VALUE ||
               sub_has_bitmaps(obj->sub, req->res, req->format, req->pts);
    }
    struct osd_result *r = result_of(obj, req->id);
    // A newer state stands for the one asked for, a state can change faster
    // than it is rendered.
    return r->id >= req->id && r->format == req->format && osd_res_equals(r->res, req->res);
}

// Called locked. The libass state of the OSD and of the script overlays has
// one user at a time.
void osd_object_render_begin(struct osd_state *osd, struct osd_object *obj)
{
    while (obj->rendering)
        mp_cond_wait(&osd->wakeup, &osd->lock);
    obj->rendering += 1;
}

void osd_object_render_end(struct osd_state *osd, struct osd_object *obj)
{
    obj->rendering -= 1;
    mp_cond_broadcast(&osd->wakeup);
}

// Called locked, see render_sub_object() for unlock.
static void render_osd_object(struct osd_state *osd, struct osd_object *obj,
                              struct osd_request *req, bool unlock)
{
    osd_object_render_begin(osd, obj);
    // The tracks are built from the newest state of the script overlays. Of
    // the OSD it is the state that the frame of the VO shows, unless the
    // request is for a newer one, which is the staged text and bar.
    bool staged = obj->type == OSDTYPE_OSD && req->id > obj->shown_id;
    int id = obj->type == OSDTYPE_OSD && !staged ? obj->shown_id : obj->state_id;
    bool changed = osd_object_prepare(osd, obj, &req->res, staged);
    if (unlock)
        mp_mutex_unlock(&osd->lock);

    struct sub_bitmaps *imgs = osd_object_render(obj, &req->res, req->format, changed);

    if (unlock)
        mp_mutex_lock(&osd->lock);
    if (imgs) {
        obj->result_change_id += imgs->change_id;
        imgs->change_id = obj->result_change_id;
    }
    struct osd_result *r = result_of(obj, id);
    talloc_free(r->imgs);
    *r = (struct osd_result){imgs, req->res, req->format, id};
    osd_object_render_end(osd, obj);
}

// Called locked. A job releases the lock while it renders. A draw keeps it, so
// that all its objects show the state of one point in time.
static struct sub_bitmaps *render_sub_object(struct osd_state *osd, struct osd_object *obj,
                                             struct mp_osd_res res, int format, double pts,
                                             bool unlock)
{
    struct dec_sub *sub = obj->sub;
    if (!sub)
        return NULL;

    obj->rendering += 1;
    if (unlock)
        mp_mutex_unlock(&osd->lock);

    struct sub_bitmaps *imgs = sub_get_bitmaps(sub, res, format, pts);

    if (unlock)
        mp_mutex_lock(&osd->lock);
    obj->rendering -= 1;
    mp_cond_broadcast(&osd->wakeup);
    return imgs;
}

// What the job renders next. A result that a draw waits for comes first.
static bool next_request(struct osd_object *obj, struct osd_request *req)
{
    do {
        if (obj->wanted) {
            obj->wanted = false;
            *req = obj->want;
        } else if (obj->num_ahead) {
            *req = obj->ahead[0];
            MP_TARRAY_REMOVE_AT(obj->ahead, obj->num_ahead, 0);
        } else {
            return false;
        }
    } while (has_result(obj, req));
    return true;
}

static void run_job(void *ptr)
{
    struct osd_object *obj = ptr;
    struct osd_state *osd = obj->osd;
    struct osd_request req;

    mp_mutex_lock(&osd->lock);
    while (next_request(obj, &req)) {
        if (obj->is_sub)
            talloc_free(render_sub_object(osd, obj, req.res, req.format, req.pts, true));
        else
            render_osd_object(osd, obj, &req, true);
    }
    obj->job = false;
    mp_mutex_unlock(&osd->lock);
}

static bool queue_job(struct osd_state *osd, struct osd_object *obj)
{
    if (!obj->job && osd->opts->osd_thread)
        obj->job = mp_thread_pool_queue(osd->pool, run_job, obj);
    return obj->job;
}

// Called locked. Pre-render next frame if possible.
void osd_object_render_ahead(struct osd_state *osd, struct osd_object *obj,
                             double pts, double next_pts)
{
    struct osd_request req = {obj->vo_res, obj->vo_format, obj->state_id, pts};
    struct osd_request next = req;
    next.pts = next_pts;
    if (has_result(obj, &req) && has_result(obj, &next))
        return;
    obj->vo_asked += 1;
    if (!obj->vo_draws || !queue_job(osd, obj))
        return;
    obj->vo_draws -= 1;
    obj->ahead[0] = req;
    obj->ahead[1] = next;
    obj->num_ahead = next_pts != MP_NOPTS_VALUE ? 2 : 1;
}

void osd_stage_frame(struct osd_state *osd, double pts, double next_pts)
{
    mp_mutex_lock(&osd->lock);
    double force_video_pts = atomic_load(&osd->force_video_pts);
    if (force_video_pts != MP_NOPTS_VALUE)
        pts = next_pts = force_video_pts;
    // A filter that draws the subtitles has drawn them for these frames.
    if (!osd->render_subs_in_filter) {
        osd_object_render_ahead(osd, osd->objs[OSDTYPE_SUB], pts, next_pts);
        osd_object_render_ahead(osd, osd->objs[OSDTYPE_SUB2], pts, next_pts);
    }
    osd_object_render_ahead(osd, osd->objs[OSDTYPE_OSD], MP_NOPTS_VALUE, MP_NOPTS_VALUE);
    struct osd_object *ext = osd->objs[OSDTYPE_EXTERNAL];
    if (osd->opts->osd_thread)
        ext->shown_id = ext->state_id;
    mp_mutex_unlock(&osd->lock);
}

// Called locked. Render or return a result if available.
static bool request_job(struct osd_state *osd, struct osd_object *obj,
                        struct osd_request *req)
{
    if (has_result(obj, req))
        return true;
    // Drop late renders if the external overlay has been updated.
    if (obj->type == OSDTYPE_EXTERNAL && obj->shown_id) {
        obj->shown_id = 0;
        take_next_result(obj);
        if (has_result(obj, req))
            return true;
    }
    if (queue_job(osd, obj)) {
        obj->want = *req;
        obj->wanted = true;
    }
    return false;
}

// Called locked. Without threads this returns at once and the caller renders.
static void wait_job(struct osd_state *osd, struct osd_object *obj,
                     struct osd_request *req)
{
    while (!request_job(osd, obj, req) && obj->job)
        mp_cond_wait(&osd->wakeup, &osd->lock);
}

static int get_format(struct osd_state *osd, const bool formats[SUBBITMAP_COUNT])
{
    if (!formats[SUBBITMAP_LIBASS] || osd->opts->force_rgba_osd)
        return SUBBITMAP_BGRA;
    return SUBBITMAP_LIBASS;
}

static bool is_drawn(struct osd_state *osd, struct osd_object *obj, int draw_flags)
{
    // Object is drawn into the video frame itself; don't draw twice
    if (osd->render_subs_in_filter && obj->is_sub &&
        !(draw_flags & OSD_DRAW_SUB_FILTER))
        return false;
    if ((draw_flags & (OSD_DRAW_SUB_ONLY | OSD_DRAW_SUB_FILTER)) && !obj->is_sub)
        return false;
    if ((draw_flags & OSD_DRAW_OSD_ONLY) && obj->is_sub)
        return false;
    return true;
}

static struct sub_bitmaps *render_object(struct osd_state *osd,
                                         struct osd_object *obj,
                                         struct mp_osd_res osdres, double video_pts,
                                         int format)
{
    struct sub_bitmaps *res = NULL;
    struct osd_request req = {osdres, format, shown_state(obj), video_pts};
    if (obj->vo_prefetched_id)
        req.id = obj->vo_prefetched_id;
    obj->vo_prefetched_id = 0;

    check_obj_resize(osd, osdres, obj);
    obj->vo_format = format;
    // A draw pays for one render ahead, unless the object changed more than
    // once since the draw before and this draw does not find its result. It
    // changes faster than it is drawn then, and a render ahead would only be
    // in the way of the one a draw asks for. Two can be paid for, the player
    // is up to a frame ahead of the draws.
    if (obj->vo_asked < 2 || has_result(obj, &req))
        obj->vo_draws = MPMIN(obj->vo_draws + 1, 2);
    obj->vo_asked = 0;

    if (obj->is_sub) {
        wait_job(osd, obj, &req);
        res = render_sub_object(osd, obj, osdres, format, video_pts, false);
    } else if (obj->type == OSDTYPE_EXTERNAL2 ||
               obj->type == OSDTYPE_DISC_MENU) {
        if (obj->image_overlay && obj->image_overlay->format) {
            res = sub_bitmaps_copy(NULL, obj->image_overlay); // need to be owner
            obj->image_overlay->change_id = 0;
        }
    } else {
        wait_job(osd, obj, &req);
        if (!has_result(obj, &req))
            render_osd_object(osd, obj, &req, false);
        res = sub_bitmaps_copy(NULL, obj->result.imgs);
    }

    if (obj->vo_had_output != !!res) {
        obj->vo_had_output = !!res;
        obj->vo_change_id += 1;
    }

    if (res) {
        if (obj->type == OSDTYPE_EXTERNAL2 || obj->type == OSDTYPE_DISC_MENU) {
            obj->vo_change_id += res->change_id;
        } else {
            obj->vo_change_id += res->change_id != obj->last_change_id;
            obj->last_change_id = res->change_id;
        }

        res->render_index = obj->type;
        res->change_id = obj->vo_change_id;
    }

    return res;
}

// Render OSD to a list of bitmap and return it. The returned object is
// refcounted. Typically you should hold it only for a short time, and then
// release it.
// draw_flags is a bit field of OSD_DRAW_* constants
struct sub_bitmap_list *osd_render(struct osd_state *osd, struct mp_osd_res res,
                                   double video_pts, int draw_flags,
                                   const bool formats[SUBBITMAP_COUNT])
{
    mp_mutex_lock(&osd->lock);

    int64_t start_time = mp_time_ns();

    struct sub_bitmap_list *list = talloc_zero(NULL, struct sub_bitmap_list);
    list->change_id = 1;
    list->w = res.w;
    list->h = res.h;

    double force_video_pts = atomic_load(&osd->force_video_pts);
    if (force_video_pts != MP_NOPTS_VALUE)
        video_pts = force_video_pts;

    int format = get_format(osd, formats);

    for (int n = 0; n < MAX_OSD_PARTS; n++) {
        struct osd_object *obj = osd->objs[n];

        if (!is_drawn(osd, obj, draw_flags))
            continue;

        char *stat_type_render = obj->is_sub ? "sub-render" : "osd-render";
        stats_time_start(osd->stats, stat_type_render);

        struct sub_bitmaps *imgs =
            render_object(osd, obj, res, video_pts, format);

        stats_time_end(osd->stats, stat_type_render);

        if (imgs && imgs->num_parts > 0) {
            if (formats[imgs->format]) {
                talloc_steal(list, imgs);
                MP_TARRAY_APPEND(list, list->items, list->num_items, imgs);
                imgs = NULL;
            } else {
                MP_ERR(osd, "Can't render OSD part %d (format %d).\n",
                       obj->type, imgs->format);
            }
        }

        list->change_id += obj->vo_change_id;

        talloc_free(imgs);
    }

    double elapsed = MP_TIME_NS_TO_MS(mp_time_ns() - start_time);
    bool slow = elapsed > 5;
    mp_msg(osd->log, slow ? MSGL_DEBUG : MSGL_TRACE, "Spent %.3f ms in %s%s\n",
           elapsed, __func__, slow ? " (slow!)" : "");

    mp_mutex_unlock(&osd->lock);
    return list;
}

bool osd_prefetch(struct osd_state *osd, struct mp_osd_res res,
                  double video_pts, int draw_flags,
                  const bool formats[SUBBITMAP_COUNT])
{
    mp_mutex_lock(&osd->lock);

    double force_video_pts = atomic_load(&osd->force_video_pts);
    if (force_video_pts != MP_NOPTS_VALUE)
        video_pts = force_video_pts;

    int format = get_format(osd, formats);
    bool ready = true;

    for (int n = 0; n < MAX_OSD_PARTS; n++) {
        struct osd_object *obj = osd->objs[n];

        if (!is_drawn(osd, obj, draw_flags))
            continue;
        // The image overlays are not rendered.
        if (obj->type == OSDTYPE_EXTERNAL2 || obj->type == OSDTYPE_DISC_MENU)
            continue;

        struct osd_request req = {res, format, shown_state(obj), video_pts};
        ready &= request_job(osd, obj, &req);
        // Without threads the draw renders what is the newest state then.
        if (osd->opts->osd_thread)
            obj->vo_prefetched_id = req.id;
    }

    mp_mutex_unlock(&osd->lock);
    return ready;
}

// Warning: this function should be considered legacy. Use osd_render() instead.
void osd_draw(struct osd_state *osd, struct mp_osd_res res,
              double video_pts, int draw_flags,
              const bool formats[SUBBITMAP_COUNT],
              void (*cb)(void *ctx, struct sub_bitmaps *imgs), void *cb_ctx)
{
    struct sub_bitmap_list *list =
        osd_render(osd, res, video_pts, draw_flags, formats);

    stats_time_start(osd->stats, "draw");

    for (int n = 0; n < list->num_items; n++)
        cb(cb_ctx, list->items[n]);

    stats_time_end(osd->stats, "draw");

    talloc_free(list);
}

// Calls mp_image_make_writeable() on the dest image if something is drawn.
// draw_flags as in osd_render().
void osd_draw_on_image(struct osd_state *osd, struct mp_osd_res res,
                       double video_pts, int draw_flags, struct mp_image *dest)
{
    osd_draw_on_image_p(osd, res, video_pts, draw_flags, NULL, dest);
}

// Like osd_draw_on_image(), but if dest needs to be copied to make it
// writeable, allocate images from the given pool. (This is a minor
// optimization to reduce "real" image sized memory allocations.)
void osd_draw_on_image_p(struct osd_state *osd, struct mp_osd_res res,
                         double video_pts, int draw_flags,
                         struct mp_image_pool *pool, struct mp_image *dest)
{
    struct sub_bitmap_list *list =
        osd_render(osd, res, video_pts, draw_flags, mp_draw_sub_formats);

    if (!list->num_items) {
        talloc_free(list);
        return;
    }

    if (!mp_image_pool_make_writeable(pool, dest))
        return; // on OOM, skip

    // Need to lock for the dumb osd->draw_cache thing.
    mp_mutex_lock(&osd->lock);

    if (!osd->draw_cache)
        osd->draw_cache = mp_draw_sub_alloc(osd, osd->global);

    stats_time_start(osd->stats, "draw-bmp");

    if (!mp_draw_sub_bitmaps(osd->draw_cache, dest, list))
        MP_WARN(osd, "Failed rendering OSD.\n");
    talloc_steal(osd, osd->draw_cache);

    stats_time_end(osd->stats, "draw-bmp");

    mp_mutex_unlock(&osd->lock);

    talloc_free(list);
}

// Setup the OSD resolution to render into an image with the given parameters.
// The interesting part about this is that OSD has to compensate the aspect
// ratio if the image does not have a 1:1 pixel aspect ratio.
struct mp_osd_res osd_res_from_image_params(const struct mp_image_params *p)
{
    return (struct mp_osd_res) {
        .w = p->w,
        .h = p->h,
        .display_par = p->p_h / (double)p->p_w,
    };
}

// Typically called to react to OSD style changes.
void osd_changed(struct osd_state *osd)
{
    mp_mutex_lock(&osd->lock);
    osd->objs[OSDTYPE_OSD]->state_id += 1;
    osd->want_redraw_notification = true;
    // Done here for a lack of a better place.
    m_config_cache_update(osd->opts_cache);
    mp_mutex_unlock(&osd->lock);
}

bool osd_query_and_reset_want_redraw(struct osd_state *osd)
{
    mp_mutex_lock(&osd->lock);
    bool r = osd->want_redraw_notification;
    osd->want_redraw_notification = false;
    mp_mutex_unlock(&osd->lock);
    return r;
}

struct mp_osd_res osd_get_vo_res(struct osd_state *osd)
{
    mp_mutex_lock(&osd->lock);
    // Any OSDTYPE is fine; but it mustn't be a subtitle one (can have lower res.)
    struct mp_osd_res res = osd->objs[OSDTYPE_OSD]->vo_res;
    mp_mutex_unlock(&osd->lock);
    return res;
}

// Position the subbitmaps in imgs on the screen. Basically, this fits the
// subtitle canvas (of size frame_w x frame_h) onto the screen, such that it
// fills the whole video area (especially if the video is magnified, e.g. on
// fullscreen). If compensate_par is >0, adjust the way the subtitles are
// "stretched" on the screen, and letter-box the result. If compensate_par
// is <0, strictly letter-box the subtitles according to the supplied aspect
// ratio. If it is 0, stretch them.
void osd_rescale_bitmaps(struct sub_bitmaps *imgs, int frame_w, int frame_h,
                         struct mp_osd_res res, double compensate_par)
{
    int vidw = res.w - res.ml - res.mr;
    int vidh = res.h - res.mt - res.mb;
    double xscale = (double)vidw / frame_w;
    double yscale = (double)vidh / frame_h;
    if (compensate_par < 0) {
        mp_assert(res.display_par);
        compensate_par = xscale / yscale / res.display_par / compensate_par * -1;
    }
    if (compensate_par > 0)
        xscale /= compensate_par;
    int cx = vidw / 2 - (int)(frame_w * xscale) / 2;
    int cy = vidh / 2 - (int)(frame_h * yscale) / 2;
    for (int i = 0; i < imgs->num_parts; i++) {
        struct sub_bitmap *bi = &imgs->parts[i];
        struct mp_rect rc = {
            .x0 = lrint(bi->x * xscale),
            .y0 = lrint(bi->y * yscale),
            .x1 = lrint((bi->x + bi->w) * xscale),
            .y1 = lrint((bi->y + bi->h) * yscale),
        };
        bi->x = rc.x0 + cx + res.ml;
        bi->y = rc.y0 + cy + res.mt;
        bi->dw = mp_rect_w(rc);
        bi->dh = mp_rect_h(rc);
    }
}

// Copy *in and return a new allocation of it. Free with talloc_free(). This
// will contain a refcounted copy of the image data.
//
// in->packed must be set and must be a refcounted image, unless there is no
// data (num_parts==0).
//
//  p_cache: if not NULL, then this points to a struct sub_bitmap_copy_cache*
//           variable. The function may set this to an allocation and may later
//           read it. You have to free it with talloc_free() when done.
//  in: valid struct, or NULL (in this case it also returns NULL)
//  returns: new copy, or NULL if there was no data in the input
struct sub_bitmaps *sub_bitmaps_copy(struct sub_bitmap_copy_cache **p_cache,
                                     struct sub_bitmaps *in)
{
    if (!in || !in->num_parts)
        return NULL;

    struct sub_bitmaps *res = talloc(NULL, struct sub_bitmaps);
    *res = *in;

    // Note: the p_cache thing is a lie and unused.

    // The bitmaps being refcounted is essential for performance, and for
    // not invalidating in->parts[*].bitmap pointers.
    mp_assert(in->packed && in->packed->bufs[0]);

    res->packed = mp_image_new_ref(res->packed);
    talloc_steal(res, res->packed);

    res->parts = NULL;
    MP_RESIZE_ARRAY(res, res->parts, res->num_parts);
    memcpy(res->parts, in->parts, sizeof(res->parts[0]) * res->num_parts);

    return res;
}
