#!/usr/bin/env bash
# Host C tests only (same commands as tools/validate.sh, without repo/doc lint).
set -euo pipefail
cd "$(dirname "$0")/.."
td=$(mktemp -d /tmp/hosttests.XXXXXX)
CC=${CC:-cc}
ok=0
run() { echo "== $1"; shift; "$@"; ok=$((ok+1)); }

run ui_pixel_math $CC -std=c11 -Wall -Wextra -Werror -Imain tests/test_ui_pixel_math.c main/ui_pixel_math.c -o $td/t1
$td/t1
run demo_navigation $CC -std=c11 -Wall -Wextra -Werror -Imain tests/test_demo_navigation.c main/demo_navigation.c -o $td/t2
$td/t2
run key_guard $CC -std=c11 -Wall -Wextra -Werror -Imain tests/test_key_guard.c -o $td/t3
$td/t3
run qwen_rt_core $CC -std=c11 -Wall -Wextra -Werror -Imain tests/test_qwen_rt_core.c -o $td/t4 -lm
$td/t4
run chat_meta_scan $CC -std=c11 -Wall -Wextra -Werror -Imain tests/test_chat_meta_scan.c -o $td/t5
$td/t5
run mimo_stream_parse $CC -std=c11 -Wall -Wextra -Werror -Imain tests/test_mimo_stream_parse.c -o $td/t6
$td/t6
run sf_chain $CC -std=c11 -Wall -Wextra -Werror -Imain tests/test_sf_chain.c -o $td/t7
$td/t7
run mimo_play_gate $CC -std=c11 -Wall -Wextra -Werror -Imain tests/test_mimo_play_gate.c -o $td/t8
$td/t8
run mimo_playback_sim $CC -std=c11 -Wall -Wextra -Werror -Imain tests/test_mimo_playback_sim.c -o $td/t9
$td/t9
run mimo_flash_ring $CC -std=c11 -Wall -Wextra -Werror -Imain tests/test_mimo_flash_ring.c -o $td/t10
$td/t10
run mimo_rate_stretch $CC -std=c11 -Wall -Wextra -Werror -Imain tests/test_mimo_rate_stretch.c -o $td/t11
$td/t11
run magpie_chain $CC -std=c11 -Wall -Wextra -Werror -Imain tests/test_magpie_chain.c -o $td/t13
$td/t13
run bsp_display_rounding $CC -std=c11 -Wall -Wextra -Werror -Icomponents/bsp/src tests/test_bsp_display_rounding.c components/bsp/src/bsp_display_rounding.c -o $td/t14
$td/t14
run bsp_es8311_sleep_check $CC -std=c11 -Wall -Wextra -Werror -Icomponents/bsp/src tests/test_bsp_es8311_sleep_check.c components/bsp/src/bsp_es8311_sleep_check.c -o $td/t15
$td/t15
run bsp_battery $CC -std=c11 -Wall -Wextra -Werror -Itests/battery_stubs -Itests/bsp_stubs -Icomponents/bsp/include tests/test_bsp_battery.c -o $td/t16
$td/t16
run bsp_button $CC -std=c11 -Wall -Wextra -Werror -Itests/bsp_stubs -Icomponents/bsp/include tests/test_bsp_button.c -o $td/t17
$td/t17
run bsp_lvgl_init $CC -std=c11 -Wall -Wextra -Werror -Itests/bsp_stubs -Icomponents/bsp/include tests/test_bsp_lvgl_init.c components/bsp/src/bsp_display_rounding.c -o $td/t18
$td/t18
run bsp_audio_recovery $CC -std=c11 -Wall -Wextra -Werror -Itests/audio_stubs -Icomponents/bsp/include -Icomponents/bsp/src tests/test_bsp_audio_recovery.c components/bsp/src/bsp_es8311_sleep_check.c -o $td/t19
$td/t19
run mem $CC -std=c11 -Wall -Wextra -Werror -Imain tests/test_mem.c main/mem.c -o $td/t22
$td/t22
for demo in audio low_power ble wifi; do
  defs=()
  [ "$demo" = ble ] && defs=(-DCONFIG_BT_ENABLED=1)
  run demo_$demo $CC -std=c11 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -Itests/demo_stubs -Imain tests/test_demo_${demo}_runtime.c "${defs[@]}" -Wl,--gc-sections -o $td/t_$demo
  $td/t_$demo
done
PYTHONDONTWRITEBYTECODE=1 python3 tests/test_battery_profile.py
PYTHONDONTWRITEBYTECODE=1 python3 tests/test_deep_sleep_contract.py
PYTHONDONTWRITEBYTECODE=1 python3 tests/test_key_wake_contract.py
PYTHONDONTWRITEBYTECODE=1 python3 tests/test_verify_firmware.py
PYTHONDONTWRITEBYTECODE=1 python3 tests/test_archive_firmware.py
PYTHONDONTWRITEBYTECODE=1 python3 tests/test_install_passport_skills.py
rm -rf "$td"
echo "HOST TESTS PASS ($ok C binaries + python checks)"
