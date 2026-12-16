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

// Temporary output file
static const char *out_path;

static void cleanup(void)
{
    exit_cleanup();
    if (out_path && *out_path)
        unlink(out_path);
}

// Play an audio-only file to ao_pcm and check that exactly the expected
// number of samples was written, i.e. the encoder delay and padding were
// trimmed.
static void test_audio_padding(const char *path, int64_t expect)
{
    set_property_string("ao", "pcm");
    set_property_string("ao-pcm-file", out_path);
    set_property_string("ao-pcm-waveheader", "no");
    set_property_string("audio-format", "s16");
    set_property_string("audio-channels", "mono");

    reload_file(path);
    while (wrap_wait_event()->event_id != MPV_EVENT_END_FILE) {}

    // Make sure the AO is closed and the output is flushed.
    command_string("quit");
    while (wrap_wait_event()->event_id != MPV_EVENT_SHUTDOWN) {}
    exit_cleanup();

    FILE *fp = fopen(out_path, "rb");
    if (!fp)
        fail("could not open output file\n");
    fseek(fp, 0, SEEK_END);
    int64_t samples = ftell(fp) / 2;
    fclose(fp);

    if (samples != expect)
        fail("expected %" PRId64 " samples but got %" PRId64 "!\n", expect, samples);
}

int main(int argc, char *argv[])
{
    if (argc != 4)
        return 1;

    ctx = mpv_create();
    if (!ctx)
        return 1;

    atexit(cleanup);

    out_path = temp_path();
    initialize();

    const char *fmt = "================ TEST: %s %s ================\n";
    printf(fmt, "test_audio_padding", argv[1]);
    test_audio_padding(argv[2], strtoll(argv[3], NULL, 10));
    printf("================ SHUTDOWN ================\n");

    return 0;
}
