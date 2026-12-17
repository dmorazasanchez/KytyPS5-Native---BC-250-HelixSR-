// What the plugin's panel and its page share: the backend's calls, the state they show and the
// shortcut sync.
import { callable, toaster } from "@decky/api";
import { useEffect, useState } from "react";
import { setMenuGames } from "./menu";
import { ART_VERSION, Game, languageChanged, needsSync, syncAll } from "./shortcuts";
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
  // How Kyty hands the game's frames to the display: Mailbox, Fifo, or Immediate set by hand.
  present_mode: string;
  // The game's own refresh rate: "global" (the setting for every game), "60", "90" or "120".
  vblank: string;
  // The game's own audio channels: "global" (the setting for every game), "auto", "2", "6" or "8".
  audio: string;
  // The in-game menu's file (menu/<title id>): "default" when it holds none, else game | hlx_fsr4 | hlx_dlss_e |
  // hlx_fsr4_full.
  upscaler: string;
  // HLX FSR 4 Full: offered with a Kyty, a wrapper and a HelixSR release that have it.
  hlx_full_supported: boolean;
  // What the game starts with when the menu file holds none (its title-defaults).
  upscaler_default: string;
  // The game's version has a tested upscaler profile: only then the launch wrapper applies one.
  upscaler_supported: boolean;
  // The versions that have one.
  upscaler_versions: string[];
  // KYTY_FLIP_RATE in the menu file: "default" when none, else title | 0 | 1 | 2.
  flip_rate: string;
  flip_rate_default: string;
  // The refresh rate the game runs at (its own, else the global one, else 60), for the cap's fps.
  refresh_hz: number;
  // KYTY_UPSCALER / KYTY_FLIP_RATE set in the game's env file, which wins over the menu file.
  env_sets: Record<string, string>;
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
const installPlugin = callable<[url: string, tag: string], Result>("install_plugin");
export const kernelApply = callable<[], Result>("kernel_apply");
export const kernelRevert = callable<[], Result>("kernel_revert");
export const reboot = callable<[], void>("reboot");
export const setGamesDir = callable<[path: string], void>("set_games_dir");
export const setHdr = callable<[on: boolean], Result>("set_hdr");
export const setPluginKeep = callable<[name: string, keep: boolean], Result>("set_plugin_keep");
const setArtVersion = callable<[version: number], void>("set_art_version");
export const getGame = callable<[titleId: string], GameInfo | null>("get_game");
export const setAddon = callable<[titleId: string, label: string, on: boolean], Result>("set_addon");
export const findAddons = callable<[titleId: string], Result>("find_addons");
export const setPresentMode = callable<[titleId: string, mode: string], Result>("set_present_mode");
export const setVblank = callable<[titleId: string, rate: string], Result>("set_vblank");
export const setUpscaler = callable<[titleId: string, upscaler: string], Result>("set_upscaler");
export const setShortcutGames = callable<[shortcuts: { path: string; appid: number }[]], Result>("set_shortcut_games");
export const setFlipRate = callable<[titleId: string, rate: string], Result>("set_flip_rate");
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
  new_switches?: Record<string, boolean>;
  game?: Record<string, string>;
  title_defaults?: Record<string, string>;
  // HLX FSR 4's skip list (HelixSR's HLX_FSR_skip.txt): the shader sets ("tiers") it leaves out, those written for
  // another d3d12core.dll than the one HLX runs on ("stale"), and whether the wrapper in use knows the list.
  hlx_skip?: { supported: boolean; exists: boolean; tiers: number[]; stale: number[]; d3d12core: number };
}
export const getFlags = callable<[titleId: string], Flags | null>("get_flags");
// Moves the skip list aside (refused while a game runs).
export const hlxSkipClear = callable<[], Result>("hlx_skip_clear");
export const setFlag = callable<[titleId: string, name: string, value: string | null], Result>("set_flag");
export const setPatch = callable<[titleId: string, name: string, on: boolean], Result>("set_patch");

export const toast = (body: string, title = "KytyPS5-Native") => toaster.toast({ title, body });
// Release tags without the project name: 2026-10-29-6957c86 (nightly-2026-10-29-6957c86 stays as is).
export const short = (tag: string) => tag.replace(/^KytyPS5-Native-/, "");
export const tagChannel = (tag: string): Channel | "" => (!tag ? "" : tag.startsWith("nightly-") ? "nightly" : "stable");
// A release tag the way the panel shows it, on one line: "27.11 · e8a5324" (withChannel: "nightly 27.11 · e8a5324").
export const pretty = (tag: string, withChannel = false) => {
  const m = /^(?:KytyPS5-Native-|nightly-)?\d{4}-(\d{2})-(\d{2})-([0-9a-f]+)$/.exec(tag || "");
  if (!m) return short(tag);
  const text = `${m[2]}.${m[1]} · ${m[3]}`;
  return withChannel ? `${tagChannel(tag)} ${text}` : text;
};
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
