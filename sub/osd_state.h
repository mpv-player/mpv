#ifndef MP_OSD_STATE_H_
#define MP_OSD_STATE_H_

#include <stdatomic.h>

#include "osd.h"
#include "osdep/threads.h"

enum mp_osdtype {
    OSDTYPE_SUB,
    OSDTYPE_SUB2, // IDs must be numerically successive

    OSDTYPE_DISC_MENU,

    OSDTYPE_OSD,

    OSDTYPE_EXTERNAL,
    OSDTYPE_EXTERNAL2,

    OSDTYPE_COUNT
};

struct ass_state {
    struct mp_log *log;
    struct ass_track *track;
    struct ass_renderer *render;
    struct ass_library *library;
    int res_x, res_y;
    bool changed;
    // The rendered track, until its events change
    struct ass_image *imgs;
    struct mp_osd_res imgs_res;
    bool imgs_valid;
};

// A kept render of a state of the OSD or of the script overlays
struct osd_result {
    struct sub_bitmaps *imgs;
    struct mp_osd_res res;
    int format;
    int id;
};

struct osd_request {
    struct mp_osd_res res;
    int format;
    int id;     // state of the OSD or of the script overlays
    double pts; // of the video frame, for the subtitles
};

struct osd_object {
    struct osd_state *osd;
    int type; // OSDTYPE_*
    bool is_sub;

    // OSDTYPE_OSD
    char *text;
    struct osd_progbar_state progbar_state;
    char *staged_text;
    bool staged_progbar;
    struct osd_progbar_state staged_progbar_state;

    // OSDTYPE_SUB/OSDTYPE_SUB2
    struct dec_sub *sub;

    // OSDTYPE_EXTERNAL
    struct osd_external **externals;
    int num_externals;

    // OSDTYPE_EXTERNAL2 / OSDTYPE_DISC_MENU
    struct sub_bitmaps *image_overlay;

    // OSDTYPE_OSD / OSDTYPE_EXTERNAL
    int state_id;
    int shown_id;
    struct osd_result result, next_result;
    int result_change_id;

    int rendering;  // Number of threads that render the object
    bool job;       // The job that renders the object is queued or running
    bool wanted;    // A draw asked for want, the job renders it next
    struct osd_request want;
    struct osd_request ahead[2];    // What the job renders for the next frames
    int num_ahead;

    // VO cache state
    int vo_change_id;
    int last_change_id;
    struct mp_osd_res vo_res;
    int vo_format;
    bool vo_had_output;
    int vo_draws;   // Draws that nothing was rendered ahead for yet, 2 at most
    int vo_asked;   // Renders ahead that were asked for since the last draw
    int vo_prefetched_id;   // State osd_prefetch() asked for, for the draw after it

    // Internally used by osd_libass.c
    bool changed;
    struct ass_state ass;
    struct mp_sub_packer *sub_packer;
    struct sub_bitmap_copy_cache *copy_cache;
    // The tracks of a render and their images
    struct ass_state **ass_states;
    struct ass_image **ass_imgs;
    int num_ass_states;
};

struct osd_external {
    struct osd_external_ass ov;
    bool update;
    struct ass_state ass;
};

struct osd_state {
    mp_mutex lock;
    mp_cond wakeup; // A render of an object is done.
    struct mp_thread_pool *pool;

    struct osd_object *objs[MAX_OSD_PARTS];

    bool render_subs_in_filter;
    _Atomic double force_video_pts;

    bool want_redraw;
    bool want_redraw_notification;

    struct m_config_cache *opts_cache;
    struct mp_osd_render_opts *opts;
    struct mpv_global *global;
    struct mp_log *log;
    struct stats_ctx *stats;

    struct mp_draw_sub_cache *draw_cache;
};

// defined in osd_libass.c
bool osd_object_prepare(struct osd_state *osd, struct osd_object *obj,
                        struct mp_osd_res *res, bool staged);
struct sub_bitmaps *osd_object_render(struct osd_object *obj, struct mp_osd_res *res,
                                      int format, bool changed);
void osd_destroy_backend(struct osd_state *osd);

void osd_object_render_begin(struct osd_state *osd, struct osd_object *obj);
void osd_object_render_end(struct osd_state *osd, struct osd_object *obj);
void osd_object_render_ahead(struct osd_state *osd, struct osd_object *obj,
                             double pts, double next_pts);

#endif
