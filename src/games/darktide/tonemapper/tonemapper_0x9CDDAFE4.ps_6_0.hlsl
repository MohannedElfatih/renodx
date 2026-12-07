#define TONEMAPPER_ENVIRONMENT_VERSION 114
#define TONEMAPPER_LAYOUT_MINIMAL_COLOR_FILTER
#define TONEMAPPER_USE_COLOR_FILTER 1
// This permutation omits global_viewport, shifting the vanilla cbuffers down one slot.
#define TONEMAPPER_ENVIRONMENT_REGISTER b0
#define TONEMAPPER_CONSTANTS_REGISTER b1

#include "tonemapper.hlsl"
