#!/usr/bin/env bash
# One-time install of the update agent on a server. Run as the user that runs the ircd. Dry run unless --apply.
set -euo pipefail
usage() { cat <<'U'
install-node.sh --ircd-dir DIR --coordinator SERVER --signers FILE --seq N --restart HOW [options] [--apply]
  --ircd-dir DIR        the live install (has bin/ etc/ logs/ var/)
  --coordinator NAME    server name where UPDATE START is run
  --signers FILE        allowed_signers with the public release keys
  --seq N               sequence number of the release running now (nothing older or equal gets installed)
  --restart HOW         systemd:UNIT | userunit:UNIT | cron | pm2:NAME
  --conf FILE           ircd.conf if it is not DIR/etc-live/ircd.conf
  --base-url URL        where releases are published (default https://www.chatnet.gg/cnircd)
  --jobs N              parallel compile jobs (default 1)
  --no-std              the conf does not include the chatnet-*.conf standard
U
exit 2; }
DIR= COORD= SIGNERS= SEQ= HOW= CONF= URL=https://www.chatnet.gg/cnircd JOBS=1 NOSTD=0 APPLY=0
while [ $# -gt 0 ]; do case $1 in
  --ircd-dir) DIR=$2; shift 2 ;; --coordinator) COORD=$2; shift 2 ;; --signers) SIGNERS=$2; shift 2 ;;
  --seq) SEQ=$2; shift 2 ;; --restart) HOW=$2; shift 2 ;; --conf) CONF=$2; shift 2 ;; --base-url) URL=$2; shift 2 ;;
  --jobs) JOBS=$2; shift 2 ;; --no-std) NOSTD=1; shift ;; --apply) APPLY=1; shift ;; *) usage ;;
esac; done
[ -n "$DIR" ] && [ -n "$COORD" ] && [ -n "$SIGNERS" ] && [ -n "$SEQ" ] && [ -n "$HOW" ] || usage
stop() { echo "STOP: $*"; exit 1; }
[ "$(id -u)" != 0 ] || stop "run this as the ircd user, not root"
CONF=${CONF:-$DIR/etc-live/ircd.conf}; CONFDIR=$(dirname "$CONF")
HERE=$(cd "$(dirname "$0")" && pwd); BASE=$HOME/cn-update; CRONTAB=${CRONTAB:-crontab}
[ -e "$DIR/bin/solanum" ] || stop "no ircd in $DIR/bin"
[ -f "$CONF" ] || stop "$CONF not found"
[ -d "$DIR/logs" ] && [ -d "$DIR/var" ] && [ -d "$DIR/etc" ] || stop "$DIR needs etc/ logs/ var/"
grep -q '^release@chatnet.gg ssh-' "$SIGNERS" || stop "$SIGNERS has no release keys"
! grep -q 'PRIVATE KEY' "$SIGNERS" || stop "$SIGNERS contains a PRIVATE key: wrong file"
case $SEQ in ''|*[!0-9]*) stop "--seq must be a number" ;; esac
for t in python3 ssh-keygen bash meson ninja pkg-config sha256sum "$CRONTAB"; do command -v "$t" >/dev/null || stop "missing $t"; done
python3 -c 'import sys; sys.exit(sys.version_info < (3, 8))' || stop "python3 is older than 3.8"

extra=
case $HOW in
  systemd:*) unit=${HOW#*:}; extra="UNIT=$unit"
             sudo -n -l systemctl restart "$unit" >/dev/null 2>&1 || stop "this user cannot restart $unit without a password. As root, add:
  $(id -un) ALL=(root) NOPASSWD: $(command -v systemctl) restart $unit" ;;
  userunit:*) extra="UNIT=${HOW#*:}
USER_UNIT=1
XDG_RUNTIME_DIR=/run/user/$(id -u)" ;;
  cron) extra="MODE=cron
CONF=$CONF" ;;
  pm2:*) name=${HOW#*:}; command -v pm2 >/dev/null || stop "pm2 not in PATH"
         extra="RESTART_CMD=$(command -v pm2) restart $name
PID_CMD=$(command -v pm2) pid $name" ;;
  *) usage ;;
esac
case $HOW in cron) ;; *) extra="$extra
CONF=$CONF" ;; esac
[ $NOSTD = 0 ] || extra="$extra
NO_STD=1"

agent_conf="base_url=$URL
ircd_dir=$DIR
state_dir=$BASE/spool
allowed_signers=$BASE/allowed_signers
scripts_dir=$BASE
heartbeat=$BASE/spool/heartbeat
jobs=$JOBS
REL_DIR=$BASE/releases
SRC_DIR=$BASE/src
LOCAL_MODULES_DIR=$BASE/local-modules
$extra"
update_conf="spool $BASE/spool
coordinator $COORD"
cron_line="* * * * * PATH=$PATH python3 $BASE/cn-update-agent $BASE/agent.conf serve >>$BASE/agent.log 2>&1 # cn-update-agent"

echo "== everything the update needs lives in $BASE: the agent and its scripts, releases/ (built versions), src/ (their sources), local-modules/ (see README), spool/"
echo "== agent.conf:"; echo "$agent_conf" | sed 's/^/   /'
echo "== $CONFDIR/update.conf$([ -f "$CONFDIR/update.conf" ] && echo ' (exists: kept)'):"; echo "$update_conf" | sed 's/^/   /'
echo "== crontab line:"; echo "   $cron_line"
echo "== the ircd must load extensions/cn_update, and opers who upgrade need the privilege oper:update"
[ $APPLY = 1 ] || { echo "== DRY RUN: nothing changed. Add --apply."; exit 0; }

umask 077
mkdir -p "$BASE/spool" "$BASE/releases" "$BASE/src" "$BASE/local-modules"
cp "$HERE/cn-update-agent" "$HERE"/node-*.sh "$BASE/"; chmod 700 "$BASE/cn-update-agent" "$BASE"/node-*.sh
cp "$SIGNERS" "$BASE/allowed_signers"
echo "$agent_conf" > "$BASE/agent.conf"
[ -f "$BASE/spool/installed_seq" ] || echo "$SEQ" > "$BASE/spool/installed_seq"
[ -f "$CONFDIR/update.conf" ] || echo "$update_conf" > "$CONFDIR/update.conf"
old=$("$CRONTAB" -l 2>/dev/null || true)
printf '%s\n' "$(printf '%s\n' "$old" | grep -v '# cn-update-agent$' || true)" "$cron_line" | sed '/./,$!d' | "$CRONTAB" -
echo "== installed. Upgrades are OFF until an oper types UPDATE ON."
