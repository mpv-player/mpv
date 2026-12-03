#include <errno.h>
#include <math.h>
#include <stdlib.h>

#include "misc/volume_state.h"

bool mp_parse_volume_state_line(const char *line, double *out_volume)
{
    if (!line || !out_volume)
        return false;

    errno = 0;
    char *end = NULL;
    double volume = strtod(line, &end);

    if (end == line || *end != '\0' || errno == ERANGE ||
        !isfinite(volume) || volume < 0 || volume > 1000)
        return false;

    *out_volume = volume;
    return true;
}
