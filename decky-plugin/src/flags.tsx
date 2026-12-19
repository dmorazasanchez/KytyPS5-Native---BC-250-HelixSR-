// The flag manager: Kyty's switches (flagcatalog.ts) in tabs and sections, for every game or for one
// game, as PCSX2 and Dolphin do their per-game settings. A game's value goes to its env file
// (env/<title id>); a value for every game to env-default. When a game has none, what it starts with
// is its title defaults' value, else the one for every game, else Kyty's own: the first entry of each
// list says which.
//
// A game's page names no other game (gaps.md G43): rows and values that act only on some titles carry a title gate
// (main.py FLAG_TITLES, in "supports") and show only on those titles' pages; the page for every game shows them with
// "Applies to: <titles>" in the description. The value that is the game's title default says so.
import { ButtonItem, DialogControlsSection, DialogControlsSectionHeader, DropdownItem, Field, Tabs, useParams } from "@decky/ui";
import { useEffect, useState } from "react";
import { Flags, getFlags, getGame, hlxSkipClear, setFlag, toast } from "./api";
import { FLAG_TABS, Flag, Opt } from "./flagcatalog";
import catalog from "./imageOptions.json"; // (its "titles": the names of the titles a gate lists)
import { Screen, Scroll } from "./page";

const labelOf = (flag: Flag, value: string) => flag.opts.find(([v]) => v === value)?.[1] ?? value;
const supported = (flags: Flags, needs?: string) => !needs || flags.supports?.[needs] === true;
// The page for every game: the titles a gate acts on, by name ("" for no gate).
const titlesOf = (flags: Flags, needs?: string): string => {
  const ids = (needs && flags.flag_titles?.[needs]) || [];
  const names = ids.map((id) => catalog.titles.find((t) => t.title === id)?.name || id);
  return names.filter((n, i) => names.indexOf(n) === i).join(", ");
};
function appliesTo(flag: Flag, flags: Flags): string {
  const row = titlesOf(flags, flag.needs);
  if (row) return ` Applies to: ${row}.`;
  const values = flag.opts.filter(([, , needs]) => titlesOf(flags, needs)).map(([, label, needs]) => `${label}: ${titlesOf(flags, needs)}`);
  return values.length ? ` Applies to: ${values.join("; ")}.` : "";
}

function inherited(flag: Flag, flags: Flags, game: boolean): string {
  const td = flags.title_defaults?.[flag.name];
  if (game && td !== undefined) return `Title default: ${labelOf(flag, td)}`;
  const all = flags.global[flag.name];
  if (game && all !== undefined) return `Every game: ${labelOf(flag, all)}`;
  return `Default: ${flag.def}`;
}

// HLX FSR 4's skip list (HelixSR's HLX_FSR_skip.txt, one for every game): shown in the Upscaler tab while there is one,
// with a wrapper that knows it. Clearing moves the file aside; the plugin refuses it while a game runs.
function HlxSkipRows(props: { skip: NonNullable<Flags["hlx_skip"]>; reload: () => void }) {
  const { skip } = props;
  const list = (t: number[]) => t.join(", ");
  const clear = async () => {
    const r = await hlxSkipClear();
    toast(r.log || (r.ok ? "Skip list cleared" : "failed"));
    props.reload();
  };
  return (
    <DialogControlsSection>
      <DialogControlsSectionHeader>HLX FSR 4 skip list</DialogControlsSectionHeader>
      <Field
        label={skip.tiers.length ? `Shader sets left out: tier ${list(skip.tiers)}` : "Skip list without tier lines"}
        description={
          "HLX FSR 4 leaves a shader set out once a game ended while it was being built, and runs a slower one (measured: tier 1 " +
          "takes 10.4 ms a frame, tier 0 5.0). For every game" +
          (skip.stale.length ? `. Tier ${list(skip.stale)} written under another vkd3d-proton than the one in use` : "")
        }
      />
      <ButtonItem layout="below" description="HelixSR tries every shader set again at the next start (the file is kept as a backup). Not while a game runs" onClick={clear}>
        Clear skip list
      </ButtonItem>
    </DialogControlsSection>
  );
}

function Row(props: { flag: Flag; flags: Flags; titleId: string; disabled: boolean; change: (name: string, value: string | null) => void }) {
  const { flag, flags, titleId } = props;
  const game = !!titleId;
  const value = (game ? flags.game?.[flag.name] : flags.global[flag.name]) ?? "";
  // The values offered here (a title gate's only on its titles); one set by hand in the file that is not offered here
  // still shows.
  const offered = flag.opts.filter(([, , needs]) => supported(flags, needs));
  const opts: Opt[] = value && !offered.some(([v]) => v === value) ? [...offered, [value, labelOf(flag, value) === value ? `${value} (set by hand)` : labelOf(flag, value)]] : offered;
  const td = game ? flags.title_defaults?.[flag.name] : undefined;
  return (
    <DropdownItem
      label={flag.label}
      description={`${flag.desc}.${game ? "" : appliesTo(flag, flags)} ${flag.name}`}
      rgOptions={[
        { data: "", label: inherited(flag, flags, game) },
        ...opts.map(([data, label]) => ({ data, label: data === td ? `${label} (this game's default)` : label })),
      ]}
      selectedOption={value}
      disabled={props.disabled}
      onChange={(o) => props.change(flag.name, o.data || null)}
    />
  );
}

export function FlagsPage() {
  const titleId = useParams<{ titleId?: string }>().titleId ?? "";
  const [flags, setFlags] = useState<Flags | null | undefined>(undefined);
  const [name, setName] = useState("");
  const [tab, setTab] = useState(FLAG_TABS[0].id);

  const load = () => getFlags(titleId).then(setFlags);
  useEffect(() => {
    load();
    if (titleId) getGame(titleId).then((g) => g && setName(g.name));
  }, [titleId]);

  if (!flags)
    return (
      <Screen>
        <Scroll>
          <Field label={flags === null ? "Not a game" : "Loading..."} />
        </Scroll>
      </Screen>
    );

  const game = !!titleId;
  const mine = game ? flags.game ?? {} : flags.global;
  const disabled = !game && !flags.global_supported;
  // A row whose values are all title-gated shows only where one of them is offered (or the file sets one).
  const shown = (x: Flag) =>
    supported(flags, x.needs) && (!x.opts.length || x.opts.some(([, , needs]) => supported(flags, needs)) || mine[x.name] !== undefined);
  const change = async (key: string, value: string | null) => {
    setFlags((f) => {
      if (!f) return f;
      const next = { ...(game ? f.game : f.global) };
      if (value === null) delete next[key];
      else next[key] = value;
      return game ? { ...f, game: next } : { ...f, global: next };
    });
    const r = await setFlag(titleId, key, value);
    if (!r.ok) {
      toast(r.log || "failed");
      load();
    }
  };

  return (
    <Screen tabs>
      <Tabs
        activeTab={tab}
        onShowTab={setTab}
        tabs={FLAG_TABS.map((t) => {
          const set = t.sections.reduce((n, s) => n + s.flags.filter((x) => mine[x.name] !== undefined).length, 0);
          return {
            id: t.id,
            title: set ? `${t.title} (${set})` : t.title,
            content: (
              <Scroll>
                <DialogControlsSection>
                  <Field
                    label={game ? `Flags of ${name || titleId}` : "Flags for every game"}
                    description={
                      (game
                        ? "Set here, a flag wins over everything else for this game; the first entry is what it gets otherwise. "
                        : "A game's own flags and its title defaults win over these. ") +
                      (t.note ? `${t.note} ` : "") +
                      "Applies from the next game start"
                    }
                  />
                  {disabled && (
                    <Field
                      label="The Kyty in use does not read flags for every game"
                      description="Its launch script is older than this page; set flags on a game's page until Kyty is updated"
                    />
                  )}
                </DialogControlsSection>
                {t.id === "upscaler" && flags.hlx_skip?.supported && flags.hlx_skip.exists && <HlxSkipRows skip={flags.hlx_skip} reload={load} />}
                {t.sections.filter((s) => s.flags.some(shown)).map((s) => (
                  <DialogControlsSection key={s.title}>
                    <DialogControlsSectionHeader>{s.title}</DialogControlsSectionHeader>
                    {s.flags.filter(shown).map((x) => (
                      <Row key={x.name} flag={x} flags={flags} titleId={titleId} disabled={disabled} change={change} />
                    ))}
                  </DialogControlsSection>
                ))}
              </Scroll>
            ),
          };
        })}
      />
    </Screen>
  );
}
