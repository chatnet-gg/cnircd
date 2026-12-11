#!/usr/bin/env bash
# Put back the binary and the chatnet-*.conf of before node-upgrade.sh, restart, verify.   node-downgrade.sh <ircd_dir>
set -eu
DIR=${1:?ircd_dir}; CONF=${CONF:-$DIR/etc-live/ircd.conf}; CONFDIR=$(dirname "$CONF")
HERE=$(cd "$(dirname "$0")" && pwd); . "$HERE/node-lib.sh"
STATE="$HOME/backups/upgrade-state-$(basename "$DIR")"; [ -f "$STATE" ] || { echo "STOP: nothing to roll back"; exit 1; }
. "$STATE"
for f in $STDF; do replace_file "$BK/$f" "$CONFDIR/$f"; done
if [ "$PLAINDIR" = 1 ]; then rm "$DIR/bin"; mv "$OLDLINK" "$DIR/bin"; else ln -sfn "$OLDLINK" "$DIR/bin"; fi
echo "== restart"; restart_ircd
if running_on "$DIR/bin/solanum"; then mv "$STATE" "$STATE.rolledback"; echo "== ROLLED BACK. Check /MAP."
else echo "!! ircd NOT running after rollback: start it by hand (backup: $BK)"; exit 1; fi
