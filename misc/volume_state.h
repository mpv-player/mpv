#pragma once

#include <stdbool.h>

bool mp_parse_volume_state_line(const char *line, double *out_volume);
