#!/bin/bash
# kytyps5-run.sh: FSR 3.1.4 (Kyty) gets what HLX gets at the profile's composite (kyty_upscaler: HLX or fsr3): title-defaults'
# render preset and output, the shipped render preset patch, the HLX output sizes for the menu, and the HDR check (a
# profile without an HDR composite keeps the game's own TAA). Runs the real script with a fake kyty_emulator that keeps
# the environment it was started with, a test title (TEST00001), its title-defaults and a profile with a render preset
# patch and a composite. Checks for fsr3 and hlx_fsr4 from title-defaults (no HLX helper here, so hlx_fsr4 falls back to
# the game's own, as before), the game's own, fsr3 from the menu file, and fsr3 in HDR from title-defaults and from the
# env file (the player's choice, kept).
# Ghost of Yotei (PPSA26344, built-in profile): the menu's default preset is the one this start runs with (gaps.md G14).
# PPSA38500's test copy with FSR 3.1: the Render resolution line picks the startup preset (gaps.md G39).
# Usage: bash tools/kytyps5-native/tests/kyty-upscaler-test.sh [kytyps5-run.sh]   (default: the one beside tests/)
# Needs bash, python3, flock. Works in a temp dir; systemctl, systemd-run and xprop are stubs. Exit status 0 when every
# check passed.
set -u
SRC=${1:-$(cd "$(dirname "$0")/.." && pwd)/kytyps5-run.sh}
FAILS=0
ID=TEST00001
check() { # <name> <shell condition>
	if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; FAILS=$((FAILS + 1)); echo "     env:"; grep -E "KYTY_(UPSCAL|RENDER_PRESET|MENU_OUTPUT)" "$T/emu-env" 2> /dev/null | sed 's/^/     /'; fi
}
envv() { sed -n "s/^$1=//p" "$T/emu-env" 2> /dev/null; } # <name>: its value at the emulator's start ("" when unset)

# setup <title-defaults upscaler> <hdr 0|1> [env lines...]   (ID: the test title, TEST00001 unless set)
setup() {
	T=$(mktemp -d /tmp/kyty-upscaler-test.XXXXXX)
	C=$T/config/KytyPS5-Native
	mkdir -p "$T/bin/title-defaults" "$T/bin/title-profiles" "$T/stub" "$T/home" "$T/game/sce_sys" "$C/env" "$C/menu"
	cp -p "$SRC" "$T/bin/kytyps5-run.sh"
	printf '{"titleId": "%s", "contentVersion": "01.000.000"}\n' "$ID" > "$T/game/sce_sys/param.json"
	printf 'EBOOT' > "$T/game/eboot.bin"
	printf '{"upscaler": "%s", "upscale_preset": "performance", "upscale_output": "2560x1440"}\n' "$1" > "$T/bin/title-defaults/$ID.json"
	cat > "$T/bin/title-profiles/$ID-01.000.000.json" << EOF
{"schema": "kyty-upscaler-profile", "game": {"title_id": "$ID", "version": "01.000.000"},
 "runtime": {"taa": {"startup_render_presets": {"patch": "$ID-render-<preset>.json"},
                     "upscale_composite": {"shader_hash": "0123456789abcdef"}}}}
EOF
	for p in dlaa ultra_quality quality balanced performance ultra_performance; do
		printf '{"mods": []}\n' > "$T/bin/title-profiles/$ID-render-$p.json"
	done
	if [ $# -gt 2 ]; then printf '%s\n' "${@:3}" > "$C/env/$ID"; fi
	printf '#!/bin/bash\n[ "${1:-}" = --zar-cat ] && exit 1\nfor a; do [ "$a" = --game ] && env > %q; done\nexit 0\n' "$T/emu-env" > "$T/bin/kyty_emulator"
	printf '#!/bin/sh\ncase "$*" in *show*) echo 0 ;; esac\nexit 0\n' > "$T/stub/systemctl"
	printf '#!/bin/sh\nexit 0\n' > "$T/stub/systemd-run"
	printf '#!/bin/sh\necho "GAMESCOPE_DISPLAY_HDR_ENABLED(CARDINAL) = %s"\n' "$2" > "$T/stub/xprop"
	printf 'import sys\n' > "$T/bin/kytyps5-decky.py"
	chmod +x "$T/bin/kyty_emulator" "$T/stub/"*
}
run() {
	( cd "$T/bin" && exec env -i HOME="$T/home" PATH="$T/stub:$PATH" XDG_CONFIG_HOME="$T/config" XDG_DATA_HOME="$T/share" \
		XDG_RUNTIME_DIR="$T" GAMESCOPE_WAYLAND_DISPLAY=gamescope-test KYTYPS5_SCREEN=1920x1080 \
		./kytyps5-run.sh "$T/game" --keep-steam < /dev/null > "$T/out" 2>&1 )
}
patch_is() { [ "$(basename "$(envv KYTY_RENDER_PRESET_PATCH)")" = "$ID-render-$1.json" ]; }

echo "== title-defaults fsr3"
setup fsr3 0
run
check "started" '[ -s "$T/emu-env" ]'
check "upscaler fsr3" '[ "$(envv KYTY_UPSCALER)" = fsr3 ]'
check "title-defaults preset" '[ "$(envv KYTY_UPSCALE_PRESET)" = performance ]'
check "title-defaults output" '[ "$(envv KYTY_UPSCALE_OUTPUT)" = 1440 ]'
check "preset patch applied" 'patch_is performance'
check "HLX output sizes offered" '[ "$(envv KYTY_MENU_OUTPUT_HLX)" = 1800,1440 ]'
check "menu default preset" '[ "$(envv KYTY_MENU_RENDER_DEFAULT)" = performance ]'
rm -rf "$T"

echo "== title-defaults hlx_fsr4 without the HLX helper: the game's own (unchanged)"
setup hlx_fsr4 0
run
check "upscaler game" '[ "$(envv KYTY_UPSCALER)" = game ]'
check "no preset, no output, no patch" '[ -z "$(envv KYTY_UPSCALE_PRESET)$(envv KYTY_UPSCALE_OUTPUT)$(envv KYTY_RENDER_PRESET_PATCH)" ]'
check "fallback reported (G47)" '[ "$(envv KYTY_FALLBACKS)" = "upscaler|HLX FSR 4.1.2 Lite|Game'"'"'s own|no HLX helper (hlx/hlx_server.exe.so)" ]'
check "fallback notice" 'grep -q "^KYTY_NOTICE_TEXT=.*asked HLX FSR 4.1.2 Lite, running Game.s own: no HLX helper" "$T/emu-env"'
check "fallback logged" 'grep -rq "upscaler: asked HLX FSR 4.1.2 Lite, running Game.s own" "$T/out" "$T/share" 2> /dev/null'
check "the menu greys HLX: KYTY_HLX_MISSING" '[ "$(envv KYTY_HLX_MISSING)" = missing:hlx_helper ]'
rm -rf "$T"

echo "== no fallback: empty list (G47)"
setup fsr3 0
run
check "KYTY_FALLBACKS empty" '[ -z "$(envv KYTY_FALLBACKS)" ] && grep -q "^KYTY_FALLBACKS=$" "$T/emu-env"'
rm -rf "$T"

echo "== PSSR source on a game without a PSSR route, and output 1080 with FSR 3.1 (G47)"
setup fsr3 0 KYTY_IMAGE_SOURCE=pssr KYTY_UPSCALE_OUTPUT=1080
run
check "two fallbacks" '[ "$(envv KYTY_FALLBACKS | tr ";" "\n" | cut -d"|" -f1 | tr "\n" " ")" = "source output " ]'
check "PSSR to Standard" 'envv KYTY_FALLBACKS | grep -q "source|PSSR (as on PS5 Pro)|Standard|Kyty has no PSSR route"'
rm -rf "$T"

echo "== Dynamic preset with FSR 3.1 runs Quality, said (G47)"
setup fsr3 0 KYTY_UPSCALE_PRESET=dynamic
run
check "quality patch" 'patch_is quality'
check "said" 'envv KYTY_FALLBACKS | grep -q "^render|Dynamic (the game.s own)|Quality|FSR 3.1.4 (Kyty) needs a fixed render size"'
rm -rf "$T"

echo "== title-defaults game (unchanged)"
setup game 0
run
check "upscaler game" '[ "$(envv KYTY_UPSCALER)" = game ]'
check "no preset, no output, no patch" '[ -z "$(envv KYTY_UPSCALE_PRESET)$(envv KYTY_UPSCALE_OUTPUT)$(envv KYTY_RENDER_PRESET_PATCH)" ]'
rm -rf "$T"

echo "== menu file fsr3 over title-defaults game, with a preset of the player's"
setup game 0
printf 'KYTY_UPSCALER=fsr3\nKYTY_UPSCALE_PRESET=balanced\n' > "$C/menu/$ID"
run
check "upscaler fsr3" '[ "$(envv KYTY_UPSCALER)" = fsr3 ]'
check "player's preset patch" 'patch_is balanced'
check "title-defaults output" '[ "$(envv KYTY_UPSCALE_OUTPUT)" = 1440 ]'
rm -rf "$T"

echo "== the menu file's choice wins over the env file's line"
setup game 0
printf 'KYTY_UPSCALER=game\nKYTY_FLIP_RATE=1\n' >> "$C/env/$ID"
printf 'KYTY_UPSCALER=fsr3\n' > "$C/menu/$ID"
run
check "upscaler fsr3 (menu)" '[ "$(envv KYTY_UPSCALER)" = fsr3 ]'
check "flip rate 1 (env file, no menu line)" '[ "$(envv KYTY_FLIP_RATE)" = 1 ]'
check "no row greyed" '[ -z "$(envv KYTY_ENV_FILE_KEYS)" ]'
check "said in the log" 'grep -q "KYTY_UPSCALER=fsr3 from the menu file" "$T/share/KytyPS5-Native/logs/$ID.log"'
rm -rf "$T"

echo "== KYTYPS5_PIN keeps the env file's value, the row is greyed"
setup game 0
printf 'KYTY_UPSCALER=game\nKYTYPS5_PIN=KYTY_UPSCALER\n' >> "$C/env/$ID"
printf 'KYTY_UPSCALER=fsr3\nKYTY_FLIP_RATE=0\n' > "$C/menu/$ID"
run
check "upscaler game (pinned)" '[ "$(envv KYTY_UPSCALER)" = game ]'
check "flip rate 0 (menu, not pinned)" '[ "$(envv KYTY_FLIP_RATE)" = 0 ]'
check "greyed row named" '[ "$(envv KYTY_ENV_FILE_KEYS)" = KYTY_UPSCALER ]'
rm -rf "$T"

echo "== HDR, profile without an HDR composite: title-defaults fsr3 keeps the game's own TAA"
setup fsr3 1
run
check "HDR run" 'grep -q -- "--hdr" "$T/emu-env" 2> /dev/null || grep -q "no HDR composite" "$T/share/KytyPS5-Native/logs/$ID.log" 2> /dev/null'
check "upscaler game" '[ "$(envv KYTY_UPSCALER)" = game ]'
rm -rf "$T"

echo "== HDR, the env file's fsr3 (the player's): kept"
setup game 1 KYTY_UPSCALER=fsr3
run
check "upscaler fsr3" '[ "$(envv KYTY_UPSCALER)" = fsr3 ]'
rm -rf "$T"

echo "== Ghost of Yotei, the game's own upscaler: no preset runs, none shown"
ID=PPSA26344
setup game 0
run
check "no preset" '[ -z "$(envv KYTY_UPSCALE_PRESET)" ]'
check "menu default: the game's own" '[ -z "$(envv KYTY_MENU_RENDER_DEFAULT)" ]'
rm -rf "$T"

echo "== Ghost of Yotei, FSR 3.1 from the menu file: title-defaults' preset runs and is shown"
setup game 0
printf 'KYTY_UPSCALER=fsr3\n' > "$C/menu/$ID"
run
check "preset performance" '[ "$(envv KYTY_UPSCALE_PRESET)" = performance ]'
check "menu default performance" '[ "$(envv KYTY_MENU_RENDER_DEFAULT)" = performance ]'
rm -rf "$T"

echo "== Ghost of Yotei, the game's own with the player's preset: shown"
setup game 0 KYTY_UPSCALE_PRESET=balanced
run
check "menu default balanced" '[ "$(envv KYTY_MENU_RENDER_DEFAULT)" = balanced ]'
rm -rf "$T"
ID=TEST00001

echo "== PPSA38500 test copy, FSR 3.1: the Render resolution line picks the preset (G39)"
ID=PPSA38500
rr_case() { # <name> <expected preset> <env lines...>: title-defaults fsr3 (preset performance)
	local name=$1 want=$2
	shift 2
	setup fsr3 0 "$@"
	[ -n "${MENU:-}" ] && printf '%b' "$MENU" > "$C/menu/$ID"
	run
	check "$name: preset $want" '[ "$(envv KYTY_UPSCALE_PRESET)" = '"$want"' ] && patch_is '"$want"
	rm -rf "$T"
}
rr_case "game (env)" quality KYTY_RENDER_RESOLUTION=game
MENU='KYTY_RENDER_RESOLUTION=fixed:1300\n' rr_case "fixed:1300 (menu)" balanced
MENU='KYTY_RENDER_RESOLUTION=scale:75\n' rr_case "scale:75" performance
MENU='KYTY_RENDER_RESOLUTION=scale:50\n' rr_case "scale:50" ultra_performance
MENU='KYTY_RENDER_RESOLUTION=fixed:600\n' rr_case "fixed:600 (none below: the smallest)" ultra_performance
MENU='KYTY_RENDER_RESOLUTION=fixed:2160\nKYTY_UPSCALE_PRESET=performance\n' rr_case "menu preset gives way" dlaa
MENU='KYTY_RENDER_RESOLUTION=game,min:720\n' rr_case "game with a floor" quality
rr_case "env preset wins" balanced KYTY_RENDER_RESOLUTION=game KYTY_UPSCALE_PRESET=balanced
rr_case "no line: title-defaults" performance
setup game 0 KYTY_RENDER_RESOLUTION=game
run
check "game's own upscaler: no preset patch" '[ -z "$(envv KYTY_RENDER_PRESET_PATCH)" ]'
rm -rf "$T"
setup fsr3 0 KYTY_RENDER_RESOLUTION=game
run
check "player's preset flag" '[ "$(envv KYTY_RENDER_PRESET_PLAYER)" = 1 ]'
check "logged" 'grep -q "render preset quality from the Render resolution choice game" "$T/out" "$T/share/KytyPS5-Native/logs/$ID.log" 2> /dev/null'
rm -rf "$T"
ID=TEST00001

echo "== a profile not checked on this title ID (game.untested_title_ids): the menu marks it; others unmarked"
setup fsr3 0
run
check "checked profile: no mark" '[ -z "$(envv KYTY_MENU_PROFILE_UNTESTED)" ]'
sed -i 's/"version": "01.000.000"}/"version": "01.000.000", "title_ids": ["TEST00009", "'"$ID"'"], "untested_title_ids": ["'"$ID"'"]}/' "$T/bin/title-profiles/$ID-01.000.000.json"
run
check "untested ID: marked" '[ "$(envv KYTY_MENU_PROFILE_UNTESTED)" = 1 ]'
sed -i 's/"untested_title_ids": \["'"$ID"'"\]/"untested_title_ids": ["TEST00009"]/' "$T/bin/title-profiles/$ID-01.000.000.json"
run
check "another ID untested: not marked" '[ -z "$(envv KYTY_MENU_PROFILE_UNTESTED)" ]'
rm -rf "$T"

echo "== Demon's Souls EU (PPSA01342) with the shipped files: the PPSA01341 profile, marked, the route's hang fixes"
REPO=$(cd "$(dirname "$SRC")/../.." && pwd)
if [ -f "$REPO/beta/title-defaults/PPSA01342.json" ]; then
	ID=PPSA01342
	setup game 0
	rm -f "$T/bin/title-profiles/"*.json
	cp "$REPO/beta/title-profiles/PPSA01341-01.007.000-"*.json "$T/bin/title-profiles/"
	cp "$REPO/beta/title-defaults/PPSA01342.json" "$T/bin/title-defaults/"
	printf '{"titleId": "%s", "contentVersion": "01.007.000"}\n' "$ID" > "$T/game/sce_sys/param.json"
	run
	check "profile picked" 'basename "$(envv KYTY_UPSCALER_PROFILE)" | grep -q "^PPSA01341-01.007.000-"'
	check "marked untested" '[ "$(envv KYTY_MENU_PROFILE_UNTESTED)" = 1 ]'
	check "deferred free on" '[ "$(envv KYTY_HLX_DEFER_FREE)" = 1 ]'
	check "composite route on" '[ "$(envv KYTY_UPSCALER_RR_COMPOSITE)" = 1 ]'
	rm -rf "$T"
	ID=TEST00001
fi

echo "== ASTRO BOT EU (PPSA21567) with the shipped files: David's EU profile, marked, presets offered; a patch only for an executable that has its bytes"
if [ -f "$REPO/beta/title-defaults/PPSA21567.json" ]; then
	ID=PPSA21567
	setup game 0
	rm -f "$T/bin/title-profiles/"*.json
	cp "$REPO/beta/title-profiles/PPSA21567-"*.json "$T/bin/title-profiles/"
	cp "$REPO/beta/title-defaults/PPSA21567.json" "$T/bin/title-defaults/"
	printf '{"titleId": "%s", "contentVersion": "01.018.000"}\n' "$ID" > "$T/game/sce_sys/param.json"
	printf 'KYTY_UPSCALER=fsr3\n' > "$C/menu/$ID"
	run
	check "profile picked" 'basename "$(envv KYTY_UPSCALER_PROFILE)" | grep -q "^PPSA21567-01.018.000-"'
	check "marked untested" '[ "$(envv KYTY_MENU_PROFILE_UNTESTED)" = 1 ]'
	check "title-defaults preset" '[ "$(envv KYTY_UPSCALE_PRESET)" = performance ]'
	check "patch left out: its original bytes are not in this executable" '[ -z "$(envv KYTY_RENDER_PRESET_PATCH)" ]'
	check "every preset offered" '[ "$(envv KYTY_MENU_RENDER_PRESETS)" = dlaa,ultra_quality,quality,balanced,performance,ultra_performance ]'
	rm -rf "$T"
	ID=TEST00001
fi

echo "== Silksong (PPSA12544) with the shipped title-defaults: the player's output 1080 tells the game 1080 (no profile)"
if [ -f "$REPO/beta/title-defaults/PPSA12544.json" ]; then
	ID=PPSA12544
	setup game 0
	rm -f "$T/bin/title-profiles/"*.json
	cp "$REPO/beta/title-defaults/PPSA12544.json" "$T/bin/title-defaults/"
	run
	check "no line: 4K" '[ -z "$(envv KYTY_VIDEO_OUT_RESOLUTION)" ]'
	check "1080 offered" '[ "$(envv KYTY_MENU_OUTPUT_GAME)" = 1080 ]'
	printf 'KYTY_UPSCALE_OUTPUT=1080\n' > "$C/menu/$ID"
	run
	check "player's 1080: told 1080" '[ "$(envv KYTY_VIDEO_OUT_RESOLUTION)" = 1080 ]'
	rm -rf "$T"
	ID=TEST00001
fi

echo "fails: $FAILS"
[ "$FAILS" = 0 ]
