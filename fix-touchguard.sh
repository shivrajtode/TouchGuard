#!/system/bin/sh
# fix-touchguard.sh — Find & Fix TouchGuard, run from the WebUI "Fix
# TouchGuard" tab (or from Termux: su -c 'sh /data/adb/modules/touchguard/fix-touchguard.sh').
#
# Idempotent and safe to run repeatedly. It finds the touch input,
# checks everything TouchGuard needs to run, fixes what it can, and
# reports one line per step so the WebUI can render a checklist:
#   OK|Title|detail
#   FIXED|Title|what changed
#   FAIL|Title|what is still wrong / what to do next
#   INFO|Title|detail
# Exit 0 if the filter is running at the end, 1 otherwise.
MODDIR="$(cd "$(dirname "$0")" && pwd)"
TMPD="${TG_TMPDIR:-/data/local/tmp}"
SYS_INPUT="${TG_SYS_INPUT:-/sys/class/input}"
PROC_INPUT="${TG_PROC_INPUT:-/proc/bus/input/devices}"
LOG="$MODDIR/touchguard.log"
BIN="$MODDIR/touchguard"
OK=0
FAILED=""

PROGRESS="$MODDIR/fix-progress.txt"
MIRROR="$TMPD/touchguard-fix-progress.txt"
printf '' > "$PROGRESS"
if [ -L "$MIRROR" ] || ! printf '' 2>/dev/null > "$MIRROR"; then MIRROR=""; fi

progress() {
  printf '%s\n' "$1" >> "$PROGRESS"
  if [ -n "$MIRROR" ]; then printf '%s\n' "$1" 2>/dev/null >> "$MIRROR"; fi
}
step_run()   { progress "PCT|$1"; progress "STEP|run|$2"; }
step_ok()    { printf 'OK|%s|%s\n' "$1" "$2"; progress "STEP|ok|$1: $2"; }
step_fixed() { printf 'FIXED|%s|%s\n' "$1" "$2"; progress "STEP|fixed|$1: $2"; }
step_fail()  {
  printf 'FAIL|%s|%s\n' "$1" "$2"
  progress "STEP|fail|$1: $2"
  FAILED="${FAILED:+$FAILED, }$1"
  OK=1
}
step_info()  { printf 'INFO|%s|%s\n' "$1" "$2"; progress "STEP|info|$1: $2"; }

# --- 1. touch input -------------------------------------------------
step_run 0 "Detecting touch input"
CANDS=""
[ -x "$MODDIR/detect-touch.sh" ] && CANDS="$(sh "$MODDIR/detect-touch.sh" 2>/dev/null)"
if [ -z "$CANDS" ]; then
  step_fail "Touch input" "No touchscreen found by /proc + sysfs + getevent. Check that a touchscreen is present in /proc/bus/input/devices."
else
  BEST="$(echo "$CANDS" | head -n 1)"
  BNAME="$(echo "$BEST" | cut -d'|' -f3)"
  BNODE="$(echo "$BEST" | cut -d'|' -f2)"
  BTYPE="$(echo "$BEST" | cut -d'|' -f4)"
  echo "$CANDS" > "$MODDIR/touchguard.candidates"
  CUR=""
  [ -f "$MODDIR/touchguard.conf" ] && . "$MODDIR/touchguard.conf" 2>/dev/null; CUR="$TS_NAME"
  if [ "$CUR" = "$BNAME" ]; then
    step_ok "Touch input" "Found $BNAME on $BNODE (type $BTYPE)"
  else
    echo "TS_NAME=\"$BNAME\"" > "$MODDIR/touchguard.conf"
    step_fixed "Touch input" "Found $BNAME on $BNODE (type $BTYPE), was ${CUR:-UNKNOWN} — updated touchguard.conf"
  fi
fi

# --- 2. binary ------------------------------------------------------
step_run 20 "Checking the filter binary"
binary_works() {
  [ -x "$1" ] || return 1
  case "$("$1" 2>&1)" in
    *usage:*excess-quarantine*) return 0 ;;
    *usage:*) [ "$2" = touchguard-arm64-v313 ] ;;
    *) return 1 ;;
  esac
}

restore_binary() {
  if cp -f "$MODDIR/prebuilt/$1" "$BIN.new.$$" 2>/dev/null &&
     chmod 755 "$BIN.new.$$" 2>/dev/null && binary_works "$BIN.new.$$" "$1" &&
     mv -f "$BIN.new.$$" "$BIN" 2>/dev/null; then
    step_fixed "Filter binary" "Restored prebuilt/$1 and verified usage"
    return 0
  fi
  rm -f "$BIN.new.$$"
  return 1
}

ensure_binary() {
  if binary_works "$BIN" installed; then
    step_ok "Filter binary" "touchguard runs and supports excess-quarantine"
    return 0
  fi
  step_info "Filter binary" "Missing, outdated or broken — checking the bundled binary"
  restore_binary touchguard-arm64 && return 0
  if [ -f "$MODDIR/build.sh" ]; then
    step_info "Filter binary" "Bundled binary unavailable or invalid — trying a source build"
    if sh "$MODDIR/build.sh" >/dev/null 2>&1 && binary_works "$BIN" built; then
      step_fixed "Filter binary" "Rebuilt from source and verified usage"
      return 0
    fi
    step_info "Filter binary" "Build failed or produced an unusable binary — retrying bundled binaries"
    restore_binary touchguard-arm64 && return 0
  fi
  restore_binary touchguard-arm64-v313
}

BIN_OK=1
if ! ensure_binary; then
  BIN_OK=0
  step_fail "Filter binary" "No working binary after checking the build and both bundled copies — check build.log"
fi

# --- 3. configs -----------------------------------------------------
step_run 40 "Checking settings"
for pair in "max_fingers.conf:2" "stale_ms.conf:30000" "stale_px.conf:15" "max_block_ms.conf:4000" "stale_pause_s.conf:3" "top_zone_pct.conf:15" "top_zone_stale_ms.conf:1500" "wake_grace_ms.conf:6000" "theme.conf:expressive" "verbose_log.conf:0" "update_dismissed.conf:0"; do
  _f="${pair%%:*}"; _d="${pair##*:}"
  if [ ! -f "$MODDIR/$_f" ]; then echo "$_d" > "$MODDIR/$_f"; step_fixed "Settings" "Recreated missing $_f with default $_d"; fi
done
step_ok "Settings" "All config files present"

# --- 4. uinput ------------------------------------------------------
step_run 50 "Checking virtual touchscreen support"
if [ -e /dev/uinput ]; then
  step_ok "Virtual touchscreen" "/dev/uinput is present"
else
  step_fail "Virtual touchscreen" "/dev/uinput is missing — this kernel/ROM does not expose uinput, TouchGuard cannot run here"
fi

# --- 5. duplicate supervisors, disable flag, start ------------------
step_run 60 "Checking the filter supervisor"
rm -f "$TMPD/touchguard_disable"
touch "$MODDIR/enabled"
# Kill duplicate launch.sh loops, keep at most one.
SUP_PIDS="$(pgrep -f "^([^ ]*/)?sh $MODDIR/launch[.]sh$" 2>/dev/null)"
SUP_COUNT=0
for sup in $SUP_PIDS; do
  SUP_COUNT=$((SUP_COUNT + 1))
  if [ "$SUP_COUNT" -gt 1 ]; then kill "$sup" 2>/dev/null; fi
done
if [ "$SUP_COUNT" -gt 1 ]; then
  step_fixed "Supervisor" "Removed duplicate supervisor loops (was $SUP_COUNT)"
fi

# A stale pidfile may point to an unrelated process. v3.13 has no pidfile.
live_daemon() {
  case "$1" in ''|0|*[!0-9]*|"$$") return 1 ;; esac
  [ "$(cat "/proc/$1/comm" 2>/dev/null)" = touchguard ] &&
    grep -q '^State:[[:space:]]*[^[:space:]ZX]' "/proc/$1/status" 2>/dev/null &&
    kill -0 "$1" 2>/dev/null
}

daemon_pid() {
  _pid="$(cat "$TMPD/touchguard.pid" 2>/dev/null)"
  if live_daemon "$_pid"; then echo "$_pid"; return 0; fi
  for _pid in $(pgrep -x touchguard 2>/dev/null); do
    if live_daemon "$_pid"; then echo "$_pid"; return 0; fi
  done
  return 1
}

virtual_present() {
  grep -Fxq 'N: Name="TouchGuard Virtual Touchscreen"' "$PROC_INPUT" 2>/dev/null ||
    grep -Fxq 'TouchGuard Virtual Touchscreen' "$SYS_INPUT"/event*/device/name 2>/dev/null
}

INITIAL_PID="$(daemon_pid)"
if [ -z "$INITIAL_PID" ] && [ "$BIN_OK" = 1 ] && [ "$SUP_COUNT" = 0 ]; then
  step_run 70 "Starting the filter"
  # Start it the same way service.sh / the WebUI does, detached + root cgroup.
  CG=""
  for c in /sys/fs/cgroup/cgroup.procs /dev/cg2_bpf/cgroup.procs; do [ -w "$c" ] && CG="$c" && break; done
  (
    if command -v setsid >/dev/null 2>&1; then setsid sh "$MODDIR/launch.sh" >/dev/null 2>&1 & else sh "$MODDIR/launch.sh" >/dev/null 2>&1 & fi
    CPID=$!
    [ -n "$CG" ] && echo "$CPID" > "$CG" 2>/dev/null
  )
fi

step_run 80 "Verifying the daemon and virtual touchscreen"
# Allow time for uinput to register and for an existing supervisor to retry.
tries=0
while :; do
  PID="$(daemon_pid)"
  if [ -n "$PID" ] && virtual_present && live_daemon "$PID"; then
    if [ "$PID" = "$INITIAL_PID" ]; then
      step_ok "Filter running" "Daemon (PID $PID) and virtual touchscreen are active"
    else
      step_fixed "Filter running" "Started daemon (PID $PID) and verified the virtual touchscreen"
    fi
    break
  fi
  if [ "$tries" -ge 5 ] || [ "$BIN_OK" = 0 ]; then
    if [ -z "$PID" ] || ! live_daemon "$PID"; then
      step_fail "Filter running" "No live touchguard daemon — check touchguard.log for EVIOCGRAB or uinput errors"
    else
      step_fail "Virtual touchscreen" "Daemon (PID $PID) is running but TouchGuard Virtual Touchscreen was not found"
    fi
    break
  fi
  sleep 1
  tries=$((tries + 1))
done

# --- 6. log errors --------------------------------------------------
step_run 95 "Checking the filter log"
if [ -f "$LOG" ]; then
  if grep -q "EVIOCGRAB failed" "$LOG" 2>/dev/null; then
    step_info "Log check" "Log shows EVIOCGRAB failed — another process is holding the touchscreen, or a second TouchGuard is running"
  elif grep -q "not found among input devices" "$LOG" 2>/dev/null; then
    step_info "Log check" "Log shows the touchscreen was not found — detection above should have fixed the name, try again"
  else
    step_ok "Log check" "No EVIOCGRAB / not-found errors in the log"
  fi
fi

progress "PCT|100"
if [ "$OK" = 0 ]; then
  echo "RESULT|TouchGuard is ready|The filter is running on the detected touchscreen"
  progress "DONE|ready"
else
  echo "RESULT|TouchGuard needs attention|Failed steps: $FAILED"
  progress "DONE|needs-attention"
fi
exit "$OK"
