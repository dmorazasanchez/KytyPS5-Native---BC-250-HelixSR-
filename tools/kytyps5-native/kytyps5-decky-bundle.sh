#!/bin/sh
# Makes the Decky plugin Kyty ships with itself: <out>/KytyPS5-Native/, the plugin unpacked as Decky installs it
# (the same files as the release zip), plus kyty-bundle.json:
#   {"release": "<release>", "commit": "<sha>", "time": <commit time, unix seconds>}
# The Home menu (Settings > System) compares it with the plugin installed in Decky and installs it through Decky's own
# installer (kytyps5-decky.py install); "time" says which of two builds is newer.
#
# Usage: kytyps5-decky-bundle.sh <repository> <out dir>
# KYTY_DECKY_RELEASE: the release name (CI passes its release tag); default <branch>-<sha of the last plugin commit>,
# with -dirty (and the time of now) when the plugin's files have uncommitted changes.
# The frontend (decky-plugin/dist/index.js) is built with rollup when it is missing or older than its sources: that
# needs node and the plugin's node_modules (pnpm install). CI builds it before calling this.
set -eu
src=$(cd "$1" && pwd)
out=$2
p=$src/decky-plugin
if [ ! -f "$p/dist/index.js" ] || [ -n "$(find "$p/src" "$p/rollup.config.js" "$p/package.json" -newer "$p/dist/index.js" -print 2>/dev/null | head -1)" ]; then
	(cd "$p" && node node_modules/rollup/dist/bin/rollup -c) >&2
fi
helper=$src/tools/bc250-lodhw/install-helper.sh
paths="decky-plugin tools/bc250-lodhw/install-helper.sh"
# shellcheck disable=SC2086 # (two paths)
commit=$(git -C "$src" log -1 --format=%h -- $paths 2>/dev/null || true)
# shellcheck disable=SC2086
time=$(git -C "$src" log -1 --format=%ct -- $paths 2>/dev/null || true)
# A shallow clone (CI) may not have that commit: HEAD's then.
if [ -z "$commit" ]; then
	commit=$(git -C "$src" log -1 --format=%h 2>/dev/null || true)
	time=$(git -C "$src" log -1 --format=%ct 2>/dev/null || true)
fi
release=${KYTY_DECKY_RELEASE:-}
if [ -z "$release" ]; then
	branch=$(git -C "$src" rev-parse --abbrev-ref HEAD 2>/dev/null || echo local)
	release="$branch-${commit:-unknown}"
	# shellcheck disable=SC2086
	if [ -n "$(git -C "$src" status --porcelain -- $paths 2>/dev/null | grep -v '^??' || true)" ]; then
		release="$release-dirty"
		time=$(date +%s)
	fi
fi
mkdir -p "$out"
tmp=$(mktemp -d "$out/.bundle.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
b=$tmp/KytyPS5-Native
mkdir -p "$b/dist"
cp "$p/plugin.json" "$p/package.json" "$p/main.py" "$p/kytyps5_mako.py" "$src/LICENSE" "$helper" "$b/"
cp "$p/dist/index.js" "$b/dist/"
# The plugin compares RELEASE with GitHub's releases to offer its own update (main.py, _plugin_release).
printf '%s\n' "$release" > "$b/RELEASE"
printf '{"release": "%s", "commit": "%s", "time": %s}\n' "$release" "${commit:-}" "${time:-0}" > "$b/kyty-bundle.json"
chmod -R u=rwX,go=rX "$b"
rm -rf "$out/KytyPS5-Native"
mv "$b" "$out/KytyPS5-Native"
echo "decky bundle: $out/KytyPS5-Native ($release)"
