"""Host-native reference engines, with isolated writable game data."""
import fcntl
import json
import os
import shutil
import sys
from pathlib import Path
root=Path(__file__).resolve().parent
family=sys.argv[1]; args=sys.argv[2:]
registry=json.loads((root/"runtime-settings.json").read_text())
if family not in registry["referenceEngines"]:raise SystemExit("Reference engine unavailable")
data=Path(os.environ["KYTYPS5_DATA_ROOT"])
work=data/"reference-runtime"/family
work.mkdir(parents=True,exist_ok=True)
with (work / ".initialize.lock").open("a") as lock:
    fcntl.flock(lock, fcntl.LOCK_EX)
    for name in ("_SaveData", "_PipelineCache", "_TempData", "_DownloadData", "_Trophies", "_Patches"):
        dst = work / name
        if not dst.exists():
            src = data / "runtime" / name
            if name == "_SaveData" and src.is_dir():
                shutil.copytree(src, dst, symlinks=False)
            else:
                dst.mkdir()
    assets = work / "assets"
    # The writable runtime's managed asset copy survives AppImage remounts.
    target = Path("../../runtime/assets")
    if assets.is_symlink() and assets.readlink() != target:
        assets.unlink()
    if not assets.is_symlink() and not assets.exists():
        assets.symlink_to(target, target_is_directory=True)
# A patch's sidecar may be rewritten by a reference engine: keep that private.
for i,arg in enumerate(args[:-1]):
    if arg=="--game-patch":
        src=Path(args[i+1])
        if src.is_file():
            dst=work/"_Patches"/src.name
            if not dst.exists():shutil.copy2(src,dst)
            enabled=Path(str(src)+".enabled")
            if enabled.is_file() and not Path(str(dst)+".enabled").exists():
                shutil.copy2(enabled,Path(str(dst)+".enabled"))
            args[i+1]=str(dst)
os.chdir(work)
print(f"[reference runtime] {family}; isolated saves: {work/'_SaveData'}",file=sys.stderr)
exe=root/"emulator/elf"/f"kyty_emulator_{family}_reference"
os.execv(str(exe),[str(exe),*args])
