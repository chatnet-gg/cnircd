#!/usr/bin/env bash
# Compile the release ON THIS NODE, next to the live ircd (never over it). Changes NOTHING that is running.
# Run as the ircd user of the node.   Usage: node-build.sh <ircd_dir> <tarball>
#   ircd_dir : the live install, e.g. /home/debian/ircd   (the new tree goes to $REL_DIR/<commit>, default <ircd_dir>-rel/<commit>)
#   tarball  : cnircd-<commit>.tar.gz made by make-source.sh (the .sha256 file must be next to it)
set -eu
DIR=${1:?usage: node-build.sh <ircd_dir> <tarball>}
TB=${2:?usage: node-build.sh <ircd_dir> <tarball>}
[ -x "$DIR/bin/solanum" ] || [ -L "$DIR/bin" ] || { echo "STOP: no live ircd in $DIR"; exit 1; }

echo "== 1. checksum of the tarball"
(cd "$(dirname "$TB")" && sha256sum -c "$(basename "$TB").sha256") || { echo "STOP: checksum mismatch"; exit 1; }
COMMIT=$(basename "$TB" .tar.gz); COMMIT=${COMMIT#cnircd-}
PREFIX="${REL_DIR:-${DIR}-rel}/$COMMIT"
SRC="${SRC_DIR:-$HOME/cnircd-build}/$COMMIT"

echo "== 2. build tools"
for t in gcc meson ninja pkg-config; do command -v "$t" >/dev/null || { echo "STOP: missing $t"; exit 1; }; done
pkg-config --exists openssl || { echo "STOP: libssl-dev missing"; exit 1; }
pkg-config --exists sqlite3 || { echo "STOP: libsqlite3-dev missing"; exit 1; }
[ -f /usr/include/ltdl.h ] || [ -f /usr/local/include/ltdl.h ] || { echo "STOP: libltdl-dev missing"; exit 1; }
command -v flex >/dev/null && command -v bison >/dev/null || echo "   note: flex/bison not found (ok only if the tarball ships generated parsers)"

echo "== 2b. free disk space for the build (needs about 1 GB)"
mkdir -p "$(dirname "$DIR")"
avail=$(df -Pk "$(dirname "$DIR")" | awk 'NR==2{print $4}')
[ "${avail:-0}" -gt 1048576 ] || { echo "STOP: only $((avail/1024)) MB free"; exit 1; }
echo "   $((avail/1024)) MB free"

echo "== 3. compile into $PREFIX (nice 10, nothing live is touched)"
[ ! -e "$PREFIX" ] || { echo "STOP: $PREFIX already exists (a previous build). Remove it or use another commit."; exit 1; }
rm -rf "$SRC"; mkdir -p "$SRC"
tar xzf "$TB" -C "$SRC" --strip-components=1
cd "$SRC"
# local modules (not in the tarball): ~/cn-update/local-modules/<name>/ with its own meson.build, built with the release
LM=${LOCAL_MODULES_DIR:-$HOME/cn-update/local-modules}
if [ -d "$LM" ] && [ -n "$(ls -A "$LM" 2>/dev/null)" ]; then
  echo "== 3a. local modules built together with this release"
  mkdir -p extensions/local; : > extensions/local/meson.build
  for d in "$LM"/*/; do
    n=$(basename "$d")
    [ -f "$d/meson.build" ] || { echo "STOP: $d has no meson.build"; exit 1; }
    cp -R "$d" "extensions/local/$n"; echo "subdir('$n')" >> extensions/local/meson.build; echo "   $n"
  done
fi
# the ChatNet standard loads the spam filter: without libhyperscan the build must fail, not lose the module
HS=; if [ "${NO_STD:-0}" != 1 ] && grep -q '^loadmodule "extensions/filter"' etc/standard/common.conf; then HS=-Dhyperscan=enabled; fi
nice -n 10 meson setup build --prefix="$PREFIX" --optimization 2 -Dopenssl=enabled $HS > "$SRC/meson-setup.log" 2>&1 || { tail -20 "$SRC/meson-setup.log"; echo "STOP: meson setup failed"; exit 1; }
nice -n 10 ninja -j"${JOBS:-2}" -C build > "$SRC/ninja.log" 2>&1 || { tail -30 "$SRC/ninja.log"; echo "STOP: build failed"; exit 1; }
meson install -C build > "$SRC/install.log" 2>&1 || { tail -20 "$SRC/install.log"; echo "STOP: install failed"; exit 1; }

if [ "${SKIP_DATA_LINKS:-0}" = 1 ]; then echo "== 3b. skipped (SKIP_DATA_LINKS=1: this ircd gets its files from explicit -configfile/-logfile/-pidfile flags)"; else
echo "== 3b. data directories: the binary has its prefix compiled in (pid file, logs, ban.db, motd), so the new tree must use the LIVE ones"
for d in logs var etc etc-live; do
  [ -d "$DIR/$d" ] || { [ "$d" = etc-live ] && continue; echo "STOP: $DIR/$d does not exist"; exit 1; }
  rm -rf "$PREFIX/$d"; ln -s "$DIR/$d" "$PREFIX/$d"; echo "   $PREFIX/$d -> $DIR/$d"
done
fi

echo "== 3c. the ChatNet standard (modules/privsets per role) and the audit tool travel with the build"
mkdir -p "$PREFIX/chatnet"
cp "$SRC/tools/chatnet-audit.py" "$PREFIX/chatnet/"
# nodes not yet on the standard that ships inside the program still keep their own copies: hand them the new ones
for s in common clients webirc; do cp "$SRC/etc/standard/$s.conf" "$PREFIX/chatnet/chatnet-$s.conf"; done
ls "$PREFIX/chatnet" | sed 's/^/   /'

echo "== 4. what we got"
"$PREFIX/bin/solanum" -version 2>&1 | head -2
echo "   modules: $(find "$PREFIX/modules" -name '*.so' | wc -l)   helpers: $(ls "$PREFIX/bin" | tr '\n' ' ')"
for m in cn_clone_except cn_uplink; do [ -f "$PREFIX/modules/extensions/$m.so" ] && echo "   OK   extensions/$m.so" || { echo "   MISSING extensions/$m.so"; exit 1; }; done
echo "== done. Nothing live changed. Next: node-switch.sh $DIR $COMMIT --dry-run"
