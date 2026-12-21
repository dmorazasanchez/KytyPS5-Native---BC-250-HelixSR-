// KytyPS5-Native itself: where it comes from, its version, the release channel, install, updates,
// the previous version and the kernel config. Shown on the plugin page's Setup tab; the side panel
// only shows what needs doing (setupNeeds) and links here. Releases are looked for only when asked.
import { ConfirmModal, DialogButton, DropdownItem, Field, Focusable, Navigation, ProgressBarWithInfo, showModal } from "@decky/ui";
import { useEffect, useState } from "react";
import {
  Channel,
  HlxDlss,
  cancelHlxDlssSetup,
  hlxDlssStatus,
  startHlxDlssSetup,
  MAKO_LICENSE_URL,
  MakoModel,
  PluginView,
  Release,
  State,
  installKyty,
  installMakoModel,
  installMakoProgram,
  makoProgramStatus,
  removeMakoProgram,
  latestRelease,
  makoModelStatus,
  pretty,
  removeMakoModel,
  rollbackKyty,
  setChannel,
  short,
  tagChannel,
  toast,
  updatePlugin,
} from "./api";

export const confirm = (title: string, text: string, ok: string, action: () => void) =>
  showModal(<ConfirmModal strTitle={title} strDescription={text} strOKButtonText={ok} onOK={action} />);

// A row with its action on a button at the right.
export function Action(props: { label: string; description?: string; button: string; disabled?: boolean; onClick: () => void }) {
  return (
    <Field label={props.label} description={props.description} childrenContainerWidth="fixed">
      <DialogButton disabled={props.disabled} onClick={props.onClick} style={{ minWidth: "11em" }}>
        {props.button}
      </DialogButton>
    </Field>
  );
}

// The AppImage's and the package's Kyty update on their own: only the plugin's own install is
// updated or rolled back here.
const kytyUpdate = (state: State, release: Release | null) =>
  state.kyty_source === "plugin" && !!release?.kyty_url && release.tag !== state.kyty_version;
const pluginUpdate = (state: State, release: Release | null) =>
  !!release?.plugin_url && !!state.plugin_release && !state.plugin_local && release.tag !== state.plugin_release;

// The version shown: the folder's VERSION while the program is that version's, else the program's own build.
export function kytyVersion(state: State): string {
  if (!state.kyty_installed) return "Not installed";
  const b = state.kyty_build;
  const hash = /([0-9a-f]{7,})$/.exec(state.kyty_version)?.[1] ?? "";
  if (!b || (b.tag && b.tag === state.kyty_version) || (b.hash && hash && (hash.startsWith(b.hash) || b.hash.startsWith(hash))))
    return pretty(state.kyty_version) || "Installed";
  const [y, m, d] = b.date.split("-");
  return b.tag ? pretty(b.tag) : `Build ${b.hash.slice(0, 9)}${b.dirty ? ", modified" : ""} · ${d}.${m}.${y.slice(2)}`;
}

// Said when the program is not the one its folder's VERSION names.
export function kytyReplaced(state: State): string {
  const b = state.kyty_build;
  if (!b || kytyVersion(state) === (pretty(state.kyty_version) || "Installed")) return "";
  return `Put in by hand over ${pretty(state.kyty_version) || state.kyty_version || "the copied version"}`;
}

export function kytyFrom(state: State): string {
  return state.kyty_source === "appimage"
    ? "From the AppImage, which updates it"
    : state.kyty_source === "package"
      ? "From the kytyps5-native-git package (pacman updates it)"
      : state.kyty_installed
        ? `Installed by this plugin${tagChannel(state.kyty_version) ? `, ${tagChannel(state.kyty_version)} channel` : ""}`
        : "Not installed";
}

export function modeText(state: State): string {
  return !state.ps5_apu ? "Vulkan path (native mode needs the PS5's APU)" : state.helper ? "Native mode, root helper running" : "Root helper not running";
}

// What the side panel points out: [what, why], in the order to do them.
export function setupNeeds(state: State): [string, string][] {
  const needs: [string, string][] = [];
  if (!state.kyty_installed) needs.push(["Install KytyPS5-Native", "Nothing to start the games with yet"]);
  if (state.ps5_apu && state.kernel.reboot) needs.push(["Reboot", "For the new kernel config"]);
  else if (state.ps5_apu && state.kernel.method !== "unsupported" && !state.kernel.all_ok)
    needs.push(["Set up this PC", "The recommended kernel config is off"]);
  return needs;
}

export function SetupRows({ view, state }: { view: PluginView; state: State }) {
  const { release, setRelease, busy, run } = view;
  const own = state.kyty_source === "plugin" || !state.kyty_installed;
  const kyty = kytyUpdate(state, release);
  const plugin = pluginUpdate(state, release);

  const install = () =>
    run("Installing KytyPS5-Native", async () => {
      const rel = release?.kyty_url ? release : await latestRelease();
      setRelease(rel);
      if (!rel.kyty_url) {
        toast(rel.error ? `No connection to GitHub: ${rel.error}` : "No release to install");
        return;
      }
      const r = await installKyty(rel.kyty_url, rel.tag);
      toast(r.ok ? `Installed ${short(rel.tag)}` : r.log || "failed");
    });

  const update = () =>
    run("Update", async () => {
      if (kyty) {
        const r = await installKyty(release!.kyty_url!, release!.tag);
        if (!r.ok) {
          toast(r.log || "failed");
          return;
        }
        toast(`${pretty(release!.tag, true)} installed`);
      }
      if (plugin) await updatePlugin(release!);
    });

  const check = () =>
    run("Check", async () => {
      const r = await latestRelease();
      setRelease(r);
      const k = kytyUpdate(state, r);
      const p = pluginUpdate(state, r);
      toast(r.error ? `No connection to GitHub: ${r.error}` : k || p ? `${pretty(r.tag, true)} is out` : "Up to date");
    });

  return (
    <>
      <Field
        label="KytyPS5-Native"
        description={
          <>
            <div>{kytyVersion(state)}</div>
            <div>{[kytyFrom(state), kytyReplaced(state), modeText(state)].filter(Boolean).join(". ")}</div>
          </>
        }
        focusable
      />
      {own && (
        <DropdownItem
          label="Release channel"
          description="Stable: the latest release. Nightly: builds of the development branch"
          disabled={!!busy}
          rgOptions={(["stable", "nightly"] as Channel[]).map((c) => ({ data: c, label: c }))}
          selectedOption={release?.channel ?? state.channel}
          onChange={(option) =>
            run("Channel", async () => {
              const r = await setChannel(option.data);
              setRelease(r);
              if (r.error) toast(`No ${option.data} release: ${r.error}`);
            })
          }
        />
      )}
      {!state.kyty_installed ? (
        <Action
          label="Install"
          description="The latest release of the channel, from GitHub"
          button={busy === "Installing KytyPS5-Native" ? "Installing..." : "Install"}
          disabled={!!busy || state.game_running}
          onClick={install}
        />
      ) : state.plugin_local && state.kyty_source !== "plugin" ? (
        <Field
          label="Updates"
          description={`Nothing to update here: Kyty comes from ${state.kyty_source === "package" ? "the package (pacman updates it)" : "the AppImage"}, and this plugin is a local build (${state.plugin_release}), which GitHub's releases would replace`}
          focusable
        />
      ) : (
        <Action
          label="Updates"
          description={
            kyty || plugin
              ? `${pretty(release!.tag, true)} is out`
              : release && !release.error
                ? "Up to date"
                : state.kyty_source === "plugin"
                  ? state.plugin_local
                    ? `Kyty only, looked for when asked; this plugin is a local build (${state.plugin_release})`
                    : "Looked for only when asked"
                  : "This plugin's own: Kyty itself updates with its source"
          }
          button={busy === "Update" ? "Updating..." : busy === "Check" ? "Checking..." : kyty || plugin ? "Update" : "Check"}
          disabled={!!busy || ((kyty || plugin) && state.game_running)}
          onClick={kyty || plugin ? update : check}
        />
      )}
      {state.kyty_source === "plugin" && (
        <Action
          label="Previous version"
          description={state.kyty_previous ? `Back to ${pretty(state.kyty_previous, true)}` : "No previous version kept yet"}
          button={busy === "Rollback" ? "Restoring..." : "Go back"}
          disabled={!!busy || !state.kyty_previous || state.game_running}
          onClick={() =>
            confirm(
              "Previous version",
              `Go back to ${pretty(state.kyty_previous, true)}? The one installed now (${pretty(state.kyty_version, true)}) is kept as the previous.`,
              "Go back",
              () =>
                run("Rollback", async () => {
                  const r = await rollbackKyty();
                  toast(r.ok ? `${pretty(r.tag || state.kyty_previous, true)} restored` : r.log || "failed");
                  setRelease(await latestRelease());
                }),
            )
          }
        />
      )}
      {release?.error && <Field label="No connection to GitHub" description={release.error} focusable />}
      <HlxDlssRow />
      <MakoFilesRow view={view} />
    </>
  );
}

// HLX DLSS's set-up (gaps.md G65): built on this PC by HelixSR's setup from NVIDIA's DLSS DLL, which it downloads under
// NVIDIA's licence; started only after that is shown and accepted, with no game running (Kyty's menu greys HLX DLSS
// until then and names this tab). It runs in the background at nice 19, its progress read every second; Cancel stops it.
function HlxDlssRow() {
  const [d, setD] = useState<HlxDlss | null>(null);
  const [tick, setTick] = useState(0);
  useEffect(() => {
    hlxDlssStatus().then(setD, () => setD(null));
  }, [tick]);
  useEffect(() => {
    if (!d?.running) return;
    const t = setTimeout(() => setTick((n) => n + 1), 1000);
    return () => clearTimeout(t);
  }, [d, tick]);
  if (!d || (d.installed && !d.running && d.job !== "done")) return null;
  const start = () =>
    confirm(
      "Set up HLX DLSS",
      "HLX DLSS runs DLSS's Model E network through HelixSR, by Lonewolf (github.com/lonewolf0622/HelixSR). Its files are built " +
        "on each PC and are not part of KytyPS5-Native. HelixSR's setup downloads NVIDIA's DLSS DLL (nvngx_dlss.dll) from " +
        "NVIDIA's DLSS repository on GitHub, under NVIDIA's licence, and builds the network from it: setting up means you " +
        "accept that licence. About 5 minutes on a BC-250; start no game meanwhile. " +
        "Saved in ~/.local/share/KytyPS5-Native/hlx/dlls/hlx-dlss. Without this, the next game start with HLX sets it up.",
      "Accept and set up",
      async () => {
        const r = await startHlxDlssSetup();
        if (!r.ok) toast(r.log || "failed");
        setTick((n) => n + 1);
      },
    );
  const cancel = async () => {
    const r = await cancelHlxDlssSetup();
    if (!r.ok) toast(r.log || "failed");
    setTimeout(() => setTick((n) => n + 1), 3500);
  };
  if (d.running) {
    return (
      <>
        <Field label="HLX DLSS" description="Setting up: HelixSR builds it from NVIDIA's DLSS DLL" childrenContainerWidth="fixed">
          <DialogButton onClick={cancel} style={{ minWidth: "11em" }}>
            Cancel
          </DialogButton>
        </Field>
        <ProgressBarWithInfo indeterminate={d.percent < 0} nProgress={Math.max(d.percent, 0)} sOperationText={d.text || "Starting..."} />
      </>
    );
  }
  const last =
    d.job === "done"
      ? `Set up at ${d.time}: it can be selected as the upscaler`
      : d.job === "failed"
        ? `${d.time}: ${d.text}`
        : d.job === "cancelled"
          ? `${d.time}: ${d.text}`
          : d.job === "stopped"
            ? "The last set-up stopped before it finished (hlx/logs/helix-dlss-setup.log)"
            : "";
  if (d.installed) return <Field label="HLX DLSS" description={last} focusable />;
  return (
    <Action
      label="HLX DLSS"
      description={
        !d.available
          ? `Cannot be set up from here: ${d.why}`
          : d.game_running
            ? "Not built on this PC yet: close the game first (building takes the CPU and memory it needs)"
            : `Not built on this PC yet (HelixSR, from NVIDIA's DLSS DLL)${last ? `. ${last}` : ""}`
      }
      button="Set up..."
      disabled={!d.available || d.game_running}
      onClick={start}
    />
  );
}

// MAKO FG's files (MAKO FG by Eugenio Segala; not part of KytyPS5-Native): the model Kyty's own MAKO FG runtime reads
// (CC BY-NC 4.0), and MAKO FG's own program (mako-fg-host: binary only; the release's terms allow using and passing it
// on unmodified, free of charge, for non-commercial purposes, to run MAKO FG models). Each is downloaded only when
// asked, after its terms are shown and accepted: here, or where MAKO FG is chosen for a game (imagepipeline.tsx; Kyty's
// Home menu does the same). Remove deletes it.
export type MakoWhat = "model" | "program";
export const makoStatus = (what: MakoWhat) => (what === "model" ? makoModelStatus() : makoProgramStatus());
const makoName = (what: MakoWhat) => (what === "model" ? "MAKO FG model" : "Original MAKO FG program");
const makoSize = (m: MakoModel) => (m.size >= 1024 * 1024 ? `${Math.round(m.size / (1024 * 1024))} MB` : `${Math.round(m.size / 1024)} KB`);

// The terms dialog of a download. `exec` runs the job (the Setup tab's busy state, or directly); `then` runs after a
// download that ended well.
export const askMakoDownload = (
  what: MakoWhat,
  m: MakoModel,
  exec: (label: string, job: () => Promise<void>) => unknown,
  then?: () => void,
) => {
  const from = `from ${m.source.replace(/^https:\/\//, "")} (commit ${m.commit.slice(0, 9)}), each checked before it is used`;
  const text =
    what === "model"
      ? `MAKO FG ${m.version} by Eugenio Segala: the two model files Kyty's MAKO frame generation reads, and their licence (${makoSize(m)}), ${from}. ` +
        `They are not part of KytyPS5-Native and are licensed under Creative Commons Attribution-NonCommercial 4.0 ` +
        `(${m.license_url}): non-commercial use only, with credit to the author. ` +
        `Saved in ${m.path}; the Setup tab's MAKO FG files can remove them. Accept the licence and download?`
      : `MAKO FG ${m.version} by Eugenio Segala: its own program (mako-fg-host), the model files it reads, its licence and ` +
        `third-party notices (${makoSize(m)}), ${from}. ` +
        `It is not part of KytyPS5-Native. The program is published in binary form only; its terms allow using it ` +
        `unmodified, free of charge and for non-commercial purposes only, to run MAKO FG models. The model is licensed ` +
        `under Creative Commons Attribution-NonCommercial 4.0: non-commercial use only, with credit to the author. ` +
        `Kyty starts it as a separate program when "MAKO FG variant" is Original MAKO FG program. ` +
        `Saved in ${m.path}; the Setup tab's MAKO FG files can remove it. Accept these terms and download?`;
  confirm(makoName(what), text, "Accept and download", () =>
    exec(makoName(what), async () => {
      const r = await (what === "model" ? installMakoModel() : installMakoProgram());
      toast(r.ok ? `${makoName(what)} downloaded (MAKO FG ${m.version})` : r.log || "failed");
      if (r.ok) then?.();
    }),
  );
};

// One entry for both downloads: what is on this PC, a button each, and the release's terms.
function MakoFilesRow({ view }: { view: PluginView }) {
  const { busy, run } = view;
  const [model, setModel] = useState<MakoModel | null>(null);
  const [program, setProgram] = useState<MakoModel | null>(null);
  useEffect(() => {
    makoModelStatus().then(setModel, () => setModel(null));
    makoProgramStatus().then(setProgram, () => setProgram(null));
  }, [busy]);
  if (!model && !program) return null;
  const state = (m: MakoModel) =>
    !m.installed ? "not downloaded" : m.ok ? `downloaded (${m.version})` : "the files differ from the ones downloaded: download again";
  const remove = (what: MakoWhat, m: MakoModel) =>
    confirm(
      makoName(what),
      what === "model"
        ? `Delete MAKO FG's model from ${m.path}? MAKO frame generation with the Kyty variants stops working until it is downloaded again.`
        : `Delete MAKO FG's program from ${m.path}? "MAKO FG variant: Original MAKO FG program" stops working until it is downloaded again.`,
      "Delete",
      () =>
        run(makoName(what), async () => {
          const r = await (what === "model" ? removeMakoModel() : removeMakoProgram());
          toast(r.ok ? `${makoName(what)} removed` : r.log || "failed");
        }),
    );
  const button = (what: MakoWhat, m: MakoModel | null) =>
    m && (
      <DialogButton
        disabled={!!busy}
        style={{ flex: 1, minWidth: 0 }}
        onClick={() => (m.installed && m.ok ? remove(what, m) : askMakoDownload(what, m, run))}
      >
        {busy === makoName(what) ? "Working..." : `${what === "model" ? "Model" : "Program"}: ${m.installed && m.ok ? "remove" : "download..."}`}
      </DialogButton>
    );
  const terms = program?.license_url || model?.license_url || MAKO_LICENSE_URL;
  return (
    <Field
      label="MAKO FG files"
      description={
        (model ? `Model for the Kyty variants (${makoSize(model)}): ${state(model)}. ` : "") +
        (program ? `Original MAKO FG program (${makoSize(program)}): ${state(program)}. ` : "") +
        "MAKO FG by Eugenio Segala, not part of KytyPS5-Native, non-commercial use. Nothing is downloaded before you accept " +
        "the terms; a game's page offers the same download where MAKO FG is chosen."
      }
      childrenLayout="below"
    >
      <Focusable flow-children="horizontal" style={{ display: "flex", gap: "0.6em" }}>
        {button("model", model)}
        {button("program", program)}
        <DialogButton style={{ flex: 1, minWidth: 0 }} onClick={() => Navigation.NavigateToExternalWeb(terms)}>
          Terms
        </DialogButton>
      </Focusable>
    </Field>
  );
}
