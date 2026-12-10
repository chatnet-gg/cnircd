# shared by node-upgrade.sh / node-downgrade.sh   (Linux and FreeBSD)
owner_of() { stat -c %U "$1" 2>/dev/null || stat -f %Su "$1"; }
# which binary a process is running: /proc on Linux, procstat on FreeBSD (no /proc there)
exe_of() { if [ -e "/proc/$1/exe" ]; then readlink -f "/proc/$1/exe"; else procstat -b "$1" 2>/dev/null | awk 'NR==2{print $NF}'; fi; }
MODE=${MODE:-systemd}; UNIT=${UNIT:-cnircd-leaf}; USER_UNIT=${USER_UNIT:-0}
if [ "$USER_UNIT" = 1 ]; then SC="systemctl --user"; SCR="systemctl --user"; elif [ "$(id -u)" = 0 ]; then SC="systemctl"; SCR="systemctl"; else SC="sudo systemctl"; SCR="systemctl"; fi
find_cron_pid() { ps axww -o pid= -o user= -o args= | awk -v u="$(id -un)" -v a="./bin/solanum -configfile $CONF" '$2==u { s=$0; sub(/^ *[0-9]+ +[^ ]+ +/, "", s); if (s==a) print $1 }'; }
restart_ircd() {
  if [ -n "${RESTART_CMD:-}" ]; then eval "$RESTART_CMD"; return 0; fi
  if [ "$MODE" != cron ]; then $SC restart "$UNIT" || true; return 0; fi
  local wd=0 pids ct="$HOME/crontab.upgrade-$(date +%s)"
  if crontab -l 2>/dev/null | grep -q 'ircd-watchdog\.sh'; then wd=1; crontab -l > "$ct"; sed 's#^\(.*ircd-watchdog\.sh.*\)$#\#PAUSED-BY-DEPLOY \1#' "$ct" | crontab -; fi
  pids=$(find_cron_pid)
  if [ "$(echo "$pids" | grep -c .)" -gt 1 ]; then [ $wd = 0 ] || crontab "$ct"; echo "STOP: more than one ircd matches ($pids)"; exit 1; fi
  if [ -n "$pids" ]; then kill -TERM "$pids"; sleep 3; fi
  ( cd "$DIR" && $(command -v setsid) nohup ./bin/solanum -configfile "$CONF" > "$DIR/logs/stdout.log" 2>&1 < /dev/null & )
  sleep 3; [ $wd = 0 ] || crontab "$ct"
}
running_on() {   # is the ircd process running exactly this binary (and still alive a bit later)?
  local want pid i
  want=$(readlink -f "$1")
  for i in 1 2 3 4 5 6 7 8 9 10 11 12; do
    sleep 5
    if [ -n "${PID_CMD:-}" ]; then pid=$(eval "$PID_CMD"); elif [ "$MODE" = cron ]; then pid=$(find_cron_pid | head -1); else pid=$($SCR show "$UNIT" -p MainPID --value 2>/dev/null || true); fi
    if [ -n "$pid" ] && [ "$pid" != 0 ] && [ "$(exe_of "$pid")" = "$want" ]; then
      sleep 5; [ "$(exe_of "$pid")" = "$want" ] && return 0
    fi
  done
  return 1
}
# new content, same owner and mode as the file it replaces, then an atomic rename.  replace_file <new> <live>
replace_file() { cp -p "$2" "$2.new" && cat "$1" > "$2.new" && mv -f "$2.new" "$2"; }
# the ircd refuses to run as root: version/conftest run as the owner of the install
ircd_user() { owner_of "$DIR/logs/"; }
as_ircd() { if [ "$(id -u)" = 0 ]; then ( cd / && runuser -u "$(ircd_user)" -- "$@" ); else "$@"; fi; }
