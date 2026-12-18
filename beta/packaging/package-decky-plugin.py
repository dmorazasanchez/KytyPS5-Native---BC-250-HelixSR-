#!/usr/bin/env python3
"""Build and verify a version-synchronized Decky plugin ZIP without dirtying the git worktree.

Decky Loader / DeckyHub reads the installed plugin version from plugin.json (falling back to
package.json). This helper builds decky-plugin/ with `pnpm install --frozen-lockfile` + `pnpm build`
in an isolated temporary directory, synchronizes plugin.json["version"], package.json["version"],
and RELEASE with the target release version/tag, writes the ZIP, and validates its contents.
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path


def resolve_pnpm_cmd() -> list[str]:
    if shutil.which("pnpm"):
        return ["pnpm"]
    if shutil.which("npx"):
        return ["npx", "--yes", "pnpm@10"]
    raise SystemExit("Neither pnpm nor npx was found on PATH")


def verify_zip(zip_path: Path, expected_version: str, expected_tag: str) -> dict:
    with zipfile.ZipFile(zip_path, "r") as zf:
        names = set(zf.namelist())
        required = {
            "KytyPS5-Native/plugin.json",
            "KytyPS5-Native/package.json",
            "KytyPS5-Native/main.py",
            "KytyPS5-Native/LICENSE",
            "KytyPS5-Native/install-helper.sh",
            "KytyPS5-Native/RELEASE",
            "KytyPS5-Native/dist/index.js",
        }
        missing = sorted(required - names)
        if missing:
            raise AssertionError(f"Missing required files in Decky ZIP: {missing}")

        plugin_json = json.loads(zf.read("KytyPS5-Native/plugin.json").decode("utf-8"))
        package_json = json.loads(zf.read("KytyPS5-Native/package.json").decode("utf-8"))
        release_txt = zf.read("KytyPS5-Native/RELEASE").decode("utf-8").strip()
        bundle_bytes = len(zf.read("KytyPS5-Native/dist/index.js"))

        if plugin_json.get("version") != expected_version:
            raise AssertionError(f"plugin.json version mismatch: {plugin_json.get('version')!r} != {expected_version!r}")
        if package_json.get("version") != expected_version:
            raise AssertionError(f"package.json version mismatch: {package_json.get('version')!r} != {expected_version!r}")
        if release_txt != expected_tag:
            raise AssertionError(f"RELEASE mismatch: {release_txt!r} != {expected_tag!r}")
        if bundle_bytes < 1024:
            raise AssertionError(f"dist/index.js unexpectedly small ({bundle_bytes} bytes)")

        sha = hashlib.file_digest(zip_path.open("rb"), "sha256").hexdigest()
        return {
            "zip": str(zip_path),
            "sha256": sha,
            "size_bytes": zip_path.stat().st_size,
            "plugin_version": plugin_json["version"],
            "package_version": package_json["version"],
            "release_tag": release_txt,
            "dist_index_js_bytes": bundle_bytes,
            "entries": sorted(names),
        }


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--repo", type=Path, default=Path(__file__).resolve().parents[2])
    ap.add_argument("--version", default="0.1.2", help="Plugin version written to plugin.json and package.json")
    ap.add_argument("--tag", default=None, help="Release tag written to RELEASE (defaults to v<version>)")
    ap.add_argument("--output", type=Path, required=True, help="Output Decky ZIP path")
    ap.add_argument("--verify-only", action="store_true", help="Only verify an existing ZIP")
    args = ap.parse_args()

    version = args.version.lstrip("v")
    tag = args.tag or f"v{version}"

    if args.verify_only:
        info = verify_zip(args.output, version, tag)
        print(json.dumps(info, indent=2))
        return

    src_dir = args.repo / "decky-plugin"
    license_path = args.repo / "LICENSE"
    helper_path = args.repo / "tools/bc250-lodhw/install-helper.sh"
    for req in (src_dir / "package.json", src_dir / "plugin.json", src_dir / "pnpm-lock.yaml", license_path, helper_path):
        if not req.is_file():
            raise SystemExit(f"Missing required source file: {req}")

    pnpm = resolve_pnpm_cmd()
    with tempfile.TemporaryDirectory(prefix="kyty-decky-build-") as td:
        work = Path(td) / "decky-plugin"
        shutil.copytree(src_dir, work, ignore=shutil.ignore_patterns("node_modules", "dist"))

        # Validate frozen-lockfile install and Rollup build against the synchronized package.json
        env = dict(os.environ)
        env.setdefault("CI", "true")
        subprocess.run([*pnpm, "install", "--frozen-lockfile"], cwd=work, env=env, check=True)
        subprocess.run([*pnpm, "build"], cwd=work, env=env, check=True)

        stage = Path(td) / "stage/KytyPS5-Native"
        (stage / "dist").mkdir(parents=True)
        for name in ("plugin.json", "package.json", "main.py"):
            shutil.copy2(work / name, stage / name)
        shutil.copy2(license_path, stage / "LICENSE")
        shutil.copy2(helper_path, stage / "install-helper.sh")
        shutil.copy2(work / "dist/index.js", stage / "dist/index.js")

        for fn in ("plugin.json", "package.json"):
            p = stage / fn
            d = json.loads(p.read_text(encoding="utf-8"))
            d["version"] = version
            p.write_text(json.dumps(d, indent=2) + "\n", encoding="utf-8")
        (stage / "RELEASE").write_text(tag + "\n", encoding="utf-8")

        args.output.parent.mkdir(parents=True, exist_ok=True)
        part = args.output.with_suffix(".zip.part")
        with zipfile.ZipFile(part, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
            for item in sorted(stage.rglob("*")):
                if item.is_file():
                    arcname = item.relative_to(stage.parent).as_posix()
                    zi = zipfile.ZipInfo(arcname, date_time=(2026, 12, 8, 0, 0, 0))
                    mode = 0o755 if item.name.endswith(".sh") else 0o644
                    zi.external_attr = (0o100000 | mode) << 16
                    zf.writestr(zi, item.read_bytes(), compress_type=zipfile.ZIP_DEFLATED)
        part.replace(args.output)

    info = verify_zip(args.output, version, tag)
    print(json.dumps(info, indent=2))


if __name__ == "__main__":
    main()
