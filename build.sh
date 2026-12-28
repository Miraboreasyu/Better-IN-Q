#!/bin/sh
# 用 w64devkit (MinGW-w64) 构建。  sh build.sh [dll|test|all]   默认 all
# 可通过 MINGW_BIN 覆盖工具链路径（未设时沿用当前 PATH）。
set -e
if [ -n "${MINGW_BIN:-}" ] && [ -d "$MINGW_BIN" ]; then
    export PATH="$MINGW_BIN:$PATH"
fi
cd "$(dirname "$0")"
mkdir -p out/obj
WHAT="${1:-all}"
BUILD_SHA="$(git rev-parse --short=7 HEAD 2>/dev/null || true)"
case "$BUILD_SHA" in
    *[!0-9a-fA-F]*|??????|?????|????|???|??|?) BUILD_SHA="" ;;
esac
printf '#pragma once\n#define BIQ_BUILD_SHA "%s"\n' "$BUILD_SHA" > out/obj/build_info.h
COMMON="-O2 -std=c++17 -static -static-libgcc -static-libstdc++ -Wall -Wno-unused-function -Iout/obj"
IM=third_party/imgui
MH=third_party/mhw_hook
WINLIBS="-lkernel32 -luser32 -lgdi32 -lshell32 -lole32 -luuid -ldinput8 -ldxguid -ladvapi32 -lwinhttp"
D3DLIBS="-ld3d11 -ld3dcompiler -ldxgi -ldwmapi -limm32"

# ImGui 本体和三个后端只在源码变了时重编
imgui_objs() {
    for f in imgui imgui_draw imgui_tables imgui_widgets; do
        [ out/obj/$f.o -nt $IM/$f.cpp ] || g++ -c -O2 -std=c++17 -I$IM -o out/obj/$f.o $IM/$f.cpp
    done
    for f in imgui_impl_dx11 imgui_impl_dx12 imgui_impl_win32; do
        # WIDL_EXPLICIT_AGGREGATE_RETURNS：让 MinGW 的 d3d12.h 按 COM 的规矩返回结构体（见 src/overlay.cpp 开头）
        [ out/obj/$f.o -nt $IM/backends/$f.cpp ] || g++ -c -O2 -std=c++17 -DWIDL_EXPLICIT_AGGREGATE_RETURNS -I$IM -o out/obj/$f.o $IM/backends/$f.cpp
    done
}

IMGUI_CORE="out/obj/imgui.o out/obj/imgui_draw.o out/obj/imgui_tables.o out/obj/imgui_widgets.o"
IMGUI_ALL="$IMGUI_CORE out/obj/imgui_impl_dx11.o out/obj/imgui_impl_dx12.o out/obj/imgui_impl_win32.o"

mhw_hook_objs() {
    for f in memory ctx_hook relay; do
        [ out/obj/mhw_hook_$f.o -nt $MH/src/$f.cpp ] || g++ -c -O2 -std=c++17 -I$MH/include -o out/obj/mhw_hook_$f.o $MH/src/$f.cpp
    done
}
MHW_HOOK_OBJS="out/obj/mhw_hook_memory.o out/obj/mhw_hook_ctx_hook.o out/obj/mhw_hook_relay.o"

if [ "$WHAT" = "dll" ] || [ "$WHAT" = "all" ]; then
    echo "==> BetterINQ.dll"
    imgui_objs
    mhw_hook_objs
    g++ -shared $COMMON -s -I$IM -I$MH/include -Iinclude -Isrc -o out/BetterINQ.dll \
        src/main.cpp src/inq.cpp src/api.cpp src/hook.cpp src/config.cpp src/input.cpp src/log.cpp \
        src/ui.cpp src/gamedata.cpp src/overlay.cpp src/padfilter.cpp src/cursorfilter.cpp \
        src/kbdfilter.cpp src/dinfilter.cpp src/hdr.cpp src/inqimport.cpp src/profile.cpp \
        src/hangdump.cpp src/settings_transfer.cpp src/canteen_rules.cpp src/palico_rules.cpp \
        src/palico_memory.cpp src/palico_apply.cpp src/audio_fix.cpp src/update_checker.cpp src/i18n.cpp \
        $MHW_HOOK_OBJS $IMGUI_ALL $D3DLIBS $WINLIBS
    ls -l out/BetterINQ.dll
fi

if [ "$WHAT" = "test" ] || [ "$WHAT" = "all" ]; then
    echo "==> tests"
    imgui_objs
    mhw_hook_objs
    g++ $COMMON -I$MH/include -Isrc -o out/hook_test.exe tests/hook_test.cpp src/hook.cpp $MHW_HOOK_OBJS $WINLIBS
    g++ $COMMON -Isrc -o out/gamedata_test.exe tests/gamedata_test.cpp src/gamedata.cpp src/i18n.cpp $WINLIBS
    g++ $COMMON -I$MH/include -Isrc -o out/config_test.exe tests/config_test.cpp src/config.cpp src/input.cpp src/padfilter.cpp src/hook.cpp src/log.cpp src/i18n.cpp $MHW_HOOK_OBJS $WINLIBS
    g++ $COMMON -I$MH/include -Isrc -o out/cursor_test.exe tests/cursor_test.cpp src/cursorfilter.cpp src/hook.cpp src/log.cpp src/i18n.cpp $MHW_HOOK_OBJS $WINLIBS
    g++ $COMMON -Isrc -o out/profile_test.exe tests/profile_test.cpp src/profile.cpp src/log.cpp src/i18n.cpp $WINLIBS
    g++ $COMMON -Isrc -o out/inqimport_test.exe tests/inqimport_test.cpp src/inqimport.cpp src/config.cpp src/i18n.cpp src/log.cpp $WINLIBS
    g++ $COMMON -I$IM -Isrc -o out/hdr_test.exe tests/hdr_test.cpp src/hdr.cpp src/log.cpp src/i18n.cpp $D3DLIBS $WINLIBS
    g++ $COMMON -I$MH/include -Isrc -o out/kbdfilter_test.exe tests/kbdfilter_test.cpp src/kbdfilter.cpp src/hook.cpp src/log.cpp src/i18n.cpp $MHW_HOOK_OBJS $WINLIBS
    g++ $COMMON -I$MH/include -Isrc -o out/dinfilter_test.exe tests/dinfilter_test.cpp src/dinfilter.cpp src/hook.cpp src/log.cpp src/i18n.cpp $MHW_HOOK_OBJS $WINLIBS
    g++ $COMMON -I$IM -I$MH/include -Isrc -o out/ui_nav_test.exe tests/ui_nav_test.cpp src/ui.cpp src/gamedata.cpp src/config.cpp src/input.cpp \
        src/padfilter.cpp src/hook.cpp src/log.cpp src/i18n.cpp src/canteen_rules.cpp src/palico_apply.cpp src/palico_memory.cpp src/palico_rules.cpp \
        $MHW_HOOK_OBJS $IMGUI_CORE out/obj/imgui_impl_dx11.o -ld3d11 -ld3dcompiler $WINLIBS
    g++ $COMMON -municode -I$IM -I$MH/include -Isrc -o out/overlay_test.exe tests/overlay_test.cpp \
        src/overlay.cpp src/hdr.cpp src/padfilter.cpp src/ui.cpp src/gamedata.cpp src/config.cpp src/input.cpp src/log.cpp src/hook.cpp src/i18n.cpp src/canteen_rules.cpp \
        $MHW_HOOK_OBJS $IMGUI_ALL $D3DLIBS $WINLIBS -lwindowscodecs -lxinput
    g++ $COMMON -municode -I$IM -I$MH/include -Isrc -o out/overlay_dx12_test.exe tests/overlay_dx12_test.cpp \
        src/hdr.cpp src/ui.cpp src/gamedata.cpp src/config.cpp src/input.cpp src/padfilter.cpp src/log.cpp src/hook.cpp src/i18n.cpp src/canteen_rules.cpp \
        $MHW_HOOK_OBJS $IMGUI_ALL -ld3d12 $D3DLIBS $WINLIBS -lwindowscodecs
    g++ $COMMON -I$IM -Isrc -o out/window_chain_test.exe tests/window_chain_test.cpp src/hdr.cpp src/log.cpp src/i18n.cpp src/hangdump.cpp \
        $IMGUI_ALL -ld3d12 $D3DLIBS $WINLIBS
    g++ $COMMON -I$IM -Isrc -o out/ime_test.exe tests/ime_test.cpp src/hdr.cpp src/log.cpp src/i18n.cpp \
        $IMGUI_ALL -ld3d12 $D3DLIBS $WINLIBS
    g++ $COMMON -Isrc -o out/runtime_state_test.exe tests/runtime_state_test.cpp
    g++ $COMMON -I$MH/include -Isrc -o out/inq_equip_apply_test.exe tests/inq_equip_apply_test.cpp src/config.cpp src/gamedata.cpp src/i18n.cpp src/hook.cpp src/canteen_rules.cpp src/palico_apply.cpp src/palico_memory.cpp src/palico_rules.cpp $MHW_HOOK_OBJS $WINLIBS
    g++ $COMMON -I$IM -Isrc -o out/panel_gamepad_gate_test.exe tests/panel_gamepad_gate_test.cpp $IMGUI_CORE $WINLIBS
    g++ $COMMON -Isrc -o out/restart_watchdog_test.exe tests/restart_watchdog_test.cpp
    g++ $COMMON -I$MH/include -Isrc -o out/inq_restart_watchdog_test.exe tests/inq_restart_watchdog_test.cpp src/config.cpp src/gamedata.cpp src/i18n.cpp src/hook.cpp src/canteen_rules.cpp src/palico_apply.cpp src/palico_memory.cpp src/palico_rules.cpp $MHW_HOOK_OBJS $WINLIBS
    g++ $COMMON -I$MH/include -Isrc -o out/inq_network_error_test.exe tests/inq_network_error_test.cpp src/config.cpp src/gamedata.cpp src/i18n.cpp src/hook.cpp src/canteen_rules.cpp src/palico_apply.cpp src/palico_memory.cpp src/palico_rules.cpp $MHW_HOOK_OBJS $WINLIBS
    g++ $COMMON -Isrc -o out/settings_transfer_test.exe tests/settings_transfer_test.cpp src/settings_transfer.cpp src/config.cpp src/profile.cpp src/gamedata.cpp src/i18n.cpp src/log.cpp $WINLIBS
    g++ $COMMON -Isrc -o out/chat_once_test.exe tests/chat_once_test.cpp tests/chat_once_other.cpp
    g++ $COMMON -Isrc -o out/canteen_rules_test.exe tests/canteen_rules_test.cpp src/canteen_rules.cpp
    g++ $COMMON -Isrc -o out/earfix_test.exe tests/earfix_test.cpp
    g++ $COMMON -Isrc -o out/update_checker_test.exe tests/update_checker_test.cpp src/update_checker.cpp $WINLIBS
    g++ -shared $COMMON -DBIQ_UPDATE_TEST_DLL -Isrc -o out/update_checker_fixture.dll tests/update_checker_exit_test.cpp $WINLIBS
    g++ $COMMON -o out/update_checker_exit_test.exe tests/update_checker_exit_test.cpp
    g++ $COMMON -Isrc -o out/palico_rules_test.exe tests/palico_rules_test.cpp src/palico_rules.cpp
    g++ $COMMON -Isrc -o out/palico_memory_test.exe tests/palico_memory_test.cpp src/palico_memory.cpp
    g++ $COMMON -I$MH/include -Isrc -o out/palico_apply_test.exe tests/palico_apply_test.cpp src/palico_apply.cpp src/palico_memory.cpp src/palico_rules.cpp src/hook.cpp $MHW_HOOK_OBJS
    g++ $COMMON -I$MH/include -Isrc -o out/palico_loadout_call_test.exe tests/palico_loadout_call_test.cpp src/palico_memory.cpp src/palico_rules.cpp src/hook.cpp $MHW_HOOK_OBJS
    g++ $COMMON -Iinclude -Isrc -o out/api_test.exe tests/api_test.cpp src/api.cpp src/config.cpp src/gamedata.cpp src/log.cpp src/i18n.cpp src/settings_transfer.cpp src/profile.cpp $WINLIBS

    for t in hook_test gamedata_test config_test cursor_test kbdfilter_test hdr_test profile_test inqimport_test \
             dinfilter_test ui_nav_test window_chain_test ime_test runtime_state_test restart_watchdog_test \
             inq_restart_watchdog_test inq_network_error_test inq_equip_apply_test panel_gamepad_gate_test settings_transfer_test \
             chat_once_test canteen_rules_test earfix_test update_checker_test update_checker_exit_test palico_rules_test palico_memory_test palico_apply_test \
             palico_loadout_call_test api_test; do
        ./out/$t.exe
    done
    OUT_WIN="$(cygpath -w "$PWD/out" 2>/dev/null || echo "$PWD/out")"
    ./out/overlay_test.exe "$OUT_WIN"
    ./out/overlay_dx12_test.exe "$OUT_WIN"
fi
