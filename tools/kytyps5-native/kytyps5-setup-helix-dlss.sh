#!/bin/bash
# HLX DLSS, once per PC: HelixSR's own setup builds its DLSS Model E network here from NVIDIA's DLSS DLL. The built
# files contain NVIDIA's work, so they are made on each PC and never shipped.
#
# kytyps5-run.sh runs it before a game whenever the DLL is missing, with --auto --status FILE: unattended (HelixSR's
# --yes, which downloads NVIDIA's DLL from NVIDIA's GitHub under NVIDIA's license), its progress in FILE for
# kyty_emulator --progress-screen, its output in hlx/logs/helix-dlss-setup.log. A failure (no network, ...) ends it
# with exit 1: the game starts anyway and the next start tries again. KYTYPS5_HLX_DLSS_AUTO=0 turns that off.
# By hand, with HelixSR's questions: `kytyps5-native --setup-helix-dlss` (package) or the AppImage's
# --setup-helix-dlss; other arguments go to helixsr-setup.sh. The result goes where kytyps5-run.sh's HLX home
# expects it: ${XDG_DATA_HOME:-~/.local/share}/KytyPS5-Native/hlx/dlls/hlx-dlss/helixsr.dll (+ helixsr.ini, and
# HelixSR's helixsr_setup.json: what was built, read by kytyps5-run.sh). With --vulkan (and --rebuild when built
# already) HelixSR also builds its Vulkan kernels, for KYTY_HLX_BACKEND=vulkan; kytyps5-run.sh asks for that by itself.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
SHARE=${XDG_DATA_HOME:-$HOME/.local/share}/KytyPS5-Native
DEST=$SHARE/hlx/dlls/hlx-dlss
AUTO=0 STATUS= shim=
TITLE='Setting up HLX DLSS (one time)'
NOTE='This happens once. The game starts by itself when it is done.'
VULKAN=0
case " $* " in *" --vulkan "*)
	VULKAN=1
	TITLE='Building HLX DLSS for Vulkan (one time)'
	NOTE='About 25 minutes on a BC-250. The game starts by itself when it is done.' ;;
esac

# The progress screen's file: whole lines, written by rename so the screen never reads half of it.
status() {   # status STATE PERCENT TEXT [NOTE]
	[ -n "$STATUS" ] || return 0
	printf 'title=%s\nstate=%s\npercent=%s\ntext=%s\nnote=%s\n' "$TITLE" "$1" "$2" "$3" "${4:-$NOTE}" > "$STATUS.tmp" &&
		mv -f "$STATUS.tmp" "$STATUS"
}
fail() {
	echo "HLX DLSS was not built: $1" >&2
	status failed -1 "Could not set up HLX DLSS: $1" "The game starts now with FSR. The next start tries again."
	exit 1
}
cleanup() { [ -n "$shim" ] && rm -rf -- "$shim"; [ -n "$STATUS" ] && rm -f -- "$STATUS.pid"; return 0; }
trap cleanup EXIT

if [ "${1:-}" = --auto ]; then
	AUTO=1
	shift
	if [ "${1:-}" = --status ]; then STATUS=$2; shift 2; fi
	# (who runs: Kyty's menu and the Decky plugin show and stop a set-up either of them started)
	[ -n "$STATUS" ] && echo $$ > "$STATUS.pid"
	mkdir -p "$SHARE/hlx/logs"
	LOGF=$SHARE/hlx/logs/helix-dlss-setup.log
	touch "$LOGF"
	START=$(wc -l < "$LOGF")
	exec >>"$LOGF" 2>&1 </dev/null
	echo "== $(date) automatic HLX DLSS setup"
	set -- --yes "$@"
	# HelixSR would offer to install numpy with sudo: never from here (its portable Python instead, ~67 MB once)
	python3 -c 'import numpy' 2>/dev/null || export HELIXSR_FORCE_PORTABLE=1
fi
status running -1 'Preparing...'

# The HelixSR release: the AppImage's copy next to this script, else the helixsr package's (as kytyps5-run.sh).
ZIP=$(ls "$HERE"/helixsr/HelixSR-*.zip 2>/dev/null | sort | tail -1 || true)
[ -n "$ZIP" ] || ZIP=$(ls /usr/share/helixsr/HelixSR-*.zip 2>/dev/null | sort | tail -1 || true)
[ -n "$ZIP" ] || fail 'no HelixSR release (the AppImage helixsr/ folder, or the helixsr package)'
NAME=$(basename "$ZIP" .zip)

# Proton 11.0 runs the setup's shader compiler (the same choice as kytyps5-run.sh's HLX helper).
WINE=
for p in "${KYTY_HLX_PROTON:-}" /usr/share/steam/compatibilitytools.d/proton-cachyos-native-bc250/files \
         "$HOME/.local/share/Steam/steamapps/common/Proton 11.0/files"; do
	[ -n "$p" ] && [ -x "$p/bin/wine" ] && { WINE=$p/bin/wine; break; }
done
[ -n "$WINE" ] || fail 'no Proton 11.0 (install proton-cachyos-native-bc250, or Proton 11.0 in Steam)'

WORK=$SHARE/helixsr-release
REL=$WORK/$NAME
if [ ! -x "$REL/helixsr-setup.sh" ]; then
	status running -1 'Unpacking HelixSR...'
	mkdir -p "$WORK"
	rm -rf "$WORK/.unpack"
	# Unpacked beside and moved in whole: an interrupted unpack is never taken for a complete one.
	python3 -c 'import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])' "$ZIP" "$WORK/.unpack" ||
		fail 'could not unpack the HelixSR release'
	rm -rf "$REL"
	mv "$WORK/.unpack/$NAME" "$REL"
	rm -rf "$WORK/.unpack"
	chmod +x "$REL/helixsr-setup.sh" "$REL/helixsr-uninstall.sh"
	find "$REL/setup" -type f \( -name '*.sh' -o -name 'launch_synth' \) -exec chmod +x {} +
fi

# HelixSR's shader compiler runs in a temporary Wine prefix that its setup deletes only at the end of a run: one
# left over by an interrupted run (killed, power off) is half made and fails with "could not load kernel32.dll".
rm -rf "${XDG_DATA_HOME:-$HOME/.local/share}/HelixSR/wineprefix"
shim=$(mktemp -d "${TMPDIR:-/tmp}/kyty-helix-wine.XXXXXXXX")
ln -s "$WINE" "$shim/wine"

# --vulkan: HelixSR compiles its Vulkan kernels with the native Linux DXC 1.9.2609, which crashes on the five largest
# and leaves 20 of 245 out (see kytyps5-dxc-vk). HelixSR takes that DXC from $XDG_CACHE_HOME/helixsr-setup/
# dxc2609-linux/bin/dxc, so for its run XDG_CACHE_HOME names a folder of ours whose bin/dxc runs kytyps5-dxc-vk, which
# runs the real one: HelixSR's own download when there, else fetched here from the URL HelixSR names and checked
# against the SHA-256 HelixSR checks. Without kytyps5-dxc-vk, that DXC or spirv-opt, HelixSR builds as by itself.
VKENV=()
if [ $VULKAN = 1 ]; then
	wrapper=
	for w in "$HERE/kytyps5-dxc-vk" /usr/lib/kytyps5-native/kytyps5-dxc-vk; do [ -x "$w" ] && { wrapper=$w; break; }; done
	real=${XDG_CACHE_HOME:-$HOME/.cache}/helixsr-setup/dxc2609-linux
	if [ ! -x "$real/bin/dxc" ]; then
		real=$SHARE/hlx/dxc2609-linux
		[ -x "$real/bin/dxc" ] || python3 -c '
import ast, hashlib, io, sys, tarfile, urllib.request
from pathlib import Path
url = sha = None
for node in ast.parse(Path(sys.argv[1]).read_text()).body:
    if isinstance(node, ast.Assign) and any(getattr(t, "id", "") == "DXC2609_LINUX" for t in node.targets):
        url, sha = ast.literal_eval(node.value)
if not url:
    sys.exit("HelixSR names no Linux DXC")
print("downloading the Linux DirectX Shader Compiler HelixSR uses for Vulkan (13 MB): " + url, flush=True)
data = urllib.request.urlopen(url, timeout=120).read()
if not hashlib.sha256(data).hexdigest().startswith(sha):
    sys.exit("the Linux DirectX Shader Compiler download is not the file HelixSR expects")
out = Path(sys.argv[2])
with tarfile.open(fileobj=io.BytesIO(data)) as t:
    for m in t.getmembers():
        name = m.name.lstrip("./")
        if m.isfile() and (name == "bin/dxc" or name.startswith("lib/libdxcompiler")):
            (out / name).parent.mkdir(parents=True, exist_ok=True)
            (out / name).write_bytes(t.extractfile(m).read())
            (out / name).chmod(0o755)
' "$REL/setup/helixsr_setup.py" "$real" || true
	fi
	spv=
	[ -x "$HERE/hlx/spirv/spirv-opt" ] && spv=$HERE/hlx/spirv
	if [ -n "$wrapper" ] && [ -x "$real/bin/dxc" ] && { [ -n "$spv" ] || command -v spirv-opt >/dev/null; }; then
		vkc=$SHARE/hlx/vulkan-compiler
		mkdir -p "$vkc/helixsr-setup/dxc2609-linux/bin" "$SHARE/hlx/logs"
		printf '#!/bin/bash\nKYTY_DXC_VK_REAL=%q KYTY_SPIRV_DIR=%q KYTY_DXC_VK_LOG=%q exec %q "$@"\n' \
			"$real/bin/dxc" "$spv" "$SHARE/hlx/logs/helix-dlss-vulkan.log" "$wrapper" > "$vkc/helixsr-setup/dxc2609-linux/bin/dxc"
		chmod +x "$vkc/helixsr-setup/dxc2609-linux/bin/dxc"
		VKENV=(XDG_CACHE_HOME="$vkc")
		echo "== $(date) Vulkan kernels through kytyps5-dxc-vk" >> "$SHARE/hlx/logs/helix-dlss-vulkan.log"
	else
		echo "note: HelixSR builds its Vulkan kernels by itself (no kytyps5-dxc-vk, Linux DXC or spirv-opt): 20 are left out"
	fi
fi
if [ $AUTO = 0 ]; then
	echo "HelixSR's setup will ask before downloading NVIDIA's DLSS DLL. When it shows a list of PC games at the"
	echo "end, press Enter on an empty line: KytyPS5-Native does not need HelixSR in any PC game."
	echo
	PATH="$shim:$PATH" env "${VKENV[@]}" "$REL/helixsr-setup.sh" --no-fg "$@" || true
else
	status running 0 'Downloading and building (a few minutes)...'
	# HelixSR's own progress lines ("[helixsr-setup] [###---]  25%  0:22  starting the shader compiler", curl's
	# \r updates) go to the log and, as percent and text, to the progress screen.
	PATH="$shim:$PATH" PYTHONUNBUFFERED=1 env "${VKENV[@]}" timeout "$([ $VULKAN = 1 ] && echo 120m || echo 45m)" \
		"$REL/helixsr-setup.sh" --no-fg "$@" 2>&1 |
		STATUS=$STATUS TITLE=$TITLE NOTE=$NOTE python3 -u -c '
import os, re, sys
status, title, note = os.environ.get("STATUS"), os.environ["TITLE"], os.environ["NOTE"]
bar = re.compile(r"\[[#-]+\]\s+(\d+)%\s+\S+\s+(.*)$")
def write(percent, text):
    if not status: return
    with open(status + ".tmp", "w") as f:
        f.write("title=%s\nstate=running\npercent=%d\ntext=%s\nnote=%s\n" % (title, percent, text, note))
    os.replace(status + ".tmp", status)
percent, buf = 0, b""
while True:
    chunk = sys.stdin.buffer.read1(4096)
    if not chunk: break
    sys.stdout.buffer.write(chunk); sys.stdout.flush()
    buf += chunk
    *lines, buf = re.split(rb"[\r\n]", buf)
    for raw in lines:
        line = raw.decode("utf-8", "replace").strip()
        if not line: continue
        line = line.removeprefix("[helixsr-setup]").strip()
        m = bar.search(line)
        if m:
            text = m.group(2).strip()
            if not text.startswith("download"):  # (the download's own bar, 100 % at its end, is not the set-up's)
                percent = max(percent, int(m.group(1)))
            write(percent, text[:90] or "Building...")
        elif line.startswith(("downloading", "using", "shader compiler", "python", "done")):
            write(percent, line[:90])
' || true
fi

# The ZIP's helixsr.dll holds only code; the built one carries the network (several times larger).
DLL=$REL/HelixSR/helixsr.dll
if [ -f "$DLL" ] && [ "$(stat -c %s "$DLL")" -ge 20000000 ]; then
	mkdir -p "$DEST"
	cp -p "$REL/HelixSR/helixsr.ini" "$DEST/"
	cp -p "$REL/helixsr_setup.json" "$DEST/" 2>/dev/null || rm -f "$DEST/helixsr_setup.json"
	cp -p "$DLL" "$DEST/helixsr.dll.new" && mv -f "$DEST/helixsr.dll.new" "$DEST/helixsr.dll"
	echo "HLX DLSS is ready: choose it as the upscaler (launcher, or the in-game menu)."
	status done 100 'HLX DLSS is ready.'
else
	# this run's lines only
	[ $AUTO = 1 ] && tail -n "+$((START + 1))" "$LOGF" |
		grep -q -i -E 'could not resolve|network is unreachable|failed to connect|connection timed out' &&
		fail 'no internet connection?'
	fail 'HelixSR setup stopped (see hlx/logs/helix-dlss-setup.log)'
fi
