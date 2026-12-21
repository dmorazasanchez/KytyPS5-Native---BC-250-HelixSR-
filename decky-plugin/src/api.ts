// What the plugin's panel and its page share: the backend's calls, the state they show and the
// shortcut sync.
import { callable, toaster } from "@decky/api";
import { useEffect, useState } from "react";
import { setMenuGames } from "./menu";
import { ART_VERSION, Game, languageChanged, needsSync, syncAll, syncGame } from "./shortcuts";
import { kytyShortcuts } from "./steamapps";

export interface KernelItem {
  key: string;
  label: string;
  ok: boolean;
  pending: boolean;
  reverting: boolean;
  configured: string;
  file?: string;
}

export interface State {
  kyty_dir: string;
  runner: string;
  kyty_version: string;
  // The build label compiled into kyty_emulator (main.py _kyty_build): what really runs, when the folder's VERSION
  // file is older than a program put there by hand.
  kyty_build: { label: string; hash: string; tag: string; dirty: boolean; date: string } | null;
  // The tag of the Kyty the last install replaced, kept for rollback; empty without one.
  kyty_previous: string;
  channel: Channel;
  kyty_installed: boolean;
  // "plugin": installed and updated here; "package": MastaG's kytyps5-native-git (pacman updates it);
  // "appimage": the BC-250 AppImage's copy, which the AppImage updates; "": none.
  kyty_source: "plugin" | "package" | "appimage" | "";
  // PS5 trophies on the Kyty shortcuts' achievement pages in Steam.
  trophies_in_steam: boolean;
  helper: boolean;
  plugin_version: string;
  plugin_release: string;
  // RELEASE names no release of a channel (a branch build): GitHub's releases are not offered for it.
  plugin_local: boolean;
  home: string;
  games_dir: string;
  games_dir_state: "ok" | "empty" | "missing";
  art_version: number;
  ps5_apu: boolean;
  games: Game[];
  gone: Record<string, { appid: number; own?: boolean }>;
  hdr: boolean;
  // The other Decky plugins: `keep` is on when one is left running while a game plays (the others are turned off).
  plugins: { name: string; keep: boolean }[];
  // The refresh rate Kyty gives every game, in Hz: "60" (its default), "90" or "120".
  vblank: string;
  // The audio output's channels for every game: "auto" (what the device reports), "2", "6" or "8".
  audio: string;
  kernel: { items: KernelItem[]; method: "files" | "rpm-ostree" | "limine" | "unsupported"; ours: boolean; reboot: boolean; all_ok: boolean };
  game_running: boolean;
}

// Stable: the latest release, built from main. Nightly: prereleases built from dev.
export type Channel = "stable" | "nightly";

export interface Release {
  tag: string;
  channel?: Channel;
  kyty_url?: string;
  plugin_url?: string;
  error?: string;
}

export interface Result {
  ok: boolean;
  log?: string;
}

// An add-on (DLC or licence) of a game: found in the game's executable, or a line the user wrote
// into the game's add-ons file (with the folder of its data, if it has any).
export interface Addon {
  label: string;
  on: boolean;
  found: boolean;
  folder: string;
}

export interface GameInfo {
  title_id: string;
  name: string;
  path: string;
  size: number;
  // The game's Steam shortcut, 0 before it is made.
  appid: number;
  version: string;
  // As last read from the collection: how many patches the game has, and how many are on.
  patches: number;
  patches_on: number;
  addons: Addon[];
  addons_known: boolean;
  // How Kyty hands the game's frames to the display: Mailbox (Kyty's default), Fifo, or Immediate set by hand.
  present_mode: string;
  // The game's own refresh rate: "global" (the setting for every game), "60", "90" or "120".
  vblank: string;
  // The game's own audio channels: "global" (the setting for every game), "auto", "2", "6" or "8".
  audio: string;
  // The in-game menu's file (menu/<title id>): "default" when it holds none, else game | hlx_fsr4 | hlx_dlss_e |
  // fsr3 | hlx_fsr4_full.
  upscaler: string;
  // What the game starts with when the menu file holds none (its title-defaults).
  upscaler_default: string;
  // The game's version has a tested upscaler profile: only then the launch wrapper applies one.
  upscaler_supported: boolean;
  // The versions that have one.
  upscaler_versions: string[];
  // KYTY_UPSCALE_PRESET in the menu file: "default" when none, else dlaa | ultra_quality | quality | balanced |
  // performance | ultra_performance | dynamic. Offered where `presets` has any.
  preset: string;
  preset_default: string;
  preset_supported: boolean;
  // The presets offered for this game (what the wrapper in use applies; "dynamic": Ghost of Yotei's own scaling).
  presets: string[];
  // KYTY_UPSCALE_OUTPUT in the menu file ("default": none, 4K), with a wrapper that reads it (output_supported); the
  // heights offered with HLX and with the game's own upscaler.
  output: string;
  output_supported: boolean;
  outputs_hlx: string[];
  outputs_game: string[];
  // FSR 3.1.4 (Kyty): offered with a Kyty that has it; its sharpening (KYTY_UPSCALER_SHARPNESS in the menu file,
  // "default" when none: the game's choice, else off | 0.0 .. 1.0) with a wrapper that passes it.
  fsr3_supported: boolean;
  // HLX FSR 4 Full: offered with a Kyty, a wrapper and a HelixSR release that have it.
  hlx_full_supported: boolean;
  sharpness_supported: boolean;
  sharpness: string;
  // The composite route's despeckle filter (KYTY_HLX_DESPECKLE in the menu file): "0", "2" or "default" (1).
  despeckle_supported: boolean;
  despeckle: string;
  // What the game's own upscaler is, from its upscaler profile: "TAA", "FSR3", or "" (not known).
  upscaler_game_kind: string;
  // Post-processing: the wrapper reads KYTY_POSTFX_* from the menu file; those lines, the env file's, a LUT file.
  postfx_supported: boolean;
  postfx: Record<string, string>;
  postfx_env: Record<string, string>;
  postfx_lut: boolean;
  // PPSA38500 graphics settings: that title, with a Kyty that has the engine.
  graphics_supported: boolean;
  // The Render resolution rows (Game / Scale / Fixed), KYTY_RENDER_RESOLUTION in the menu file: the title's backend
  // ("live": PPSA38500 01.002.001 with its live render scale, the game's own TAA; "table": Ghost of Yotei's mapped table;
  // "": none), whether the Kyty and wrapper in use take it, the menu file's value ("default": none, the title default;
  // else game | scale:<percent> | fixed:<height>), the steps offered, the game's own height where known (0: not
  // without the game running), whether the value is an upper limit (dynamic resolution), Yotei's title-default preset.
  rr_backend: string;
  title_key: string; // the ID the title's rows are keyed by: another region's copy gives the title's (gaps.md G17)
  rr_supported: boolean;
  rr: string;
  rr_scales: number[];
  rr_heights: number[];
  rr_ps5: number;
  rr_drs: boolean;
  rr_default: string;
  // Saros: the Lowest row (",min:<height>" after the value in the menu file; `rr` is the value without it): offered with
  // a Kyty that takes it, the floor (0: the game's own, rr_game_floor, capped at the upper limit), the heights offered.
  rr_floor_supported: boolean;
  rr_floor: number;
  rr_floors: number[];
  rr_game_floor: number;
  preset_versions: string[];
  // KYTY_FLIP_RATE in the menu file: "default" when none, else title | 0 | 1 | 2.
  flip_rate: string;
  flip_rate_default: string;
  // The refresh rate the game runs at (its own, else the global one), for the cap's fps; 0: the screen's.
  refresh_hz: number;
  // KYTY_UPSCALER / KYTY_FLIP_RATE set in the game's env file, which wins over the menu file.
  env_sets: Record<string, string>;
  env_starts?: Record<string, string>;
  // The game's title-defaults turn native ray tracing on; rt: not switched off (KYTY_NATIVE_RT=0, env file).
  rt_available: boolean;
  rt: boolean;
  // This game's HDR: "global" (the switch for all games, hdr_all), "on" or "off" (hdr/<title id>).
  hdr: string;
  hdr_all: boolean;
  // The launch wrapper in use reads hdr/<title id>; an older one only the switch for all games.
  hdr_per_game: boolean;
  // From the game's param.json, for Steam's Game Info tab.
  facts: { content_id: string; languages: number; age: string; created: string; system: string };
  // How the dump is stored (main.py _dump_format).
  format: "folder" | "zar" | "kyl4" | "zar?";
  game_running: boolean;
}

// A patch (a cheat) of a game: bytes of its code changed as it loads.
export interface Patch {
  name: string;
  hint: string;
  on: boolean;
}

// The patches the collection has for the game's version: "none" when it has none (`others` are the
// versions it has some for), "offline" when it could not be reached and nothing was read before.
export interface Patches {
  state: "ready" | "none" | "offline";
  version: string;
  file: string;
  credits: string[];
  mods: Patch[];
  others: string[];
  error: string;
}

const readState = callable<[], State>("get_state");
// Every read also tells the library's menu which shortcuts are the games'.
export async function getState(): Promise<State> {
  const s = await readState();
  setMenuGames(s.games);
  return s;
}
// Without a channel: the one set.
export const latestRelease = callable<[channel?: Channel], Release>("latest_release");
export const setChannel = callable<[channel: Channel], Release>("set_channel");
export const installKyty = callable<[url: string, tag: string], Result>("install_kyty");
export const rollbackKyty = callable<[], Result & { tag?: string }>("rollback_kyty");
// MAKO FG's licence (main.py MAKO_LICENSE_URL; a test compares them): opened with a button, reachable with a pad (G25).
export const MAKO_LICENSE_URL = "https://creativecommons.org/licenses/by-nc/4.0/";
// MAKO FG's model (by Eugenio Segala, CC BY-NC 4.0): downloaded only after the user accepts its licence.
export interface MakoModel {
  installed: boolean;
  ok: boolean;
  version: string;
  path: string;
  source: string;
  commit: string;
  license_url: string;
  size: number;
}
export const makoModelStatus = callable<[], MakoModel>("mako_model_status");
export const installMakoModel = callable<[], Result>("install_mako_model");
export const removeMakoModel = callable<[], Result>("remove_mako_model");
// MAKO FG's own program (mako-fg-host, binary only, non-commercial terms) with its model files: the same shape.
export const makoProgramStatus = callable<[], MakoModel>("mako_program_status");
export const installMakoProgram = callable<[], Result>("install_mako_program");
export const removeMakoProgram = callable<[], Result>("remove_mako_program");
// HLX DLSS's set-up (main.py _hlx_dlss_status): built on this PC by HelixSR's setup from NVIDIA's DLSS DLL.
export interface HlxDlss {
  available: boolean;
  installed: boolean;
  running: boolean;
  game_running: boolean;
  job: "" | "running" | "done" | "failed" | "cancelled" | "stopped";
  percent: number;
  text: string;
  time: string;
  why: string;
}
export const hlxDlssStatus = callable<[], HlxDlss>("hlx_dlss_status");
export const startHlxDlssSetup = callable<[], Result>("start_hlx_dlss_setup");
export const cancelHlxDlssSetup = callable<[], Result>("cancel_hlx_dlss_setup");
const installPlugin = callable<[url: string, tag: string], Result>("install_plugin");
export const kernelApply = callable<[], Result>("kernel_apply");
export const kernelRevert = callable<[], Result>("kernel_revert");
export const reboot = callable<[], void>("reboot");
// This PC: the checks of the AppImage's --doctor; "auto" ones the plugin sets up (and undoes).
export interface PcCheck {
  key: string;
  label: string;
  state: "ok" | "warn" | "fail" | "reboot";
  detail: string;
  fix: "auto" | "bios" | "hand" | "";
}
export interface Pc {
  checks: PcCheck[];
  changes: string[];
  undo: boolean;
  reboot: boolean;
}
export const getPc = callable<[], Pc>("get_pc");
export const pcSetup = callable<[], Result>("pc_setup");
export const pcUndo = callable<[], Result>("pc_undo");
export const setGamesDir = callable<[path: string], void>("set_games_dir");
export const setHdr = callable<[on: boolean], Result>("set_hdr");
export const setPluginKeep = callable<[name: string, keep: boolean], Result>("set_plugin_keep");
const setArtVersion = callable<[version: number], void>("set_art_version");
export const getGame = callable<[titleId: string], GameInfo | null>("get_game");
export const setAddon = callable<[titleId: string, label: string, on: boolean], Result>("set_addon");
export const findAddons = callable<[titleId: string], Result>("find_addons");
export const setPresentMode = callable<[titleId: string, mode: string], Result>("set_present_mode");
export const setVblank = callable<[titleId: string, rate: string], Result>("set_vblank");
// PPSA38500 graphics settings (David Mora Sanchez's engine).
export interface GfxDef {
  id: string;
  group: string;
  label: string;
  desc: string;
  kind: "toggle" | "selector" | "int" | "float";
  lo: number;
  hi: number;
  step: number;
  unit: string;
  restart: boolean;
  choices: string[];
}
export interface GfxStatus {
  mode?: string;
  effective?: string;
  original?: string;
  override?: number;
  patched_at_start?: boolean;
  overwritten_by_game?: boolean;
}
export interface Graphics {
  catalog: GfxDef[];
  on: boolean;
  path: string;
  outside: boolean;
  values: Record<string, boolean | number>;
  status: Record<string, GfxStatus>;
  supported: boolean;
  game_running: boolean;
}
export const getGraphics = callable<[titleId: string], Graphics | null>("get_graphics");
// value null: the game's own; key null: every value (Reset).
export const setGraphicsValue = callable<[titleId: string, key: string | null, value: boolean | number | null], Result>(
  "set_graphics_value",
);
// key null: every KYTY_POSTFX_ line of the game (Reset); value null or neutral: no line.
export const setPostfx = callable<[titleId: string, key: string | null, value: number | null], Result>("set_postfx");
// "default": off (no line); "50", "100", "150": on at that level.
// The image pipeline's rows (imagepipeline.tsx): Kyty's plan file for the game (null before its first start with it),
// the menu file's values of the rows' keys and the ones the env file sets.
// note: a code on a usable option (untested: the profile was not checked on this title ID), note_text its words.
export type PlanOption = { value: string; ok: boolean; reason: string; hint: string; note?: string; note_text?: string; mib: number | null; when: string };
export type PlanRow = { key: string; visible: boolean; when: string; selected: string | null; reason: string; options: PlanOption[] };
// A choice that did not run as asked (G47): the row, what was asked, what runs, why; "start" from the launch wrapper,
// "kyty" from the emulator; text is "asked X, running Y: why".
export type PlanFallback = { row: string; asked: string; running: string; why: string; source: string; text: string };
export type ImagePlan = { schema: string; title: string; status: string; memory: { line: string }; rows: PlanRow[]; fallbacks?: PlanFallback[] };
export type ImagePlanInfo = { plan: ImagePlan | null; values: Record<string, string>; env_sets: Record<string, string>; env_starts?: Record<string, string>; stale?: boolean };
export const getImagePlan = callable<[titleId: string], ImagePlanInfo>("get_image_plan");
export const setImageOption = callable<[titleId: string, key: string, value: string], Result>("set_image_option");
export const setUpscalePreset = callable<[titleId: string, preset: string], Result>("set_upscale_preset");
// "default" (no line: the title default), "game", "scale:<percent>" or "fixed:<height>", Saros also with ",min:<height>"
// (the Lowest row); refused while a game runs.
export const setRenderResolution = callable<[titleId: string, value: string], Result>("set_render_resolution");
export const setShortcutGames = callable<[shortcuts: { path: string; appid: number }[]], Result>("set_shortcut_games");
export const setNativeRt = callable<[titleId: string, on: boolean], Result>("set_native_rt");
export const setGameHdr = callable<[titleId: string, mode: string], Result>("set_game_hdr");
export const setVblankDefault = callable<[rate: string], Result>("set_vblank_default");
export const setAudio = callable<[titleId: string, mode: string], Result>("set_audio");
export const setAudioDefault = callable<[mode: string], Result>("set_audio_default");
export const getPatches = callable<[titleId: string, again: boolean], Patches>("get_patches");
// With no name and `on` false: all of them off.
export interface Flags {
  global: Record<string, string>;
  global_supported: boolean;
  game?: Record<string, string>;
  title_defaults?: Record<string, string>;
  supports?: Record<string, boolean>;
  // The page for every game: the title IDs each title gate of "supports" acts on (main.py FLAG_TITLES), for "Applies to".
  flag_titles?: Record<string, string[]>;
  // HLX FSR 4's skip list (HelixSR's HLX_FSR_skip.txt): the shader sets ("tiers") it leaves out, those written for
  // another d3d12core.dll than the HLX prefix's ("stale"), and whether the wrapper in use knows the list.
  hlx_skip?: { supported: boolean; exists: boolean; tiers: number[]; stale: number[]; d3d12core: number };
}
export const getFlags = callable<[titleId: string], Flags | null>("get_flags");
// Moves the skip list aside (refused while a game runs).
export const hlxSkipClear = callable<[], Result>("hlx_skip_clear");
export const setFlag = callable<[titleId: string, name: string, value: string | null], Result>("set_flag");
// Controller profiles (~/.config/KytyPS5-Native/controllers/<kind>): the plugin's settings of each kind, and how
// many mapping lines the file has (kept as they are).
export interface PadProfile {
  kind: string;
  values: Record<string, string>;
  mappings: number;
}
export const getControllers = callable<[], { profiles: PadProfile[]; game_running: boolean }>("get_controllers");
export const setController = callable<[kind: string, key: string, value: string | null], Result>("set_controller");
// A game's mappings by kind: its own lines, the every-game lines and the shipped ones (title-defaults) under them.
export interface GamePad {
  kind: string;
  game: Record<string, string>;
  every: Record<string, string>;
  shipped: Record<string, string>;
  values: Record<string, string>;
  // This game's strengths and switches ("<title id>.<key>="), with a Kyty that reads them.
  game_values: Record<string, string>;
}
export interface GamePads {
  profiles: GamePad[];
  game_running: boolean;
  // The Kyty in use reads strengths per game.
  game_strengths: boolean;
}
export const getGameControllers = callable<[titleId: string], GamePads | null>(
  "get_game_controllers",
);
export const setGameStrength = callable<[titleId: string, kind: string, key: string, value: string | null], Result>(
  "set_game_strength",
);
// titleId "": the line for every game. source null with target null: every line of that layer for the kind.
export const setGameMapping = callable<[titleId: string, kind: string, source: string | null, target: string | null], Result>(
  "set_game_mapping",
);
export const setPatch = callable<[titleId: string, name: string, on: boolean], Result>("set_patch");

export const toast = (body: string, title = "KytyPS5-Native") => toaster.toast({ title, body });
// Release tags without the project name: 2026-10-29-6957c86 (nightly-2026-10-29-6957c86 stays as is).
export const short = (tag: string) => tag.replace(/^KytyPS5-Native-/, "");
export const tagChannel = (tag: string): Channel | "" => (!tag ? "" : tag.startsWith("nightly-") ? "nightly" : "stable");
// A release tag the way the panel shows it, on one line: "27.11 · e8a5324" (withChannel: "nightly 27.11 · e8a5324").
export const pretty = (tag: string, withChannel = false) => {
  // KytyPS5-Native-2026-12-06-3c09c3f, nightly-2026-12-09-abc1234, and the AppImage's
  // bc250-nightly-20261205-1313-df38e7d (date without dashes, a time after it).
  const m = /^(?:[A-Za-z0-9]+-)*?\d{4}-?(\d{2})-?(\d{2})(?:-\d{4})?-([0-9a-f]{6,})$/.exec(tag || "");
  if (!m) return short(tag);
  const text = `${m[2]}.${m[1]} · ${m[3]}`;
  return withChannel ? `${tagChannel(tag)} ${text}` : text;
};
export const formatName = (format: string) =>
  ({ folder: "Folder", zar: "ZAR (zstd)", kyl4: "ZAR, LZ4 (KYL4)" } as Record<string, string>)[format] ?? "ZAR, unknown kind";
export const gigabytes = (bytes: number) => `${(bytes / 1e9).toFixed(1)} GB`;

// Decky's own installer (as its store): asks, swaps the files and reloads this plugin alone. Without
// it, the backend swaps them and restarts Decky.
export async function updatePlugin(release: Release) {
  const decky = (window as any).DeckyBackend;
  if (decky?.call) {
    await decky.call("utilities/install_plugin", release.plugin_url!, "KytyPS5-Native", release.tag, "", 2);
    // This view is the old version's: wait for the new one (the user confirms Decky's prompt first)
    // and, if Decky's panel shows this plugin, have it show the new one, as when the panel is opened.
    for (let i = 0; i < 60; i++) {
      await new Promise((r) => setTimeout(r, 2000));
      try {
        if ((await getState()).plugin_release === release.tag) {
          toast(`Plugin updated to ${short(release.tag)}`);
          const decky = (window as any).DeckyPluginLoader?.deckyState;
          if (decky?.publicState?.().activePlugin?.name === "KytyPS5-Native") decky.setActivePlugin("KytyPS5-Native");
          return;
        }
      } catch {
        // the backend restarts with the new version
      }
    }
    return;
  }
  const r = await installPlugin(release.plugin_url!, release.tag);
  toast(r.ok ? "Updated, Decky restarts" : r.log || "failed");
}

// One game's Steam shortcut, made (or updated, its artwork made again) now: the games list's "Add to Steam".
// Returns the shortcut's app id.
export async function addToSteam(titleId: string): Promise<number> {
  const s = await getState();
  if (!s.kyty_installed) throw new Error("Kyty is not installed");
  const g = s.games.find((x) => x.title_id === titleId);
  if (!g) throw new Error("The game is not in the games folder any more");
  return syncGame(g, s.runner, s.kyty_dir, true);
}

let syncRunning = false;
async function sync(s: State) {
  if (syncRunning) return;
  syncRunning = true;
  try {
    const redoArt = s.art_version !== ART_VERSION;
    await syncAll(s.games, s.gone, s.runner, s.kyty_dir, redoArt);
    if (redoArt) await setArtVersion(ART_VERSION);
  } catch (e) {
    console.error("KytyPS5-Native sync", e);
  }
  syncRunning = false;
}

const wantsSync = async (s: State) =>
  s.kyty_installed && (needsSync(s.games, s.gone) || s.art_version !== ART_VERSION || (await languageChanged()));

export const getShortcuts = callable<[], { title_id: string; appid: number }[]>("get_shortcuts");

// The plugin's state for a view: read when the view opens, and again after each action.
export function usePlugin() {
  const [state, setState] = useState<State | null>(null);
  const [release, setRelease] = useState<Release | null>(null);
  const [busy, setBusy] = useState("");
  const [syncing, setSyncing] = useState(false);

  // New games in the folder (and the folder itself) get their shortcuts on their own.
  const refresh = async () => {
    // Games of Kyty shortcuts outside the games folder are listed too: their paths come from Steam.
    await setShortcutGames([...(await kytyShortcuts())].map(([path, appid]) => ({ path, appid }))).catch(() => undefined);
    const s = await getState();
    setState(s);
    if ((await wantsSync(s)) && !syncRunning) {
      setSyncing(true);
      await sync(s);
      setSyncing(false);
      setState(await getState());
    }
  };
  // Releases are read when asked for (Updates, Install, the channel), not when a view opens.
  useEffect(() => {
    refresh();
  }, []);

  const run = async (what: string, work: () => Promise<void>) => {
    setBusy(what);
    try {
      await work();
    } catch (e) {
      toast(String(e), what);
    }
    setBusy("");
    await refresh();
  };

  return { state, release, setRelease, busy, syncing, refresh, run };
}

export type PluginView = ReturnType<typeof usePlugin>;
