#!/usr/bin/env bash
# Shared native builds reserve and verify their graphics VMID before title GPU work.
# Enabled in the backend for every game; no per-title or experimental environment switch.
# All previous binary experiments remain available only through the Fast profile.
# The upstream path removes unrelated SharpEmu/BC-250 experiment overrides.
set -euo pipefail
bundle_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
beta_data="${KYTYPS5_DATA_ROOT:?}"

mode="${KYTY_NATIVE_GPU_PM4_MODE:-upstream}"
runtime_backend="${KYTYPS5_RUNTIME_BACKEND:-dmoraza}"
runtime_preset="${KYTYPS5_RUNTIME_PRESET:-dmoraza}"
runtime_overrides="${KYTYPS5_RUNTIME_OVERRIDES:-}"
trainer_opt_in="${KYTYPS5_BASIC_MENU:-0}"
unset KYTY_EXPERIMENTAL_BASIC_MENU_PRX KYTY_EXPERIMENTAL_BASIC_MENU_START


dry_run="${KYTY_EMULATOR_SELECTOR_DRY_RUN:-0}"
# Presentation-only choice from the SharpEmu frontend. Never applied to the
# native renderer itself; only the host Vulkan presentation layer.
fg_mode="${KYTY_SHARP_FG_MODE:-off}"
scream_requested="${KYTY_DEMONS_SCREAM_ASSERT_RECOVERY:-0}"
scream_title="${KYTY_BC250_TITLE_ID:-}"
user_spin_pacer="${KYTY_NATIVE_GPU_SPIN_PACER:-}"
user_pops_sleep="${KYTY_NATIVE_GPU_POPS_SLEEP:-}"
user_hlx_despeckle="${KYTY_HLX_DESPECKLE:-}"
user_amm_apr_order="${KYTY_AMM_APR_ORDER:-}"
# Retain explicit candidate settings across the legacy environment strip.
declare -A candidate_overrides=()
for name in KYTY_HLX_GLINT_RANK KYTY_HLX_DESPECKLE KYTY_FLIP_AHEAD KYTY_FLIP_RATE KYTY_LOG_STREAMING_TIMING \
            KYTY_APR_ONE_POLLER KYTY_NATIVE_GPU_HANDLES_CACHE KYTY_NATIVE_GPU_STREAM_SLICE_DW \
            KYTY_NATIVE_GPU_STREAM_SLICE_WORK KYTY_NATIVE_GPU_STREAM_SLICE_MS10 KYTY_NATIVE_GPU_STREAM_YIELD \
            KYTY_NATIVE_GPU_CTX_PRIORITY \
            KYTY_PAD_TRACKPADS KYTY_PAD_FOLLOW KYTY_PAD_FOLLOW_IDLE_MS KYTY_PAD_HAPTIC_RUMBLE \
            KYTY_STEAM_GRIP_HAPTICS KYTY_STEAM_GRIP_GAIN KYTY_AVPLAYER_CONVERT KYTY_AVPLAYER_TRIM \
            KYTY_AVPLAYER_THREADS KYTY_AVPLAYER_THREAD_PRIO KYTY_AVPLAYER_DROP KYTY_AVPLAYER_STATS; do
    if [[ -v "$name" ]]; then candidate_overrides["$name"]="${!name}"; fi
done
unset KYTY_FLIP_RATE
# Capture before the legacy renderer override strip.
menu_settings="${KYTYPS5_MENU_SETTINGS:-}"
graphics_settings="${KYTYPS5_GRAPHICS_SETTINGS:-}"
graphics_smoke="${KYTY_GRAPHICS_SMOKE_TEST:-}"
telemetry_log="${KYTY_TELEMETRY_LOG:-}"
frame_times="${KYTY_FRAME_TIMES:-}"
hlx_timing="${KYTY_HLX_TIMING:-}"
native_gpu_ctl="${KYTY_NATIVE_GPU_CTL:-}"
upscaler_stall="${KYTY_NATIVE_UPSCALER_STALL:-}"
vblank_lead_ms="${KYTY_VBLANK_LEAD_MS:-}"
user_vrr="${KYTY_VRR:-}"
kfd_flush_on_map="${KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP:-}"
atomic_align="${KYTY_NATIVE_GPU_ATOMIC_ALIGN:-}"
thread_layout="${KYTY_THREAD_LAYOUT:-}"
thread_rt="${KYTY_THREAD_RT:-}"
amm_va_batch="${KYTY_AMM_VA_BATCH:-}"
amm_u1="${KYTY_AMM_U1:-}"
amm_demote="${KYTY_AMM_DEMOTE:-}"
amm_resident_pack="${KYTY_AMM_RESIDENT_PACK:-}"
kept_remap="${KYTY_NATIVE_GPU_KEPT_REMAP:-}"
zswap_policy_env="${KYTYPS5_ZSWAP_SHRINKER-}"
unset KYTYPS5_ZSWAP_SHRINKER
jitter32="${KYTY_GTA_JITTER32:-1}"
fg_edge="${KYTY_FRAMEGEN_EDGE:-1}"
fg_local="${KYTY_FRAMEGEN_LOCAL:-0.5,0.10,0.30}"
fg_timing="${KYTY_FRAMEGEN_TIMING:-0}"
fg_pg="${KYTY_FRAMEGEN_PG:-1}"
fg_steady="${KYTY_FRAMEGEN_STEADY:-1}"
apr_lookahead="${KYTY_APR_LOOKAHEAD:-2}"
apr_fadvise="${KYTY_APR_FADVISE:-random}"
case "$apr_lookahead" in 0|1|2|3) ;; *) apr_lookahead=2 ;; esac
case "$apr_fadvise" in normal|random|sequential) ;; *) apr_fadvise=random ;; esac
unmap_requested="${KYTYPS5_UNMAP_BATCH:-1}"
unmap_explicit="${KYTYPS5_UNMAP_BATCH+set}"
ab_trace="${KYTYPS5_UNMAP_AB_TRACE:-0}"
audio_test="${KYTY_BC250_AUDIO_TEST:-off}"
audio_binary="$bundle_root/emulator/kyty_emulator_audio"
case "$fg_mode" in off|fixed|adaptive) ;; *) fg_mode=off ;; esac
unset KYTY_SHARP_FG_MODE
# Native upscaler build (copy of the selector for the upscaling frontend build): captured before the KYTY_* strip.
up_build="${KYTY_NATIVE_UPSCALER_BUILD:-0}"; up_kind="${KYTY_UPSCALER:-game}"; up_preset="${KYTY_UPSCALE_PRESET:-dynamic}"
up_output="${KYTY_UPSCALE_OUTPUT:-}"; case "$up_output" in 1800|1440|1080) ;; *) up_output= ;; esac
up_fg="${KYTY_FRAMEGEN:-}"; case "$up_fg" in off|fsr3|fsr3_dynamic|auto) ;; *) up_fg= ;; esac
case "$up_kind" in auto|game|hlx_fsr4|hlx_dlss_e) ;; *) up_kind=game ;; esac
unset KYTY_NATIVE_UPSCALER_BUILD KYTY_UPSCALER KYTY_UPSCALE_PRESET KYTY_UPSCALE_OUTPUT KYTY_FRAMEGEN KYTY_RENDER_PRESET_PATCH
# The validated copy (development builds use other names, so they never change what the launcher runs).
upscaler_binary="$bundle_root/emulator/kyty_emulator_native_upscaler"
unset ENABLE_LSFGVK ENABLE_LSFGVK_EXPERIMENTAL LSFGVK_CONFIG LSFGVK_PROFILE LSFGVK_ENV
unset VK_ADD_IMPLICIT_LAYER_PATH
# Presentation settings are opt-in for each launch, including inherited MAKO settings.
while IFS= read -r name; do
    case "$name" in MAKO_*|ENABLE_MAKO*|DISABLE_MAKO*) unset "$name" ;; esac
done < <(compgen -e)
export DISABLE_MAKO=1 DISABLE_MAKO_SPATIAL_SCALING=1
export DISABLE_LSFGVK=1 DISABLE_LSFGVK_EXPERIMENTAL=1

upstream="$bundle_root/emulator/kyty_emulator_native"
# Helix routes: which backend (decided per game once the title is known, below).
legacy_request="${KYTYPS5_LEGACY_UPSCALER_BACKEND:-}"
legacy_upscaler=0
upstream_data="$beta_data/runtime"
upstream_guard="$bundle_root/emulator/kyty_emulator_guard"
safe="$bundle_root/emulator/kyty_emulator_fast"
safe_guard="$bundle_root/emulator/kyty_emulator_fast_guard"

if [[ "$mode" == "upstream" ]]; then
    # The earlier selector silently fell back to an old Demon\'s Souls renderer.
    # NEVER make that substitution in this clean upstream profile.
    selected="$upstream"
    # Demon's Souls' Scream assertion recovery is part of the main backends now (loader/demonsScreamRecovery.h): it
    # runs on them with the newest fixes, armed by the variables below. The separate guard build stays only for the
    # dialogue audio test.
    if [[ "$scream_title" == "PPSA01341" && "$scream_requested" == "1" && "$audio_test" == "dialogue" ]]; then
        selected="$audio_binary"
    fi

    # The custom SharpEmu bridge currently exports KFD=0, partial GEM residency,
    # skip-shader controls, and other experiments. NONE are allowed to reach the
    # native backend. The game's native GPU path selects its own defaults.
    while IFS= read -r name; do
        case "$name" in
            KYTY_*|ENABLE_LSFGVK|LSFGVK_*) unset "$name" ;;
        esac
    done < <(compgen -e)
    if [[ "$scream_title" == "PPSA01341" && "$scream_requested" == "1" ]]; then
        export KYTY_DEMONS_SCREAM_ASSERT_RECOVERY=1 KYTY_BC250_TITLE_ID=PPSA01341
        if [[ "$selected" == "$audio_binary" ]]; then export KYTY_BC250_AUDIO_TEST=dialogue; fi
    fi
else
    # Preserve the existing rollback/experimental profile for separate tests.
    if [[ "${KYTY_BC250_TITLE_ID:-}" == "PPSA01341" &&
          "${KYTY_DEMONS_SCREAM_ASSERT_RECOVERY:-0}" == "1" ]]; then
        selected="$safe_guard"
    else
        selected="$safe"
    fi
fi

# Identify the game before choosing its presentation backend.
content_title="$scream_title"
game_arg=
if [[ -z "$game_arg" ]]; then
    prev=
    for a in "$@"; do
        if [[ "$prev" == --game ]]; then game_arg="$a"; fi
        prev="$a"
    done
fi
if [[ "$mode" == upstream && -z "$content_title" && -n "$game_arg" ]]; then
    content_title="$(python3 -I "$bundle_root/prepare-runtime.py" --title "$game_arg")"
fi
if [[ -z "$zswap_policy_env" ]]; then
    zswap_policy="$(python3 -I "$bundle_root/prepare-runtime.py" --zswap-policy "${content_title:-}" "${game_arg:-}" 2>/dev/null || echo auto)"
else
    zswap_policy="$zswap_policy_env"
fi
case "$zswap_policy" in auto|enabled|disabled) ;; *) zswap_policy=auto ;; esac

# Since 0.1.1 the Helix routes run on the consolidated backend (the Helix hand-off, KYL4, native ray tracing and the
# same fixes as GTA VI). As of 0.1.2, every tested title runs on the consolidated core by default: ASTRO BOT, Ghost of
# Yotei, Marvel's Wolverine (with the AMM/APR cross-queue deadlock resolved via KYTY_AMM_APR_ORDER=0), and Demon's
# Souls (controlled A/B confirmed locked 30->60 FPS with Helix FSR 4 + FSR 3 FG on consolidated 0.1.2, whereas the
# 0.1.0 compatibility backend paused FSR 3 FG under BC-250 memory pressure).
# KYTYPS5_LEGACY_UPSCALER_BACKEND=1 (0.1.0 routing) or 0 (consolidated) remains available as an explicit fallback.
case "$legacy_request" in
    0|1) legacy_upscaler="$legacy_request" ;;
    *) legacy_upscaler=0 ;;
esac
if [[ "$legacy_upscaler" != 1 ]]; then upscaler_binary="$upstream"; fi

# Marvel's Wolverine paces its frames with a compute shader that spins on the GPU clock until a target its CPU
# computed; on this path every frame then waited a full extra flip interval (15 fps Fidelity, 30-40 Performance).
# Without that dispatch the game runs at its GPU's pace with flips at the vblanks: Fidelity 30, Performance ~50.
# KYTY_NATIVE_GPU_SPIN_PACER=keep (set by the user) leaves it in.
# Wolverine also submits an AMM mapper record whose guest sync waits on an earlier APR read, causing a circular
# AMM<->APR cross-queue deadlock (2 fps / 504 ms stall on the consolidated core) when QueueOrder is enabled.
# KYTY_AMM_APR_ORDER=0 resolves the deadlock cleanly (an explicit user value is preserved).
if [[ "$mode" == upstream && "$content_title" == PPSA03671 ]]; then
    export KYTY_NATIVE_GPU_SPIN_PACER="${user_spin_pacer:-skip}"
    if [[ "$legacy_upscaler" != 1 && "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 ]]; then
        export KYTY_NATIVE_GPU_POPS_SLEEP="${user_pops_sleep:-64}"
    fi
    export KYTY_AMM_APR_ORDER="${user_amm_apr_order:-0}"
fi

# Lossless Scaling frame generation through the bundled MAKO Renderer 4.6.0 Vulkan layer (GPL-3.0). The only
# file the user provides is Lossless.dll: found in a Steam install of Lossless Scaling, or imported once with
# --setup-lossless. The selected emulator ELF and its GPU command parameters are identical with LSFG on or off.
mako_layer="$bundle_root/framegen/mako/share/vulkan/implicit_layer.d"
if [[ "$fg_mode" != off ]]; then
    mako_config="$(python3 -I "$bundle_root/prepare-runtime.py" --mako-config)" || mako_config=
    if [[ -z "$mako_config" || ! -f "$mako_layer/VkLayer_MAKO_render.json" ]]; then
        echo '[Kyty launcher] Lossless Scaling frame generation is off: Lossless.dll was not found. Install Lossless Scaling from Steam, or run AppRun --setup-lossless /path/to/Lossless.dll.' >&2
        fg_mode=off
        up_fg=off
        export KYTY_FRAMEGEN=off
    else
        unset DISABLE_MAKO
        export ENABLE_MAKO=1 MAKO_CONFIG="$mako_config"
        case "$fg_mode" in
            fixed) export MAKO_PROFILE="Kyty Fixed 2x" ;;
            adaptive)
                # The validated Yotei profile (Quality/Performance 30 FPS base, 60 FPS output).
                if [[ "$mode" == upstream && "$content_title" == PPSA26344 ]]; then export MAKO_PROFILE="Yotei Dynamic 60 FPS"
                else export MAKO_PROFILE="Kyty Adaptive 60 FPS"; fi ;;
        esac
        export VK_ADD_IMPLICIT_LAYER_PATH="$mako_layer"
        # This single-GPU host crashes in Mesa's device-selection layer when MAKO creates an instance.
        export NODEVICE_SELECT=1
        export DISABLE_LSFGVK=1 DISABLE_LSFGVK_EXPERIMENTAL=1 DISABLE_MAKO_SPATIAL_SCALING=1
        export VK_LOADER_DEBUG=layer
    fi
fi
# One frame generator only: Lossless Scaling replaces Kyty's own FSR 3 frame generation for this launch.
if [[ "$fg_mode" != off ]]; then up_fg=off; export KYTY_FRAMEGEN=off; fi
# Only on LSFG launches: diagnose whether the Vulkan loader enables the layer (stderr goes to the game's log).
if [[ "$fg_mode" != off ]]; then
    printf '[KytyPS5 LSFG diagnostic] mode=%s profile=%s config=%s layer_dir=%s\n' \
        "$fg_mode" "${MAKO_PROFILE:-}" "${MAKO_CONFIG:-}" "${VK_ADD_IMPLICIT_LAYER_PATH:-default}" >&2
fi
# Yotei also needs license labels for add-ons it cannot mount. Keep the mounted data
# for any labels the selected DLC directory already supplies.
if [[ "$mode" == "upstream" && "$content_title" == "PPSA26344" ]]; then
    dlc_dir= prev=
    for arg in "$@"; do
        if [[ "$prev" == --addcont-dir ]]; then dlc_dir="$arg"; break; fi
        prev="$arg"
    done
    installed_labels=
    if [[ -d "$dlc_dir" ]]; then
        installed_labels="$("$upstream" --list-addon-labels "$dlc_dir" "$content_title")"
    fi
    for label in GHOST2APP0000000 GHOST2BASE000000 GHOST2BASEME0000 GHOST2CEUPGRADE0 \
        GHOST2COLLECTORS GHOST2DDE0000000 GHOST2DISC000000 GHOST2DLC0000000 GHOST2DLCPREPURC \
        GHOST2DLCREVIEW0 GHOST2LEGENDS000 GHOST2LEGENDSUPG GHOST2PREORDER00 GHOST2SAPPORO000 GHOST2SHIP000000; do
        if ! grep -Fxq "$label" <<< "$installed_labels"; then
            set -- "$@" --addcont "$label"
        fi
    done
fi

# Native upscaling for any game whose profile has a supported route: kyty-upscaler-scan identifies the game's
# upscaler interface offline when the launcher adds it (or here, once; cached by path and size/mtime). The profile
# build takes every game-specific address from that profile and replaces nothing before its runtime self-check has
# matched the live bindings. Games without a supported route keep the production build and their own upscaler.
if [[ "$legacy_upscaler" == 1 ]]; then
    auto_binary="$bundle_root/emulator/kyty_emulator_auto_upscaler"
    taa_binary="$bundle_root/emulator/kyty_emulator_launcher_taa_fg"
else
    auto_binary="$upstream" taa_binary="$upstream"
fi
scanner="${KYTYPS5_UPSCALER_SCANNER:-$bundle_root/tools/upscaler-scan/kyty-upscaler-scan}"
up_profile= up_state= up_fg_state= up_adapter=
scanned_route=0
# Manual Astro integration: exact installed archive and stamp; no scanner/discovery on this route.
astro_game_arg= prev=
for a in "$@"; do
    if [[ "$prev" == --game ]]; then astro_game_arg="$a"; fi
    prev="$a"
done
astro_root="$beta_data/astro/not-matched"
if [[ "$up_build" == 1 && "$mode" == upstream && "$content_title" == PPSA21567 ]]; then
    # A copy this package cannot bind (another region/version, an unreadable archive) is not an error: the game
    # then takes the scanned route below, or its own upscaler. Never refuse the launch over it.
    bound="$(python3 -I "$bundle_root/prepare-runtime.py" --astro "$astro_game_arg")" || {
        echo '[Kyty launcher] The tested ASTRO BOT profile could not be matched to this copy; continuing without it.' >&2
        bound=
    }
    if [[ -n "$bound" ]]; then astro_root="$bound"; fi
fi
astro_binary="$bundle_root/emulator/kyty_emulator_astro"
if [[ "$legacy_upscaler" != 1 ]]; then astro_binary="$upstream"; fi
astro_manual=0
if [[ "$up_build" == "1" && "$mode" == upstream && -f "$astro_root/astro-manual.json" ]]; then
    astro_game_arg= prev=
    for a in "$@"; do
        if [[ "$prev" == --game ]]; then astro_game_arg="$a"; fi
        prev="$a"
    done
    if [[ -f "$astro_root/astro-manual.json" ]]
    then
        [[ -x "$astro_binary" ]] || { echo '[Kyty launcher] Astro backend missing; using native backend.' >&2; astro_binary="$upstream"; }
        astro_manual=1
        up_profile="$astro_root/astro-manual.json"
        if [[ "$up_kind" != game ]]; then
            # Fixed render tiers (upscalers/astro-templates, make-astro-presets.py): Ultra Quality 2944x1656, Quality
            # 2560x1440, Balanced 2304x1296, Performance 1920x1080, Ultra Performance 1280x720, Native 3840x2160 (dlaa),
            # each upscaled to 4K. Dynamic keeps the game's own resolution tiers (2432x1368 output).
            case "$up_preset" in
                dlaa) astro_preset=native-dlaa ;;
                ultra_quality|quality|balanced|performance|ultra_performance) astro_preset="${up_preset//_/-}" ;;
                *) astro_preset= ;;
            esac
            if [[ -n "$astro_preset" && -f "$astro_root/astro-$astro_preset.json" && -f "$astro_root/astro-$astro_preset-render.json" ]]; then
                up_profile="$astro_root/astro-$astro_preset.json"
                export KYTY_RENDER_PRESET_PATCH="$astro_root/astro-$astro_preset-render.json"
                # Fixed ASTRO BOT templates upscale to 4K (3840x2160); a smaller KYTY_UPSCALE_OUTPUT mismatches the
                # render template and rejects every HLX frame.
                up_output=
            else
                if [[ "$up_preset" != dynamic ]]; then
                    printf '[Kyty launcher] ASTRO BOT has no %s render template; using the game'"'"'s own dynamic resolution.\n' "$up_preset" >&2
                fi
                up_preset=dynamic
            fi
        fi
        up_state=available up_fg_state=available up_adapter=taa_paths_v1
        # ASTRO BOT runs near 60 FPS natively at 1440p->4K; keep framegen off on auto unless explicitly chosen.
        if [[ "$up_fg" == auto && "$fg_mode" == off ]]; then up_fg=off; fi
        # Leave KYTY_LOD_STATS_MODE unset so ASTRO BOT uses hardware LOD reports via kyty-lodhw when available;
        # forcing banks after d2fca03cb runs CPU T# scanning on every draw/dispatch and cuts in-level FPS in half.
        export KYTY_ASTRO_DECOUPLE=1 KYTY_FRAMEGEN_WORKING_HEIGHT=720 KYTY_FRAMEGEN_OPTICAL_FLOW_DIVISOR=2
        export KYTY_FRAMEGEN_MV_CHECK=0
    fi
fi
if [[ "$astro_manual" == "0" && "$mode" == "upstream" && -f "$scanner" &&
      ( -x "$auto_binary" || ( "$content_title" == PPSA38500 && -x "$bundle_root/emulator/kyty_emulator_gta_vi" ) ) &&
      ( "$up_build" == 1 || "$content_title" == PPSA38500 ) ]]; then
    game_arg= prev=
    for a in "$@"; do
        if [[ "$prev" == "--game" ]]; then game_arg="$a"; fi
        prev="$a"
    done
    scan_path="${game_arg%%!/*}" # an archived game is passed as <archive>.zar!/<game root>
    if [[ -n "$scan_path" ]]; then
        # Keep the scanner's own message: a failed scan must be visible in the game's log, never silent.
        scan_log="$(mktemp "${TMPDIR:-/tmp}/kyty-scan.XXXXXXXX" 2>/dev/null)" || scan_log=/dev/null
        up_profile="$(python3 -I "$scanner" ensure "$scan_path" 2>"$scan_log")" || up_profile=
        if [[ -z "$up_profile" ]]; then
            scan_why="$(tail -n 1 -- "$scan_log" 2>/dev/null)" || scan_why=
            echo "[Kyty launcher] The upscaler scan of this game failed (${scan_why:-no message}); it runs without a scanned upscaler profile." >&2
        fi
        if [[ "$scan_log" != /dev/null ]]; then rm -f -- "$scan_log"; fi
    fi
    if [[ -n "$up_profile" && -f "$up_profile" ]]; then
        read -r up_state up_fg_state up_adapter < <(python3 -I - "$up_profile" <<'PY'
import json, sys
try:
    p = json.load(open(sys.argv[1], encoding='utf-8'))
    c = p.get('capabilities', {})
    print(c.get('upscaler', {}).get('state', 'unknown'), c.get('frame_generation', {}).get('state', 'unknown'),
          (p.get('runtime') or {}).get('adapter', 'unknown'))
except (OSError, ValueError, AttributeError):
    print('unknown unknown unknown')
PY
) || true
    fi
fi
# Marvel's Wolverine: the static scan does not find its temporal upscaler (the resolve was found at run time), so the
# package carries the tested profile (upscalers/title-profiles) for the executable it was made with. It is used only
# when this copy's executable is that one (same SHA-256 as the scan's); a copy into the profile folder keeps the
# calibration the emulator caches next to it. The render presets fix the render size; Dynamic keeps the game's own.
title_profiles="$bundle_root/upscalers/title-profiles"
gta_binary="$bundle_root/emulator/kyty_emulator_gta_vi"
gta_profile=
if [[ "$mode" == upstream && "$content_title" == PPSA38500 && -x "$gta_binary" && -f "$up_profile" ]]; then
    gta_profile="$(python3 -I "$bundle_root/prepare-runtime.py" --gta-profile "$up_profile")" || gta_profile=
    if [[ -n "$gta_profile" ]] && ! "$gta_binary" --help >/dev/null 2>&1; then
        echo '[Kyty launcher] This host cannot run the CachyOS GTA VI backend. Using the standard backend.' >&2
        gta_profile=
    fi
    if [[ -n "$gta_profile" ]]; then
        up_profile="$gta_profile" up_state=available up_fg_state=available up_adapter=taa_static_v1
        if [[ "$up_kind" == game ]]; then up_output=; fi
        case "$up_preset" in
            dlaa|ultra_quality|quality|balanced|performance|ultra_performance) ;;
            *) up_preset=quality ;;
        esac
        gta_render_h=1440
        if [[ "$up_kind" != game ]]; then
            gta_out_h="${up_output:-2160}"
            gta_use_jitter=0
            case "${gta_profile##*/}" in
                PPSA38500-01.002.001-f32c890c6adf.tested.json|PPSA38500-01.002.001-4a8b2d1dc72d.tested.json)
                    if [[ "$jitter32" != 0 ]]; then
                        patch_path= prev_arg=
                        for arg in "$@"; do
                            if [[ "$prev_arg" == --game-patch ]]; then patch_path="$arg"; break; fi
                            prev_arg="$arg"
                        done
                        if ! python3 -I - "$patch_path" <<'PYJITTER'
import json,sys
try:
    mods=json.load(open(sys.argv[1]))["mods"]
    present=any(m.get("enabled",True) and "32-phase PS5 Pro camera jitter" in m.get("name","") for m in mods)
except (OSError,ValueError,TypeError,KeyError):
    present=False
sys.exit(0 if present else 1)
PYJITTER
                        then
                            gta_use_jitter=1
                        fi
                    fi ;;
            esac
            gta_gen="$title_profiles/gta-render-preset.py"
            gta_plan="$(dirname -- "$gta_profile")/PPSA38500-render-${up_preset}-${gta_out_h}p${gta_use_jitter:+-j${gta_use_jitter}}.json"
            if [[ -f "$gta_gen" ]] && gta_sizes="$(python3 -I "$gta_gen" "$up_preset" "$gta_out_h" "$gta_plan" $([[ "$gta_use_jitter" == 1 ]] && echo --jitter32))"; then
                export KYTY_RENDER_PRESET_PATCH="$gta_plan"
                gta_render_wh="${gta_sizes%% *}"
                gta_out_wh="${gta_sizes#* }"
                gta_render_h="${gta_render_wh#*x}"
                echo "[Kyty launcher] PPSA38500: $up_preset renders at $gta_render_wh -> HLX $gta_out_wh." >&2
            else
                case "$up_preset" in
                    performance|balanced|quality) ;;
                    ultra_performance) up_preset=performance ;;
                    *) up_preset=quality ;;
                esac
                if [[ "$gta_use_jitter" == 1 && -f "$title_profiles/PPSA38500-render-$up_preset-jitter32.json" ]]; then
                    export KYTY_RENDER_PRESET_PATCH="$title_profiles/PPSA38500-render-$up_preset-jitter32.json"
                else
                    export KYTY_RENDER_PRESET_PATCH="$title_profiles/PPSA38500-render-$up_preset.json"
                fi
                case "$up_preset" in
                    performance) gta_render_h=1080 ;;
                    balanced) gta_render_h=1296 ;;
                    *) gta_render_h=1440 ;;
                esac
            fi
        fi
        # These are the native mapping and streaming settings used in the CachyOS gameplay tests.
        export KYTY_NATIVE_GPU_VA_EXPLICIT=1 KYTY_NATIVE_GPU_VA_DEFER=0 KYTY_NATIVE_GPU_PRESPLIT_EXACT=1
        export KYTY_APR_HOST_ARCHIVE=1 KYTY_APR_ARCHIVE_CACHE=1 KYTY_APR_LOOKAHEAD="$apr_lookahead" KYTY_APR_ARCHIVE_COPY_ONCE=1
        export KYTY_AMM_UNBIND_BATCH=1 KYTY_ACM_ASYNC=1 KYTY_ACM_TWO_LEVEL=1 KYTY_ACM_STATS=0
        export KYTY_NATIVE_GPU_REGISTER_ONCE=1 KYTY_NATIVE_GPU_PACK_RESTORE=1 KYTY_NATIVE_GPU_TYPED_BASE_ELISION=1
        export KYTY_PM4_FLAT_REUSE=0 KYTY_QUIET_PLAY=1
        export KYTY_GTA_TAA_MASK=1 KYTY_HLX_EARLY_GUIDES=1 KYTY_HLX_DESPECKLE="${user_hlx_despeckle:-1}" KYTY_UPSCALER_COMPOSITE_KEEP_TAA=0
        export KYTY_APR_FADVISE="$apr_fadvise" KYTY_ZAR_FADVISE=random KYTY_DUALSENSE_BT_HAPTICS=0
        # Keep the corrections available if native frame generation is enabled in the PS menu later.
        export KYTY_FRAMEGEN_EDGE="$fg_edge" KYTY_FRAMEGEN_LOCAL="$fg_local"
        export KYTY_FRAMEGEN_PG="$fg_pg" KYTY_FRAMEGEN_STEADY="$fg_steady"
        # Apply the large tested direct-memory budget only to the BC-250 with sufficient GTT.
        for dev in /sys/class/drm/card*/device; do
            if [[ "$(cat "$dev/vendor" 2>/dev/null || true)" == 0x1002 && "$(cat "$dev/device" 2>/dev/null || true)" == 0x13fe ]]; then
                gtt=$(cat "$dev/mem_info_gtt_total" 2>/dev/null || echo 0)
                if [[ "$gtt" =~ ^[0-9]+$ ]] && ((gtt >= 14336*1024*1024)); then export KYTY_DIRECT_MEMORY_MB=12800; fi
            fi
        done
        export KYTY_NATIVE_GPU_SHADER_SCAN=0
        export KYTY_SAVEDATA_TRANSACTIONS=1
        if [[ "$up_kind" != game && "$fg_mode" == off && ( "$up_fg" == auto || "$up_fg" == fsr3 || "$up_fg" == fsr3_dynamic ) ]]; then
            up_fg=fsr3
            fg_work_h="$gta_render_h"
            if (( fg_work_h > 1440 )); then fg_work_h=1440; fi
            if (( fg_work_h < 720 )); then fg_work_h=720; fi
            export KYTY_FRAMEGEN_WORKING_HEIGHT="$fg_work_h" KYTY_FRAMEGEN_GUIDE_HEIGHT="$fg_work_h"
            export KYTY_FRAMEGEN_REQUIRE_HUDLESS=1 KYTY_FRAMEGEN_OPTICAL_FLOW_DIVISOR=2
            export KYTY_FRAMEGEN_MV_CHECK=0 KYTY_FRAMEGEN_MV_DEPTH_BOUNDARY=0 KYTY_FRAMEGEN_MV_NO_ZERO=0
            export KYTY_FRAMEGEN_RGBA8_HUD_GUARD=1
            export KYTY_FRAMEGEN_TIMING="$fg_timing"
        else
            up_fg=off
        fi
    fi
fi
if [[ "$astro_manual" == "0" && "$up_build" == "1" && "$mode" == upstream && "$content_title" == PPSA03671 &&
      -n "$up_profile" && -f "$up_profile" ]]; then
    tested="$(python3 -I - "$up_profile" "$title_profiles" <<'PY'
import json, sys, pathlib
try:
    sha = json.load(open(sys.argv[1], encoding='utf-8'))['game']['sha256']
    for p in sorted(pathlib.Path(sys.argv[2]).glob('PPSA03671-*.json')):
        d = json.load(open(p, encoding='utf-8'))
        if isinstance(d, dict) and d.get('schema') == 'kyty-upscaler-profile' and d.get('game', {}).get('sha256') == sha:
            print(p)
            break
except (OSError, ValueError, KeyError, TypeError):
    pass
PY
)" || tested=
    if [[ -n "$tested" ]]; then
        tested_copy="$(dirname -- "$up_profile")/$(basename -- "$tested" .json).tested.json"
        # The tested calibration (jitter, motion vectors) as the first cache: the first launch starts calibrated.
        tested_cal="${tested%.json}.calibration.json"
        if [[ -f "$tested_cal" && ! -f "${tested_copy%.json}.calibration.json" ]]; then
            cp -f -- "$tested_cal" "${tested_copy%.json}.calibration.json" 2>/dev/null || true
        fi
        if cp -f -- "$tested" "$tested_copy" 2>/dev/null; then
            up_profile="$tested_copy" up_state=available up_fg_state=available up_adapter=taa_static_v1
            # HLX upscales to the game's own target (4K / 1440p, see below); a smaller HLX output would only be scaled
            # back up into it. The output choice still sets the window (the presenter scales to the display).
            if [[ -n "$up_output" ]]; then
                # The launcher requests a 4K window for intermediate HLX output sizes. This title
                # uses its own internal output size, so apply the chosen size to its window here.
                case "$up_output" in
                    1440) window_width=2560 ;;
                    1800) window_width=3200 ;;
                esac
                window_args=()
                while (($#)); do
                    case "$1" in
                        --screen-width|--screen-height) shift; (($#)) && shift ;;
                        --screen-width=*|--screen-height=*) shift ;;
                        *) window_args+=("$1"); shift ;;
                    esac
                done
                set -- "${window_args[@]}" --screen-width "$window_width" --screen-height "$up_output"
            fi
            up_output=
            # Render presets (wolverine-render-preset.py): each graphics mode renders at its own target / the preset's
            # ratio (Fidelity and the menus upscale to 3840x2160, Performance to 2560x1440, whatever the window size;
            # the output choice only scales the window), always below the target (Native AA one step below).
            # Dynamic keeps the game's own resolution range.
            # With frame generation on, Fidelity renders at most 1920x1080: larger sizes leave its 30 fps no room for
            # frame generation and fall to 20-28 (measured; see the script).
            wolverine_drs= wolverine_fg= wolverine_fg_note=
            case "$up_fg" in fsr3|fsr3_dynamic|auto) wolverine_fg=--framegen ;; esac
            [[ "$fg_mode" != off ]] && wolverine_fg=--framegen
            case "$up_preset" in
                dlaa|ultra_quality|quality|balanced|performance|ultra_performance)
                    wolverine_drs="$(dirname -- "$up_profile")/PPSA03671-render-${up_preset}${wolverine_fg:+-fg}.json"
                    if ! wolverine_sizes="$(python3 -I "$title_profiles/wolverine-render-preset.py" "$up_preset" "$wolverine_drs" $wolverine_fg)"; then
                        echo "[Kyty launcher] Marvel's Wolverine: the $up_preset render preset could not be prepared; the game keeps its own resolution." >&2
                        wolverine_drs=
                    else
                        [[ -n "$wolverine_fg" ]] && wolverine_fg_note=" (frame generation on: Fidelity at most 1920x1080, so it keeps 30 fps)"
                        echo "[Kyty launcher] Marvel's Wolverine: $up_preset renders Fidelity at ${wolverine_sizes% *} (to 3840x2160) and Performance at ${wolverine_sizes#* } (to 2560x1440)$wolverine_fg_note." >&2
                    fi ;;
            esac
            if [[ "$up_kind" != game && -n "$wolverine_drs" && -f "$wolverine_drs" ]]; then export KYTY_RENDER_PRESET_PATCH="$wolverine_drs"; fi
            echo "[Kyty launcher] Marvel's Wolverine: the package's tested upscaler profile ($(basename -- "$tested"))." >&2
        fi
    else
        echo "[Kyty launcher] Marvel's Wolverine: this copy's executable is not the one the package's upscaler profile was tested with; the game keeps its own upscaler." >&2
    fi
fi
if [[ "$up_state" == "available" && "${KYTYPS5_SAFE_LAUNCH:-0}" == 1 ]]; then
    up_state=unknown
    up_build=0
    up_kind=game
    up_fg=off
    unset KYTY_RENDER_PRESET_PATCH
fi
if [[ "$up_state" == "available" ]]; then
    selected="$auto_binary"
    if [[ -n "$gta_profile" ]]; then selected="$gta_binary";
    elif [[ "$astro_manual" == "1" ]]; then selected="$astro_binary";
    elif [[ "$up_adapter" == taa_paths_v1 && -x "$taa_binary" ]]; then selected="$taa_binary"; fi
    # The scanned generic route (not GTA VI's or ASTRO BOT's own). Since 0.1.1 all routes share one executable, so the
    # route is recorded here instead of being told apart by the executable's path.
    if [[ -z "$gta_profile" && "$astro_manual" != "1" ]]; then scanned_route=1; fi
    export KYTY_UPSCALER_PROFILE="$up_profile" KYTY_UPSCALER="$up_kind" KYTY_UPSCALE_PRESET="$up_preset"
    if [[ -n "$up_output" ]]; then export KYTY_UPSCALE_OUTPUT="$up_output"; fi
    # Native frame generation, unless Lossless Scaling FG was chosen for this launch (one frame generator only).
    if [[ "$fg_mode" == off && ( "$up_fg" == off || ( -n "$up_fg" && "$up_fg_state" == available ) ) ]]; then export KYTY_FRAMEGEN="$up_fg"; fi
    auto_logs="${KYTYPS5_STATE_ROOT:-$beta_data}/logs"
    mkdir -p "$auto_logs"
    if [[ "${KYTYPS5_DIAGNOSTICS:-0}" == 1 ]]; then export KYTY_NATIVE_UPSCALER_LOG="$auto_logs/frontend-$(date +%Y%m%d-%H%M%S).jsonl"; fi
# Without a profile (scanner unavailable or failed): the previous rule, Ghost of Yotei and its validated build.
elif [[ -z "$up_profile" && "$up_build" == "1" && "$mode" == "upstream" && "$content_title" == "PPSA26344" && -x "$upscaler_binary" ]]; then
    selected="$upscaler_binary"
    case "$up_kind" in auto) up_kind=hlx_fsr4 ;; esac # (that build has no automatic mode)
    case "$up_fg" in auto) up_fg= ;; esac
    export KYTY_UPSCALER="$up_kind" KYTY_UPSCALE_PRESET="$up_preset"
    if [[ -n "$up_output" ]]; then export KYTY_UPSCALE_OUTPUT="$up_output"; fi
    # Native frame generation, unless Lossless Scaling FG was chosen for this launch (one frame generator only).
    if [[ -n "$up_fg" && "$fg_mode" == off ]]; then export KYTY_FRAMEGEN="$up_fg"; fi
    mkdir -p "${KYTYPS5_STATE_ROOT:-$beta_data}/logs"
    export KYTY_NATIVE_UPSCALER_LOG="${KYTYPS5_STATE_ROOT:-$beta_data}/logs/frontend-$(date +%Y%m%d-%H%M%S).jsonl"
fi

# Some TAA titles expose their render size through startup constants rather than a live DRS controller. Apply
# the scanned profile's selected preset before render-graph construction, independently of --game-patch cheats.
if [[ "$scanned_route" == 1 && -n "$up_profile" && "$up_kind" != game &&
      "$content_title" != PPSA03671 ]]; then
    preset_tool="$(dirname -- "$scanner")/kyty-render-preset"
    if [[ -f "$preset_tool" ]]; then
        if preset_plan="$(python3 -I "$preset_tool" --profile "$up_profile" --preset "$up_preset" --output "${up_output:-2160}")"; then
            if [[ -n "$preset_plan" ]]; then export KYTY_RENDER_PRESET_PATCH="$preset_plan"; fi
        else
            # Without its render size the HLX route would run at the game's full resolution (on Demon's Souls that
            # did not fit in GPU memory together with frame generation). Start the game with its own upscaler
            # instead of refusing the launch.
            echo "[Kyty launcher] The $up_preset render preset could not be prepared for this game; using the game's own upscaler for this launch." >&2
            up_kind=game
            export KYTY_UPSCALER=game
        fi
    fi
fi

# Recovery belongs to the title/option, independently of later upscaler backend selection.
if [[ "$mode" == upstream && "$content_title" == PPSA01341 && "$scream_requested" == 1 ]]; then
    export KYTY_DEMONS_SCREAM_ASSERT_RECOVERY=1 KYTY_BC250_TITLE_ID=PPSA01341
elif [[ "$mode" == upstream ]]; then
    unset KYTY_DEMONS_SCREAM_ASSERT_RECOVERY
fi

export KYTY_HLX_HOME="$beta_data/upscalers"
export KYTY_HLX_PROTON="${KYTY_HLX_PROTON:-$KYTY_HLX_HOME/proton}"
requested_upscaler="${KYTY_UPSCALER:-game}"
if [[ "$up_kind" == hlx_* && -z "${KYTY_UPSCALER:-}" ]]; then
    echo "[Kyty launcher] Reconstruction requested: $up_kind. Effective: game-native. The selected title or renderer does not expose a compatible HLX route." >&2
fi
hlx_fsr4_dll="$KYTY_HLX_HOME/dlls/hlx/amd_fidelityfx_upscaler_dx12.dll"
hlx_fsr4_vk="$KYTY_HLX_HOME/dlls/hlx/amd_fidelityfx_upscaler_vk.dll"
hlx_dlss_dll="$KYTY_HLX_HOME/dlls/hlx-dlss/helixsr.dll"
hlx_unavailable=
if [[ "$requested_upscaler" == hlx_* || "$requested_upscaler" == auto ]]; then
    if [[ ! -x "$KYTY_HLX_PROTON/bin/wine" || ! -f "$KYTY_HLX_HOME/helper/hlx_server.exe.so" ]]; then
        hlx_unavailable='install the optional Proton 11 runtime and HLX helper'
    elif [[ "$requested_upscaler" == hlx_dlss_e && ! -f "$hlx_dlss_dll" ]]; then
        hlx_unavailable='run --setup-helix-dlss explicitly to prepare the DLSS network'
    elif [[ ! -f "$hlx_fsr4_dll" || ! -f "$hlx_fsr4_vk" ]]; then
        hlx_unavailable='import the HelixSR 3.4.1 runtime with --import-upscalers'
    fi
fi
if [[ -n "$hlx_unavailable" ]]; then
    echo "[Kyty launcher] Reconstruction requested: $requested_upscaler. Effective: game-native. To enable HLX, $hlx_unavailable." >&2
    export KYTY_UPSCALER=game
    unset KYTY_RENDER_PRESET_PATCH
    if [[ -n "$gta_profile" ]]; then
        unset KYTY_FRAMEGEN_WORKING_HEIGHT
        export KYTY_FRAMEGEN=off
    fi
fi
# KYL4 is a codec extension, not a title or a filename convention.
archive_codec=
archive_game= prev=
for arg in "$@"; do
    if [[ "$prev" == --game ]]; then archive_game="$arg"; break; fi
    prev="$arg"
done
if [[ -n "$archive_game" ]]; then
    if ! archive_codec="$(python3 -I "$bundle_root/prepare-runtime.py" --archive-codec "$archive_game")"; then
        exit 65
    fi
fi
if [[ "$archive_codec" == kyl4 && "$selected" != "$upstream" && "$selected" != "$gta_binary" ]]; then
    echo '[Kyty launcher] KYL4 requires the consolidated backend; legacy title-specific routes have not been tested with KYL4.' >&2
    selected="$upstream"
fi
if [[ "${KYTYPS5_ARCHIVE_READER:-fast}" == compatibility && ( "$selected" == "$upstream" || "$selected" == "$gta_binary" ) ]]; then
    selected="$bundle_root/emulator/kyty_emulator_archive_compat"
fi
# Safe launch bypasses optional title-specific injection; still supports both archive codecs.
if [[ "${KYTYPS5_SAFE_LAUNCH:-0}" == 1 ]]; then
    selected="$bundle_root/emulator/kyty_emulator_archive_compat"
    export KYTY_UPSCALER=game KYTY_FRAMEGEN=off
    unset KYTY_RENDER_PRESET_PATCH KYTY_UPSCALER_PROFILE
fi
# Reference implementations have isolated writable data.
if [[ "$runtime_backend" != dmoraza ]]; then
    case "$runtime_backend" in mastag|superkeka-dev|superkeka-main) ;; *) echo "Invalid runtime backend" >&2; exit 78;; esac
    if [[ "$archive_codec" == kyl4 ]]; then
        echo '[Kyty launcher] Reference engines do not support KYL4. Select the consolidated backend or use a compatible ZAR.' >&2; exit 78
    fi
    if [[ "${KYTYPS5_SAFE_LAUNCH:-0}" == 1 ]]; then
        echo '[Kyty launcher] Safe launch requires the consolidated backend.' >&2; exit 78
    fi
    selected="$bundle_root/emulator/kyty_emulator_${runtime_backend}_reference"
    [[ -x "$selected" ]] || { echo '[Kyty launcher] Reference engine unavailable.' >&2; exit 78; }
    unset KYTY_GRAPHICS_SETTINGS KYTY_GRAPHICS_SMOKE_TEST KYTY_MENU_SETTINGS KYTY_UPSCALER_PROFILE KYTY_RENDER_PRESET_PATCH
    export KYTY_UPSCALER=game KYTY_FRAMEGEN=off
    mode=upstream
fi
# ASTRO BOT's Helix route ran without native ray tracing in 0.1.0 (its backend had none); keep that until tested.
if [[ "$astro_manual" == 1 ]]; then
    args=()
    for arg in "$@"; do
        if [[ "$arg" == --native-rt ]]; then
            echo '[Kyty launcher] ASTRO BOT with Helix runs without native ray tracing (as in 0.1.0).' >&2
        else
            args+=("$arg")
        fi
    done
    set -- "${args[@]}"
fi
# Keep the legacy backends launchable when a profile enables the newer ray-tracing option.
# An activity is an explicit launch request, so report when the chosen backend cannot open it.
case "${selected##*/}" in
    kyty_emulator_astro|kyty_emulator_audio|kyty_emulator_guard|kyty_emulator_fast|kyty_emulator_fast_guard)
        args=()
        for arg in "$@"; do
            case "$arg" in
                --native-rt)
                    echo '[Kyty launcher] The selected legacy backend does not support native ray tracing.' >&2 ;;
                --launch-activity)
                    echo '[Kyty launcher] The selected legacy backend cannot launch activities. Use a current native or upscaler backend.' >&2
                    exit 78 ;;
                *) args+=("$arg") ;;
            esac
        done
        set -- "${args[@]}"
        ;;
esac

# Log the final choice after every backend override. The frontend captures stderr
# in the game's log, so a crash cannot leave us guessing which executable ran.
# These are requested settings; the backend reports what actually initializes.
backend_fingerprint="$(sha256sum -- "$bundle_root/emulator/elf/${selected##*/}" 2>/dev/null)" || backend_fingerprint=unavailable
eff_win_w= eff_win_h= prev_dim=
for arg in "$@"; do
    if [[ "$prev_dim" == --screen-width ]]; then eff_win_w="$arg"
    elif [[ "$prev_dim" == --screen-height ]]; then eff_win_h="$arg"; fi
    prev_dim="$arg"
done
render_patch_name="${KYTY_RENDER_PRESET_PATCH:-none}"
render_patch_name="${render_patch_name##*/}"
printf '[Kyty launcher] Backend: %s\n[Kyty launcher] Backend SHA-256: %s\n' \
    "$selected" "${backend_fingerprint%% *}" >&2
printf '[Kyty launcher] Profile: %s; upscaler: %s; preset: %s; hlx_output: %s; window: %sx%s; render_patch: %s; native frame generation: %s; Lossless Scaling: %s\n' \
    "$mode" "${KYTY_UPSCALER:-backend-default}" "${KYTY_UPSCALE_PRESET:-backend-default}" \
    "${KYTY_UPSCALE_OUTPUT:-native}" "${eff_win_w:-default}" "${eff_win_h:-default}" \
    "$render_patch_name" \
    "${KYTY_FRAMEGEN:-backend-default}" "$fg_mode" >&2

# Apply the session's presentation settings only to an emulator game launch.
launch_game=0
session_hdr=off
for arg in "$@"; do
    case "$arg" in
        --game) launch_game=1 ;;
        --hdr) session_hdr=on ;;
        --guest-exec) break ;;
    esac
done
if [[ "$launch_game" == 1 && "${KYTYPS5_HDR_MODE:-auto}" != 0 ]]; then
    auto_hdr=0
    if [[ -n "${KYTYPS5_LABWC_CONFIG:-}" ]]; then
        auto_hdr=1
    elif [[ -n "${DISPLAY:-}" ]] &&
         [[ "$session_hdr" == on || ! -e "${XDG_CONFIG_HOME:-$HOME/.config}/KytyPS5-Native/sdr" ]] &&
         [[ "$(DISPLAY="${KYTYPS5_ROOT_DISPLAY:-$DISPLAY}" xprop -root GAMESCOPE_DISPLAY_HDR_ENABLED 2>/dev/null | awk '{print $NF}')" == 1 ]]; then
        socket=${GAMESCOPE_WAYLAND_DISPLAY:-}
        session_env="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/gamescope-environment"
        if [[ -z "$socket" && -r "$session_env" ]]; then
            socket=$(sed -n 's/^GAMESCOPE_WAYLAND_DISPLAY=//p' "$session_env" | head -n 1)
        fi
        if [[ -n "$socket" ]]; then
            export GAMESCOPE_WAYLAND_DISPLAY="$socket" ENABLE_GAMESCOPE_WSI=1
            auto_hdr=1
        fi
    fi
    if [[ "$auto_hdr" == 1 && "$session_hdr" == off ]]; then
        set -- --hdr "$@"
        session_hdr=on
    fi
fi

# Forward persistent per-game graphics, menu, telemetry, and explicit 0.1.2 opt-in settings.
case "${selected##*/}" in
    kyty_emulator_native|kyty_emulator_gta_vi|kyty_emulator_archive_compat|kyty_emulator_auto_upscaler|kyty_emulator_astro|kyty_emulator_launcher_taa_fg|kyty_emulator_native_upscaler|kyty_emulator_upscaling)
        if [[ -n "$menu_settings" ]]; then export KYTY_MENU_SETTINGS="$menu_settings"; fi
        if [[ -n "$graphics_settings" ]]; then export KYTY_GRAPHICS_SETTINGS="$graphics_settings"; fi
        if [[ "$graphics_smoke" == "1" ]]; then export KYTY_GRAPHICS_SMOKE_TEST=1; fi
        if [[ -n "$telemetry_log" ]]; then export KYTY_TELEMETRY_LOG="$telemetry_log"; fi
        if [[ -n "$frame_times" ]]; then export KYTY_FRAME_TIMES="$frame_times"; fi
        if [[ -n "$hlx_timing" ]]; then export KYTY_HLX_TIMING="$hlx_timing"; fi
        if [[ -n "$native_gpu_ctl" ]]; then export KYTY_NATIVE_GPU_CTL="$native_gpu_ctl"; fi
        if [[ -n "$upscaler_stall" ]]; then export KYTY_NATIVE_UPSCALER_STALL="$upscaler_stall"; fi
        if [[ -n "$vblank_lead_ms" ]]; then export KYTY_VBLANK_LEAD_MS="$vblank_lead_ms"; fi
        if [[ -n "$user_vrr" ]]; then export KYTY_VRR="$user_vrr"; fi
        ;;
esac
case "${selected##*/}" in
    kyty_emulator_native|kyty_emulator_gta_vi|kyty_emulator_archive_compat)
        if [[ -n "$kfd_flush_on_map" ]]; then export KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP="$kfd_flush_on_map"; fi
        if [[ -n "$atomic_align" ]]; then export KYTY_NATIVE_GPU_ATOMIC_ALIGN="$atomic_align"; fi
        if [[ -n "$thread_layout" ]]; then export KYTY_THREAD_LAYOUT="$thread_layout"; fi
        if [[ -n "$thread_rt" ]]; then export KYTY_THREAD_RT="$thread_rt"; fi
        if [[ -n "$amm_va_batch" ]]; then export KYTY_AMM_VA_BATCH="$amm_va_batch"; fi
        if [[ -n "$amm_u1" ]]; then export KYTY_AMM_U1="$amm_u1"; fi
        if [[ -n "$amm_demote" ]]; then export KYTY_AMM_DEMOTE="$amm_demote"; fi
        if [[ -n "$amm_resident_pack" ]]; then export KYTY_AMM_RESIDENT_PACK="$amm_resident_pack"; fi
        if [[ -n "$kept_remap" ]]; then export KYTY_NATIVE_GPU_KEPT_REMAP="$kept_remap"; fi
        if [[ "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 ]]; then
            for name in "${!candidate_overrides[@]}"; do
                case "$name" in
                    KYTY_NATIVE_GPU_STREAM_SLICE_DW|KYTY_NATIVE_GPU_STREAM_SLICE_WORK|KYTY_NATIVE_GPU_STREAM_SLICE_MS10)
                        [[ "${candidate_overrides[$name]}" =~ ^(0|[1-9][0-9]{0,8})$ ]] || continue ;;
                    KYTY_NATIVE_GPU_STREAM_YIELD|KYTY_NATIVE_GPU_HANDLES_CACHE|KYTY_APR_ONE_POLLER)
                        [[ "${candidate_overrides[$name]}" =~ ^[01]$ ]] || continue ;;
                    KYTY_FLIP_RATE)
                        [[ "${candidate_overrides[$name]}" =~ ^[012]$ ]] || continue ;;
                    KYTY_NATIVE_GPU_CTX_PRIORITY)
                        case "${candidate_overrides[$name]}" in normal|low|very_low) ;; *) continue ;; esac ;;
                esac
                export "$name=${candidate_overrides[$name]}"
            done
        fi
        ;;
esac

# Kernel-aware PRT optimization is capability-gated inside the new Neon core.
case "${selected##*/}" in
    kyty_emulator_native|kyty_emulator_gta_vi|kyty_emulator_archive_compat)
        # Helix hand-off (0.1.1): the rest of the frame waits for the helper's job in the kernel instead of on the CPU,
        # and the helper's job starts on the GPU as soon as the game's work before it ends. Both fall back to the old
        # hand-off by themselves (older helper, compute-ring boundary, a fence already signalled). KYTYPS5_HLX_EARLY=0: off.
        if [[ "${KYTYPS5_HLX_EARLY:-1}" != 0 ]]; then
            export KYTY_HLX_EARLY_RELEASE=1 KYTY_HLX_EARLY_START=1
        else
            unset KYTY_HLX_EARLY_RELEASE KYTY_HLX_EARLY_START
        fi
        export KYTY_NATIVE_GPU_GARLIC=0 KYTY_NATIVE_GPU_KERNEL_PRT_REMAINDER=0 KYTY_NATIVE_HDR_COMPOSITE=0 KYTY_NATIVE_GPU_VA_DEFER=0
        # The Helix routes that ran on the compatibility backend in 0.1.0 (ASTRO BOT, Demon's Souls, Ghost of Yotei,
        # Marvel's Wolverine) keep its unbatched unmaps: on Ghost of Yotei a batched guest unmap while the Helix helper
        # starts stalls the GPU (the watchdog stops the title, 0.1.0's core included). KYTYPS5_UNMAP_BATCH still decides.
        if [[ -z "$unmap_explicit" && ( "$scanned_route" == 1 || "$astro_manual" == 1 ) && "$up_kind" != game ]]; then
            unmap_requested=0
        fi
        case "$unmap_requested" in 0|1) export KYTY_AMM_UNBIND_BATCH="$unmap_requested";; *) export KYTY_AMM_UNBIND_BATCH=1;; esac
        if [[ "$ab_trace" == 1 ]]; then
            export KYTY_NATIVE_GPU_FLIP_TRACE=1 KYTY_FRAMEGEN_TIMING=1 KYTY_AMM_STATS=1
        fi
        printf '[Kyty launcher] Unmap batching=%s; A/B tracing=%s\n' "$unmap_requested" "$ab_trace" >&2
        ;;
esac
# Apply validated implementation-specific settings after legacy preset resolution.
if [[ "$runtime_backend" != dmoraza || "$runtime_preset" != dmoraza || ( -n "$runtime_overrides" && "$runtime_overrides" != '{}' ) ]]; then
    if [[ "${KYTYPS5_SAFE_LAUNCH:-0}" == 1 ]]; then
        echo '[Kyty launcher] Safe launch ignores implementation tuning.' >&2
    else
        if [[ "$runtime_backend" != dmoraza ]]; then
            while IFS='=' read -r name ignored; do
                [[ "$name" == KYTY_* ]] && unset "$name" || true
            done < <(env)
        fi
        export KYTYPS5_RUNTIME_OVERRIDES="${runtime_overrides:-}"
        [[ -n "$KYTYPS5_RUNTIME_OVERRIDES" ]] || export KYTYPS5_RUNTIME_OVERRIDES='{}'
        tested_runtime=
        if [[ "$selected" == "$gta_binary" && -n "$gta_profile" ]]; then tested_runtime=tested-gta; fi
        resolved="$(python3 -I "$bundle_root/runtime-implementation.py" "$runtime_backend" "$runtime_preset" "$content_title" "${selected##*/}" "$tested_runtime")" || exit $?
        while IFS= read -r setting; do
            [[ -z "$setting" ]] || export "$setting"
        done <<< "$resolved"
        printf '[runtime tuning] Backend: %s; performance profile: %s\n' "$runtime_backend" "$runtime_preset" >&2
    fi
fi
# The original BasicMenu release is optional and installed in user data.
# Never inject it into Safe Launch, reference engines, or unrecognized games.
if [[ "$trainer_opt_in" == 1 && "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 &&
      "$runtime_backend" == dmoraza && "$content_title" == PPSA38500 &&
      ( "$selected" == "$upstream" || "$selected" == "$gta_binary" || "$selected" == "$bundle_root/emulator/kyty_emulator_archive_compat" ) ]]; then
    trainer_prx="$beta_data/trainers/PPSA38500/BasicMenu.prx"
    trainer_digest="$(sha256sum -- "$trainer_prx" 2>/dev/null || true)"
    if [[ "${trainer_digest%% *}" == 700ea24e22e691fc046ef12bb56c13d935a28ae59722c0c3edaa20bab8c2b9ee ]]; then
        export KYTY_EXPERIMENTAL_BASIC_MENU_PRX="$trainer_prx" KYTY_EXPERIMENTAL_BASIC_MENU_START=1
        echo '[Kyty launcher] Verified optional BasicMenu by XeMo; offline and exact-version checks in core.' >&2
    else
        echo '[Kyty launcher] BasicMenu unavailable or hash mismatch; use Cheats > Install BasicMenu.' >&2
    fi
fi
# Report the delivered settings for launcher diagnostics. Driver activation is logged by the core.
while IFS= read -r name; do
    case "$name" in
        KYTY_AMM_*|KYTY_APR_*|KYTY_NATIVE_GPU_VA*|KYTY_NATIVE_GPU_PRESPLIT_EXACT|KYTY_NATIVE_GPU_STREAM_VM_RENEW|KYTY_NATIVE_GPU_VM_*|KYTY_FRAMEGEN_*|KYTYPS5_NO_SWAP)
            printf '[runtime effective] %s=%s\n' "$name" "${!name}" >&2 ;;
    esac
done < <(compgen -e)
if [[ "$dry_run" == "1" ]]; then
    printf 'Profile: %s\nExecutable: %s\nLossless Scaling frame generation: %s\nNative frame generation: %s\n' "$mode" "$selected" "$fg_mode" "${KYTY_FRAMEGEN:-off}"
    printf 'Upscaler profile: %s (upscaler %s, frame generation %s)\n' "${up_profile:-none}" "${up_state:-n/a}" "${up_fg_state:-n/a}"
    if [[ -x "$bundle_root/bin/kyty-zswap-lease" ]]; then
        "$bundle_root/bin/kyty-zswap-lease" --policy "$zswap_policy" --title "${content_title:-}" --dry-run
    else
        printf 'Zswap shrinker: policy=%s title=%s (lease client unavailable)\n' "$zswap_policy" "${content_title:-unknown}"
    fi
    printf 'Argument: %q\n' "$@"
    printf 'Remaining Kyty/LSFG environment overrides:\n'
    env | grep -E '^(KYTY_|MAKO_|ENABLE_MAKO|DISABLE_MAKO|NODEVICE_SELECT=|ENABLE_LSFGVK|DISABLE_LSFGVK|LSFGVK_|VK_ADD_IMPLICIT_LAYER_PATH=|VK_LOADER_DEBUG=)' || printf '(none)\n'
    exit 0
fi

if [[ ! -x "$selected" ]]; then
    printf 'Kyty profile %s: missing executable %s\n' "$mode" "$selected" >&2
    exit 127
fi
# The official release expects its own assets, Qt libraries, saves and caches
# relative to the package directory; SharpEmu normally starts from its bridge.
if [[ "$mode" == "upstream" ]]; then
    # Both stock and separately guarded upstream variants MUST use the same
    # game data directory.  Kyty resolves _SaveData relative to its CWD.
    # The guarded ELF lives in a different release folder; using its own
    # directory hides the user's existing saves.
    cd "$upstream_data"
fi
# The emulator built from Superkeka's 2026-11-13 main (native and the upscaler family) no longer has
# --shader-optimization-type, which the launcher still sends; it would refuse to start. The older backends keep it.
case "$(basename -- "$selected")" in
    kyty_emulator_native|kyty_emulator_native_upscaler|kyty_emulator_auto_upscaler|kyty_emulator_astro|kyty_emulator_launcher_taa_fg|kyty_emulator_upscaling|kyty_emulator_gta_vi|kyty_emulator_archive_compat|kyty_emulator_*_reference)
        args=()
        while (($#)); do
            case "$1" in
                --shader-optimization-type) shift; (($#)) && shift ;;
                --shader-optimization-type=*) shift ;;
                *) args+=("$1"); shift ;;
            esac
        done
        set -- "${args[@]}" ;;
esac
if [[ "$launch_game" == 1 && -n "${KYTYPS5_LABWC_CONFIG:-}" ]]; then
    "$bundle_root/bin/python3" -I "$bundle_root/session-hdr.py" "$session_hdr"
fi
# Per-game zswap shrinker lifecycle (shared across GUI, direct --runtime, and Steam launches).
# Uses the narrowly scoped opt-in kyty-zswap-helper daemon via kyty-zswap-lease, restoring the exact
# previous /sys/module/zswap/parameters/shrinker_enabled value on exit, crash, or failed launch.
zswap_prefix=()
if [[ "$launch_game" == 1 && -x "$bundle_root/bin/kyty-zswap-lease" ]]; then
    zswap_prefix=("$bundle_root/bin/kyty-zswap-lease" --policy "$zswap_policy" --title "${content_title:-}" --)
elif [[ "$launch_game" == 1 && -r /sys/module/zswap/parameters/enabled && -r /sys/module/zswap/parameters/shrinker_enabled ]]; then
    if [[ "$(cat /sys/module/zswap/parameters/enabled 2>/dev/null || true)" == Y ]] &&
       [[ "$(cat /sys/module/zswap/parameters/shrinker_enabled 2>/dev/null || true)" == N ]] &&
       [[ "$zswap_policy" == enabled || ( "$zswap_policy" == auto && ( "$content_title" == PPSA26344 || "$content_title" == PPSA01341 ) ) ]]; then
        echo '[Kyty launcher] Warning: host zswap.shrinker_enabled=N can OOM-kill Helix/FrameGen on 16 GB BC-250; install opt-in helper via AppRun --install-zswap-helper.' >&2
    fi
fi
# Allow swap by default on 16 GB BC-250 so cold host/desktop pages can swap out under heavy GTT pressure.
# Set KYTYPS5_NO_SWAP=1 to explicitly opt into a MemorySwapMax=0 transient scope.
if [[ "$launch_game" == 1 && "${KYTYPS5_NO_SWAP:-0}" == 1 && "${PS5_MINIMAL_SESSION:-0}" != 1 ]] &&
   command -v systemd-run >/dev/null && [[ -r /sys/fs/cgroup/cgroup.controllers ]]; then
    if systemd-run --user --scope --quiet -p MemorySwapMax=0 /bin/sh -c 'p=$(cut -d: -f3 /proc/self/cgroup); test "$(cat "/sys/fs/cgroup$p/memory.swap.max" 2>/dev/null)" = 0' >/dev/null 2>&1; then
        exec "${zswap_prefix[@]}" systemd-run --user --scope --quiet -p MemorySwapMax=0 -- "$selected" "$@"
    fi
fi
exec "${zswap_prefix[@]}" "$selected" "$@"
