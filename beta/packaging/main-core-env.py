#!/usr/bin/env python3
"""The last step before the main core starts: this launcher's settings in the names and files that core reads.

Since the 2026-12-25 merge the main core is MastaG's and Etisare's, with their picture pipeline. selector-relocated.sh keeps
choosing the route, the preset and the tuning as before; this step only translates the result:

  * the PSSR route's switch and values (KYTY_PSSR_BASE; 0.2.0: KYTY_GTA_PSSR_BASE / KYTY_PSSR_UNLOCK), live render size included;
  * native-motion frame generation, a generator of its own there (KYTY_FRAMEGEN=native_motion);
  * GTA VI's profile and render plan for that core (title-profiles, by title, region and version);
  * the menu file: that core keeps NAME=VALUE lines in <config>/menu/<title id> and takes the title from the file's name. The
    launcher's own file (<profile>.menu.json, upscaler and frame generation only) is named in KYTY_LAUNCHER_MENU; the core
    writes the choice there too, so the launcher shows it.

Prints NAME=VALUE for each variable to set and -NAME for each to unset. Notes go to stderr. Reads no game file.
"""
import argparse
import json
import os
import re
import shutil
import sys

# Another region's ID of a title the core's features are keyed by (beta/image-options.json "region_of"; a test compares them).
REGION_OF = {"PPSA01547": "PPSA38500", "PPSA29660": "PPSA38500", "PPSA01342": "PPSA01341"}
FRAMEGENS = {"off", "auto", "fsr3", "fsr3_dynamic", "mako", "mako_dynamic", "native_motion"}
PRESET_LINES = {"dlaa": 2160, "ultra_quality": 1656, "quality": 1440, "balanced": 1296, "performance": 1080, "ultra_performance": 720}
# The menu file's lines for rows the launcher has too: whichever changed last wins. Then those only the PS menu has.
SHARED = ("KYTY_UPSCALE_PRESET", "KYTY_UPSCALE_OUTPUT", "KYTY_FLIP_RATE")
MENU_ONLY = ("KYTY_RENDER_RESOLUTION", "KYTY_IMAGE_SOURCE", "KYTY_SHARPEN", "KYTY_HLX_DESPECKLE", "KYTY_HLX_BACKEND",
             "KYTY_PAD_GLYPHS", "KYTY_FRAMEGEN_DRAW_AHEAD", "KYTY_FRAMEGEN_PACE_LEAD", "KYTY_MAKO_FG_HUD_MASK")
# Decided by the launcher's own file or profile; only a value it has no name for is taken from the lines.
IN_LAUNCHER = {"KYTY_UPSCALER": ("upscaler", {"game", "qssr", "hlx_fsr4", "hlx_fsr4_full", "hlx_dlss_e"}),
               "KYTY_FRAMEGEN": ("framegen", FRAMEGENS)}
VALUE = re.compile(r"[A-Za-z0-9._:,+-]{1,64}")


def note(text):
    print("[Kyty launcher] " + text, file=sys.stderr)


def load(path):
    try:
        with open(path, encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def read_lines(path):
    lines = {}
    try:
        with open(path, encoding="utf-8") as f:
            for line in f:
                key, _, value = line.strip().partition("=")
                if value and VALUE.fullmatch(value):
                    lines[key] = value
    except (OSError, UnicodeDecodeError):
        pass
    return lines


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path + ".new", "w", encoding="utf-8") as f:
        f.write(text)
    os.replace(path + ".new", path)


def title_profile(folder, title, version, sha256):
    """The package's profile of this version, for this title or the region it is a copy of: the one made from this
    executable first, then the newest format (the core takes an older one as outdated)."""
    found = []
    try:
        names = sorted(os.listdir(folder))
    except OSError:
        return None
    for name in names:
        if not name.endswith(".json") or name.endswith((".calibration.json", ".runtime.json", ".pssr.json")):
            continue
        path = os.path.join(folder, name)
        profile = load(path)
        game = profile.get("game") if isinstance(profile, dict) and profile.get("schema") == "kyty-upscaler-profile" else None
        if isinstance(game, dict) and game.get("version") == version and title in [game.get("title_id")] + (game.get("title_ids") or []):
            found.append((profile.get("schema_version") or 0, game.get("sha256") == sha256, path, profile))
    newest = max((f[0] for f in found), default=0)
    found = sorted((f for f in found if f[0] == newest), key=lambda f: not f[1])
    return found[0][2:] if found else None


def translate(env, title, version, pssr, profiles, defaults, menu_dir, menu_json, dry_run=False, hdr=False):
    """The changes: {name: value, or None to unset}."""
    out = {}
    now = lambda name: out[name] if name in out else env.get(name)
    keyed = REGION_OF.get(title, title)
    route = load(os.path.join(profiles, "%s-%s.pssr.json" % (keyed, version))) if version else None
    route = route if isinstance(route, dict) and route.get("schema") == "kyty-pssr-route" else None
    out["KYTY_TITLE_PROFILES_DIR"] = profiles
    out["KYTY_TITLE_DEFAULTS_DIR"] = defaults

    # The menu's choices. `last` is what the launcher asked for at the previous start.
    if title:
        menu = os.path.join(menu_dir, title)
        lines = read_lines(menu)
        seen = os.path.join(menu_dir, ".launcher", title + ".json")
        last = load(seen)
        last = last if isinstance(last, dict) else {}
        asked = {k: env.get(k, "") for k in SHARED}
        for key in SHARED:
            if key in lines and asked[key] == last.get(key, asked[key]):
                out[key] = lines[key]
        for key in MENU_ONLY:
            if key in lines:
                out[key] = lines[key]
        for key, value in lines.items():
            if key.startswith("KYTY_POSTFX_"):
                out[key] = value
        choices = load(menu_json) if menu_json else None
        for key, (name, known) in IN_LAUNCHER.items():
            if key in lines and lines[key] not in known and isinstance(choices, dict) and choices.get(name) == lines[key]:
                out[key] = lines[key]
        out["KYTY_MENU_SETTINGS"] = menu
        if menu_json:
            out["KYTY_LAUNCHER_MENU"] = menu_json
        if not dry_run:
            # (lines a newer launcher choice replaced go, or the menu would show them as the next start's)
            stale = [k for k in SHARED if k in lines and k not in out]
            if stale:
                with open(menu, encoding="utf-8") as f:
                    write(menu, "".join(l for l in f if l.partition("=")[0] not in stale))
            write(seen, json.dumps(asked) + "\n")

    # Frame generation: the generators' names there.
    fg = now("KYTY_FRAMEGEN") or "off"
    if fg in ("fsr3", "auto") and env.get("KYTY_FRAMEGEN_BACKEND") == "native-motion":
        fg = "native_motion"
    if fg == "native_motion" and hdr:
        note("Native motion frame generation is for SDR; FSR 3 for this HDR launch.")
        fg = "fsr3"
    if fg not in FRAMEGENS:
        note("Frame generation %s is not in the main core; FSR 3 for this launch." % fg)
        fg = "fsr3"
    if pssr and fg in ("mako", "mako_dynamic") and env.get("KYTY_MAKO_FG_VARIANT") == "program":
        note("MAKO's own program does not take the game's PSSR inputs; MAKO in Kyty (flow) for this launch.")
        out["KYTY_MAKO_FG_VARIANT"] = "flow"
    out["KYTY_FRAMEGEN"] = fg
    out["KYTY_FRAMEGEN_BACKEND"] = None

    # The package's profile in this core's format (the launcher's copy was made for the TAA core, or by the scanner).
    if version and env.get("KYTY_UPSCALER_PROFILE"):
        given = load(env["KYTY_UPSCALER_PROFILE"])
        given = given.get("game") if isinstance(given, dict) else None
        found = title_profile(profiles, title, version, given.get("sha256") if isinstance(given, dict) else None)
        if found is not None:
            path = found[0]
            folder = os.path.join(os.path.dirname(env["KYTY_UPSCALER_PROFILE"]), "main-core")
            dest = os.path.join(folder, os.path.basename(path))
            if not dry_run:
                os.makedirs(folder, exist_ok=True)
                shutil.copyfile(path, dest + ".new")
                os.replace(dest + ".new", dest)
                calibration, kept = path[:-5] + ".calibration.json", dest[:-5] + ".calibration.json"
                if os.path.isfile(calibration) and not os.path.exists(kept):
                    shutil.copyfile(calibration, kept)
            out["KYTY_UPSCALER_PROFILE"] = dest
        # GTA VI's render plan goes with that profile, for HelixSR / QSSR only: without it the game keeps its own size, as with upstream's
        # launcher. (Marvel's Wolverine: the launcher's own live one stays.)
        if found is not None and keyed == "PPSA38500" and ((now("KYTY_UPSCALER") or "").startswith("hlx") or now("KYTY_UPSCALER") in ("qssr", "fsr3")):
            runtime = found[1].get("runtime") or {}
            plans = ((runtime.get("taa") or {}).get("startup_render_presets") or {}).get("patch", "")
            preset = now("KYTY_UPSCALE_PRESET")
            plan = os.path.join(profiles, plans.replace("<preset>", preset if preset in PRESET_LINES else "quality")) if plans else ""
            out["KYTY_RENDER_PRESET_PATCH"] = plan if os.path.isfile(plan) else None

    if pssr and route is None:
        note("%s %s: no PSSR route file for the main core; the game keeps its own inputs." % (title, version or "?"))
    on = pssr and route is not None and now("KYTY_IMAGE_SOURCE") != "standard"
    if on:
        out["KYTY_PSSR_BASE"] = "1"
        out["KYTY_NATIVE_PSSR"] = "hlx-hdr"
        out["KYTY_IMAGE_SOURCE"] = "pssr"
        if route.get("render_size") == "scale_load":
            # The game's reset takes a new size during play, asked for by the menu.
            out["KYTY_LIVE_RENDER_SCALE"] = "menu" if env.get("KYTY_PSSR_LIVE") == "1" else "0"
        if now("KYTY_UPSCALE_OUTPUT") not in (None, "", "2160", "1800", "1440"):
            note("The PSSR inputs have no %sp output; 4K for this launch." % now("KYTY_UPSCALE_OUTPUT"))
            out["KYTY_UPSCALE_OUTPUT"] = None
        out["KYTY_MENU_OUTPUT_HLX"] = "1800,1440"
    else:
        if pssr:
            out["KYTY_NATIVE_PSSR"] = None
            out["KYTY_HLX_EARLY_GUIDES"] = None
        out["KYTY_PSSR_BASE"] = None
    # The names only the former main core had.
    for name in ("KYTY_GTA_PSSR_BASE", "KYTY_PSSR_UNLOCK", "KYTY_PSSR_FRAMEGEN", "KYTY_FRAMEGEN_LIVE"):
        out[name] = None
    # An interpolation height the launcher was given (0.2.0's name for it); without one the core's own default stays.
    if env.get("KYTY_FRAMEGEN_LIVE_LINES") in ("2160", "1440", "1080"):
        out["KYTY_FRAMEGEN_WORKING_HEIGHT"] = env["KYTY_FRAMEGEN_LIVE_LINES"]
    out["KYTY_FRAMEGEN_LIVE_LINES"] = None
    out["KYTY_HLX_MISSING"] = "" if os.path.isfile(os.path.join(env.get("KYTY_HLX_HOME", ""), "helper/hlx_server.exe.so")) else "missing:hlx_helper"
    return {k: v for k, v in out.items() if v is not None or k in env}


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--title", default="")
    p.add_argument("--version", default="")
    p.add_argument("--pssr", type=int, default=0)
    p.add_argument("--profiles", required=True)
    p.add_argument("--defaults", required=True)
    p.add_argument("--menu-dir", required=True)
    p.add_argument("--menu-json", default="")
    p.add_argument("--hdr", type=int, default=0)
    p.add_argument("--dry-run", type=int, default=0)
    a = p.parse_args()
    version = a.version
    if not version:  # (the profile's file name: <title id>-<version>-<hash>, or its game.version field)
        prof_path = os.environ.get("KYTY_UPSCALER_PROFILE", "")
        m = re.match(r"[A-Z]{4}\d{5}-(\d+(?:\.\d+)+)-", os.path.basename(prof_path))
        if m:
            version = m.group(1)
        elif prof_path:
            prof = load(prof_path)
            if isinstance(prof, dict) and isinstance(prof.get("game"), dict):
                version = str(prof["game"].get("version") or "")
    title = a.title if re.fullmatch(r"[A-Z]{4}\d{5}", a.title) else ""
    changes = translate(dict(os.environ), title, version, a.pssr == 1, a.profiles, a.defaults, a.menu_dir, a.menu_json, a.dry_run == 1, a.hdr == 1)
    for name, value in sorted(changes.items()):
        if value is None:
            print("-" + name)
        elif "\n" not in value:
            print(name + "=" + value)


if __name__ == "__main__":
    main()
