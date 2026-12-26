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

static void step(void)
{
    double old, pos;
    get_property("time-pos", MPV_FORMAT_DOUBLE, &old);
    command_string("frame-step");
    do {
        wrap_wait_event();
        get_property("time-pos", MPV_FORMAT_DOUBLE, &pos);
    } while (pos == old);
}

// Play sub_redecode.ass, and create the track again for each frame. None of them
// is exactly at the start or end of a line because of the delay.
static void test_delay(double delay)
{
    char value[20];
    snprintf(value, sizeof(value), "%g", delay);
    set_property_string("sub-delay", value);
    command_string("seek 0 absolute+exact");
    while (wrap_wait_event()->event_id != MPV_EVENT_PLAYBACK_RESTART) {}

    for (int n = 0; n < 48; n++) {
        double pos;
        get_property("time-pos", MPV_FORMAT_DOUBLE, &pos);
        double pts = pos - delay;
        char expect[20];
        snprintf(expect, sizeof(expect), "%s%s%s%s",
                 pts > 0 && pts < 1.6 ? "Sign" : "", pts > 0.3 && pts < 0.9 ? "\nA" : "",
                 pts > 0.6 && pts < 1.2 ? "\nB" : "", pts > 1.3 && pts < 1.5 ? "\nC" : "");
        printf("delay %g, position %g\n", delay, pos);
        check_string("sub-text", expect);
        set_property_string("sub-ass-style-overrides", n % 2 ? "Bold=1" : "Bold=0");
        check_string("sub-text", expect);
        step();
    }
}

int main(int argc, char *argv[])
{
    if (argc < 2)
        return 1;

    ctx = mpv_create();
    if (!ctx)
        return 1;

    atexit(exit_cleanup);

    set_property_string("pause", "yes");
    set_property_string("sid", "1");
    initialize();
    // So that there is an event for each frame
    mpv_observe_property(ctx, 0, "time-pos", MPV_FORMAT_NONE);
    reload_file(argv[1]);
    while (wrap_wait_event()->event_id != MPV_EVENT_PLAYBACK_RESTART) {}

    test_delay(0.01);
    test_delay(0.51);
    test_delay(-0.29);

    command_string("quit");
    while (wrap_wait_event()->event_id != MPV_EVENT_SHUTDOWN) {}

    return 0;
}
