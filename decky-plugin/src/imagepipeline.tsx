import { DialogButton, DialogControlsSection, DialogControlsSectionHeader, DropdownItem, Field, Navigation } from "@decky/ui";
import { ReactNode, useEffect, useState } from "react";
import catalog from "./imageOptions.json"; // (beta/image-options.json, copied by tools/image-options/gen_image_options.py)
import { getImagePlan, ImagePlanInfo, MAKO_LICENSE_URL, PlanOption, PlanRow, Result, setImageOption } from "./api";
import { askMakoDownload, MakoWhat, makoStatus } from "./setup";

// The game page's image pipeline rows (image-pipeline-design.md section 7): the same rows, groups, labels and
// descriptions as Kyty's Home menu (Graphics tab), from the one catalog (beta/image-options.json; its copy here is
// bundled). Which rows
// show and which options are greyed, with the reason naming the row that blocks them, come from the plan file Kyty
// writes for the game (~/.local/state/KytyPS5-Native/plan/<title id>.json); without it every row shows and the page
// asks to start the game once. Changes go to the game's menu file for its next start (the Home menu changes the same
// lines; the last change wins); a value the game's env file pins (KYTYPS5_PIN) wins over both.

type CatRow = (typeof catalog.rows)[number];
const reasonText = (code: string): string => {
  const text = (c: string) => catalog.reasons.find((r) => r.code === c)?.text || c;
  const colon = code.indexOf(":");
  const kind = colon < 0 ? code : code.slice(0, colon);
  if (kind === "memory") return text("memory").replace("{mib}", code.slice(colon + 1).replace("+", ""));
  if (kind === "needs" || kind === "not_with") {
    const [row, value] = code.slice(colon + 1).split("=");
    const r = catalog.rows.find((x) => x.key === row);
    const o = r?.options.find((x) => x.key === value || x.value === value);
    return text(kind).replace("{row}", r?.label || row).replace("{value}", o?.label || value);
  }
  return text(code);
};
// An option greyed only because its MAKO FG files are not on this PC: choosing it offers the download (setup.tsx).
const missingOf = (reason: string): MakoWhat | null =>
  reason === "missing:mako_package" ? "model" : reason === "missing:mako_program" ? "program" : null;
const whenText = (key: string) => catalog.when.find((w) => w.key === key)?.text || "";

export function ImagePipelineSection(props: {
  titleId: string;
  name: string;
  renderRows: ReactNode; // the Render resolution rows (the game page's own, as before)
  toast: (text: string, title: string) => void;
}) {
  const { titleId, name } = props;
  const [info, setInfo] = useState<ImagePlanInfo | null>(null);
  useEffect(() => {
    let live = true;
    getImagePlan(titleId).then((i) => live && setInfo(i));
    return () => {
      live = false;
    };
  }, [titleId]);
  // (the plan file is from the game's last start: files downloaded since then are asked for here)
  const [have, setHave] = useState<{ model?: boolean; program?: boolean }>({});
  useEffect(() => {
    let live = true;
    (["model", "program"] as MakoWhat[]).forEach((what) =>
      makoStatus(what).then((m) => live && setHave((h) => ({ ...h, [what]: m.installed && m.ok })), () => undefined),
    );
    return () => {
      live = false;
    };
  }, [titleId]);
  if (!info) return null;
  const greyed = (po: PlanOption | undefined) => {
    if (!po || po.ok) return false;
    const what = missingOf(po.reason);
    return !(what && have[what]);
  };
  const plan = info.plan;
  const planRow = (key: string): PlanRow | undefined => plan?.rows.find((r) => r.key === key);
  const shown = (key: string) => !plan || !!planRow(key)?.visible;
  const change = async (row: CatRow, value: string) => {
    const opt: PlanOption | undefined = planRow(row.key)?.options.find((o) => o.value === value);
    const what = opt && !opt.ok ? missingOf(opt.reason) : null;
    if (opt && what && !have[what]) {
      const m = await makoStatus(what).catch(() => null);
      if (!m) {
        props.toast(`${row.label}: ${opt.hint || reasonText(opt.reason)}`, name);
        return;
      }
      const got = () => {
        setHave((h) => ({ ...h, [what]: true }));
        write(row, value);
      };
      if (m.installed && m.ok) got();
      else askMakoDownload(what, m, (_label, job) => job(), got);
      return;
    }
    if (greyed(opt)) {
      props.toast(`${row.label}: ${opt!.hint || reasonText(opt!.reason)}`, name);
      return;
    }
    await write(row, value);
  };
  const write = async (row: CatRow, value: string) => {
    const before = info;
    setInfo({ ...info, values: { ...info.values, [row.menu_key]: value } });
    const r: Result = await setImageOption(titleId, row.menu_key, value);
    if (!r.ok) {
      props.toast(r.log || "failed", name);
      setInfo(before);
    }
  };
  const item = (row: CatRow) => {
    const pr = planRow(row.key);
    // Output's 4K is a 2160 line (the option value ""): over a title default's output it must be written (G41)
    const isOut = row.menu_key === "KYTY_UPSCALE_OUTPUT";
    const raw = info.values[row.menu_key];
    // Image source without a line: the plan's (PSSR where a Kyty upscaler implies it, a title with a route and no profile)
    const implied = raw === undefined && row.menu_key === "KYTY_IMAGE_SOURCE" && pr?.selected === "pssr" ? "pssr" : undefined;
    const value = implied ?? (raw === undefined ? "default" : isOut && raw === "2160" ? "" : raw);
    const selected = row.options.find((o) => o.value === value);
    // An option whose value is "" is the default (no line), except Output's 4K; else "Default" leaves the line out.
    const mapped = row.options.map((o) => {
      const po = pr?.options.find((x) => x.value === o.value);
      // A usable option with a note (a profile not checked on this copy) keeps it in its label.
      const label = po && greyed(po) ? `${o.label} (${po.hint || reasonText(po.reason)})`
        : po && po.note ? `${o.label} (${po.note_text || reasonText(po.note)})` : o.label;
      return { data: o.value === "" && !isOut ? "default" : o.value, label };
    });
    const opts = mapped.some((o) => o.data === "default") ? mapped : [{ data: "default", label: "Default" }, ...mapped];
    const env = info.env_sets[row.menu_key];
    const start = info.env_starts?.[row.menu_key];
    const po = pr?.options.find((x) => x.value === (selected?.value ?? ""));
    const description =
      (pr?.reason ? reasonText(pr.reason) + ". " : "") +
      (po?.note ? (po.note_text || reasonText(po.note)) + ". " : "") +
      row.description +
      (selected ? " " + selected.description : "") +
      (po ? " " + whenText(po.when) + "." : pr ? " " + whenText(pr.when) + "." : " " + whenText("next_start") + ".") +
      (env !== undefined ? ` The game's env file pins ${row.menu_key}=${env} (KYTYPS5_PIN), which wins over this.`
        : start !== undefined ? ` The game's env file starts with ${row.menu_key}=${start} until a choice is made here.` : "");
    return (
      <DropdownItem
        key={row.key}
        label={row.label}
        description={description}
        rgOptions={opts}
        selectedOption={value === "" && !isOut ? "default" : value}
        disabled={!!pr?.reason}
        onChange={(o) => change(row, o.data === "default" ? "default" : o.data)}
      />
    );
  };
  const rows = (group: string) =>
    catalog.rows
      // (Pro console mode: the game page's PS5 Pro mode row, which writes the env file)
      .filter((r) => r.group === group && r.options.length > 0 && r.menu_key !== "KYTY_RENDER_RESOLUTION" && r.menu_key !== "KYTYPS5_TRINITY" && shown(r.key))
      .map(item);
  const advanced = rows("advanced");
  return (
    <>
      <DialogControlsSection>
        <DialogControlsSectionHeader>{catalog.groups.find((g) => g.key === "graphics")?.label}</DialogControlsSectionHeader>
        {plan ? (
          <Field label={plan.status} description={plan.memory.line} focusable />
        ) : (
          <Field label={reasonText("start_once")} description="Every row is shown until then." focusable />
        )}
        {/* What ran in place of what was asked at the game's last start (G47: never a silent fallback) */}
        {(plan?.fallbacks || []).map((f, i) => (
          <Field key={`fb${i}`} label="Not running as chosen" description={f.text} focusable />
        ))}
        {plan && info.stale ? (
          <Field label="Changed since the game last ran" description="The status and greyed options above are from that start; the next start checks the new choices." focusable />
        ) : null}
        {shown("render") ? props.renderRows : null}
        {rows("graphics")}
        {shown("framegen") ? (
          <Field label="MAKO FG licence" description="MAKO FG by Eugenio Segala, CC BY-NC 4.0: non-commercial use, with credit to the author" childrenContainerWidth="fixed">
            <DialogButton onClick={() => Navigation.NavigateToExternalWeb(MAKO_LICENSE_URL)} style={{ minWidth: "11em" }}>
              Open licence
            </DialogButton>
          </Field>
        ) : null}
      </DialogControlsSection>
      <DialogControlsSection>
        <DialogControlsSectionHeader>{catalog.groups.find((g) => g.key === "display")?.label}</DialogControlsSectionHeader>
        {rows("display")}
      </DialogControlsSection>
      {advanced.length ? (
        <DialogControlsSection>
          <DialogControlsSectionHeader>{catalog.groups.find((g) => g.key === "advanced")?.label}</DialogControlsSectionHeader>
          {advanced}
        </DialogControlsSection>
      ) : null}
    </>
  );
}
