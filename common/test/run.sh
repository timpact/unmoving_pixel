#!/bin/sh
# Builds and runs the unit tests of common/, dash/app and core/app on the host.
#   sh common/test/run.sh
set -e
cd "$(dirname "$0")/../.."
out="${TMPDIR:-/tmp}/unmoving-pixel-tests"
mkdir -p "$out"
flags="-Wall -Wextra -std=c11 -fsanitize=address,undefined -I common/include"
cc $flags common/test/test_proto.c common/src/up_proto.c -o "$out/test_proto"
cc $flags common/test/test_lights.c common/src/up_lights.c -lm -o "$out/test_lights"
cc $flags common/test/test_preset.c -o "$out/test_preset"
cc $flags -I dash/app dash/app/test/test_measurement.c dash/app/measurement.c -o "$out/test_measurement"
cc $flags -I dash/app -I dash/ui dash/app/test/test_dash_state.c dash/app/dash_state.c dash/app/measurement.c -o "$out/test_dash_state"
python3 tools/gen_presets.py presets "$out/presets_builtin.c"
cc $flags -I dash/app -I dash/third_party/cjson dash/app/test/test_editor_api.c dash/app/editor_api.c \
    dash/app/preset_ram.c dash/third_party/cjson/cJSON.c "$out/presets_builtin.c" -Wno-deprecated-declarations -lm -o "$out/test_editor_api"
cc $flags -I dash/app -I dash/ui -I core/app -I dash/third_party/cjson dash/app/test/test_link.c dash/app/link.c \
    dash/app/preset_link.c dash/app/editor_api.c dash/app/preset_ram.c core/app/core_link.c common/src/up_proto.c \
    dash/third_party/cjson/cJSON.c "$out/presets_builtin.c" -Wno-deprecated-declarations -lm -o "$out/test_link"
cc $flags -I core/app core/app/test/test_odometer.c core/app/odometer.c -o "$out/test_odometer"
cc $flags -I core/app core/app/test/test_sk9822.c core/app/sk9822.c -o "$out/test_sk9822"
cc $flags -I core/app core/app/test/test_render.c core/app/render.c common/src/up_lights.c -lm -o "$out/test_render"
for t in test_proto test_lights test_preset test_measurement test_dash_state test_editor_api test_link test_odometer test_sk9822 test_render; do
    "$out/$t"
done
