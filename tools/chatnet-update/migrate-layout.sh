#!/usr/bin/env bash
# Move an already installed node to the single-folder layout (see README, "Where things are"). Dry run unless --apply.
# Run as the ircd user, never root. Restarts NOTHING and changes no running process:
#   <ircd_dir>-rel/    -> ~/cn-update/releases/     (a symlink stays at the old path: the running ircd has that path
#                                                    compiled in and still loads modules from it until its next restart)
#   ~/cnircd-build/    -> ~/cn-update/src/
#   ~/cn-update/local-modules/ is created, and agent.conf gets REL_DIR / SRC_DIR / LOCAL_MODULES_DIR.
#   --rename-live NAME   also give the live folder a true name (e.g. cnircd-1.4.0 -> ircd): a folder named after a version
#                        lies after the first upgrade. The old name stays as a symlink, so nothing running notices.
# Usage: migrate-layout.sh --ircd-dir DIR [--build-dir ~/cnircd-build] [--rename-live NAME] [--apply]
set -euo pipefail
DIR= BUILD=$HOME/cnircd-build APPLY=0 RENAME=
while [ $# -gt 0 ]; do case $1 in
  --ircd-dir) DIR=$2; shift 2 ;; --build-dir) BUILD=$2; shift 2 ;; --rename-live) RENAME=$2; shift 2 ;; --apply) APPLY=1; shift ;;
  *) echo "usage: migrate-layout.sh --ircd-dir DIR [--build-dir DIR] [--rename-live NAME] [--apply]"; exit 2 ;; esac; done
[ -n "$DIR" ] || { echo "usage: migrate-layout.sh --ircd-dir DIR [--build-dir DIR] [--rename-live NAME] [--apply]"; exit 2; }
stop() { echo "STOP: $*"; exit 1; }
case "$RENAME" in ""|*[!A-Za-z0-9._-]*|.*) [ -z "$RENAME" ] || stop "--rename-live: use a plain name (letters, digits . _ -)" ;; esac
[ "$(id -u)" != 0 ] || stop "run this as the ircd user, not root"
BASE=$HOME/cn-update; AC=$BASE/agent.conf; REL="${DIR}-rel"
[ -f "$AC" ] || stop "$AC not found: the update agent is not installed here"
grep -q '^REL_DIR=' "$AC" && stop "agent.conf already has REL_DIR: already migrated"
[ -d "$REL" ] && [ ! -L "$REL" ] || stop "$REL is not a folder (nothing to move, or already migrated)"
[ ! -e "$BASE/releases" ] || stop "$BASE/releases already exists"
[ ! -e "$BASE/src" ] || stop "$BASE/src already exists"
[ "$(stat -c %d "$REL" 2>/dev/null || stat -f %d "$REL")" = "$(stat -c %d "$BASE" 2>/dev/null || stat -f %d "$BASE")" ] || stop "$REL and $BASE are on different filesystems: a move would copy, not rename"
state=$BASE/spool/state; if [ -f "$state" ] && ! grep -qiE 'idle|^$|done|ok' "$state" 2>/dev/null; then echo "   note: $state says: $(head -c 80 "$state")"; fi
case "$(readlink -f "$DIR/bin")" in "$(readlink -f "$REL")"/*) live_in_rel=1 ;; *) live_in_rel=0 ;; esac

echo "== now"; echo "   releases: $REL ($(ls "$REL" | wc -l) built)    sources: $BUILD ($( [ -d "$BUILD" ] && ls "$BUILD" | wc -l || echo 0 ))"
echo "   live bin -> $(readlink "$DIR/bin" 2>/dev/null || echo "(not a link)")"
echo "== after"
echo "   $BASE/releases   (was $REL)      $REL  ->  symlink to it"
echo "   $BASE/src        (was $BUILD)    $BUILD  ->  symlink to it"
echo "   $BASE/local-modules/   (new, empty)"
echo "   $DIR/bin  ->  retargeted into $BASE/releases (the running ircd is not touched)"
REAL=$(readlink -f "$DIR")
[ -z "$RENAME" ] || { [ "$(basename "$REAL")" != "$RENAME" ] || stop "the live folder is already called $RENAME"; [ ! -e "$(dirname "$REAL")/$RENAME" ] || stop "$(dirname "$REAL")/$RENAME already exists"; echo "   live folder $REAL  ->  $(dirname "$REAL")/$RENAME   (the old name stays as a symlink$([ "$REAL" != "$DIR" ] && echo ", and $DIR points at the new one"))"; }
echo "   agent.conf: + REL_DIR=$BASE/releases  SRC_DIR=$BASE/src  LOCAL_MODULES_DIR=$BASE/local-modules"
[ $APPLY = 1 ] || { echo "== DRY RUN: nothing changed. Add --apply."; exit 0; }

BK=$HOME/backups/migrate-layout-$(date +%Y%m%d_%H%M%S); mkdir -p "$BK"; cp -p "$AC" "$BK/agent.conf"
readlink "$DIR/bin" > "$BK/bin-link" 2>/dev/null || true; echo "$REL" > "$BK/rel-path"; echo "$BUILD" > "$BK/build-path"
mv "$REL" "$BASE/releases" && ln -s "$BASE/releases" "$REL"
if [ -d "$BUILD" ] && [ ! -L "$BUILD" ]; then mv "$BUILD" "$BASE/src" && ln -s "$BASE/src" "$BUILD"; else mkdir -p "$BASE/src"; fi
mkdir -p "$BASE/local-modules"
if [ -n "$RENAME" ]; then
  NEWLIVE=$(dirname "$REAL")/$RENAME; mv "$REAL" "$NEWLIVE" && ln -s "$RENAME" "$REAL"; echo "$REAL" > "$BK/live-old-name"
  [ "$REAL" = "$DIR" ] || ln -sfn "$NEWLIVE" "$DIR"
fi
if [ -L "$DIR/bin" ]; then
  old=$(readlink "$DIR/bin"); case "$old" in "$REL"/*) ln -sfn "$BASE/releases/${old#"$REL"/}" "$DIR/bin" ;; esac
fi
printf 'REL_DIR=%s\nSRC_DIR=%s\nLOCAL_MODULES_DIR=%s\n' "$BASE/releases" "$BASE/src" "$BASE/local-modules" >> "$AC"
[ -x "$DIR/bin/solanum" ] || { echo "PROBLEM: $DIR/bin/solanum is gone, putting everything back"; \
  [ -z "$RENAME" ] || { rm -f "$REAL"; mv "$NEWLIVE" "$REAL"; [ "$REAL" = "$DIR" ] || ln -sfn "$REAL" "$DIR"; }; rm -f "$REL" "$BUILD"; mv "$BASE/releases" "$REL"; [ -d "$BASE/src" ] && mv "$BASE/src" "$BUILD"; cp -p "$BK/agent.conf" "$AC"; \
  [ -s "$BK/bin-link" ] && ln -sfn "$(cat "$BK/bin-link")" "$DIR/bin"; exit 1; }
echo "== migrated. Backup of agent.conf and the old paths in $BK."
echo "== undo: mv $BASE/releases $REL (after rm the symlink), same for src, restore agent.conf from the backup."
echo "== the old paths stay as symlinks until this server restarts on a build made in the new place; then remove them."
