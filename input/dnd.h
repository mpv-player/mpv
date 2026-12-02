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
#pragma once

#include "player/client.h"

void mp_dnd_init(mpv_handle *mpv);

// Load the files in the array of strings files, or add them as subtitles if
// they all have subtitle extensions. action is "replace", "append" or
// "insert-next".
void mp_load_files(mpv_handle *mpv, mpv_node *files, const char *action);
