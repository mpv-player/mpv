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

#include <mpv/render.h>

#include "libmpv_common.h"

#define SIZE 64

enum color { RED, GREEN, BLUE, WHITE };

static const unsigned char colors[][3] = {
    [RED]   = {255, 0, 0},
    [GREEN] = {0, 255, 0},
    [BLUE]  = {0, 0, 255},
    [WHITE] = {255, 255, 255},
};

static mpv_render_context *render_ctx;

static void render_cleanup(void)
{
    if (render_ctx)
        mpv_render_context_free(render_ctx);
    render_ctx = NULL;
    exit_cleanup();
}

// Load an image which has a different color in each quarter:
//   red  green
//   blue white
static void load_image(void)
{
    char header[32];
    int header_len = snprintf(header, sizeof(header), "P6\n%d %d\n255\n", SIZE, SIZE);

    static char url[16 + 2 * (sizeof(header) + SIZE * SIZE * 3)];
    char *pos = url + sprintf(url, "hex://");
    for (int n = 0; n < header_len; n++)
        pos += sprintf(pos, "%02x", (unsigned char)header[n]);
    for (int y = 0; y < SIZE; y++) {
        for (int x = 0; x < SIZE; x++) {
            const unsigned char *c = colors[(y >= SIZE / 2) * 2 + (x >= SIZE / 2)];
            pos += sprintf(pos, "%02x%02x%02x", c[0], c[1], c[2]);
        }
    }

    const char *cmd[] = {"loadfile", url, NULL};
    command(cmd);
}

// Render until the image shows up. Before that, only black is drawn.
static void render_image(unsigned char *buf)
{
    int size[] = {SIZE, SIZE};
    size_t stride = SIZE * 4;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_SW_SIZE, size},
        {MPV_RENDER_PARAM_SW_FORMAT, "rgb0"},
        {MPV_RENDER_PARAM_SW_STRIDE, &stride},
        {MPV_RENDER_PARAM_SW_POINTER, buf},
        {0}
    };

    while (!buf[0] && !buf[1] && !buf[2]) {
        mpv_event *ev = mpv_wait_event(ctx, 0.01);
        if (ev->event_id == MPV_EVENT_END_FILE)
            fail("The image was not played!\n");
        if (mpv_render_context_update(render_ctx) & MPV_RENDER_UPDATE_FRAME) {
            int ret = mpv_render_context_render(render_ctx, params);
            if (ret < 0)
                fail("Rendering failed: %s\n", mpv_error_string(ret));
        }
    }
}

static void test_rotation(const char *rotate, const enum color expect[4])
{
    ctx = mpv_create();
    if (!ctx)
        fail("Creating the mpv instance failed!\n");

    set_property_string("vo", "libmpv");
    set_property_string("image-display-duration", "inf");
    set_property_string("video-rotate", rotate);
    int ret = mpv_initialize(ctx);
    if (ret < 0)
        fail("Initializing mpv failed: %s\n", mpv_error_string(ret));

    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE, MPV_RENDER_API_TYPE_SW},
        {0}
    };
    ret = mpv_render_context_create(&render_ctx, ctx, params);
    if (ret < 0)
        fail("Creating the render context failed: %s\n", mpv_error_string(ret));

    static unsigned char buf[SIZE * SIZE * 4];
    memset(buf, 0, sizeof(buf));
    load_image();
    render_image(buf);

    for (int n = 0; n < 4; n++) {
        int x = n % 2 ? SIZE * 3 / 4 : SIZE / 4;
        int y = n / 2 ? SIZE * 3 / 4 : SIZE / 4;
        const unsigned char *got = buf + (y * SIZE + x) * 4;
        const unsigned char *want = colors[expect[n]];
        for (int c = 0; c < 3; c++) {
            if (abs(got[c] - want[c]) > 8) {
                fail("Rotation %s, pixel %d,%d: expected %d,%d,%d but got %d,%d,%d!\n",
                     rotate, x, y, want[0], want[1], want[2], got[0], got[1], got[2]);
            }
        }
    }

    render_cleanup();
}

int main(int argc, char *argv[])
{
    if (argc != 1)
        return 1;

    atexit(render_cleanup);

    const char *fmt = "================ TEST: %s ================\n";
    printf(fmt, "test_rotation");
    test_rotation("0",   (enum color[]){RED, GREEN, BLUE, WHITE});
    test_rotation("90",  (enum color[]){BLUE, RED, WHITE, GREEN});
    test_rotation("180", (enum color[]){WHITE, BLUE, GREEN, RED});
    test_rotation("270", (enum color[]){GREEN, WHITE, RED, BLUE});
    printf("================ SHUTDOWN ================\n");

    return 0;
}
