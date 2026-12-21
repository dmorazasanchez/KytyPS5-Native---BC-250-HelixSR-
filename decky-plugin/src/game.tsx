// A game's page, laid out as Steam's own page of a game: the artwork on top with the name over it,
// then what Kyty adds to the game in tabs: its settings, its graphics, its controller mappings, its patches, its add-ons, what it is.
import {
  DialogBody,
  DialogButton,
  DialogControlsSection,
  DropdownItem,
  Field,
  Focusable,
  GamepadButton,
  NavEntryPositionPreferences,
  ScrollPanel,
  ScrollPanelGroup,
  Spinner,
  ToggleField,
  useParams,
} from "@decky/ui";
import { Dispatch, SetStateAction, useEffect, useRef, useState } from "react";
import { ImagePipelineSection } from "./imagepipeline";
import {
  GameInfo,
  Patches,
  Result,
  findAddons,
  getGame,
  getPatches,
  formatName,
  gigabytes,
  setAddon,
  setAudio,
  setGameHdr,
  setNativeRt,
  setPatch,
  setPresentMode,
  setRenderResolution,
  setUpscalePreset,
  setVblank,
  toast,
} from "./api";
import { ControllersTab } from "./gamepads";
import { GraphicsTab } from "./graphics";
import { PictureTab } from "./picture";
import { openFlags } from "./routes";

// PPSA38500's render presets by size (quality is its PS5 size); other titles' by name.
const PPSA38500_PRESETS: Record<string, string> = {
  dlaa: "3840x2160 (native 4K, above PS5)",
  ultra_quality: "2944x1656 (above PS5)",
  quality: "2560x1440 (as on PS5)",
  balanced: "2304x1296 (below PS5)",
  performance: "1920x1080 (below PS5)",
  ultra_performance: "1280x720 (below PS5)",
};
const PRESET_NAMES: Record<string, string> = {
  dynamic: "Dynamic (as on PS5)",
  dlaa: "DLAA (render at the output size)",
  ultra_quality: "Ultra quality",
  quality: "Quality",
  balanced: "Balanced",
  performance: "Performance",
  ultra_performance: "Ultra performance",
};
// Ghost of Yotei's presets as the heights its table renders them at the 4K output (nativeUpscaler.cpp PresetLevelFor).
const TABLE_PRESET_HEIGHTS: Record<string, number> = {
  dlaa: 2160,
  ultra_quality: 1656,
  quality: 1440,
  balanced: 1296,
  performance: 1080,
  ultra_performance: 720,
};
// The DLSS ratio a render height has at an upscaler's target height (output / render), for HLX's labels.
const DLSS_RATIOS: [number, string][] = [
  [1.0, "DLAA"],
  [1.3, "Ultra Quality"],
  [1.5, "Quality"],
  [1.7, "Balanced"],
  [2.0, "Performance"],
  [3.0, "Ultra Performance"],
];
function dlssName(height: number, target: number): string {
  const r = target / height;
  const hit = DLSS_RATIOS.find(([ratio]) => Math.abs(r / ratio - 1) <= 0.03);
  return hit ? hit[1] : "";
}


// Sizes and colours are those of Steam's page of a game, so the two read as one.
const CSS = `
.kyty-game { position: relative; height: calc(100% - var(--gamepadui-current-footer-height, 42px)); overflow: hidden; background: #0e141b; }
.kyty-backdrop { position: absolute; inset: -12%; background-size: cover; background-position: center; filter: blur(64px) saturate(1.5); }
.kyty-backdrop::after { content: ""; position: absolute; inset: 0; background: rgba(14,20,27,0.8); }
.kyty-scroll { position: relative; height: 100%; }
.kyty-hero { position: relative; height: 38vh; min-height: 220px; background-size: cover; background-position: center 22%; background-color: #17202b; }
.kyty-hero::after { content: ""; position: absolute; inset: 0; background: linear-gradient(to bottom, rgba(14,20,27,0.62) 0, rgba(14,20,27,0) 26%, rgba(14,20,27,0) 44%, rgba(14,20,27,0.8) 100%); }
.kyty-hero-text { position: absolute; left: 2.8vw; right: 2.8vw; bottom: 18px; z-index: 1; }
.kyty-title { font-size: 40px; font-weight: 700; line-height: 1.1; color: #fff; text-shadow: 0 2px 14px rgba(0,0,0,0.65); }
.kyty-chips { display: flex; flex-wrap: wrap; gap: 8px; margin-top: 12px; }
.kyty-chip { padding: 4px 12px; border-radius: 64px; background: rgba(255,255,255,0.16); color: #fff; font-size: 12px; font-weight: 700; letter-spacing: 0.5px; }
.kyty-tabs { display: flex; justify-content: center; gap: 2px; padding: 16px 0 12px; }
.kyty-pill { padding: 6px 16px; border-radius: 64px; color: #dcdedf; font-size: 12px; font-weight: 700; letter-spacing: 0.5px; text-transform: uppercase; white-space: nowrap; }
.kyty-pill.kyty-on { background: rgba(255,255,255,0.15); color: #fff; }
.kyty-pill.kyty-focus { background: #fff; color: #0e141b; }
.kyty-pill span { margin-left: 8px; opacity: 0.6; }
.kyty-body { padding: 0 2.8vw 2.5em; }
`;

type TabId = "settings" | "graphics" | "controllers" | "patches" | "addons" | "about";
// Settings first, then its graphics as the Home menu's Graphics page has them (upscaling rows, post-processing with a
// Kyty that has it, PPSA38500's graphics settings with a Kyty that has that engine), its controls, then what some games
// have: patches, add-ons.
const TABS: TabId[] = ["settings", "graphics", "controllers", "patches", "addons", "about"];
// The present modes offered, the first Kyty's default: [the word Kyty takes, its name here].
const PRESENT_MODES: [string, string][] = [
  ["Mailbox", "Mailbox (default)"],
  ["Fifo", "FIFO"],
];

// The refresh rates offered for a game: [what the plugin's backend takes, its name here].
const VBLANK_RATES: [string, string][] = [
  ["global", "Global setting"],
  ["60", "60 Hz"],
  ["90", "90 Hz"],
  ["120", "120 Hz"],
];

// The audio output's channels offered for a game: [what the plugin's backend takes, its name here].
const AUDIO_MODES: [string, string][] = [
  ["global", "Global setting"],
  ["auto", "Auto (the output device)"],
  ["2", "Stereo"],
  ["6", "5.1"],
  ["8", "7.1"],
];

const steamStore = () => (window as any).appStore;
// The game's Steam shortcut, as Steam knows it.
function shortcut(appid: number): any {
  try {
    return (appid && steamStore()?.GetAppOverviewByAppID(appid)) || null;
  } catch {
    return null;
  }
}
// The artwork the shortcut got from the game (its picture under its icon), as Steam serves it.
function heroOf(app: any): string {
  try {
    const url = app ? steamStore().GetCustomHeroImageURLs(app)?.[0] : "";
    return url ? (url.startsWith("/") ? `https://steamloopback.host${url}` : url) : "";
  } catch {
    return "";
  }
}
const Scroll = ScrollPanel as any;
const ScrollGroup = ScrollPanelGroup as any;

export function GamePage() {
  const { titleId } = useParams<{ titleId: string }>();
  const [game, setGame] = useState<GameInfo | null | undefined>(undefined);
  const [patches, setPatches] = useState<Patches | undefined>(undefined);
  const [tab, setTab] = useState<TabId>(TABS[0]);
  const pills = useRef<Partial<Record<TabId, HTMLDivElement | null>>>({});

  // While the game's executable is still being read for the first time, ask again.
  useEffect(() => {
    let open = true;
    let timer: ReturnType<typeof setTimeout> | undefined;
    const load = async () => {
      const g = await getGame(titleId);
      if (!open) return;
      setGame(g);
      if (g && !g.addons_known) timer = setTimeout(load, 1500);
    };
    load();
    getPatches(titleId, false).then((p) => {
      if (!open) return;
      setPatches(p);
    });
    return () => {
      open = false;
      clearTimeout(timer);
    };
  }, [titleId]);

  if (!game)
    return (
      <div className="kyty-game">
        <style>{CSS}</style>
        <div className="kyty-body" style={{ paddingTop: "calc(var(--basicui-header-height, 40px) + 12px)" }}>
          <DialogBody>
            {game === undefined ? (
              <Field label="Loading..." />
            ) : (
              <Field label="This game is not in the games folder any more" description={titleId} focusable />
            )}
          </DialogBody>
        </div>
      </div>
    );

  const app = shortcut(game.appid);
  const hero = heroOf(app);
  const patchesOn = patches ? patches.mods.filter((m) => m.on).length : game.patches_on;
  const patchesAll = patches ? patches.mods.length : game.patches;
  const addonsOn = game.addons.filter((a) => a.on).length;
  const shown = tab;
  const titles: Record<TabId, [string, string]> = {
    patches: ["Patches", patchesAll ? `${patchesOn}/${patchesAll}` : ""],
    addons: ["Add-ons", game.addons.length ? `${addonsOn}/${game.addons.length}` : ""],
    settings: ["Settings", ""],
    graphics: ["Graphics", ""],
    controllers: ["Controllers", ""],
    about: ["About", ""],
  };

  // With a bumper the focus goes to the tab's name: what it was on is gone with the tab left.
  const pick = (id: TabId) => setTab(id);
  const tabs = TABS;
  const step = (by: number) => {
    const next = tabs[(tabs.indexOf(shown) + by + tabs.length) % tabs.length];
    pick(next);
    requestAnimationFrame(() => pills.current[next]?.focus());
  };

  return (
    <Focusable
      className="kyty-game"
      onButtonDown={(e) => {
        if (e.detail.button === GamepadButton.BUMPER_LEFT) step(-1);
        if (e.detail.button === GamepadButton.BUMPER_RIGHT) step(1);
      }}
      actionDescriptionMap={{ [GamepadButton.BUMPER_LEFT]: "Previous tab", [GamepadButton.BUMPER_RIGHT]: "Next tab" }}
    >
      <style>{CSS}</style>
      {hero && <div className="kyty-backdrop" style={{ backgroundImage: `url("${hero}")` }} />}
      <ScrollGroup focusable={false} className="kyty-scroll">
        <Scroll>
          <div className="kyty-hero" style={hero ? { backgroundImage: `url("${hero}")` } : undefined}>
            <div className="kyty-hero-text">
              <div className="kyty-title">{game.name}</div>
              <div className="kyty-chips">
                <span className="kyty-chip">{game.title_id}</span>
                {game.version && <span className="kyty-chip">{game.version}</span>}
                <span className="kyty-chip">{gigabytes(game.size)}</span>
              </div>
            </div>
          </div>

          {/* The row is entered at the tab that is open, and moving along it opens the next. */}
          <Focusable
            className="kyty-tabs"
            flow-children="horizontal"
            navEntryPreferPosition={NavEntryPositionPreferences.PREFERRED_CHILD}
          >
            {tabs.map((id) => (
              <Focusable
                key={id}
                ref={(el) => {
                  pills.current[id] = el;
                }}
                className={`kyty-pill${shown === id ? " kyty-on" : ""}`}
                focusClassName="kyty-focus"
                noFocusRing
                preferredFocus={shown === id}
                onActivate={() => pick(id)}
                onClick={() => pick(id)}
                onGamepadFocus={() => pick(id)}
              >
                {titles[id][0]}
                {titles[id][1] && <span>{titles[id][1]}</span>}
              </Focusable>
            ))}
          </Focusable>

          <div className="kyty-body">
            <DialogBody>
              {shown === "patches" && <PatchesTab game={game} patches={patches} setPatches={setPatches} />}
              {shown === "addons" && <AddonsTab game={game} setGame={setGame} />}
              {shown === "settings" && <SettingsTab game={game} setGame={setGame} />}
              {shown === "controllers" && <ControllersTab game={game} />}
              {shown === "graphics" && <SettingsTab game={game} setGame={setGame} part="graphics" />}
              {shown === "graphics" && game.postfx_supported && <PictureTab game={game} setGame={setGame} />}
              {shown === "graphics" && game.graphics_supported && <GraphicsTab game={game} />}
              {shown === "about" && <AboutTab game={game} app={app} />}
            </DialogBody>
          </div>
        </Scroll>
      </ScrollGroup>
    </Focusable>
  );
}

// A row with its action on a button at the right.
function Action(props: { label: string; description?: string; button: string; disabled?: boolean; onClick: () => void }) {
  return (
    <Field label={props.label} description={props.description} childrenContainerWidth="fixed">
      <DialogButton disabled={props.disabled} onClick={props.onClick} style={{ minWidth: "11em" }}>
        {props.button}
      </DialogButton>
    </Field>
  );
}

function PatchesTab(props: { game: GameInfo; patches?: Patches; setPatches: Dispatch<SetStateAction<Patches | undefined>> }) {
  const { game, patches, setPatches } = props;
  const [looking, setLooking] = useState(false);
  const again = async () => {
    setLooking(true);
    setPatches(await getPatches(game.title_id, true));
    setLooking(false);
  };
  const change = async (name: string, on: boolean) => {
    // From the state as it is now: two switches flipped at once both count.
    setPatches((p) => p && { ...p, mods: p.mods.map((m) => (name && m.name !== name ? m : { ...m, on })) });
    const r = await setPatch(game.title_id, name, on);
    if (!r.ok) {
      toast(r.log || "failed", game.name);
      setPatches(await getPatches(game.title_id, false));
    }
  };

  if (!patches)
    return (
      <DialogControlsSection>
        <Field label="Looking for patches..." description={`For version ${game.version} of the game`} focusable>
          <Spinner style={{ width: 24, height: 24 }} />
        </Field>
      </DialogControlsSection>
    );
  if (patches.state !== "ready")
    return (
      <DialogControlsSection>
        <Action
          label={
            patches.state === "offline"
              ? "The patch collection could not be reached"
              : patches.others.length
                ? "No patches for this version"
                : "No patches for this game"
          }
          description={
            patches.state === "offline"
              ? patches.error
              : patches.others.length
                ? `The collection has them for ${patches.others.join(", ")}, not for ${patches.version || "this one"}`
                : "The HEN Cheats Collection has none for it"
          }
          button={looking ? "Looking..." : patches.state === "none" ? "Look again" : "Try again"}
          disabled={looking}
          onClick={again}
        />
      </DialogControlsSection>
    );

  const on = patches.mods.filter((m) => m.on).length;
  return (
    <>
      <DialogControlsSection>
        <Action
          label={`${patches.mods.length} ${patches.mods.length === 1 ? "patch" : "patches"} for version ${patches.version}`}
          button="All off"
          disabled={!on}
          onClick={() => change("", false)}
        />
        {patches.mods.map((m) => (
          <ToggleField
            key={m.name}
            label={m.name}
            description={m.hint || undefined}
            checked={m.on}
            onChange={(value) => change(m.name, value)}
          />
        ))}
      </DialogControlsSection>
      <DialogControlsSection>
        <Action
          label="Look again"
          description={
            (patches.credits.length ? `Made by ${patches.credits.join("; ")}. ` : "") +
            "From the HEN Cheats Collection (github.com/TeeKay87/HEN-Cheats-Collection)" +
            (patches.error ? `. Could not be reached now: ${patches.error}` : "")
          }
          button={looking ? "Looking..." : "Look"}
          disabled={looking}
          onClick={again}
        />
      </DialogControlsSection>
    </>
  );
}

// Where the listed add-ons come from: the executable's labels, the user's own lines in the game's file, or both.
function addonSource(addons: { found: boolean }[]): string {
  const found = addons.filter((a) => a.found).length;
  const hand = addons.length - found;
  if (!hand) return "Found in the game's executable";
  if (!found) return `Added by hand in the game's file (${hand})`;
  return `Found in the game's executable (${found}) and added by hand in the game's file (${hand})`;
}

function AddonsTab(props: { game: GameInfo; setGame: Dispatch<SetStateAction<GameInfo | null | undefined>> }) {
  const { game, setGame } = props;
  const [looking, setLooking] = useState(false);
  const change = async (label: string, on: boolean) => {
    setGame((g) => g && { ...g, addons: g.addons.map((a) => (a.label === label ? { ...a, on } : a)) });
    const r = await setAddon(game.title_id, label, on);
    if (!r.ok) {
      toast(r.log || "failed", game.name);
      setGame(await getGame(game.title_id));
    }
  };
  return (
    <DialogControlsSection>
      {!game.addons_known ? (
        <Field label="Looking for add-ons..." description="Reading the game's executable" focusable>
          <Spinner style={{ width: 24, height: 24 }} />
        </Field>
      ) : game.addons.length ? (
        <Field
          label="DLC and licences"
          description={`${addonSource(game.addons)}, all on to begin with: Kyty tells the game it has them. Switch off the ones it should not have. Applies from the game's next start`}
          focusable
        />
      ) : (
        <Field
          label="None found"
          description={`The game's executable names none. One can be added by hand: a line with its label in ~/.config/KytyPS5-Native/addcont/${game.title_id}`}
          focusable
        />
      )}
      {game.addons.map((a) => (
        <ToggleField
          key={a.label}
          label={a.label}
          description={a.found ? undefined : a.folder ? `Added by hand, its data in ${a.folder}` : "Added by hand"}
          checked={a.on}
          onChange={(value) => change(a.label, value)}
        />
      ))}
      {game.addons_known && (
        <Action
          label="Look again"
          description="After the game was updated or replaced"
          button={looking ? "Looking..." : "Look"}
          disabled={looking}
          onClick={async () => {
            setLooking(true);
            await findAddons(game.title_id);
            setGame(await getGame(game.title_id));
            setLooking(false);
          }}
        />
      )}
    </DialogControlsSection>
  );
}

// part "graphics": the Graphics tab's upscaling rows; else the Settings tab's rows.
function SettingsTab(props: {
  game: GameInfo;
  setGame: Dispatch<SetStateAction<GameInfo | null | undefined>>;
  part?: "graphics";
}) {
  const { game, setGame } = props;
  // A mode set by hand in the game's file that is not offered here still shows as the game's.
  const modes = PRESENT_MODES.some(([mode]) => mode === game.present_mode)
    ? PRESENT_MODES
    : [...PRESENT_MODES, [game.present_mode, game.present_mode] as [string, string]];
  const change = async (mode: string) => {
    setGame((g) => g && { ...g, present_mode: mode });
    const r = await setPresentMode(game.title_id, mode);
    if (!r.ok) {
      toast(r.log || "failed", game.name);
      setGame(await getGame(game.title_id));
    }
  };
  const changeVblank = async (rate: string) => {
    setGame((g) => g && { ...g, vblank: rate });
    const r = await setVblank(game.title_id, rate);
    if (!r.ok) {
      toast(r.log || "failed", game.name);
      setGame(await getGame(game.title_id));
    }
  };
  // A setting changed here: shown at once, read back from the backend when it fails.
  const apply = async (patch: Partial<GameInfo>, call: () => Promise<Result>) => {
    setGame((g) => g && { ...g, ...patch });
    const r = await call();
    if (!r.ok) {
      toast(r.log || "failed", game.name);
      setGame(await getGame(game.title_id));
    }
  };
  const envNote = (key: string) =>
    game.env_sets[key] !== undefined
      ? `. The game's env file pins ${key}=${game.env_sets[key]} (KYTYPS5_PIN), which wins over this`
      : game.env_starts?.[key] !== undefined
        ? `. The game's env file starts with ${key}=${game.env_starts[key]} until a choice is made here`
        : "";
  // The Render resolution rows (Game / Scale / Fixed and its value), as in the Home menu, for the next start, with every
  // upscaler (PPSA38500's live scale too: its render preset row is gone with them, as in the Home menu).
  const upNext = game.upscaler === "default" ? game.upscaler_default : game.upscaler;
  const rrShown = game.rr_supported;
  const rrRows = () => {
    const table = game.rr_backend === "table";
    // Wolverine 01.001.005: its own fixed path holds one step of its resolution table; the heights are its table's.
    const step = game.rr_backend === "step";
    // Demon's Souls 01.007.000 / GT7 01.710.000: a render size written at start; Scale of the game's own height
    // (Demon's Souls: its Performance mode's 1440p; GT7 2160p).
    const mode = game.rr_backend === "mode";
    const gt7 = mode && game.title_key === "PPSA01317";
    // Saros 01.005.002: Unreal Engine's dynamic-resolution bounds (900p .. 1296p on a PS5), live.
    const bounds = game.rr_backend === "bounds";
    // Astro Bot 01.019.000: its own Fixed Resolution setting, its tiers (and tier 3 resized at start); no Scale.
    const tier = game.rr_backend === "tier";
    const hlx = upNext !== "game";
    const [kind, n]: [string, number] =
      game.rr === "game"
        ? ["game", 0]
        : game.rr.startsWith("scale:")
          ? ["scale", Number(game.rr.slice(6))]
          : game.rr.startsWith("fixed:")
            ? ["fixed", Number(game.rr.slice(6))]
            : ["default", 0];
    // No line: the title default as what it is (Ghost of Yotei's preset as a height; PPSA38500: the game's own size).
    const defHeight = table ? TABLE_PRESET_HEIGHTS[game.rr_default] || 0 : 0;
    const shown = kind === "default" ? (defHeight ? "fixed" : "game") : kind;
    // HLX's target: its output height when set below 4K (Ghost of Yotei), else 4K. Heights above it are not offered.
    const target = hlx && table && (game.output === "1800" || game.output === "1440") ? Number(game.output) : 2160;
    const heights = game.rr_heights.filter((h) => h <= target);
    const heightLabel = (h: number) => {
      const dlss = hlx && !step ? dlssName(h, target) : "";
      return `${game.rr_drs ? "up to " : ""}${h}p${h === game.rr_ps5 ? " (PS5)" : ""}${dlss ? ` · ${dlss}` : ""}`;
    };
    // PPSA38500: a share of its own 2560x1440; Ghost of Yotei: of its current mode's best size, which only the running
    // game shows (its Home menu gives the height).
    const scaleLabel = (p: number) =>
      game.rr_backend === "live"
        ? `${p} % · ${Math.round((game.rr_ps5 * p) / 100)}p`
        : mode
        ? `${p} % · ${Math.round((game.rr_ps5 * p) / 100 / 8) * 8}p`
        : bounds
        ? `${p} % · up to ${Math.round((game.rr_ps5 * p) / 100)}p`
        : `${p} % of the mode's best size${step && p > 100 ? " (the best: no more)" : ""}`;
    // Saros's Lowest row: the floor goes after the value (",min:<height>"); "default" with a floor is written as "game".
    const floorRow = bounds && game.rr_floor_supported;
    const floor = floorRow ? game.rr_floor : 0;
    const withFloor = (value: string, f: number) => (f ? `${value === "default" ? "game" : value},min:${f}` : value);
    const write = (value: string) => apply({ rr: value }, () => setRenderResolution(game.title_id, withFloor(value, floor)));
    // The upper limit's height (Game: the game's own 1296p), and the floors offered under it.
    const ceiling = Math.min(2160, kind === "scale" ? Math.round((game.rr_ps5 * n) / 100) : kind === "fixed" ? n : game.rr_ps5);
    const floorShown = Math.min(floor || game.rr_game_floor, ceiling);
    const floorValues = game.rr_floors
      .filter((h) => h <= ceiling)
      .map((h) => ({
        data: h === game.rr_game_floor ? 0 : h,
        label: `${h}p${h === game.rr_game_floor ? " (PS5)" : ""}${h === ceiling ? " · the upper limit" : ""}`,
      }));
    if (!floorValues.some((v) => v.data === floor))
      floorValues.unshift({ data: floor, label: `${floorShown}p · ${floor ? `${floor}p` : "the PS5's 900p"} capped at the upper limit` });
    const writeFloor = (f: number) =>
      apply({ rr: kind === "default" && f ? "game" : game.rr, rr_floor: f }, () =>
        setRenderResolution(game.title_id, withFloor(kind === "default" && f ? "game" : game.rr, f)));
    const firstHeight = (want: number) => heights.find((h) => h <= want) || heights[heights.length - 1];
    const values =
      shown === "scale"
        ? game.rr_scales.map((p) => ({ data: `scale:${p}`, label: scaleLabel(p) }))
        : heights.map((h) => ({ data: `fixed:${h}`, label: heightLabel(h) }));
    if (kind === "default" && defHeight)
      values.unshift({ data: "default", label: `${heightLabel(defHeight)} · title default (${PRESET_NAMES[game.rr_default]})` });
    if (kind !== "default" && kind !== "game" && !values.some((v) => v.data === game.rr))
      values.push({ data: game.rr, label: `${kind === "scale" ? scaleLabel(n) : heightLabel(n)} (not offered now)` });
    return (
      <>
        <DropdownItem
          label="Render resolution"
          description={
            "Game: what the game renders on a PS5. Scale: a share of that. Fixed: one height in every mode. " +
            (gt7
              ? "The PS5 size is 3840x2160 (checkerboard); smaller sizes only, the output stays 4K. "
              : mode
              ? "Scale: of the Performance mode's 1440p (the Cinematic mode keeps native 4K). Fixed: that height in the " +
                "Performance and the Cinematic mode. The output stays 4K. "
              : bounds
              ? "The game's resolution is dynamic (900p to 1296p on a PS5): Scale and Fixed set the upper limit" +
                (floorRow ? ", Lowest the lower one" : ", Scale moves both limits") +
                ". Above 1296p the game allocates larger render buffers once. "
              : tier
              ? "Game: dynamic resolution as on a PS5 (up to 1368p in a level). Fixed: one render size in every " +
                "scene (the game's Fixed Resolution setting). 2160, 1872 and 1368p are sizes the game offers; the sizes " +
                "between them resize one of them when the game starts (in the Home menu: from the next start). "
              : step
              ? "The game's resolution is dynamic within its graphics mode's range: Scale and Fixed hold one step of it, " +
                "the mode's nearest height not above the one chosen (one of its modes reaches 1440p at most). "
              : table
                ? "The game's resolution is dynamic: the value is an upper limit, and its graphics mode can allow less; " +
                  "Scale follows the mode. Applies at the 4K output. "
                : "Up to 2560x1440, what the game's render memory plan takes at 4K; with the game's own TAA only. ") +
            (mode ? "" : "In the game's Home menu it also changes during play" + (table ? " with the game's own upscaler" : "")) +
            (mode ? "Takes effect" : ". Takes effect") + " when the game is started again" +
            envNote("KYTY_RENDER_RESOLUTION")
          }
          rgOptions={[
            { data: "game", label: kind === "default" && !defHeight ? "Game (default)" : "Game" },
            ...(game.rr_scales.length ? [{ data: "scale", label: "Scale" }] : []),
            { data: "fixed", label: "Fixed" },
          ]}
          selectedOption={shown}
          onChange={(option) => {
            if (option.data === shown) return;
            write(option.data === "game" ? "game" : option.data === "scale" ? "scale:100" : `fixed:${firstHeight(defHeight || game.rr_ps5 || 1440)}`);
          }}
        />
        {shown !== "game" && (
          <DropdownItem
            label={shown === "scale" ? "Scale" : "Height"}
            description={
              shown === "scale"
                ? "Of the game's render size" + (mode ? " in the Performance mode" : table || step ? " in its current graphics mode" : "")
                : "The render height" + (table || step ? ", at most: the game's mode can render less" : "")
            }
            rgOptions={values}
            selectedOption={kind === "default" ? "default" : game.rr}
            onChange={(option) => option.data !== game.rr && write(option.data)}
          />
        )}
        {floorRow && (
          <DropdownItem
            label="Lowest"
            description={
              "The smallest size the game's dynamic resolution may drop to in a heavy scene (900p on a PS5). Lower keeps " +
              "the frame rate up with a softer picture; higher keeps the picture sharper and lets the frame rate drop. " +
              "Never above the upper limit. In the game's Home menu it also changes during play" +
              envNote("KYTY_RENDER_RESOLUTION")
            }
            rgOptions={floorValues}
            selectedOption={floor}
            onChange={(option) => option.data !== floor && writeFloor(option.data)}
          />
        )}
      </>
    );
  };
  // PPSA38500 (a profile with render presets): the size the game renders at. The game default (2560x1440, as on a base
  // PS5) is the default and writes nothing; a lower one is the player's choice, never a default.
  const renderRow = () => {
    if (rrShown) return rrRows();
    if (game.preset_supported) {
      const up = game.upscaler === "default" ? game.upscaler_default : game.upscaler;
      const hlx = up.startsWith("hlx_") || up === "fsr3"; // an upscaler of Kyty's: HLX's or FSR 3.1
      const p38500 = game.title_key === "PPSA38500";
      const yotei = game.title_id === "PPSA26344";
      const name = (p: string) => (p38500 && PPSA38500_PRESETS[p]) || PRESET_NAMES[p] || p;
      // Without HLX a profile's quality is the game's own size, the default row itself: listed only when the menu
      // file holds it. Ghost of Yotei's default is its title default (its table takes a preset with either upscaler).
      const presets = game.presets.filter((p) => p !== "quality" || hlx || yotei || game.preset === "quality");
      const fixedDefault = game.preset_default === "dynamic" || game.presets.includes(game.preset_default) ? game.preset_default : "quality";
      const options = [
        {
          data: "default",
          label:
            yotei || hlx
              ? `Default (${name(yotei ? game.preset_default : fixedDefault)})`
              : p38500
                ? `${PPSA38500_PRESETS.quality} (game default)`
                : "Game default (as on PS5)",
        },
        ...presets.map((p) => ({ data: p, label: name(p) })),
      ];
      if (game.preset !== "default" && !options.some((o) => o.data === game.preset))
        options.push({ data: game.preset, label: `${name(game.preset)} (not offered for this game)` });
      return (
        <DropdownItem
          label="Render resolution"
          description={
            (p38500
              ? "The size the game renders at before it is shown. The game default is 2560x1440, the same as on a base PS5. " +
                (presets.includes("dlaa") ? "3840x2160 and 2944x1656 render above it: a sharper picture at a lower frame rate. " : "")
              : "The size the game renders at before it is upscaled. Presets above the game's default give a sharper " +
                "picture at a lower frame rate. ") +
            "Sizes below the PS5's give a softer picture for a higher frame rate, if you want that. " +
            (hlx ? "With an HLX upscaler or FSR 3.1.4 (Kyty) this is the size it upscales from. " : "") +
            "Takes effect when the game is started again" +
            envNote("KYTY_UPSCALE_PRESET")
          }
          rgOptions={options}
          selectedOption={game.preset}
          onChange={(option) => apply({ preset: option.data }, () => setUpscalePreset(game.title_id, option.data))}
        />
      );
    }
    if (!game.preset_versions.length) return null;
    return (
      <Field
        label="Render resolution"
        description={
          game.preset_versions.includes(game.version)
            ? "Needs a newer KytyPS5-Native: the launch script in use does not read it yet"
            : `Tested for version ${game.preset_versions.join(", ")}; this copy is ${game.version || "of another version"}`
        }
        focusable
      />
    );
  };
  const changeAudio = async (mode: string) => {
    setGame((g) => g && { ...g, audio: mode });
    const r = await setAudio(game.title_id, mode);
    if (!r.ok) {
      toast(r.log || "failed", game.name);
      setGame(await getGame(game.title_id));
    }
  };
  // The Graphics tab: the image pipeline's rows (imagepipeline.tsx; the Home menu's Graphics tab), with the Render
  // resolution rows first.
  if (props.part === "graphics")
    return <ImagePipelineSection titleId={game.title_id} name={game.name} renderRows={renderRow()} toast={toast} />;
  return (
    <DialogControlsSection>
      <DropdownItem
        label="Refresh rate"
        description={
          "The rate Kyty gives this game and paces its frames on. The global setting follows the screen unless it " +
          "is set to a rate. 120 Hz reaches the game only if the game supports the PS5's 120 Hz mode; otherwise " +
          "it runs at 60. Applies from the game's next start"
        }
        rgOptions={VBLANK_RATES.map(([data, label]) => ({ data, label }))}
        selectedOption={game.vblank}
        onChange={(option) => changeVblank(option.data)}
      />
      <DropdownItem
        label="Audio output channels"
        description={
          "How many speakers this game is told the output has. Stereo can lighten a game that mixes more " +
          "channels than it needs; 7.1 on a 5.1 output is mixed down by the system. " +
          "Applies from the game's next start"
        }
        rgOptions={AUDIO_MODES.map(([data, label]) => ({ data, label }))}
        selectedOption={game.audio}
        onChange={(option) => changeAudio(option.data)}
      />
      <DropdownItem
        label="Present mode"
        description={
          "How finished frames reach the display. Mailbox shows the newest one and never holds the game back. " +
          "FIFO waits for the display on every frame: steadier for a game that runs faster than the display, " +
          "slower for one that only just keeps up. Applies from the game's next start"
        }
        rgOptions={modes.map(([data, label]) => ({ data, label }))}
        selectedOption={game.present_mode}
        onChange={(option) => change(option.data)}
      />
      <DropdownItem
        label="HDR"
        description={
          game.hdr_per_game
            ? "HDR10 when Steam's display outputs HDR. Like all games follows the HDR switch on the plugin page's Settings tab. " +
              "Applies from the game's next start"
            : "This Kyty's launch script only knows the HDR switch for all games (Settings tab); a newer one " +
              "reads this setting"
        }
        disabled={!game.hdr_per_game}
        rgOptions={[
          { data: "global", label: `Like all games (${game.hdr_all ? "on" : "off"})` },
          { data: "on", label: "On" },
          { data: "off", label: "Off" },
        ]}
        selectedOption={game.hdr}
        onChange={(option) => apply({ hdr: option.data }, () => setGameHdr(game.title_id, option.data))}
      />
      {game.rt_available && (
        <ToggleField
          label="Ray tracing"
          description={
            "The game's ray-traced effects, which its defaults turn on. Off saves GPU time and memory; " +
            "written as KYTY_NATIVE_RT=0 in the game's env file. Applies from the game's next start"
          }
          checked={game.rt}
          onChange={(on) => apply({ rt: on }, () => setNativeRt(game.title_id, on))}
        />
      )}
      <Action
        label="Flags"
        description="Kyty's switches for this game, over the ones for every game and the game's defaults"
        button="Open"
        onClick={() => openFlags(game.title_id)}
      />
    </DialogControlsSection>
  );
}

function AboutTab({ game, app }: { game: GameInfo; app: any }) {
  return (
    <DialogControlsSection>
      <Field label="Title ID" focusable>
        {game.title_id}
      </Field>
      {game.version && (
        <Field label="Version" focusable>
          {game.version}
        </Field>
      )}
      <Field label="Size" description={game.path} focusable>
        {gigabytes(game.size)}
      </Field>
      <Field label="Format" focusable>
        {formatName(game.format)}
      </Field>
      <Field label="Steam shortcut" focusable>
        {app ? app.display_name : "Not made yet"}
      </Field>
      <Field label="Log of the last start" description={`~/.local/share/KytyPS5-Native/logs/${game.title_id}.log`} focusable />
    </DialogControlsSection>
  );
}
