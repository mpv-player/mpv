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

#include "libmpv_common.h"

// Each entry of the playlist below and the title it should get
static const char *const titles[] = {
    "Plain title",
    "A title, with a comma",
    "HI, HOW ARE YOU",
    "News",
    "Unbalanced",
    "Say \"hi\", there",
};

static const char playlist[] =
    "#EXTM3U\n"
    "#EXTINF:123,Plain title\n"
    "a.mkv\n"
    "#EXTINF:123,A title, with a comma\n"
    "b.mkv\n"
    "#EXTINF:-1 tvg-name=\"Hi, how are you\" group-title=\"News, World\",HI, HOW ARE YOU\n"
    "c.mkv\n"
    "#EXTINF:-1 tvg-id=\"\" tvg-logo=\"logo.png\",News\n"
    "d.mkv\n"
    // A quote that is never closed: the title starts after the first comma
    "#EXTINF:-1 tvg-name=\"x,Unbalanced\n"
    "e.mkv\n"
    "#EXTINF:-1 tvg-name=\"A\",Say \"hi\", there\n"
    "f.mkv\n";

static void test_m3u_titles(void)
{
    const char *path = temp_path();
    FILE *f = fopen(path, "wb");
    if (!f)
        fail("Unable to write the test playlist!\n");
    fputs(playlist, f);
    fclose(f);

    const char *cmd[] = {"loadlist", path, "append", NULL};
    command(cmd);
    remove(path);

    int count = sizeof(titles) / sizeof(titles[0]);
    check_int("playlist-count", count);
    for (int n = 0; n < count; n++) {
        char property[32];
        snprintf(property, sizeof(property), "playlist/%d/title", n);
        check_string(property, titles[n]);
    }
}

int main(void)
{
    ctx = mpv_create();
    if (!ctx)
        return 1;

    atexit(exit_cleanup);

    initialize();

    const char *fmt = "================ TEST: %s ================\n";
    printf(fmt, "test_m3u_titles");
    test_m3u_titles();
    printf("================ SHUTDOWN ================\n");

    command_string("quit");
    while (wrap_wait_event()->event_id != MPV_EVENT_SHUTDOWN) {}

    return 0;
}
