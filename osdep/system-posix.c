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

#include "mpv_talloc.h"
#include "osdep/system.h"

char *mp_get_system_version(void *talloc_ctx)
{
    return talloc_strdup(talloc_ctx, "");
}

const char *mp_get_issue_template(void)
{
    return "2_bug_report_linux.yml";
}

char *mp_get_other_information(void *talloc_ctx)
{
    char *version = mp_get_system_version(NULL);
    char *res = talloc_asprintf(talloc_ctx,
        "- Linux version: %s\n"
        "- Kernel Version:\n"
        "- GPU Model:\n"
        "- Mesa/GPU Driver Version:\n"
        "- Window Manager and Version:\n"
        "- Source of mpv:\n"
        "- Latest known working version:\n"
        "- Issue started after the following happened:",
        version);
    talloc_free(version);
    return res;
}
