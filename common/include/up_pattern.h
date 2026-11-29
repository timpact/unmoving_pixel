/*
 * Pattern presets (ADR 0011): list of segments with hard edges, repeated along
 * the ground. Shared by core and dash. The segment type and the preset
 * categories are part of the protocol (up_proto.h).
 */
#ifndef UP_PATTERN_H
#define UP_PATTERN_H

#include <stdint.h>

#include "up_proto.h"

#define UP_PATTERN_MAX_SEGMENTS 2048
#define UP_SEGMENT_MIN_CM       1
#define UP_SEGMENT_MAX_CM       65535

/* Overlay fades: together at most the maximum main part length (ADR 0012, 0018) */
#define UP_OVERLAY_FADE_MAX_MM 1000

#endif /* UP_PATTERN_H */
