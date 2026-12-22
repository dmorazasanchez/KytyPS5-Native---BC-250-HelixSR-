"""Resolve strategy requests for the selected, already staged emulator."""
import json
import os
import sys
from pathlib import Path

CONSOLIDATED = "dmoraza"
NATIVE_CORES = {"kyty_emulator_native", "kyty_emulator_gta_vi", "kyty_emulator_taa", "kyty_emulator_archive_compat"}


def kernel_enabled(parameter):
    try:
        return Path("/sys/module/amdgpu/parameters", parameter).read_text().strip() in {"1", "Y", "y"}
    except OSError:
        return False


def main():
    root = Path(__file__).resolve().parent
    registry = json.loads((root / "runtime-settings.json").read_text())
    backend, preset, title, core = sys.argv[1:5]
    tested_gta = len(sys.argv) > 5 and sys.argv[5] == "tested-gta"
    if backend != CONSOLIDATED and backend not in registry["referenceEngines"]:
        raise ValueError(f"{backend} reference engine is not installed")
    if preset not in registry["presets"]:
        raise ValueError(f"Unknown preset {preset}")
    raw = json.loads(os.environ.get("KYTYPS5_RUNTIME_OVERRIDES", "{}"))
    if not isinstance(raw, dict):
        raise ValueError("Runtime overrides must be an object")

    rows = {entry["flag"]: entry for entry in registry["flags"]}
    requested = registry["presets"][preset].copy()
    if preset == "mastag" and title != "PPSA38500":
        for key in registry["titleMeasuredMastaG"]:
            requested.pop(key, None)
    for key, value in raw.items():
        if key not in rows or not isinstance(value, str) or value not in rows[key]["values"]:
            raise ValueError(f"Invalid runtime override: {key}")
        requested[key] = value

    if backend != CONSOLIDATED and (policy := requested.pop("KYTY_AMM_POOL_POLICY", None)) is not None:
        alias = rows["KYTY_AMM_POOL_POLICY"]["referenceAliases"].get(backend)
        if alias and policy in alias["values"]:
            requested.setdefault(alias["flag"], alias["values"][policy])
        else:
            print(f"[runtime tuning] Allocation strategy {policy} unavailable on {backend}", file=sys.stderr)

    for key, value in sorted(requested.items()):
        row = rows[key]
        if backend not in row["backends"]:
            print(f"[runtime tuning] {key}: unsupported by {backend}; not applied", file=sys.stderr)
            continue
        if backend == CONSOLIDATED and core not in NATIVE_CORES and core not in row.get("coreAlso", ()) and key != "KYTYPS5_NO_SWAP":
            print(f"[runtime tuning] {key}: unavailable on this title-specific or legacy core", file=sys.stderr)
            continue
        if backend == CONSOLIDATED and title == "PPSA38500" and row.get("key"):
            # This game uses the single launcher value restored by the executable-hash guard.
            # For direct CLI use, the selected profile still supplies the APR defaults.
            if not tested_gta or os.environ.get("KYTYPS5_TITLE_TUNING") == "1":
                continue
        parameter = row.get("kernel")
        if value == "1" and parameter and not kernel_enabled(parameter):
            print(f"[runtime tuning] {key}: current kernel lacks {parameter}; not applied", file=sys.stderr)
            continue
        if backend == CONSOLIDATED and key == "KYTY_NATIVE_GPU_VA2" and value == "1" and not os.uname().release.startswith("7.3."):
            print(f"[runtime tuning] {key}: this core probes on Linux 7.3; not applied", file=sys.stderr)
            continue
        print(f"{key}={value}")


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, OSError) as exc:
        print(f"[runtime tuning] {exc}", file=sys.stderr)
        sys.exit(78)
