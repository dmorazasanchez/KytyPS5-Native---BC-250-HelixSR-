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
trainer_request="${KYTYPS5_KEROSENE_PROBE:-$trainer_opt_in}"
unset KYTY_EXPERIMENTAL_BASIC_MENU_PRX KYTY_EXPERIMENTAL_BASIC_MENU_START KYTY_KEROSENE_PROBE_PATH


dry_run="${KYTY_EMULATOR_SELECTOR_DRY_RUN:-0}"
# Presentation-only choice from the SharpEmu frontend. Never applied to the
# native renderer itself; only the host Vulkan presentation layer.
fg_mode="${KYTY_SHARP_FG_MODE:-off}"
scream_requested="${KYTY_DEMONS_SCREAM_ASSERT_RECOVERY:-0}"
scream_title="${KYTY_BC250_TITLE_ID:-}"
user_spin_pacer="${KYTY_NATIVE_GPU_SPIN_PACER:-}"
user_pops_sleep="${KYTY_NATIVE_GPU_POPS_SLEEP:-}"
user_hlx_despeckle="${KYTY_HLX_DESPECKLE:-}"
# PPSA38500: [2, 336] is empirically verified as the per-frame R8 reactive/particle mask; keep enabled unless explicitly 0.
user_gta_taa_mask="${KYTY_GTA_TAA_MASK:-}"
user_amm_apr_order="${KYTY_AMM_APR_ORDER:-}"
# Retain explicit candidate settings across the legacy environment strip.
declare -A candidate_overrides=()
for name in KYTY_PRESENT_TILED_IMPORT KYTY_PRESENT_DCC_IMPORT KYTY_PRESENT_DCC_COMPARE KYTY_PRESENT_IMPORT_GTT \
            KYTY_LIVE_RENDER_SCALE_SYNC KYTY_ZAR_DONTNEED KYTY_ZAR_DIRECT KYTY_ZAR_IN_PLACE KYTY_SOUND_MEMORY KYTY_APR_WAKE_ALL KYTY_NATIVE_GPU_DISPLAY_COPY \
            KYTY_DIRECT_PRESENT KYTY_DIRECT_PRESENT_ROUTE KYTY_DIRECT_PRESENT_REPEAT KYTY_DIRECT_PRESENT_VRAM_MIB KYTY_DIRECT_PRESENT_FRAME_VRAM_MIB KYTY_DIRECT_HUD_FULL KYTY_DIRECT_TRACE KYTY_NATIVE_GPU_EMIT_STOP \
            KYTY_PSSR_TRACKER_GO KYTY_PSSR_FG_TRACKER_GO KYTY_PSSR_MERGE_EOP KYTY_NATIVE_GPU_STREAM_REHEAD KYTY_NATIVE_GPU_STREAM_SLOT_RELEASE KYTY_NATIVE_GPU_STREAM_LIVE_FLUSH \
            KYTY_HLX_GLINT_RANK KYTY_HLX_DESPECKLE KYTY_FLIP_AHEAD KYTY_FLIP_AHEAD_FENCE KYTY_FLIP_RATE KYTY_LOG_STREAMING_TIMING \
            KYTY_APR_ONE_POLLER KYTY_NATIVE_GPU_HANDLES_CACHE KYTY_NATIVE_GPU_PICK_CURSOR KYTY_NATIVE_GPU_TRANSLATE_FAST KYTY_NATIVE_GPU_LABEL_AHEAD KYTY_NATIVE_GPU_DIRECT_FRAME_UPLOAD \
            KYTY_SYNC_FASTPATH KYTY_AMM_FAST_RESERVE KYTY_APR_DIRECT KYTY_NATIVE_GPU_ACB_CUS_PER_SH KYTY_NATIVE_GPU_TRANSLATE_SPLIT KYTY_EVENT_FLAG_WAKE_UNLOCKED KYTY_AMPR_CROSS_WAKE KYTY_GUEST_CPU_THREADS KYTY_NATIVE_GPU_STREAM_SLICE_DW \
            KYTY_NATIVE_GPU_STREAM_SLICE_WORK KYTY_NATIVE_GPU_STREAM_SLICE_MS10 KYTY_NATIVE_GPU_STREAM_YIELD KYTY_NATIVE_GPU_PRT_NET_UNSYNC \
            KYTY_NATIVE_GPU_CTX_PRIORITY KYTY_NATIVE_GPU_GS_CUS_PER_SH KYTY_NATIVE_GPU_COND_WAITS_NATIVE KYTY_GUEST_MUTEX_FAST KYTY_DIRECT_MEMORY_SHRINK_MB \
            KYTY_FRAMEPOOL_GROW KYTY_VRR_ANCHOR KYTY_PRESENT_DIRECT_DETILE KYTY_FG_VRR_EARLY_REAL KYTY_FLIP_SUBMIT_DEPTH \
            KYTY_GTA_LIVE_INPLACE KYTY_GTA_IMAGE_PROBE KYTY_GTA_TEMPORAL KYTY_HLX_COLOR_TRANSFER KYTY_NATIVE_PSSR KYTY_QSSR_PRX \
            KYTY_PSSR_TRACE KYTY_PSSR_STAGE_DIR KYTY_PSSR_STAGE_IDS \
            KYTY_PAD_TRACKPADS KYTY_PAD_FOLLOW KYTY_PAD_FOLLOW_IDLE_MS KYTY_PAD_HAPTIC_RUMBLE \
            KYTY_STEAM_GRIP_HAPTICS KYTY_STEAM_GRIP_GAIN KYTY_AVPLAYER_CONVERT KYTY_AVPLAYER_TRIM \
            KYTY_AVPLAYER_THREADS KYTY_AVPLAYER_THREAD_PRIO KYTY_AVPLAYER_DROP KYTY_AVPLAYER_STATS \
            KYTY_GEM_LOCK_STATS KYTY_VRR_TRACE KYTY_QUIET_PLAY KYTY_FRAMEGEN_BACKEND KYTY_FRAMEGEN_KFD \
            KYTY_MAKO_FG_VARIANT KYTY_MAKO_FG_RUNTIME KYTY_MAKO_FG_MOTION KYTY_MAKO_FG_PACKAGE KYTY_MAKO_FG_HOST \
            KYTY_MAKO_FG_HUD_MASK KYTY_MAKO_FG_HUD_DIFF KYTY_MAKO_FG_GUIDE_LINES KYTY_MAKO_FG_MODE KYTY_MAKO_FG_FLOW \
            KYTY_MAKO_FG_DUMP KYTY_MAKO_FG_PACE_LOG KYTY_FRAMEGEN_DYNAMIC_CLOCK KYTY_LSFG_LIB KYTY_FRAMEGEN_LSFG_DLL \
            KYTY_FRAMEGEN_LSFG_PERF KYTY_FRAMEGEN_LSFG_FLOW KYTY_FRAMEGEN_LSFG_HUDLESS KYTY_FRAMEGEN_LSFG_UI_THRESHOLD \
            KYTY_FRAMEGEN_LSFG_UI_DEBUG KYTY_FRAMEGEN_LSFG_TIMING KYTY_FRAMEGEN_FP16 KYTY_NET_OFFLINE_ISOLATE; do
    if [[ -v "$name" ]]; then candidate_overrides["$name"]="${!name}"; fi
done
unset KYTY_PSSR_TRACKER_GO KYTY_PSSR_FG_TRACKER_GO KYTY_PSSR_MERGE_EOP KYTY_NATIVE_GPU_STREAM_REHEAD KYTY_NATIVE_GPU_STREAM_SLOT_RELEASE KYTY_NATIVE_GPU_STREAM_LIVE_FLUSH
unset KYTY_FLIP_RATE KYTY_FRAMEPOOL_GROW
# Capture before the legacy renderer override strip.
menu_settings="${KYTYPS5_MENU_SETTINGS:-}"
graphics_settings="${KYTYPS5_GRAPHICS_SETTINGS:-}"
graphics_smoke="${KYTY_GRAPHICS_SMOKE_TEST:-}"
cheat_smoke="${KYTY_CHEAT_SMOKE_TEST:-}"
telemetry_log="${KYTY_TELEMETRY_LOG:-}"
frame_times="${KYTY_FRAME_TIMES:-}"
hlx_timing="${KYTY_HLX_TIMING:-}"
hlx_fused_guides="${KYTY_HLX_FUSED_GUIDES:-}"
upscaler_fit="${KYTY_UPSCALER_FIT:-}"            # Etisare 81577cf3: size the upscaler to the job (opt-in)
upscaler_log="${KYTY_NATIVE_UPSCALER_LOG:-}"     # the native upscaler's JSON events (diagnostics)
native_gpu_ctl="${KYTY_NATIVE_GPU_CTL:-}"
upscaler_stall="${KYTY_NATIVE_UPSCALER_STALL:-}"
vblank_lead_ms="${KYTY_VBLANK_LEAD_MS:-}"
user_vrr="${KYTY_VRR:-}"
kfd_flush_on_map="${KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP:-}"
atomic_align="${KYTY_NATIVE_GPU_ATOMIC_ALIGN:-}"
thread_layout="${KYTY_THREAD_LAYOUT:-}"
thread_rt="${KYTY_THREAD_RT:-}"
amm_va_batch="${KYTY_AMM_VA_BATCH:-}"
amm_winmap="${KYTY_AMM_WINMAP:-}"
amm_winmap_batch="${KYTY_AMM_WINMAP_BATCH:-}"
dmem_winmap="${KYTY_DMEM_WINMAP:-}"
dmem_ranges="${KYTY_DMEM_WINMAP_RANGES:-}"
# The rollback profile skips the general KYTY_* strip.
unset KYTY_AMM_WINMAP KYTY_AMM_WINMAP_BATCH KYTY_DMEM_WINMAP KYTY_DMEM_WINMAP_RANGES
amm_demote="${KYTY_AMM_DEMOTE:-}"
amm_resident_pack="${KYTY_AMM_RESIDENT_PACK:-}"
kept_remap="${KYTY_NATIVE_GPU_KEPT_REMAP:-}"
zswap_policy_env="${KYTYPS5_ZSWAP_SHRINKER-}"
unset KYTYPS5_ZSWAP_SHRINKER
jitter32="${KYTY_GTA_JITTER32:-1}"
fg_edge="${KYTY_FRAMEGEN_EDGE:-1}"
fg_local="${KYTY_FRAMEGEN_LOCAL:-0.5,0.10,0.30}"
fg_timing="${KYTY_FRAMEGEN_TIMING:-0}"
fg_fuse_present="${KYTY_FG_FUSE_PRESENT:-}"
fg_pg="${KYTY_FRAMEGEN_PG:-1}"
fg_steady="${KYTY_FRAMEGEN_STEADY:-1}"
apr_lookahead="${KYTY_APR_LOOKAHEAD:-2}"
# MastaG kytyps5-run: a kernel without the BC-250 page-table patches (no amdgpu bc250_va_defer_tlb_flush) takes no
# explicit sync on mappings, so deferred page-table updates are forced off there; elsewhere the title default decides.
if [[ -v KYTY_GUEST_CPU_THREADS ]]; then requested_guest_threads="$KYTY_GUEST_CPU_THREADS"; fi
va_defer="${KYTY_NATIVE_GPU_VA_DEFER:-0}"
if [[ -d /sys/module/amdgpu/parameters && ! -e /sys/module/amdgpu/parameters/bc250_va_defer_tlb_flush ]]; then va_defer=0; fi
apr_fadvise="${KYTY_APR_FADVISE:-random}"
case "$apr_lookahead" in 0|1|2|3) ;; *) apr_lookahead=2 ;; esac
case "$apr_fadvise" in normal|random|sequential) ;; *) apr_fadvise=random ;; esac
requested_defer= requested_advice=
if [[ -v KYTY_NATIVE_GPU_VA_DEFER ]]; then requested_defer="$va_defer"; fi
if [[ -v KYTY_APR_FADVISE ]]; then requested_advice="$apr_fadvise"; fi
unmap_requested="${KYTYPS5_UNMAP_BATCH:-1}"
unmap_explicit="${KYTYPS5_UNMAP_BATCH+set}"
ab_trace="${KYTYPS5_UNMAP_AB_TRACE:-0}"
audio_test="${KYTY_BC250_AUDIO_TEST:-off}"
audio_binary="$bundle_root/emulator/kyty_emulator_audio"
case "$fg_mode" in off|fixed|adaptive) ;; *) fg_mode=off ;; esac
unset KYTY_SHARP_FG_MODE
# Native upscaler build (copy of the selector for the upscaling frontend build): captured before the KYTY_* strip.
up_build="${KYTY_NATIVE_UPSCALER_BUILD:-0}"; up_kind="${KYTY_UPSCALER:-game}"; up_preset="${KYTY_UPSCALE_PRESET:-dynamic}"
up_output="${KYTY_UPSCALE_OUTPUT:-}"
gta_fg_output_valid=1
case "$up_output" in
    1800|1440|1080) ;;
    ""|native|2160) up_output= ;;
    *) up_output=; gta_fg_output_valid=0 ;;
esac
up_fg="${KYTY_FRAMEGEN:-}"; case "$up_fg" in off|fsr3|fsr3_dynamic|auto|mako|mako_dynamic|lsfg) ;; *) up_fg= ;; esac
fg_asked="$up_fg" fit_asked="$upscaler_fit" fuse_asked="$fg_fuse_present" layout_asked="$thread_layout" fg_lines_asked="${KYTY_FRAMEGEN_LIVE_LINES:-}"
winmap_asked="$amm_winmap" winmap_batch_asked="$amm_winmap_batch"
case "$up_kind" in auto|game|qssr|hlx_fsr4|hlx_fsr4_full|hlx_dlss_e) ;; *) up_kind=game ;; esac
fg_reconstruct="${KYTY_FRAMEGEN_RECONSTRUCT:-1}"
unset KYTY_FRAMEGEN_RECONSTRUCT
gta_fg_lines="${KYTY_FRAMEGEN_LIVE_LINES:-}"
unset KYTY_FRAMEGEN_LIVE_LINES KYTY_FRAMEGEN_WORKING_HEIGHT KYTY_FRAMEGEN_GUIDE_HEIGHT
gta_live_requested="${KYTY_GTA_LIVE_RENDER:-1}"
unset KYTY_GTA_LIVE_RENDER KYTY_YOTEI_LIVE_RENDER KYTY_FRAMEGEN_LIVE KYTY_GTA_LIVE_UPSCALER
unset KYTY_NATIVE_UPSCALER_BUILD KYTY_UPSCALER KYTY_UPSCALE_PRESET KYTY_UPSCALE_OUTPUT KYTY_FRAMEGEN KYTY_RENDER_PRESET_PATCH
# The validated copy (development builds use other names, so they never change what the launcher runs).
upscaler_binary="$bundle_root/emulator/kyty_emulator_native_upscaler"
unset ENABLE_LSFGVK ENABLE_LSFGVK_EXPERIMENTAL LSFGVK_CONFIG LSFGVK_PROFILE LSFGVK_ENV
unset VK_ADD_IMPLICIT_LAYER_PATH
# HLX FSR 4's skip list guard (prepare-runtime.py --hlx-skip-guard): off unless 1; captured before the KYTY_* strip
# (KYTYPS5_ survives it).
hlx_skip_guard="${KYTYPS5_HLX_SKIP_GUARD:-${KYTY_HLX_SKIP_GUARD:-0}}"
hlx_skip_retry="${KYTYPS5_HLX_SKIP_RETRY:-${KYTY_HLX_SKIP_RETRY:-0}}"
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
# GTA VI titles with the native GTA core and its tested routes: PPSA38500 and PPSA01547 (EU). The exact executables
# (01.002.001 and 01.003.001) are bound below by their tested profiles and checked again by the core
# (src/loader/gtaBuild.h). The integrated trainer, Vice Suite, MastaG's flag set and the TAA live render stay with
# PPSA38500 01.002.001, which they were made on.
gta_title=0
case "$content_title" in PPSA38500|PPSA01547) gta_title=1 ;; esac
# Marvel's Wolverine: "Auto" is native motion, on whatever the game's PSSR inputs or TAA route gives.
if [[ "$up_fg" == auto && "$content_title" == PPSA03671 && ! -v candidate_overrides[KYTY_FRAMEGEN_BACKEND] ]]; then
    up_fg=fsr3; candidate_overrides[KYTY_FRAMEGEN_BACKEND]=native-motion
fi
title_env_names=()
# The native preset uses the same packaged per-title environment as kytyps5-run.
# Import it after the legacy override strip, before explicit per-game settings.
# Read only the trusted bundle. Never evaluate values as shell commands.
if [[ "$mode" == upstream && "$runtime_backend" == dmoraza && "$runtime_preset" == dmoraza &&
      "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 && "${KYTYPS5_UPSTREAM_AUDIT:-0}" != 1 &&
      "$content_title" =~ ^[A-Z]{4}[0-9]{5}$ && -f "$bundle_root/title-defaults/$content_title.json" ]]; then
    title_env="$(python3 -I - "$bundle_root/title-defaults/$content_title.json" <<'PY'
import json, os, re, sys
with open(sys.argv[1], encoding="utf-8") as f:
    defaults = json.load(f)
values = dict(defaults.get("env", {}))
if len(os.sched_getaffinity(0)) >= 16:
    values.update(defaults.get("env_16cpu", {}))
params = "/sys/module/amdgpu/parameters"
if os.path.isdir(params) and not os.path.exists(params + "/bc250_va_defer_tlb_flush"):
    values.update(defaults.get("env_stock_kernel", {}))
    if "KYTY_NATIVE_GPU_VA_DEFER" in values:
        values["KYTY_NATIVE_GPU_VA_DEFER"] = "0"
for name, value in values.items():
    if re.fullmatch(r"KYTY_[A-Z0-9_]+", name) and isinstance(value, str) and not any(c in value for c in "\r\n\0"):
        print(name + "=" + value)
PY
)"
    while IFS='=' read -r name value; do
        [[ -n "$name" ]] || continue
        case "$name" in
            KYTY_DIRECT_MEMORY_MB) continue ;; # hardware and GTT check on the tested route below
            KYTY_AMM_WINMAP) amm_winmap="${amm_winmap:-$value}"; continue ;;
            KYTY_NATIVE_GPU_VA_DEFER) va_defer="${requested_defer:-$value}"; value="$va_defer" ;;
            KYTY_APR_FADVISE) apr_fadvise="${requested_advice:-$value}"; value="$apr_fadvise" ;;
            KYTY_THREAD_LAYOUT) thread_layout="${thread_layout:-$value}"; value="$thread_layout" ;;
            KYTY_GUEST_CPU_THREADS) value="${requested_guest_threads-$value}" ;;
        esac
        export "$name=$value"
        title_env_names+=("$name")
    done <<< "$title_env"
fi
if [[ -z "$zswap_policy_env" ]]; then
    zswap_policy="$(python3 -I "$bundle_root/prepare-runtime.py" --zswap-policy "${content_title:-}" "${game_arg:-}" 2>/dev/null || echo auto)"
else
    zswap_policy="$zswap_policy_env"
fi
case "$zswap_policy" in auto|enabled|disabled) ;; *) zswap_policy=auto ;; esac

# Since 0.1.1 the Helix routes run on the consolidated backend (the Helix hand-off, KYL4, native ray tracing and the
# same fixes as PPSA38500). As of 0.1.2, every tested title runs on the consolidated core by default: ASTRO BOT, Ghost of
# Yotei, Marvel's Wolverine (with the AMM/APR cross-queue deadlock resolved via KYTY_AMM_APR_ORDER=0), and Demon's
# Souls (controlled A/B confirmed locked 30->60 FPS with Helix FSR 4 + FSR 3 FG on consolidated 0.1.2, whereas the
# 0.1.0 compatibility backend paused FSR 3 FG under BC-250 memory pressure).
# KYTYPS5_LEGACY_UPSCALER_BACKEND=1 (0.1.0 routing) or 0 (consolidated) remains available as an explicit fallback.
case "$legacy_request" in
    0|1) legacy_upscaler="$legacy_request" ;;
    *) legacy_upscaler=0 ;;
esac
if [[ "$legacy_upscaler" != 1 ]]; then upscaler_binary="$upstream"; fi

# PPSA03671 paces its frames with a compute shader that spins on the GPU clock until a target its CPU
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
      ( -x "$auto_binary" || ( "$gta_title" == 1 && -x "$bundle_root/emulator/kyty_emulator_gta_vi" ) ) &&
      ( "$up_build" == 1 || "$gta_title" == 1 ) ]]; then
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
# PPSA03671: the static scan does not find its temporal upscaler (the resolve was found at run time), so the
# package carries the tested profile (upscalers/title-profiles) for the executable it was made with. It is used only
# when this copy's executable is that one (same SHA-256 as the scan's); a copy into the profile folder keeps the
# calibration the emulator caches next to it. The render presets fix the render size; Dynamic keeps the game's own.
title_profiles="$bundle_root/upscalers/title-profiles"
gta_binary="$bundle_root/emulator/kyty_emulator_gta_vi"
gta_profile=
gta_live=0
gta_tested=0   # the tested profile of one of the core's exact GTA VI executables (PSSR route, FG, live PSSR)
gta_build_id=  # TITLE-VERSION of that executable (render preset generator)
if [[ "$mode" == upstream && "$gta_title" == 1 && -x "$gta_binary" && -f "$up_profile" ]]; then
    gta_profile="$(python3 -I "$bundle_root/prepare-runtime.py" --gta-profile "$up_profile")" || gta_profile=
    case "${gta_profile##*/}" in
        PPSA38500-01.002.001-f32c890c6adf.tested.json) gta_tested=1 gta_build_id=PPSA38500-01.002.001 ;;
        PPSA01547-01.003.001-c6ffaa504ac5.tested.json) gta_tested=1 gta_build_id=PPSA01547-01.003.001 ;;
        PPSA38500-01.002.001-4a8b2d1dc72d.tested.json) gta_build_id=PPSA38500-01.002.001 ;;
    esac
    if [[ -n "$gta_profile" ]] && ! "$gta_binary" --help >/dev/null 2>&1; then
        echo '[Kyty launcher] This host cannot run the CachyOS PPSA38500 backend. Using the standard backend.' >&2
        gta_profile=
    fi
    if [[ -n "$gta_profile" ]]; then
        up_profile="$gta_profile" up_state=available up_fg_state=available up_adapter=taa_static_v1
        if [[ "$up_kind" == game ]]; then up_output=; fi
        case "$up_preset" in
            quality|balanced|performance|ultra_performance) ;;
            dlaa|ultra_quality)
                # PPSA38500's fixed render-target pool holds up to 2560x1440 (base PS5); larger sizes stop the game.
                echo "[Kyty launcher] PPSA38500: $up_preset is not supported for PPSA38500 (its render-target pool holds up to 2560x1440); using Quality for this launch. The saved setting is unchanged." >&2
                up_preset=quality ;;
            *) up_preset=quality ;;
        esac
        # PPSA01547 has the PSSR route only (the TAA route knows PPSA38500's executables): start with what that route takes.
        # Render size, HLX DLSS / FSR 4 and frame generation change live in the PS menu.
        if [[ "$gta_build_id" == PPSA01547-* && "$up_kind" != game ]]; then
            gta_asked="$up_kind $up_preset ${up_output:-2160}"
            case "$up_kind" in
                auto) up_kind=hlx_fsr4; [[ -f "$beta_data/upscalers/dlls/hlx-dlss/helixsr.dll" ]] && up_kind=hlx_dlss_e ;;
                hlx_fsr4_full) up_kind=hlx_fsr4 ;;
            esac
            up_preset=performance up_output=
            unset "candidate_overrides[KYTY_NATIVE_PSSR]"
            if [[ "$gta_asked" != "$up_kind performance 2160" ]]; then
                echo "[Kyty launcher] PPSA01547: HelixSR starts at 1080p -> 4K on the game's PSSR inputs ($up_kind). Other render sizes are in the PS menu, live." >&2
            fi
        fi
        # (the game's own upscaler: on 0.1.9's core only, which has the hooks for it)
        if [[ "$gta_live_requested" == 1 && ( "$up_kind" == hlx_* || "$up_kind" == qssr || ( "$up_kind" == game && "$content_title" == PPSA38500 ) ) && "$fg_mode" == off && -z "$up_output" &&
              "$runtime_backend" == dmoraza && "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 &&
              "${gta_profile##*/}" == PPSA38500-01.002.001-f32c890c6adf.tested.json ]]; then
            gta_live=1
        fi
        if [[ "$up_kind" != game || "$gta_live" == 1 ]]; then
            gta_out_h="${up_output:-2160}"
            gta_use_jitter=0
            case "${gta_profile##*/}" in
                PPSA38500-01.002.001-f32c890c6adf.tested.json|PPSA38500-01.002.001-4a8b2d1dc72d.tested.json|PPSA01547-01.003.001-c6ffaa504ac5.tested.json)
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
            gta_plan="$(dirname -- "$gta_profile")/${gta_build_id%%-*}-render-${up_preset}-${gta_out_h}p${gta_use_jitter:+-j${gta_use_jitter}}.json"
            if [[ -f "$gta_gen" && -n "$gta_build_id" ]] && gta_sizes="$(python3 -I "$gta_gen" "$up_preset" "$gta_out_h" "$gta_plan" --build "$gta_build_id" $([[ "$gta_use_jitter" == 1 ]] && echo --jitter32))"; then
                export KYTY_RENDER_PRESET_PATCH="$gta_plan"
                gta_render_wh="${gta_sizes%% *}"
                gta_out_wh="${gta_sizes#* }"
                echo "[Kyty launcher] PPSA38500: $up_preset renders at $gta_render_wh -> HLX $gta_out_wh." >&2
            elif [[ "$gta_build_id" == PPSA38500-01.002.001 ]]; then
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
            fi
        fi
        # These are the native mapping and streaming settings used in the CachyOS gameplay tests.
        export KYTY_NATIVE_GPU_VA_EXPLICIT=1 KYTY_NATIVE_GPU_VA_DEFER="$va_defer" KYTY_NATIVE_GPU_PRESPLIT_EXACT=1
        export KYTY_APR_HOST_ARCHIVE=1 KYTY_APR_ARCHIVE_CACHE=1 KYTY_APR_LOOKAHEAD="$apr_lookahead" KYTY_APR_ARCHIVE_COPY_ONCE=1
        export KYTY_AMM_UNBIND_BATCH=1 KYTY_ACM_ASYNC=1 KYTY_ACM_TWO_LEVEL=1 KYTY_ACM_STATS=0
        # huma0xB 129e35554: three of four sounds in the city were decoded before; they come from a table (bit for bit the same).
        export KYTY_SOUND_MEMORY="${KYTY_SOUND_MEMORY:-1}"
        # MastaG 17999d32: the indexed pass-1 AMM search (same placements as the legacy walk; compare mode 2 matched
        # through the dense city). Only this title; an explicit value (0 legacy, 2 compare) is kept.
        export KYTY_AMM_FAST_RESERVE="${KYTY_AMM_FAST_RESERVE:-1}"
        # 16-CPU hosts (8-core BC-250): MastaG f1f24ea33 went back to the title's own CPU masks (layout 1; "host" put
        # the title's threads anywhere and made the vblank thread wake late), the audio decoders on Kyty's CPUs.
        # A 6-core board (12 CPUs) keeps Kyty's defaults; explicit KYTY_THREAD_LAYOUT/KYTY_GUEST_CPU_THREADS win.
        if (( $(nproc 2>/dev/null || echo 0) >= 16 )); then
            if [[ -z "$thread_layout" ]]; then
                # Preserve the fixed host baseline in isolated translation/label audits.
                thread_layout=1
                if [[ "${KYTYPS5_UPSTREAM_AUDIT:-0}" == 1 ]]; then thread_layout=host; fi
                export KYTY_THREAD_LAYOUT="$thread_layout"
            fi
            if [[ ! -v KYTY_GUEST_CPU_THREADS ]]; then export KYTY_GUEST_CPU_THREADS=; fi
        fi
        export KYTY_NATIVE_GPU_REGISTER_ONCE=1 KYTY_NATIVE_GPU_PACK_RESTORE=1 KYTY_NATIVE_GPU_TYPED_BASE_ELISION=1
        export KYTY_PM4_FLAT_REUSE=0 KYTY_QUIET_PLAY=1
        # PPSA38500 [2, 336] is empirically verified as the per-frame R8 reactive/particle mask (0 on opaque geometry,
        # non-zero on unvectored moving leaves/particles). Keep it enabled unless the user explicitly sets 0.
        if [[ "$user_gta_taa_mask" == 0 ]]; then
            export KYTY_GTA_TAA_MASK=0
        else
            export KYTY_GTA_TAA_MASK=1
        fi
        # In strict temporal mode (KYTY_GTA_TEMPORAL=1), default despeckle off (0) to preserve 1 px wires, foliage,
        # and highlights; explicit KYTY_HLX_DESPECKLE always wins, and the default route stays at 1.
        default_hlx_despeckle=1
        if [[ "${candidate_overrides[KYTY_GTA_TEMPORAL]:-}" == 1 ]]; then
            default_hlx_despeckle=0
        fi
        export KYTY_HLX_EARLY_GUIDES=1 KYTY_HLX_DESPECKLE="${user_hlx_despeckle:-$default_hlx_despeckle}" KYTY_UPSCALER_COMPOSITE_KEEP_TAA=0
        # 12-19 merge: no forced KYTY_DUALSENSE_BT_HAPTICS=0 any more. On Bluetooth that turned the DualSense's HD haptics into
        # plain rumble and silenced its speaker; Superkeka's default (haptics and speaker over report 0x39) held on this link.
        export KYTY_APR_FADVISE="$apr_fadvise" KYTY_ZAR_FADVISE=random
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
        # The FG backend (FSR 3, MAKO FG 2x or dynamic, LSFG): every one takes the route's guides; the checks below
        # treat any of them as "fsr3" (FG on) and the backend chosen is put back before KYTY_FRAMEGEN is exported.
        gta_fg_backend=fsr3
        case "$up_fg" in mako|mako_dynamic|lsfg) gta_fg_backend="$up_fg" ;; esac
        if [[ "$up_kind" != game && "$fg_mode" == off && ( "$up_fg" == auto || "$up_fg" == fsr3 || "$up_fg" == fsr3_dynamic ||
              "$gta_fg_backend" != fsr3 ) ]]; then
            up_fg=fsr3
        else
            up_fg=off
        fi
        # The title's live resize executor is 4K-only. FG can switch independently on a fixed lower HLX output.
        if [[ "$gta_live_requested" == 1 && ( "$up_kind" == hlx_* || "$up_kind" == qssr ) && "$fg_mode" == off &&
              "$runtime_backend" == dmoraza && "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 &&
              "$gta_tested" == 1 &&
              "${up_output:-2160}" != 1800 ]]; then
            export KYTY_FRAMEGEN_LIVE=1
            case "${up_output:-2160}/$gta_fg_lines" in
                2160/2160|2160/1440|1440/1440|1440/1080|1080/1080) export KYTY_FRAMEGEN_LIVE_LINES="$gta_fg_lines" ;;
                2160/) if [[ "$up_fg" == fsr3 ]]; then export KYTY_FRAMEGEN_LIVE_LINES=1440; fi ;;
                1440/|1080/) ;;
                *) echo "[Kyty launcher] Unsupported FG height for ${up_output:-2160}p output. Frame generation left off." >&2
                   up_fg=off ;;
            esac
        elif [[ -n "$gta_fg_lines" && "$up_fg" == fsr3 ]]; then
            echo '[Kyty launcher] A live FG height was requested outside a live session. Frame generation left off.' >&2
            up_fg=off
        elif [[ "$up_output" == 1800 && "$up_fg" == fsr3 ]]; then
            echo '[Kyty launcher] No PPSA38500 frame generation quality for 1800p output. Frame generation left off.' >&2
            up_fg=off
        fi
        if [[ "$gta_fg_output_valid" != 1 ]]; then
            echo '[Kyty launcher] Unsupported output for PPSA38500 frame generation. Frame generation left off.' >&2
            up_fg=off
            unset KYTY_FRAMEGEN_LIVE_LINES
        fi
        # Both live and restart-only GTA routes use the core's output-sized buffers and memory checks.
        if [[ "$up_fg" == fsr3 || "${KYTY_FRAMEGEN_LIVE:-}" == 1 ]]; then
            export KYTY_FRAMEGEN_REQUIRE_HUDLESS=1 KYTY_FRAMEGEN_OPTICAL_FLOW_DIVISOR=2
            export KYTY_FRAMEGEN_MV_CHECK=0 KYTY_FRAMEGEN_MV_DEPTH_BOUNDARY=0 KYTY_FRAMEGEN_MV_NO_ZERO=0
            export KYTY_FRAMEGEN_RGBA8_HUD_GUARD=1 KYTY_FRAMEGEN_TIMING="$fg_timing"
        fi
        # v0.1.9: PPSA38500 HelixSR inputs. Default (launcher "PPSA38500 HelixSR inputs" = auto): the title's own PSSR (mfsr2)
        # inputs on the guarded base-mode PSSR path, where the emulator turns on the checkerboard silhouette repair and
        # the HDR tone-map bridge. "taa" keeps the v0.1.8 route: HelixSR through the TAA pass inputs. The PSSR route
        # needs what the loader's install gate checks (src/loader/gtaPssrInstall.h): HLX DLSS, Performance (1080p ->
        # 4K), no output override, the 12800 MiB budget, and native FG off or FSR 3 (fixed 2x on the PSSR route).
        # Anything else keeps the TAA route for this launch. In a live PSSR session, the PS menu switches fixed 2x FG
        # (HUD-less, interpolated at 1440p by default or 2160p full output, independent of the render size and upscaler),
        # internal render size (1080/1296/1440), and HLX DLSS <-> HLX FSR 4 (via the separate KHL2 exposure helper) for
        # the running session without modifying saved launcher defaults.
        gta_inputs="${candidate_overrides[KYTY_NATIVE_PSSR]:-auto}"
        if [[ "$gta_inputs" == auto || "$gta_inputs" == hlx-hdr ]]; then
            # Only an executable the core's exact-build table knows (gtaBuild.h, bound through its tested profile): on any
            # other one the core's install gate refuses and stops the launch.
            if [[ "$gta_tested" == 1 && ( "$up_kind" == hlx_dlss_e || "$up_kind" == qssr || ( "$up_kind" == hlx_fsr4 && "$gta_build_id" == PPSA01547-* ) ) &&
                  "$up_preset" == performance && -z "$up_output" &&
                  "${KYTY_DIRECT_MEMORY_MB:-}" == 12800 && "$fg_mode" == off && ( "$up_fg" == off || "$up_fg" == fsr3 ) &&
                  "${candidate_overrides[KYTY_GTA_TEMPORAL]:-0}" != 1 && "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 ]]; then
                # Live PSSR graphics changes use PssrLive (KYTY_PSSR_LIVE=1), never TAA live render (KYTY_GTA_LIVE_RENDER).
                pssr_live=0
                if [[ "$gta_live_requested" == 1 && "$runtime_backend" == dmoraza && "$gta_tested" == 1 ]]; then
                    pssr_live=1
                fi
                gta_live=0 gta_pssr=1
                unset KYTY_FRAMEGEN_LIVE KYTY_LOG_DIRECT_MEMORY KYTY_LIVE_RENDER_SCALE
                if [[ "$up_fg" == fsr3 && -z "$fg_fuse_present" ]]; then fg_fuse_present=0; fi
                # Preserve explicit opt-in GPU timestamps on the PSSR route.
                export KYTY_FRAMEGEN_TIMING="$fg_timing"
                export KYTY_NATIVE_PSSR=hlx-hdr KYTY_GTA_PSSR_BASE=hlx-hdr KYTY_HLX_MEMORY_GUARD=1
                export KYTY_HLX_EARLY_START=0 KYTY_HLX_EARLY_RELEASE=0 KYTY_HLX_EARLY_GUIDES=0
                if [[ "$pssr_live" == 1 ]]; then
                    export KYTY_PSSR_LIVE=1 KYTY_PSSR_FRAMEGEN=1 KYTY_FRAMEGEN_LIVE=1
                else
                    unset KYTY_PSSR_LIVE
                    if [[ "$up_fg" == fsr3 ]]; then
                        export KYTY_PSSR_FRAMEGEN=1
                        export KYTY_FRAMEGEN_REQUIRE_HUDLESS=1
                    else
                        unset KYTY_PSSR_FRAMEGEN KYTY_FRAMEGEN_WORKING_HEIGHT KYTY_FRAMEGEN_GUIDE_HEIGHT
                    fi
                fi
                if [[ "$up_fg" == fsr3 ]]; then
                    echo "[Kyty launcher] PPSA38500: HelixSR on the game's PSSR inputs ($up_kind, 1080p -> 4K) with frame generation ($gta_fg_backend). \"PPSA38500 HelixSR inputs = taa\" selects the TAA inputs." >&2
                else
                    echo "[Kyty launcher] PPSA38500: HelixSR on the game's PSSR inputs ($up_kind, 1080p -> 4K). \"PPSA38500 HelixSR inputs = taa\" selects the TAA inputs." >&2
                fi
            elif [[ "$gta_build_id" == PPSA01547-* ]]; then
                if [[ "$up_kind" != game ]]; then
                    echo '[Kyty launcher] PPSA01547: HelixSR needs the 12800 MiB budget (14 GiB of GTT) and no Lossless Scaling layer; the game keeps its own upscaler for this launch.' >&2
                fi
                up_kind=game up_fg=off
                unset KYTY_RENDER_PRESET_PATCH KYTY_FRAMEGEN_LIVE KYTY_FRAMEGEN_LIVE_LINES
            else
                echo '[Kyty launcher] PPSA38500: HelixSR on the TAA inputs for this launch (the PSSR inputs need HLX DLSS, Performance, the default output, the 12800 MiB budget and native FG off or FSR 3).' >&2
            fi
        fi
        # Validated BC-250 v0.1.9 PPSA38500 performance defaults (dmoraza backend/preset, non-safe/non-audit).
        # Every switch stays user-overridable and fails closed on stock kernels (WinMap / LiveVmFlush).
        if [[ "$runtime_backend" == dmoraza && "$runtime_preset" == dmoraza && "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 && "${KYTYPS5_UPSTREAM_AUDIT:-0}" != 1 ]]; then
            # Match the tested FIFO run: follow Gamescope VRR unless explicitly overridden.
            # Leave DCC opt-in and retain direct detile as the import fallback.
            export KYTY_PRESENT_TILED_IMPORT=1
            if [[ -z "$upscaler_fit" ]]; then upscaler_fit=1; fi
            if [[ "$fg_reconstruct" == 1 ]]; then export KYTY_FRAMEGEN_RECONSTRUCT=1; fi
            export KYTY_VRR_ANCHOR="${candidate_overrides[KYTY_VRR_ANCHOR]:-1}"
            export KYTY_FG_VRR_EARLY_REAL="${candidate_overrides[KYTY_FG_VRR_EARLY_REAL]:-1}"
            export KYTY_PRESENT_DIRECT_DETILE="${candidate_overrides[KYTY_PRESENT_DIRECT_DETILE]:-1}"
            export KYTY_PRESENT_MULTI_DETILE=1
            export KYTY_NATIVE_GPU_DIRECT_FRAME_UPLOAD="${candidate_overrides[KYTY_NATIVE_GPU_DIRECT_FRAME_UPLOAD]:-1}"
            if [[ -z "$vblank_lead_ms" ]]; then export KYTY_VBLANK_LEAD_MS=6; fi
            export KYTY_NATIVE_GPU_STREAM_VM_RENEW=1
            export KYTY_NATIVE_GPU_STREAM_REHEAD="${candidate_overrides[KYTY_NATIVE_GPU_STREAM_REHEAD]:-1}"
            export KYTY_NATIVE_GPU_STREAM_SLOT_RELEASE="${candidate_overrides[KYTY_NATIVE_GPU_STREAM_SLOT_RELEASE]:-1}"
            export KYTY_NATIVE_GPU_STREAM_LIVE_FLUSH="${candidate_overrides[KYTY_NATIVE_GPU_STREAM_LIVE_FLUSH]:-2}"
            export KYTY_NATIVE_GPU_PICK_CURSOR="${candidate_overrides[KYTY_NATIVE_GPU_PICK_CURSOR]:-1}"
            export KYTY_SYNC_FASTPATH="${candidate_overrides[KYTY_SYNC_FASTPATH]:-1}"
            export KYTY_APR_ONE_POLLER="${candidate_overrides[KYTY_APR_ONE_POLLER]:-1}"
            export KYTY_AMPR_CROSS_WAKE="${candidate_overrides[KYTY_AMPR_CROSS_WAKE]:-1}"
            export KYTY_NATIVE_GPU_CTX_PRIORITY="${candidate_overrides[KYTY_NATIVE_GPU_CTX_PRIORITY]:-low}"
            export KYTY_AMM_VA_BATCH="${amm_va_batch:-1}"
            export KYTY_AMM_DEMOTE="${amm_demote:-1}"
            export KYTY_AMM_RESIDENT_PACK="${amm_resident_pack:-1}"
            export KYTY_AMM_SKIP_RESERVED_UNMAP=1
            export KYTY_AMM_RENDERER_BATCH=1
            export KYTY_AMM_SKIP_PRESENT_DRAIN=1
            export KYTY_AMM_APR_ORDER="${user_amm_apr_order:-1}"
            export KYTY_ZAR_DONTNEED=1
            export KYTY_HLX_PRERECORD=1
            export KYTY_HLX_FUSED_GUIDES=1
            export KYTY_FRAMEGEN_MEMORY_GUARD=1
            if [[ "${gta_pssr:-0}" == 1 ]]; then
                export KYTY_PSSR_MERGE_EOP="${candidate_overrides[KYTY_PSSR_MERGE_EOP]:-1}"
                export KYTY_PSSR_CB_SIL=1
                if [[ "${KYTY_FRAMEGEN_LIVE_LINES:-}" == 1440 ]]; then
                    export KYTY_PSSR_FG_TRACKER_GO="${candidate_overrides[KYTY_PSSR_FG_TRACKER_GO]:-1}"
                fi
            fi
            if [[ -z "$amm_winmap" ]]; then amm_winmap=1; fi
            if [[ -z "$amm_winmap_batch" ]]; then amm_winmap_batch=1; fi
        fi
    fi
fi
tested=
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
        # Kyty writes what it measures itself to the same file: <file>.shipped has the SHA-256 of the tested one put there,
        # so another tested one takes its place (the old file kept as .old) and one measured since stays.
        tested_cal="${tested%.json}.calibration.json" cal_copy="${tested_copy%.json}.calibration.json"
        if [[ -f "$tested_cal" ]]; then
            cal_sha="$(sha256sum < "$tested_cal")"
            if [[ ! -f "$cal_copy" || "$(cat -- "$cal_copy.shipped" 2>/dev/null)" != "$cal_sha" ]]; then
                [[ -f "$cal_copy" ]] && ! cmp -s -- "$tested_cal" "$cal_copy" && mv -f -- "$cal_copy" "$cal_copy.old"
                cp -f -- "$tested_cal" "$cal_copy" 2>/dev/null && printf '%s\n' "$cal_sha" > "$cal_copy.shipped" || true
            fi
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
            # Render presets (ppsa03671-render-preset.py): each graphics mode renders at its own target / the preset's
            # ratio (Fidelity and the menus upscale to 3840x2160, Performance to 2560x1440, whatever the window size;
            # the output choice only scales the window), always below the target (Native AA one step below).
            # Dynamic keeps the game's own resolution range.
            # With frame generation on, Fidelity renders at most 1920x1080: larger sizes leave its 30 fps no room for
            # frame generation and fall to 20-28 (measured; see the script).
            ppsa03671_drs= ppsa03671_fg= ppsa03671_fg_note=
            case "$up_fg" in fsr3|fsr3_dynamic|auto|mako|mako_dynamic|lsfg) ppsa03671_fg=--framegen ;; esac
            [[ "$fg_mode" != off ]] && ppsa03671_fg=--framegen
            # Native motion costs 0.9 ms of GPU instead of FSR 3's 2.6 (4K, 2026-12-22): Fidelity keeps its size.
            if [[ "$up_fg" == fsr3 && "${candidate_overrides[KYTY_FRAMEGEN_BACKEND]:-}" == native-motion &&
                  "${candidate_overrides[KYTY_NATIVE_PSSR]:-auto}" != taa ]]; then ppsa03671_fg=; fi
            case "$up_preset" in
                dlaa|ultra_quality|quality|balanced|performance|ultra_performance)
                    ppsa03671_drs="$(dirname -- "$up_profile")/PPSA03671-render-${up_preset}${ppsa03671_fg:+-fg}.json"
                    if ! ppsa03671_sizes="$(python3 -I "$title_profiles/ppsa03671-render-preset.py" "$up_preset" "$ppsa03671_drs" $ppsa03671_fg)"; then
                        echo "[Kyty launcher] PPSA03671: the $up_preset render preset could not be prepared; the game keeps its own resolution." >&2
                        ppsa03671_drs=
                    else
                        [[ -n "$ppsa03671_fg" ]] && ppsa03671_fg_note=" (frame generation on: Fidelity at most 1920x1080, so it keeps 30 fps)"
                        echo "[Kyty launcher] PPSA03671: $up_preset renders Fidelity at ${ppsa03671_sizes% *} (to 3840x2160) and Performance at ${ppsa03671_sizes#* } (to 2560x1440)$ppsa03671_fg_note." >&2
                    fi ;;
            esac
            if [[ "$up_kind" != game && -n "$ppsa03671_drs" && -f "$ppsa03671_drs" ]]; then export KYTY_RENDER_PRESET_PATCH="$ppsa03671_drs"; fi
            echo "[Kyty launcher] PPSA03671: the package's tested upscaler profile ($(basename -- "$tested"))." >&2
        fi
    else
        echo "[Kyty launcher] PPSA03671: this copy's executable is not the one the package's upscaler profile was tested with; the game keeps its own upscaler." >&2
    fi
fi
# PPSA38500: the FG backend chosen (MAKO FG, LSFG) after the route's checks, which counted it as "fsr3".
if [[ "$up_fg" == fsr3 && -n "${gta_fg_backend:-}" ]]; then up_fg="$gta_fg_backend"; fi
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
    # The scanned generic route (not PPSA38500's or ASTRO BOT's own). Since 0.1.1 all routes share one executable, so the
    # route is recorded here instead of being told apart by the executable's path.
    if [[ -z "$gta_profile" && "$astro_manual" != "1" ]]; then scanned_route=1; fi
    export KYTY_UPSCALER_PROFILE="$up_profile" KYTY_UPSCALER="$up_kind" KYTY_UPSCALE_PRESET="$up_preset"
    if [[ -n "$up_output" ]]; then export KYTY_UPSCALE_OUTPUT="$up_output"; fi
    # Native frame generation, unless Lossless Scaling FG was chosen for this launch (one frame generator only).
    if [[ "$fg_mode" == off && ( "$up_fg" == off || ( -n "$up_fg" && "$up_fg_state" == available ) ) ]]; then export KYTY_FRAMEGEN="$up_fg"; fi
    if [[ "$gta_live" == 1 ]]; then
        export KYTY_GTA_LIVE_RENDER=1
        # Verified PPSA38500 main display. The presenter checks the actual layout and
        # falls back to the cached surface for conversion or incompatible flips.
        export KYTY_NATIVE_GPU_DIRECT_FRAME_UPLOAD=1
    fi
    auto_logs="${KYTYPS5_STATE_ROOT:-$beta_data}/logs"
    mkdir -p "$auto_logs"
    if [[ "${KYTYPS5_DIAGNOSTICS:-0}" == 1 ]]; then export KYTY_NATIVE_UPSCALER_LOG="$auto_logs/frontend-$(date +%Y%m%d-%H%M%S).jsonl"; fi
# Without a profile (scanner unavailable or failed): the previous rule, Ghost of Yotei and its validated build.
elif [[ -z "$up_profile" && "$up_build" == "1" && "$mode" == "upstream" && "$content_title" == "PPSA26344" && -x "$upscaler_binary" ]]; then
    selected="$upscaler_binary"
    case "$up_kind" in auto|hlx_fsr4_full) up_kind=hlx_fsr4 ;; esac # (that build has no automatic mode and no HLX FSR 4 Full)
    case "$up_fg" in auto) up_fg= ;; esac
    export KYTY_UPSCALER="$up_kind" KYTY_UPSCALE_PRESET="$up_preset"
    if [[ -n "$up_output" ]]; then export KYTY_UPSCALE_OUTPUT="$up_output"; fi
    # Native frame generation, unless Lossless Scaling FG was chosen for this launch (one frame generator only).
    if [[ -n "$up_fg" && "$fg_mode" == off ]]; then export KYTY_FRAMEGEN="$up_fg"; fi
    if [[ "${KYTYPS5_DIAGNOSTICS:-0}" == 1 ]]; then
        mkdir -p "${KYTYPS5_STATE_ROOT:-$beta_data}/logs"
        export KYTY_NATIVE_UPSCALER_LOG="${KYTYPS5_STATE_ROOT:-$beta_data}/logs/frontend-$(date +%Y%m%d-%H%M%S).jsonl"
    fi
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
# HLX FSR 4 Full (hlx_fsr4_full, opt-in, never a default): its DLL comes from the HelixSR import (dlls/hlx-full). Without
# it the launch takes HLX FSR 4, which has the same inputs and needs the files checked above (Kyty falls back the same way).
if [[ -z "$hlx_unavailable" && "${KYTY_UPSCALER:-}" == hlx_fsr4_full && ! -f "$KYTY_HLX_HOME/dlls/hlx-full/amd_fidelityfx_upscaler_dx12.dll" ]]; then
    echo '[Kyty launcher] Reconstruction requested: hlx_fsr4_full. Effective: hlx_fsr4. HLX FSR 4 Full is not in the imported HelixSR runtime (dlls/hlx-full).' >&2
    export KYTY_UPSCALER=hlx_fsr4
fi
if [[ -n "$hlx_unavailable" ]]; then
    echo "[Kyty launcher] Reconstruction requested: $requested_upscaler. Effective: game-native. To enable HLX, $hlx_unavailable." >&2
    export KYTY_UPSCALER=game
    unset KYTY_RENDER_PRESET_PATCH
    if [[ -n "$gta_profile" ]]; then
        unset KYTY_FRAMEGEN_WORKING_HEIGHT KYTY_FRAMEGEN_GUIDE_HEIGHT KYTY_FRAMEGEN_LIVE_LINES KYTY_NATIVE_PSSR KYTY_GTA_PSSR_BASE KYTY_PSSR_FRAMEGEN KYTY_PSSR_LIVE KYTY_FRAMEGEN_LIVE
        export KYTY_FRAMEGEN=off
    fi
fi
# QSSR (Native ML) uses a user-supplied libScePsmlMfsr2b.prx (never bundled for licensing reasons).
# If missing, fall back cleanly to game-native reconstruction with clear setup instructions.
if [[ "${KYTY_UPSCALER:-}" == qssr ]]; then
    qssr_prx="${candidate_overrides[KYTY_QSSR_PRX]:-${KYTY_QSSR_PRX:-}}"
    if [[ -z "$qssr_prx" || ! -r "$qssr_prx" ]]; then
        if [[ -r "$beta_data/qssr/libScePsmlMfsr2b.prx" ]]; then
            qssr_prx="$beta_data/qssr/libScePsmlMfsr2b.prx"
        elif [[ "$beta_data" == "${XDG_DATA_HOME:-$HOME/.local/share}/KytyPS5-Beta" &&
                -r "${XDG_DATA_HOME:-$HOME/.local/share}/KytyPS5-Native/qssr/libScePsmlMfsr2b.prx" ]]; then
            qssr_prx="${XDG_DATA_HOME:-$HOME/.local/share}/KytyPS5-Native/qssr/libScePsmlMfsr2b.prx"
        else
            qssr_prx=
        fi
    fi
    if [[ -z "$qssr_prx" ]]; then
        echo '[Kyty launcher] Reconstruction requested: qssr. Effective: game-native. QSSR (libScePsmlMfsr2b.prx) is not bundled; add your own with --setup-qssr <prx or Control Resonant> or Settings > Updates.' >&2
        export KYTY_UPSCALER=game
        unset KYTY_RENDER_PRESET_PATCH
        if [[ -n "$gta_profile" ]]; then
            unset KYTY_FRAMEGEN_WORKING_HEIGHT KYTY_FRAMEGEN_GUIDE_HEIGHT KYTY_FRAMEGEN_LIVE_LINES KYTY_NATIVE_PSSR KYTY_GTA_PSSR_BASE KYTY_PSSR_FRAMEGEN KYTY_PSSR_LIVE KYTY_FRAMEGEN_LIVE
            export KYTY_FRAMEGEN=off
        fi
    fi
fi
# Ghost of Yotei (PPSA26344) and Marvel's Wolverine (PPSA03671): HelixSR on the game's base-mode PSSR (libScePsml_mfsr2)
# inputs, with the frame generation options and live PS-menu switching of GTA VI's route (FSR 3 2x, Native-motion 2x, MAKO
# Flow/Game/Dynamic/Program, LSFG 2x, 1440p/2160p FG resolution, edge reconstruction, memory guard).
# KYTY_NATIVE_PSSR=auto|hlx-hdr, or KYTYPS5_PSSR_UNLOCK=1; "taa" keeps the title's FSR 3 / TAA inputs (the TAA core, below).
# auto on Marvel's Wolverine is PSSR for the executable the package's profile was made with, TAA for any other.
base_pssr=0
if [[ "$mode" == upstream && ( "$content_title" == PPSA26344 || "$content_title" == PPSA03671 ) &&
      "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 ]]; then
    title_pssr_req="${candidate_overrides[KYTY_NATIVE_PSSR]:-auto}"
    if [[ "$title_pssr_req" == auto && "$content_title" == PPSA03671 && -z "$tested" ]]; then title_pssr_req=taa; fi
    if [[ "${KYTYPS5_PSSR_UNLOCK:-0}" == 1 ]]; then title_pssr_req=hlx-hdr; fi
    if [[ ( "$title_pssr_req" == auto || "$title_pssr_req" == hlx-hdr ) && -z "$up_output" && "$fg_mode" == off &&
          ( "${KYTY_UPSCALER:-}" == hlx_dlss_e || "${KYTY_UPSCALER:-}" == hlx_fsr4 || "${KYTY_UPSCALER:-}" == hlx_fsr4_full || "${KYTY_UPSCALER:-}" == qssr || "${KYTY_UPSCALER:-}" == auto ) ]]; then
        if [[ "${KYTY_UPSCALER:-}" == auto ]]; then export KYTY_UPSCALER=hlx_fsr4; fi
        export KYTY_PSSR_UNLOCK=1 KYTY_NATIVE_PSSR=hlx-hdr KYTY_PSSR_FRAMEGEN=1
        export KYTY_HLX_EARLY_START=0 KYTY_HLX_EARLY_RELEASE=0 KYTY_HLX_EARLY_GUIDES=0
        base_pssr=1
        if [[ "$fg_mode" == off && "$runtime_backend" == dmoraza ]]; then
            export KYTY_FRAMEGEN_EDGE="$fg_edge" KYTY_FRAMEGEN_LOCAL="$fg_local"
            export KYTY_FRAMEGEN_PG="$fg_pg" KYTY_FRAMEGEN_STEADY="$fg_steady"
            export KYTY_FRAMEGEN_OPTICAL_FLOW_DIVISOR=2
            export KYTY_FRAMEGEN_MV_CHECK=0 KYTY_FRAMEGEN_MV_DEPTH_BOUNDARY=0 KYTY_FRAMEGEN_MV_NO_ZERO=0
            export KYTY_FRAMEGEN_TIMING="$fg_timing" KYTY_FRAMEGEN_MEMORY_GUARD=1
            if [[ "$fg_reconstruct" == 1 ]]; then export KYTY_FRAMEGEN_RECONSTRUCT=1; fi
            if [[ "${up_output:-2160}" != 1800 ]]; then
                export KYTY_FRAMEGEN_LIVE=1
                case "${up_output:-2160}/$gta_fg_lines" in
                    2160/2160|2160/1440|1440/1440|1440/1080|1080/1080) export KYTY_FRAMEGEN_LIVE_LINES="$gta_fg_lines" ;;
                    2160/) export KYTY_FRAMEGEN_LIVE_LINES=1440 ;;
                    1440/|1080/) ;;
                esac
            fi
            if [[ -n "$up_fg" && "$up_fg" != off && -z "$fg_fuse_present" ]]; then fg_fuse_present=0; fi
            if [[ -z "$upscaler_fit" ]]; then upscaler_fit=1; fi
        fi
        # Wolverine: the preset holds one of the game's own resolution steps at run time (RenderStepTable), so the PS menu can
        # change it live; the one-size table patch would leave nothing to change to. Under it a ceiling in the table: left
        # alone the game's dynamic resolution climbs to 1872 lines, which it cannot pay for next to the upscaler and frame
        # generation (18-28 fps instead of 30, 2026-12-22). Dynamic keeps the game's own range.
        if [[ "$content_title" == PPSA03671 ]]; then
            unset KYTY_RENDER_PRESET_PATCH KYTY_RENDER_RESOLUTION
            case "$up_preset" in
                dlaa|ultra_quality|quality|balanced|performance|ultra_performance)
                    wolverine_live="$(dirname -- "$up_profile")/PPSA03671-render-${up_preset}-live.json"
                    if wolverine_sizes="$(python3 -I "$title_profiles/ppsa03671-render-preset.py" "$up_preset" "$wolverine_live" --live)" && [[ -f "$wolverine_live" ]]; then
                        export KYTY_RENDER_PRESET_PATCH="$wolverine_live" KYTY_RENDER_RESOLUTION="fixed:${wolverine_sizes%% *}"
                        echo "[Kyty launcher] Marvel's Wolverine: Fidelity holds ${wolverine_sizes%% *} lines (never above ${wolverine_sizes#* }); the PS menu can change it live." >&2
                    else
                        # No ceiling then, but still a hold: the emulator moves it to the preset's own step at the first frame.
                        export KYTY_RENDER_RESOLUTION=fixed:1440
                        echo "[Kyty launcher] Marvel's Wolverine: the $up_preset ceiling could not be prepared; the render size is held without it." >&2
                    fi ;;
            esac
        fi
        echo "[Kyty launcher] $content_title: HelixSR on the game's PSSR (mfsr2) inputs (${KYTY_UPSCALER}, FG=${KYTY_FRAMEGEN:-off}). Set HelixSR inputs = TAA/FSR3 to use the non-PSSR route." >&2
    elif [[ "${KYTYPS5_PSSR_UNLOCK:-0}" == 1 ]]; then
        echo "[Kyty launcher] $content_title: PSSR unlock not available for this launch (needs an HLX upscaler, default output, no Lossless Scaling layer, no safe launch)." >&2
    fi
fi
# HLX FSR 4's skip list (HelixSR's HLX_FSR_skip.txt): named in the log before any helper starts, also when the game
# starts with its own upscaler (the PS menu can switch to HLX FSR 4 live). Stale lines are dropped only with
# KYTYPS5_HLX_SKIP_GUARD=1, after a backup; never while a helper runs. It never stops the launch.
if [[ -f "$KYTY_HLX_HOME/dlls/hlx/HLX_FSR_skip.txt" || ( "$hlx_skip_retry" == 1 && -f "$KYTY_HLX_HOME/dlls/hlx/HLX_FSR_skip.kyty" ) ]]; then
    if [[ "${KYTYPS5_SAFE_LAUNCH:-0}" == 1 ]]; then hlx_skip_retry=0; fi
    KYTY_HLX_SKIP_RETRY="$hlx_skip_retry" KYTY_HLX_SKIP_GUARD="$hlx_skip_guard" python3 -I "$bundle_root/prepare-runtime.py" --hlx-skip-guard "$KYTY_HLX_HOME" || true
fi
# The Vulkan FSR 4 DLL has a list of its own, and adds a line whenever a game ends while the helper starts: another try.
if [[ "$dry_run" != 1 && "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 && -f "$KYTY_HLX_HOME/dlls/hlx/HLX_FSR_vk_skip.txt" ]]; then
    python3 -I "$bundle_root/prepare-runtime.py" --hlx-vk-skip-retry "$KYTY_HLX_HOME" || true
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
# HelixSR and native frame generation on a game's own TAA / FSR 3 inputs (every route but PSSR) run on the TAA core: 0.1.9's,
# with the fix for its GPU lock-up (branch release/v0.2.0-taa-core). Its PM4 translator has the hooks for those passes; the
# main core runs the game's command buffers in place and has only the PSSR route's. The settings are 0.1.9's as well.
# PPSA38500 stays on it completely, PSSR route and own upscaler included: that version of the game was not at hand to test the
# main core with. Only the frame generation methods 0.1.9 did not have (native motion, MAKO, LSFG) take the main core there.
taa_core=0 kept_title=0
if [[ "$content_title" == PPSA38500 && "${KYTYPS5_VICE_SUITE:-0}" != 1 && "${KYTYPS5_MASTAG_FLAGS:-0}" != 1 && "${gta_fg_backend:-fsr3}" == fsr3 && "${candidate_overrides[KYTY_FRAMEGEN_BACKEND]:-}" != native-motion ]]; then
    kept_title=1
fi
if [[ "$mode" == upstream && "$runtime_backend" == dmoraza && "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 &&
      "${KYTY_UPSCALER:-game}" != qssr &&
      ( "$selected" == "$upstream" || "$selected" == "$gta_binary" ) &&
      ( "$kept_title" == 1 || ( -n "${KYTY_UPSCALER_PROFILE:-}" && "${gta_pssr:-0}" != 1 && "$base_pssr" != 1 ) ) ]]; then
    # Automatic frame generation comes with HelixSR: on the game's own upscaler the main core runs, without it.
    if [[ "${KYTY_UPSCALER:-game}" == game && "$fg_asked" == auto ]]; then export KYTY_FRAMEGEN=off; fi
    if [[ "$kept_title" == 1 || "${KYTY_UPSCALER:-game}" != game || ( -n "${KYTY_FRAMEGEN:-}" && "$KYTY_FRAMEGEN" != off ) ]]; then
        taa_core=1 selected="$bundle_root/emulator/kyty_emulator_taa"
        if [[ "${KYTY_FRAMEGEN:-off}" != off ]]; then
            case "$fg_asked" in
                auto|fsr3_dynamic) export KYTY_FRAMEGEN="$fg_asked" ;;
                mako|mako_dynamic|lsfg)
                    export KYTY_FRAMEGEN=fsr3
                    echo "[Kyty launcher] Frame generation $fg_asked needs the game's PSSR inputs; FSR 3 for this launch." >&2 ;;
                *) if [[ "${candidate_overrides[KYTY_FRAMEGEN_BACKEND]:-}" == native-motion ]]; then
                       echo "[Kyty launcher] Native-motion frame generation needs the game's PSSR inputs; FSR 3 for this launch." >&2
                   fi ;;
            esac
        fi
        unset "candidate_overrides[KYTY_FRAMEGEN_BACKEND]"
        upscaler_fit="$fit_asked" fg_fuse_present="$fuse_asked" va_defer=0
        unset KYTY_FRAMEGEN_RECONSTRUCT
        [[ -n "$fg_lines_asked" || "${gta_pssr:-0}" == 1 ]] || unset KYTY_FRAMEGEN_LIVE_LINES
        if [[ -n "$gta_profile" ]]; then
            # (what this version's title defaults and rules add for the main core)
            unset KYTY_PRESENT_TILED_IMPORT KYTY_LIVE_RENDER_SCALE KYTY_FLIP_AHEAD KYTY_FLIP_RATE KYTY_FRAMEPOOL_GROW KYTY_GUEST_MUTEX_FAST \
                  KYTY_NATIVE_GPU_COND_WAITS_NATIVE KYTY_NATIVE_GPU_LABEL_AHEAD KYTY_NATIVE_GPU_VA_BATCH KYTY_NATIVE_GPU_VM_COMPLETION \
                  KYTY_NATIVE_GPU_VM_UNLOCKED_WAIT KYTY_STEAM_GRIP_SPEAKER KYTY_STEAM_GRIP_SPEAKER_GAIN
            [[ "$KYTY_FRAMEGEN" == auto ]] && export KYTY_FRAMEGEN=fsr3
            if [[ "$runtime_preset" == dmoraza ]]; then
                amm_winmap="${winmap_asked:-1}" amm_winmap_batch="${winmap_batch_asked:-1}"
                export KYTY_AMM_U1=1 KYTY_AMM_U1_MAX=32
            fi
            export KYTY_APR_FADVISE="${requested_advice:-random}" KYTY_DUALSENSE_BT_HAPTICS=0
            if [[ -z "$layout_asked" ]] && (( $(nproc 2>/dev/null || echo 0) >= 16 )); then thread_layout=host; export KYTY_THREAD_LAYOUT=host; fi
        else
            for name in "${title_env_names[@]}"; do
                case "$name" in
                    KYTY_DEMONS_SCREAM_ASSERT_RECOVERY|KYTY_NATIVE_GPU_SPIN_PACER|KYTY_NATIVE_GPU_POPS_SLEEP|KYTY_AMM_APR_ORDER) ;;
                    *) unset "$name" ;;
                esac
            done
        fi
        # A kernel without the BC-250 page-table patches: ebowwa's net for unmapped sparse pages (PR #20), which the main
        # core turns on by itself.
        if [[ -d /sys/module/amdgpu/parameters && ! -e /sys/module/amdgpu/parameters/bc250_va_defer_tlb_flush &&
              ! -v candidate_overrides[KYTY_NATIVE_GPU_PRT_NET_UNSYNC] ]]; then
            candidate_overrides[KYTY_NATIVE_GPU_PRT_NET_UNSYNC]=1
        fi
        if [[ "$kept_title" == 1 ]]; then
            echo "[Kyty launcher] PPSA38500 runs on v0.1.9's core (the TAA core). Native-motion, MAKO and LSFG frame generation use the new one." >&2
        else
            echo '[Kyty launcher] This game has no PSSR route for these settings: HelixSR and frame generation run on the TAA core.' >&2
        fi
    fi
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
    kyty_emulator_native|kyty_emulator_gta_vi|kyty_emulator_taa|kyty_emulator_archive_compat|kyty_emulator_auto_upscaler|kyty_emulator_astro|kyty_emulator_launcher_taa_fg|kyty_emulator_native_upscaler|kyty_emulator_upscaling)
        if [[ -n "$menu_settings" ]]; then export KYTY_MENU_SETTINGS="$menu_settings"; fi
        if [[ -n "$graphics_settings" ]]; then export KYTY_GRAPHICS_SETTINGS="$graphics_settings"; fi
        if [[ "$graphics_smoke" == "1" ]]; then export KYTY_GRAPHICS_SMOKE_TEST=1; fi
        if [[ "$cheat_smoke" == "1" ]]; then export KYTY_CHEAT_SMOKE_TEST=1; fi
        if [[ -n "$telemetry_log" ]]; then export KYTY_TELEMETRY_LOG="$telemetry_log"; fi
        if [[ -n "$frame_times" ]]; then export KYTY_FRAME_TIMES="$frame_times"; fi
        if [[ "$fg_fuse_present" == 0 && "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 ]]; then export KYTY_FG_FUSE_PRESENT=0; fi
        if [[ -n "$hlx_timing" ]]; then export KYTY_HLX_TIMING="$hlx_timing"; fi
        if [[ "$hlx_fused_guides" == 0 ]]; then export KYTY_HLX_FUSED_GUIDES=0; fi
        if [[ "$upscaler_fit" == 1 ]]; then export KYTY_UPSCALER_FIT=1; fi
        if [[ -n "$upscaler_log" ]]; then export KYTY_NATIVE_UPSCALER_LOG="$upscaler_log"; fi
        if [[ -n "$native_gpu_ctl" ]]; then export KYTY_NATIVE_GPU_CTL="$native_gpu_ctl"; fi
        if [[ -n "$upscaler_stall" ]]; then export KYTY_NATIVE_UPSCALER_STALL="$upscaler_stall"; fi
        if [[ -n "$vblank_lead_ms" ]]; then export KYTY_VBLANK_LEAD_MS="$vblank_lead_ms"; fi
        if [[ -n "$user_vrr" ]]; then export KYTY_VRR="$user_vrr"; fi
        ;;
esac
case "${selected##*/}" in
    kyty_emulator_native|kyty_emulator_gta_vi|kyty_emulator_taa|kyty_emulator_archive_compat)
        if [[ -n "$kfd_flush_on_map" ]]; then export KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP="$kfd_flush_on_map"; fi
        if [[ -n "$atomic_align" ]]; then export KYTY_NATIVE_GPU_ATOMIC_ALIGN="$atomic_align"; fi
        if [[ -n "$thread_layout" ]]; then export KYTY_THREAD_LAYOUT="$thread_layout"; fi
        if [[ -n "$thread_rt" ]]; then export KYTY_THREAD_RT="$thread_rt"; fi
        if [[ -n "$amm_va_batch" ]]; then export KYTY_AMM_VA_BATCH="$amm_va_batch"; fi
        if [[ -n "$amm_demote" ]]; then export KYTY_AMM_DEMOTE="$amm_demote"; fi
        if [[ -n "$amm_resident_pack" ]]; then export KYTY_AMM_RESIDENT_PACK="$amm_resident_pack"; fi
        if [[ -n "$kept_remap" ]]; then export KYTY_NATIVE_GPU_KEPT_REMAP="$kept_remap"; fi
        if [[ "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 ]]; then
            for name in "${!candidate_overrides[@]}"; do
                case "$name" in
                    KYTY_NATIVE_GPU_STREAM_SLICE_DW|KYTY_NATIVE_GPU_STREAM_SLICE_WORK|KYTY_NATIVE_GPU_STREAM_SLICE_MS10)
                        [[ "${candidate_overrides[$name]}" =~ ^(0|[1-9][0-9]{0,8})$ ]] || continue ;;
                    KYTY_NATIVE_GPU_PRT_NET_UNSYNC|KYTY_PSSR_TRACKER_GO|KYTY_PSSR_FG_TRACKER_GO|KYTY_PSSR_MERGE_EOP|KYTY_NATIVE_GPU_STREAM_REHEAD|KYTY_NATIVE_GPU_STREAM_SLOT_RELEASE|KYTY_NATIVE_GPU_STREAM_YIELD|KYTY_NATIVE_GPU_HANDLES_CACHE|KYTY_NATIVE_GPU_PICK_CURSOR|KYTY_NATIVE_GPU_TRANSLATE_FAST|KYTY_NATIVE_GPU_LABEL_AHEAD|KYTY_NATIVE_GPU_DIRECT_FRAME_UPLOAD|KYTY_NATIVE_GPU_TRANSLATE_SPLIT|KYTY_EVENT_FLAG_WAKE_UNLOCKED|KYTY_AMPR_CROSS_WAKE|KYTY_SYNC_FASTPATH|KYTY_APR_ONE_POLLER)
                        [[ "${candidate_overrides[$name]}" =~ ^[01]$ ]] || continue ;;
                    KYTY_NATIVE_GPU_STREAM_LIVE_FLUSH|KYTY_FLIP_RATE|KYTY_AMM_FAST_RESERVE|KYTY_APR_DIRECT)
                        [[ "${candidate_overrides[$name]}" =~ ^[012]$ ]] || continue ;;
                    KYTY_NATIVE_GPU_ACB_CUS_PER_SH|KYTY_NATIVE_GPU_GS_CUS_PER_SH)
                        [[ "${candidate_overrides[$name]}" =~ ^(0|2|4|6|8|10|12|14|16)$ ]] || continue ;;
                    KYTY_PRESENT_TILED_IMPORT|KYTY_PRESENT_IMPORT_GTT|KYTY_LIVE_RENDER_SCALE_SYNC|KYTY_ZAR_DONTNEED)
                        [[ "${candidate_overrides[$name]}" =~ ^[01]$ ]] || continue ;;
                    KYTY_PRESENT_DCC_IMPORT)
                        [[ "${candidate_overrides[$name]}" =~ ^[012]$ ]] || continue ;;
                    KYTY_PRESENT_DCC_COMPARE)
                        [[ "${candidate_overrides[$name]}" =~ ^(0|[1-9][0-9]{0,4})$ ]] || continue ;;
                    KYTY_NATIVE_GPU_DISPLAY_COPY)
                        [[ "$content_title" == PPSA12544 || "$content_title" == PPSA36082 ]] &&
                            [[ "${candidate_overrides[$name]}" =~ ^[012]$ ]] || continue ;;
                    KYTY_DIRECT_MEMORY_SHRINK_MB)
                        if [[ "$content_title" == PPSA17599 ]]; then
                            [[ "${candidate_overrides[$name]}" =~ ^(0|1024|3072)$ ]] || continue
                        elif [[ "$content_title" == PPSA26344 || "$content_title" == PPSA03671 ]]; then
                            # These titles need the console's whole direct memory: a smaller arena stops both at startup.
                            [[ "${candidate_overrides[$name]}" == 0 ]] || continue
                        else
                            [[ "$content_title" == PPSA01341 && "${candidate_overrides[$name]}" =~ ^(0|512|1024|2048)$ ]] || continue
                        fi ;;
                    KYTY_NATIVE_GPU_CTX_PRIORITY)
                        case "${candidate_overrides[$name]}" in normal|low|very_low) ;; *) continue ;; esac ;;
                    # Frame generation backend (frameGen.cpp): native-motion (12-15 Astra, experimental, strict fixed 2x SDR;
                    # anything it cannot run falls back to FSR 3). Unset: FSR 3.
                    KYTY_FRAMEGEN_BACKEND)
                        [[ "${candidate_overrides[$name]}" == native-motion ]] || continue ;;
                    # MAKO FG (KYTY_FRAMEGEN=mako | mako_dynamic) and LSFG (KYTY_FRAMEGEN=lsfg) switches.
                    KYTY_MAKO_FG_VARIANT)
                        [[ "${candidate_overrides[$name]}" =~ ^(flow|game|program)$ ]] || continue ;;
                    KYTY_MAKO_FG_RUNTIME)
                        [[ "${candidate_overrides[$name]}" =~ ^(kyty|host)$ ]] || continue ;;
                    KYTY_MAKO_FG_MOTION)
                        [[ "${candidate_overrides[$name]}" =~ ^(flow|game)$ ]] || continue ;;
                    KYTY_FRAMEGEN_DYNAMIC_CLOCK)
                        [[ "${candidate_overrides[$name]}" =~ ^(tick|smooth)$ ]] || continue ;;
                    KYTY_MAKO_FG_PACKAGE|KYTY_MAKO_FG_HOST|KYTY_LSFG_LIB|KYTY_FRAMEGEN_LSFG_DLL|KYTY_MAKO_FG_DUMP|KYTY_MAKO_FG_PACE_LOG|KYTY_QSSR_PRX)
                        [[ "${candidate_overrides[$name]}" == /* ]] || continue ;;
                    KYTY_MAKO_FG_HUD_MASK|KYTY_FRAMEGEN_LSFG_PERF|KYTY_FRAMEGEN_LSFG_HUDLESS|KYTY_FRAMEGEN_LSFG_UI_DEBUG|KYTY_FRAMEGEN_LSFG_TIMING|KYTY_FRAMEGEN_FP16|KYTY_FRAMEGEN_KFD|KYTY_NET_OFFLINE_ISOLATE)
                        [[ "${candidate_overrides[$name]}" =~ ^[01]$ ]] || continue ;;
                    KYTY_FRAMEGEN_LSFG_FLOW|KYTY_FRAMEGEN_LSFG_UI_THRESHOLD|KYTY_MAKO_FG_HUD_DIFF|KYTY_MAKO_FG_GUIDE_LINES|KYTY_MAKO_FG_MODE|KYTY_MAKO_FG_FLOW)
                        [[ "${candidate_overrides[$name]}" =~ ^[A-Za-z0-9.,-]{1,32}$ ]] || continue ;;
                    # Presentation pacing A/B switches (all off unless set): VRR due-time anchoring, direct detile of
                    # native display buffers, fixed-2x FG early real on idle VRR vblanks, and the SetFlip submit depth
                    # (0 off, 2..16 frames; the queue holds 16).
                    KYTY_FRAMEPOOL_GROW|KYTY_VRR_ANCHOR|KYTY_PRESENT_DIRECT_DETILE|KYTY_FLIP_AHEAD*|KYTY_FG_VRR_EARLY_REAL|KYTY_NATIVE_GPU_COND_WAITS_NATIVE|KYTY_GUEST_MUTEX_FAST)
                        [[ "${candidate_overrides[$name]}" =~ ^[01]$ ]] || continue ;;
                    KYTY_FLIP_SUBMIT_DEPTH)
                        [[ "${candidate_overrides[$name]}" =~ ^(0|[2-9]|1[0-6])$ ]] || continue ;;
                    # PPSA38500 live render / Helix image A/B switches (off unless set): in-place live resize under Helix,
                    # the read-only image probe, and FidelityFX's perceptual-colour flag on the display-referred route.
                    KYTY_GTA_LIVE_INPLACE|KYTY_GTA_IMAGE_PROBE|KYTY_GTA_TEMPORAL)
                        [[ "${candidate_overrides[$name]}" =~ ^[01]$ ]] || continue ;;
                    KYTY_HLX_COLOR_TRANSFER)
                        [[ "${candidate_overrides[$name]}" == srgb ]] || continue ;;
                    # PSSR packets on the native path (PS5 Pro mode only): probe logs them, linear writes a spatial
                    # upscale into their output on the GPU. hlx-hdr explicitly selects the linear HDR contract.
                    KYTY_NATIVE_PSSR)
                        [[ "${candidate_overrides[$name]}" =~ ^(probe|linear|hlx-hdr)$ ]] || continue ;;
                    KYTY_PSSR_TRACE)
                        [[ "${candidate_overrides[$name]}" =~ ^[01]$ ]] || continue ;;
                    KYTY_PSSR_STAGE_DIR|KYTY_PSSR_STAGE_IDS)
                        [[ "${candidate_overrides[$name]}" =~ ^[A-Za-z0-9._/,+-]+$ ]] || continue ;;
                    # Diagnostics (explicit only): GemBacking m_lock stats ("[gem-lock]"; unset follows quiet play),
                    # quiet play itself (PPSA38500 defaults it to 1), and the per-vblank VRR CSV trace (a file path).
                    KYTY_GEM_LOCK_STATS|KYTY_QUIET_PLAY)
                        [[ "${candidate_overrides[$name]}" =~ ^[01]$ ]] || continue ;;
                    KYTY_VRR_TRACE)
                        [[ "${candidate_overrides[$name]}" =~ ^[A-Za-z0-9._/+-]+$ ]] || continue ;;
                esac
                export "$name=${candidate_overrides[$name]}"
            done
        fi
        ;;
esac

# Kernel-aware PRT optimization is capability-gated inside the new Neon core.
case "${selected##*/}" in
    kyty_emulator_native|kyty_emulator_gta_vi|kyty_emulator_taa|kyty_emulator_archive_compat)
        # Helix hand-off (0.1.1): the rest of the frame waits for the helper's job in the kernel instead of on the CPU,
        # and the helper's job starts on the GPU as soon as the game's work before it ends. Both fall back to the old
        # hand-off by themselves (older helper, compute-ring boundary, a fence already signalled). KYTYPS5_HLX_EARLY=0: off.
        # The PPSA38500 PSSR route was validated with the original hand-off: keep the early start and release off there.
        if [[ "${gta_pssr:-0}" == 1 || "${base_pssr:-0}" == 1 ]]; then
            export KYTY_HLX_EARLY_RELEASE=0 KYTY_HLX_EARLY_START=0
        elif [[ "${KYTYPS5_HLX_EARLY:-1}" != 0 ]]; then
            export KYTY_HLX_EARLY_RELEASE=1 KYTY_HLX_EARLY_START=1
        else
            unset KYTY_HLX_EARLY_RELEASE KYTY_HLX_EARLY_START
        fi
        export KYTY_NATIVE_GPU_GARLIC=0 KYTY_NATIVE_GPU_KERNEL_PRT_REMAINDER=0 KYTY_NATIVE_HDR_COMPOSITE=0 KYTY_NATIVE_GPU_VA_DEFER="$va_defer"
        # The Helix routes that ran on the compatibility backend in 0.1.0 (ASTRO BOT, Demon's Souls, Ghost of Yotei,
        # Marvel's Wolverine) keep its unbatched unmaps: on Ghost of Yotei a batched guest unmap while the Helix helper
        # starts stalls the GPU (the watchdog stops the title, 0.1.0's core included). KYTYPS5_UNMAP_BATCH still decides.
        if [[ -z "$unmap_explicit" && ( ( ( "$scanned_route" == 1 || "$astro_manual" == 1 ) && "$up_kind" != game ) ||
              "$content_title" == PPSA03671 ) ]]; then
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
        if [[ ( "$selected" == "$gta_binary" || "$taa_core" == 1 ) && -n "$gta_profile" ]]; then tested_runtime=tested-gta; fi
        tuning_title="$content_title"
        if [[ "$gta_title" == 1 ]]; then tuning_title=PPSA38500; fi # both regions take GTA VI's measured tuning rows
        resolved="$(python3 -I "$bundle_root/runtime-implementation.py" "$runtime_backend" "$runtime_preset" "$tuning_title" "${selected##*/}" "$tested_runtime")" || exit $?
        while IFS= read -r setting; do
            [[ -z "$setting" ]] || export "$setting"
        done <<< "$resolved"
        printf '[runtime tuning] Backend: %s; performance profile: %s\n' "$runtime_backend" "$runtime_preset" >&2
    fi
fi
# A runtime preset cannot enable deferred VA without the kernel support.
if [[ -v KYTY_NATIVE_GPU_VA_DEFER && -d /sys/module/amdgpu/parameters && ! -e /sys/module/amdgpu/parameters/bc250_va_defer_tlb_flush ]]; then
    export KYTY_NATIVE_GPU_VA_DEFER=0
fi
# The bundled trainer generates verification data from the original local ELF.
# Off by default; exact title/profile, normal launch and native core only.
if [[ "$trainer_request" == 1 ]]; then
    if [[ "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 && "$runtime_backend" == dmoraza &&
          "$content_title" == PPSA38500 && ( "$selected" == "$gta_binary" || "$taa_core" == 1 ) &&
          "${gta_profile##*/}" == PPSA38500-01.002.001-f32c890c6adf.tested.json &&
          -f "$bundle_root/kerosene/libkerosene_probe.so" ]]; then
        export KYTY_KEROSENE_PROBE_PATH="$bundle_root/kerosene/libkerosene_probe.so"
        echo '[Kyty launcher] Integrated offline trainer requested. Core will verify the original local image.' >&2
    else
        echo '[Kyty launcher] Integrated trainer not available for this launch; continuing without it.' >&2
    fi
fi
# Vice Suite (voidgrain's GTA VI story-mode menu, Kyty port by ConnorHowell, CC BY-NC-SA 4.0): never bundled. Opt-in,
# from an external copy only (KYTYPS5_VICE_SUITE_DIR, else the port's own install folder), with the integrated
# trainer's checks. Both menus read the pad, so the integrated trainer stays out of that launch. Only the emulator gets
# the loader (LD_PRELOAD on the exec below). The menu goes in after KYTYPS5_VICE_SUITE_DELAY s of play (0-600, default
# 20) and keeps its settings and logs in the data root's vice-suite folder. The game autosaves what the menu does.
# The presenter blends the menu's picture itself (KYTY_EXTERNAL_OVERLAY_SHM): no window for gamescope to composite
# over every frame, no copies through the X server. KYTYPS5_VICE_SUITE_OVERLAY=window: the port's vs-overlay window.
vice_preload=
unset VICE_SUITE_ELF VICE_SUITE_DATA VICE_SUITE_OVERLAY VICE_SUITE_DELAY VICE_SUITE_SHM VICE_SUITE_ALLOW_MAIN_SAVE \
      KYTY_EXTERNAL_OVERLAY_SHM
# KYTYPS5_LIMINE_GTA_VICE_SUITE=1 (the GAMESCOPE entries' start script): on for GTA VI EU 01.003.001, whatever the launcher says.
if [[ "${KYTYPS5_VICE_SUITE:-0}" == 1 ||
      ( "${KYTYPS5_LIMINE_GTA_VICE_SUITE:-0}" == 1 && "$content_title" == PPSA01547 &&
        "${gta_profile##*/}" == PPSA01547-01.003.001-c6ffaa504ac5.tested.json ) ]]; then
    vice_home="$(getent passwd "$(id -u)" 2>/dev/null | cut -d: -f6)"
    vice_dir="${KYTYPS5_VICE_SUITE_DIR:-${vice_home:-$HOME}/.local/share/vice-suite-kyty}"
    # The exact executable decides: GTA VI EU 01.003.001 needs its own build (make KYTY=1 GTA=01547),
    # KYTYPS5_VICE_SUITE_DIR_01547, else ~/.local/share/vice-suite-kyty-01547. (The title can be aliased to PPSA38500
    # for tuning.) Each build also checks the game's cheat table at its own addresses and stays out of the other one.
    vice_build=0
    case "${gta_profile##*/}" in
        PPSA38500-01.002.001-f32c890c6adf.tested.json) vice_build=1 ;;
        PPSA01547-01.003.001-c6ffaa504ac5.tested.json)
            vice_build=1
            vice_dir="${KYTYPS5_VICE_SUITE_DIR_01547:-${vice_home:-$HOME}/.local/share/vice-suite-kyty-01547}" ;;
    esac
    vice_delay="${KYTYPS5_VICE_SUITE_DELAY:-20}"
    [[ "$vice_delay" =~ ^[0-9]{1,3}$ && "$vice_delay" -le 600 ]] || vice_delay=20
    if [[ "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 && "$runtime_backend" == dmoraza &&
          ( "$content_title" == PPSA38500 || "$content_title" == PPSA01547 ) && "$selected" == "$gta_binary" &&
          "$vice_build" == 1 &&
          "$vice_dir" == /* && -f "$vice_dir/vice_suite.elf" && -f "$vice_dir/libvs-kyty.so" ]]; then
        vice_preload="$vice_dir/libvs-kyty.so"
        export VICE_SUITE_ELF="$vice_dir/vice_suite.elf" VICE_SUITE_DATA="$beta_data/vice-suite" VICE_SUITE_DELAY="$vice_delay"
        export VICE_SUITE_SHM="/dev/shm/vice-suite-overlay-$(id -u)"
        if [[ "${KYTYPS5_VICE_SUITE_OVERLAY:-kyty}" == window ]]; then
            if [[ -n "${DISPLAY:-}" && -x "$vice_dir/vs-overlay" ]]; then
                export VICE_SUITE_OVERLAY="$vice_dir/vs-overlay"
            fi
        else
            export KYTY_EXTERNAL_OVERLAY_SHM="$VICE_SUITE_SHM"
        fi
        if [[ -n "${KYTY_KEROSENE_PROBE_PATH:-}" ]]; then
            unset KYTY_KEROSENE_PROBE_PATH
            echo '[Kyty launcher] Vice Suite replaces the integrated trainer for this launch (both read the pad).' >&2
        fi
        printf '[Kyty launcher] Vice Suite from %s: the menu goes in after %s s of play (R3 + D-pad right opens it).\n' \
            "$vice_dir" "$vice_delay" >&2
    else
        echo '[Kyty launcher] Vice Suite not available for this launch (PPSA38500 01.002.001 or PPSA01547 01.003.001 on its tested profile, and vice_suite.elf and libvs-kyty.so in KYTYPS5_VICE_SUITE_DIR(_01547) or ~/.local/share/vice-suite-kyty(-01547)); continuing without it.' >&2
    fi
fi
vice_env=()
[[ -z "$vice_preload" ]] || vice_env=(env "LD_PRELOAD=$vice_preload${LD_PRELOAD:+:$LD_PRELOAD}")
# Etisare WinMap is opt-in on the unified core. Validate after all route and preset changes.
# Match gemWinMap.h's numbers and units, bounded to the low 1 TiB guest address space.
valid_dmem_ranges() {
    [[ -n "$1" && ${#1} -le 512 ]] || return 1
    python3 -I - "$1" <<'PYWIN'
import re, sys

def number(text):
    match = re.fullmatch(r' *(0[xX][a-fA-F0-9]+|[0-9]+)(?:([kKmMgGtT])(?:i?B)?)? *', text)
    if not match:
        raise SystemExit(1)
    digits, unit = match.groups()
    value = int(digits, 16 if digits.lower().startswith('0x') else 10)
    return value << (10 * ' KMGT'.index(unit.upper()) if unit else 0)

ranges = sys.argv[1].split(',')
if len(ranges) > 8:
    raise SystemExit(1)
for item in ranges:
    if item.count('+') != 1:
        raise SystemExit(1)
    base, size = map(number, item.split('+'))
    if not base or not size or (base | size) % 65536 or base + size > 1 << 40:
        raise SystemExit(1)
PYWIN
}
unset KYTY_AMM_WINMAP KYTY_AMM_WINMAP_BATCH KYTY_DMEM_WINMAP KYTY_DMEM_WINMAP_RANGES
if [[ "$mode" == upstream && "$runtime_backend" == dmoraza && "${KYTYPS5_SAFE_LAUNCH:-0}" == 0 &&
      ( "$selected" == "$upstream" || "$selected" == "$gta_binary" || "$taa_core" == 1 || "$selected" == "$bundle_root/emulator/kyty_emulator_archive_compat" ) ]]; then
    case "$amm_winmap" in 0|1|2) export KYTY_AMM_WINMAP="$amm_winmap" ;; esac
    case "$dmem_winmap" in 0|1|2) export KYTY_DMEM_WINMAP="$dmem_winmap" ;; esac
    if [[ "$dmem_winmap" == [12] ]] && valid_dmem_ranges "$dmem_ranges"; then
        export KYTY_DMEM_WINMAP_RANGES="$dmem_ranges"
    fi
    if [[ "$amm_winmap" == [12] || "$dmem_winmap" == [12] ]]; then
        case "$amm_winmap_batch" in 0|1) export KYTY_AMM_WINMAP_BATCH="$amm_winmap_batch" ;; esac
    fi
fi
# The paired graphics audit uses the same mapping policy in every arm.
# Apply it after the runtime resolver, including safe launch and helper retries.
if [[ "${KYTYPS5_UPSTREAM_AUDIT:-0}" == 1 ]]; then
    export KYTY_PRESENT_DIRECT_DETILE=0 KYTY_AMM_WINMAP=0 KYTY_DMEM_WINMAP=0
    unset KYTY_AMM_WINMAP_BATCH KYTY_DMEM_WINMAP_RANGES
fi
# Only request RADV modifiers in a process explicitly testing DCC.
if [[ "${KYTYPS5_SAFE_LAUNCH:-0}" == 1 || "${KYTYPS5_UPSTREAM_AUDIT:-0}" == 1 ]]; then
    unset KYTY_FRAMEGEN_RECONSTRUCT KYTY_PRESENT_TILED_IMPORT KYTY_PRESENT_DCC_IMPORT KYTY_PRESENT_DCC_COMPARE KYTY_PRESENT_IMPORT_GTT
elif [[ "${KYTY_PRESENT_DCC_IMPORT:-0}" == [12] || "${KYTY_PRESENT_DCC_COMPARE:-0}" =~ ^[1-9][0-9]*$ ]]; then
    export RADV_BC250_KYTY_DCC_IMPORT="${RADV_BC250_KYTY_DCC_IMPORT:-1}"
fi
# Direct --runtime launches can omit the launcher's per-game mode.
if [[ "$gta_title" == 1 && -n "$archive_game" && ( "$selected" == "$gta_binary" || "$selected" == "$upstream" ) ]]; then
    has_present=0
    for arg in "$@"; do
        case "$arg" in --present-mode|--present-mode=*) has_present=1 ;; esac
    done
    if [[ "$has_present" == 0 ]]; then set -- "$@" --present-mode Fifo; fi
    printf '[PPSA38500] VRR pacing=%s tiled=%s DCC=%s FG reconstruction=%s\n' \
        "${KYTY_VRR:-auto}" "${KYTY_PRESENT_TILED_IMPORT:-0}" "${KYTY_PRESENT_DCC_IMPORT:-0}" "${KYTY_FRAMEGEN_RECONSTRUCT:-0}" >&2
fi
# KYTYPS5_MASTAG_FLAGS=1 (opt-in, PPSA38500 on the native GTA core): run MastaG's own GTA VI tuning. His
# title-defaults env (beta/title-defaults/PPSA38500.json, env + env_16cpu) is already exported above; this also drops
# the extra memory, PM4, audio and archive switches our launcher adds, so they fall back to the core's defaults as
# under his kytyps5-run (his Decky flag catalog lists AMM_DEMOTE, AMM_RESIDENT_PACK, AMM_VA_BATCH, ACM_ASYNC,
# PACK_RESTORE and REGISTER_ONCE as Off). Unsetting KYTY_NATIVE_GPU_KERNEL_PRT_REMAINDER lets the core use the
# kernel's clipped PRT remainders (bc250_prt_remainder) instead of PRT pre-splits, as his launcher does. Presenter,
# frame generation, PSSR and Helix settings stay ours.
if [[ "${KYTYPS5_MASTAG_FLAGS:-0}" == 1 && "$content_title" == PPSA38500 && "$selected" == "$gta_binary" ]]; then
    unset KYTY_AMM_DEMOTE KYTY_AMM_RESIDENT_PACK KYTY_AMM_VA_BATCH KYTY_AMM_UNBIND_BATCH KYTY_AMM_APR_ORDER \
          KYTY_ACM_ASYNC KYTY_ACM_TWO_LEVEL KYTY_ACM_STATS \
          KYTY_NATIVE_GPU_PACK_RESTORE KYTY_NATIVE_GPU_REGISTER_ONCE KYTY_NATIVE_GPU_KERNEL_PRT_REMAINDER \
          KYTY_NATIVE_GPU_GARLIC KYTY_PM4_FLAT_REUSE \
          KYTY_ZAR_FADVISE KYTY_ZAR_DONTNEED KYTY_APR_ARCHIVE_COPY_ONCE KYTY_APR_LOOKAHEAD
    echo "[Kyty launcher] MastaG flags: his PPSA38500 tuning only (our extra AMM/PM4/ACM/ZAR switches dropped, kernel PRT remainder $(cat /sys/module/amdgpu/parameters/bc250_prt_remainder 2>/dev/null || echo n/a))" >&2
fi
# The main core is MastaG's and Etisare's since the 2026-12-25 merge: the same settings in its names, its own title files, and its
# menu file (main-core-env.py). The TAA core, the compatibility core and the reference engines take what is set above.
if [[ "$mode" == upstream && "$runtime_backend" == dmoraza && "${taa_core:-0}" != 1 &&
      ( "$selected" == "$upstream" || "$selected" == "$gta_binary" ) && -f "$bundle_root/main-core-env.py" ]]; then
    main_pssr=0
    if [[ "${gta_pssr:-0}" == 1 || "${base_pssr:-0}" == 1 ]]; then main_pssr=1; fi
    main_env="$(python3 -I "$bundle_root/main-core-env.py" --title "${content_title:-}" --version "${gta_build_id#*-}" --pssr "$main_pssr" \
        --profiles "$bundle_root/title-profiles" --defaults "$bundle_root/title-defaults" \
        --menu-dir "${KYTYPS5_CONFIG_ROOT:-${XDG_CONFIG_HOME:-$HOME/.config}/KytyPS5-Beta}/menu" \
        --menu-json "${KYTY_MENU_SETTINGS:-}" --hdr "$([[ "$session_hdr" == on ]] && echo 1 || echo 0)" --dry-run "$dry_run")" || {
        echo '[Kyty launcher] The settings for the main core could not be prepared.' >&2
        exit 78
    }
    while IFS= read -r setting; do
        case "$setting" in
            '') ;;
            -*) unset "${setting#-}" ;;
            *) export "$setting" ;;
        esac
    done <<< "$main_env"
fi
# Report the delivered settings for launcher diagnostics. Driver activation is logged by the core.
while IFS= read -r name; do
    case "$name" in
        KYTY_PRESENT_*|KYTY_DIRECT_PRESENT*|KYTY_DIRECT_TRACE|KYTY_LIVE_RENDER_SCALE_SYNC|KYTY_ZAR_DONTNEED|KYTY_NATIVE_GPU_DISPLAY_COPY|KYTY_DIRECT_MEMORY_SHRINK_MB|KYTY_AMM_*|KYTY_DMEM_WINMAP*|KYTY_APR_*|KYTY_THREAD_LAYOUT|KYTY_GUEST_CPU_THREADS|KYTY_SYNC_FASTPATH|KYTY_GUEST_MUTEX_FAST|KYTY_NATIVE_GPU_TRANSLATE_FAST|KYTY_NATIVE_GPU_LABEL_AHEAD|KYTY_NATIVE_GPU_DIRECT_FRAME_UPLOAD|KYTY_NATIVE_GPU_PICK_CURSOR|KYTY_NATIVE_GPU_VA*|KYTY_NATIVE_GPU_PRESPLIT_EXACT|KYTY_NATIVE_GPU_STREAM_*|KYTY_NATIVE_GPU_CTX_PRIORITY|KYTY_AMPR_CROSS_WAKE|KYTY_PSSR_TRACKER_GO|KYTY_PSSR_FG_TRACKER_GO|KYTY_PSSR_MERGE_EOP|KYTY_NATIVE_GPU_TYPED_BASE_ELISION|KYTY_NATIVE_GPU_VM_*|KYTY_FRAMEGEN_*|KYTYPS5_NO_SWAP|KYTY_FRAMEPOOL_GROW|KYTY_VRR_ANCHOR|KYTY_PRESENT_DIRECT_DETILE|KYTY_FLIP_AHEAD*|KYTY_FG_VRR_EARLY_REAL|KYTY_FLIP_SUBMIT_DEPTH|KYTY_VBLANK_LEAD_MS|KYTY_VRR|KYTY_GTA_LIVE_INPLACE|KYTY_GTA_IMAGE_PROBE|KYTY_GTA_TEMPORAL|KYTY_HLX_COLOR_TRANSFER|KYTY_NATIVE_PSSR|KYTY_PSSR_LIVE|KYTY_PSSR_FRAMEGEN|KYTY_GEM_LOCK_STATS|KYTY_VRR_TRACE|KYTY_QUIET_PLAY)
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
    [[ -z "$vice_preload" ]] || printf 'Vice Suite preload: %s\n' "$vice_preload"
    printf 'Argument: %q\n' "$@"
    printf 'Remaining Kyty/LSFG environment overrides:\n'
    env | grep -E '^(RADV_BC250_KYTY_DCC_IMPORT=|KYTY_|VICE_SUITE_|MAKO_|ENABLE_MAKO|DISABLE_MAKO|NODEVICE_SELECT=|ENABLE_LSFGVK|DISABLE_LSFGVK|LSFGVK_|VK_ADD_IMPLICIT_LAYER_PATH=|VK_LOADER_DEBUG=)' || printf '(none)\n'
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
    kyty_emulator_native|kyty_emulator_taa|kyty_emulator_native_upscaler|kyty_emulator_auto_upscaler|kyty_emulator_astro|kyty_emulator_launcher_taa_fg|kyty_emulator_upscaling|kyty_emulator_gta_vi|kyty_emulator_archive_compat|kyty_emulator_*_reference)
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
       [[ "$zswap_policy" == enabled || ( "$zswap_policy" == auto && ( "$content_title" == PPSA26344 || "$content_title" == PPSA01341 || "$content_title" == PPSA01342 || "$content_title" == PPSA03671 ) ) ]]; then
        echo '[Kyty launcher] Warning: host zswap.shrinker_enabled=N can OOM-kill Helix/FrameGen on 16 GB BC-250; install opt-in helper via AppRun --install-zswap-helper.' >&2
    fi
fi
# KYTYPS5_OOM_ADJ=<n> (the env file, or env-default for every game; unset: off): Kyty and everything it starts get
# oom_score_adj <n> (-999 to 1000) instead of the session's 200, so that when RAM runs out the kernel's OOM killer picks
# another process first (a lower value is picked later; system services have 0). Called in the block below that runs
# Kyty: $BASHPID is that subshell, and the processes it starts inherit the value; this script, the videos and Steam's
# helpers keep theirs. HLX's helper still sets 1000 for itself (nativeUpscaler.cpp), so it stays first in line. A value
# below the current one needs root: choom then runs through sudo -n (never asks for a password; refused, the log says so
# and the game starts as before). -1000 (never killed) is refused: the kernel would kill everything else first.
# gamescope and its Xwayland servers (this user's) get the same value when it is lower than theirs (never raised): the
# game ends with them, and at the session's 200 they were next in line after HLX's helper. At the same value the kernel
# picks the process with more memory first (Kyty, several GB, before gamescope's ~50 MB), so a game that has to go goes
# before the display it runs on. They keep the value after the game: they are the session (Steam's UI runs on them), and
# the next start sets the same; a restarted gamescope session starts at 200 again.
oom_adj_display() { # <value>
	local p cur now
	for p in $(pgrep -u "$(id -u)" -x 'gamescope|gamescope-wl|Xwayland'); do
		cur=$(cat "/proc/$p/oom_score_adj" 2>/dev/null) || continue
		if [ "$cur" -le "$1" ]; then
			echo "oom_score_adj: $(cat "/proc/$p/comm" 2>/dev/null) $p left at $cur (not above $1)"
			continue
		fi
		"$choom" -n "$1" -p "$p" >/dev/null 2>&1 || sudo -n "$choom" -n "$1" -p "$p" >/dev/null 2>&1 || true
		now=$(cat "/proc/$p/oom_score_adj" 2>/dev/null) || continue
		echo "oom_score_adj: $(cat "/proc/$p/comm" 2>/dev/null) $p $([ "$now" = "$1" ] && echo "$now (was $cur)" || echo "not set, left at $now")"
	done
}
oom_adj() {
	local want=${KYTYPS5_OOM_ADJ:-} cur now choom
	[ -n "$want" ] || return 0
	cur=$(cat "/proc/$BASHPID/oom_score_adj" 2>/dev/null)
	case ${want#-} in '' | *[!0-9]*) want=x ;; *) [ ${#want} -gt 5 ] && want=x ;; esac
	[ "$want" = x ] || want=$(( ${want%%[0-9]*}10#${want#-} ))   # (10#: 0500 is 500, not octal)
	if [ "$want" = x ] || [ "$want" -lt -999 ] || [ "$want" -gt 1000 ]; then
		echo "oom_score_adj: KYTYPS5_OOM_ADJ='$KYTYPS5_OOM_ADJ' is not -999 to 1000: left at $cur"
		return 0
	fi
	choom=$(command -v choom || echo /usr/bin/choom)
	"$choom" -n "$want" -p "$BASHPID" >/dev/null 2>&1 || sudo -n "$choom" -n "$want" -p "$BASHPID" >/dev/null 2>&1 || true
	now=$(cat "/proc/$BASHPID/oom_score_adj" 2>/dev/null)
	if [ "$now" = "$want" ]; then
		echo "oom_score_adj $now for Kyty and what it starts (KYTYPS5_OOM_ADJ; was $cur)"
	else
		echo "oom_score_adj: $want not set (KYTYPS5_OOM_ADJ; below $cur it needs sudo -n $choom): left at $now"
	fi
	if [[ "$now" == "$want" ]]; then oom_adj_display "$want"; fi
	return 0
}
# Optional OOM preference. Never change host scores in a dry run, safe launch, or reference backend.
if [[ "$launch_game" == 1 && "$runtime_backend" == dmoraza && "${KYTYPS5_SAFE_LAUNCH:-0}" != 1 ]]; then
    oom_adj
fi

# Allow swap by default on 16 GB BC-250 so cold host/desktop pages can swap out under heavy GTT pressure.
# Set KYTYPS5_NO_SWAP=1 to explicitly opt into a MemorySwapMax=0 transient scope.
if [[ "$launch_game" == 1 && "${KYTYPS5_NO_SWAP:-0}" == 1 && "${PS5_MINIMAL_SESSION:-0}" != 1 ]] &&
   command -v systemd-run >/dev/null && [[ -r /sys/fs/cgroup/cgroup.controllers ]]; then
    if systemd-run --user --scope --quiet -p MemorySwapMax=0 /bin/sh -c 'p=$(cut -d: -f3 /proc/self/cgroup); test "$(cat "/sys/fs/cgroup$p/memory.swap.max" 2>/dev/null)" = 0' >/dev/null 2>&1; then
        exec "${zswap_prefix[@]}" systemd-run --user --scope --quiet -p MemorySwapMax=0 -- "${vice_env[@]}" "$selected" "$@"
    fi
fi
exec "${zswap_prefix[@]}" "${vice_env[@]}" "$selected" "$@"
