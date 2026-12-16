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

#include "libmpv_common.h"

static void test_file_loading(char *file)
{
    const char *cmd[] = {"loadfile", file, NULL};
    command(cmd);
    bool loaded = false;
    bool finished = false;
    while (!finished) {
        mpv_event *event = wrap_wait_event();
        switch (event->event_id) {
        case MPV_EVENT_FILE_LOADED:
            // make sure it loads before exiting
            loaded = true;
            break;
        case MPV_EVENT_END_FILE:
            if (loaded)
                finished = true;
            break;
        }
    }
    if (!finished)
        fail("Unable to load test file!\n");
}

#ifndef _WIN32
static void test_autocreate_playlist_alias(void)
{
    char dir[] = "./playlist.XXXXXX";
    if (!mkdtemp(dir))
        fail("Unable to create playlist test directory\n");

    char first[sizeof(dir) + sizeof("/a.ppm")];
    char second[sizeof(dir) + sizeof("/b.ppm")];
    char alias[sizeof(dir) + sizeof("/.b.ppm")];
    snprintf(first, sizeof(first), "%s/a.ppm", dir);
    snprintf(second, sizeof(second), "%s/b.ppm", dir);
    snprintf(alias, sizeof(alias), "%s/.b.ppm", dir);

    const char *files[] = {first, second};
    for (int i = 0; i < 2; i++) {
        FILE *file = fopen(files[i], "w");
        if (!file || fputs("P3\n1 1\n255\n0 0 0\n", file) < 0 ||
            fclose(file) != 0)
            fail("Unable to write playlist test image\n");
    }
    if (link(second, alias) < 0)
        fail("Unable to create playlist test alias\n");

    set_property_string("autocreate-playlist", "filter");
    set_property_string("directory-filter-types", "image");
    set_property_string("image-exts", "ppm");
    set_property_string("pause", "yes");
    reload_file(alias);
    check_string("filename", "b.ppm");
    check_int("playlist-count", 2);
    reload_file(first);
    check_string("filename", "a.ppm");

    unlink(alias);
    unlink(second);
    unlink(first);
    rmdir(dir);
}
#endif

int main(int argc, char *argv[])
{
    if (argc != 2)
        return 1;

    ctx = mpv_create();
    if (!ctx)
        return 1;

    atexit(exit_cleanup);

    initialize();

    const char *fmt = "================ TEST: %s ================\n";
    printf(fmt, "test_file_loading");
    test_file_loading(argv[1]);
#ifndef _WIN32
    printf(fmt, "test_autocreate_playlist_alias");
    test_autocreate_playlist_alias();
#endif
    printf("================ SHUTDOWN ================\n");

    command_string("quit");
    while (wrap_wait_event()->event_id != MPV_EVENT_SHUTDOWN) {}

    return 0;
}
