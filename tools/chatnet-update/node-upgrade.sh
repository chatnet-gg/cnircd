#!/usr/bin/env bash
# Upgrade ONE node that already follows the ChatNet standard: new binary + new chatnet-*.conf, restart, verify,
# auto-rollback. ircd.conf itself is never edited. Backups go in $HOME/backups, never next to the live conf.
#   node-upgrade.sh <ircd_dir> <commit> --dry-run | --yes
# env: CONF, MODE=systemd|cron, UNIT, USER_UNIT=1, NO_STD=1 (art: binary only), RESTART_CMD / PID_CMD (tests only)
set -eu
DIR=${1:?ircd_dir}; COMMIT=${2:?commit}; ACT=${3:?--dry-run or --yes}
case "$ACT" in --dry-run|--yes) ;; *) echo "use --dry-run or --yes"; exit 2;; esac
CONF=${CONF:-$DIR/etc-live/ircd.conf}; CONFDIR=$(dirname "$CONF")
PREFIX="${REL_DIR:-${DIR}-rel}/$COMMIT"; NEWBIN="$PREFIX/bin/solanum"
HERE=$(cd "$(dirname "$0")" && pwd); TS=$(date +%Y%m%d_%H%M%S); BK="$HOME/backups/upgrade-$COMMIT-$TS"
STATE="$HOME/backups/upgrade-state-$(basename "$DIR")"; . "$HERE/node-lib.sh"
stop() { echo "STOP: $*"; exit 1; }
[ -x "$NEWBIN" ] || stop "$NEWBIN missing: run node-build.sh first"
[ -x "$DIR/bin/solanum" ] || stop "no live ircd in $DIR"
OLDPREFIX=$(dirname "$(readlink -f "$DIR/bin")")
[ "$(readlink -f "$DIR/bin")" != "$(readlink -f "$PREFIX/bin")" ] || stop "already on $COMMIT"
echo "== live: $(as_ircd "$DIR/bin/solanum" -version 2>&1 | head -1)"; echo "== new : $(as_ircd "$NEWBIN" -version 2>&1 | head -1)"
miss=0
for f in "$OLDPREFIX"/bin/*; do [ -e "$PREFIX/bin/$(basename "$f")" ] || { echo "MISSING program $(basename "$f")"; miss=1; }; done
while read -r m; do [ -f "$PREFIX/modules/$m" ] || { echo "MISSING module $m"; miss=1; }; done < <(cd "$OLDPREFIX/modules" && find . -name '*.so')
[ $miss = 0 ] || stop "the new build lacks something the live one has"
STDF=""
if [ "${NO_STD:-0}" != 1 ]; then
  STDF=$(grep -E '^[[:space:]]*\.include' "$CONF" | grep -oE 'chatnet-[a-z]+\.conf' | sort -u)
  # the standard that ships inside the program (.include "standard/leaf.conf") comes with the new version: nothing to copy
  if grep -qE '^[[:space:]]*\.include[[:space:]]+"standard/(hub|leaf|leaf-webirc)\.conf"' "$CONF"; then STDF=
  else echo "$STDF" | grep -qx chatnet-common.conf || stop "$CONF includes neither standard/<role>.conf nor chatnet-common.conf"; fi
  # a chatnet-*.conf this release does not carry is the node's own: it is left as it is, never a reason to stop
  keep=""; for f in $STDF; do
    if [ -f "$PREFIX/chatnet/$f" ]; then keep="$keep $f"; else echo "== $f is not part of this release: left as it is"; fi
  done; STDF=$(echo $keep)
fi
CAND=$(mktemp -d /tmp/cnrollout-cand.XXXXXX); trap 'rm -rf "$CAND"' EXIT
cp "$CONF" "$CAND/ircd.conf"
for f in $STDF; do
  cp "$PREFIX/chatnet/$f" "$CAND/$f"
  sed -E "s#^([[:space:]]*\.include[[:space:]]+\")([^\"]*/)?$f\"#\1$CAND/$f\"#" "$CAND/ircd.conf" > "$CAND/ircd.conf.tmp"
  mv "$CAND/ircd.conf.tmp" "$CAND/ircd.conf"
  echo "== changes in $f:"; diff "$CONFDIR/$f" "$CAND/$f" | sed 's/^/   /' || true
done
[ "$(id -u)" != 0 ] || chown -R "$(ircd_user)" "$CAND"
as_ircd "$NEWBIN" -version 2>&1 | grep -q "cnircd-" || stop "cannot run the new binary: conftest would prove nothing"
msgs() { as_ircd "$1" -conftest -configfile "$2" 2>&1 | grep -iE 'error|cannot|unable|syntax|warning' | sed -E "s/line [0-9]+/line N/; s#$CAND#$CONFDIR#g; s/^[0-9/: .]+//; s/^[[:space:]]+//" | sort -u || true; }
out=$(as_ircd "$NEWBIN" -conftest -configfile "$CAND/ircd.conf" 2>&1) || { echo "$out" | tail -5; stop "conftest of the new binary failed: nothing changed"; }
! echo "$out" | grep -q "Failed in reading" || stop "the new binary could not read the candidate conf: nothing changed"
# the spam filter refuses to load on a CPU without SSSE3 (hub.ca): that is by design, not a problem with the new build
extra=$(comm -13 <(msgs "$DIR/bin/solanum" "$CONF") <(msgs "$NEWBIN" "$CAND/ircd.conf") | grep -v 'CPU is not supported by Hyperscan' || true)
[ -z "$extra" ] || { echo "$extra"; stop "the new binary reports new problems: nothing changed"; }
echo "== conftest: no new messages"
[ "$ACT" = --yes ] || { echo "== DRY RUN: nothing live changed"; exit 0; }
mkdir -p "$BK"; for f in $STDF; do cp -p "$CONFDIR/$f" "$BK/$f"; done; cp -p "$CONF" "$BK/ircd.conf"
[ ! -d "$DIR/var" ] || tar czf "$BK/var.tgz" -C "$DIR" var
if [ -L "$DIR/bin" ]; then OLDLINK=$(readlink "$DIR/bin"); else OLDLINK="$BK/bin"; fi
printf 'BK=%q\nOLDLINK=%q\nSTDF=%q\nPLAINDIR=%q\n' "$BK" "$OLDLINK" "$(echo $STDF)" "$([ -L "$DIR/bin" ] && echo 0 || echo 1)" > "$STATE"
for f in $STDF; do replace_file "$CAND/$f" "$CONFDIR/$f"; done
[ -L "$DIR/bin" ] || mv "$DIR/bin" "$OLDLINK"
ln -sfn "$PREFIX/bin" "$DIR/bin"
echo "== restart"; restart_ircd
if running_on "$NEWBIN"; then echo "== UPGRADED. Check from IRC: /MAP, SSL 6697, /UPLINK STATUS. Back: $HERE/node-downgrade.sh $DIR"
else echo "== new ircd did not come up: ROLLING BACK"; exec "$HERE/node-downgrade.sh" "$DIR"; fi
