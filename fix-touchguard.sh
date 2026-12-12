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
TMPD="/data/local/tmp"
LOG="$MODDIR/touchguard.log"
OK=0

step_ok()    { echo "OK|$1|$2"; }
step_fixed() { echo "FIXED|$1|$2"; }
step_fail()  { echo "FAIL|$1|$2"; OK=1; }
step_info()  { echo "INFO|$1|$2"; }

# --- 1. touch input -------------------------------------------------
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
BIN_OK=0
if [ -x "$MODDIR/touchguard" ]; then
  OUT="$("$MODDIR/touchguard" 2>&1)"
  case "$OUT" in
    *usage:*excess-quarantine*) BIN_OK=1; step_ok "Filter binary" "touchguard runs and has the v3.14.3 features" ;;
    *usage:*) step_info "Filter binary" "Binary runs but is the old pre-pause build — trying to rebuild from source" ;;
    *) step_info "Filter binary" "Binary did not print a usage line — trying to rebuild from source" ;;
  esac
else
  step_info "Filter binary" "Binary missing — trying to build from source"
fi
if [ "$BIN_OK" = 0 ]; then
  if [ -x "$MODDIR/build.sh" ]; then
    if sh "$MODDIR/build.sh" >/dev/null 2>&1 && [ -x "$MODDIR/touchguard" ]; then
      OUT="$("$MODDIR/touchguard" 2>&1)"
      case "$OUT" in
        *usage:*) BIN_OK=1; step_fixed "Filter binary" "Rebuilt from source, binary now runs" ;;
        *) step_fail "Filter binary" "Build finished but the binary still does not run — see build.log" ;;
      esac
    else
      # Fall back to the bundled prebuilt binary if one is present.
      if [ -f "$MODDIR/prebuilt/touchguard-arm64" ]; then
        cp -f "$MODDIR/prebuilt/touchguard-arm64" "$MODDIR/touchguard" 2>/dev/null && chmod 755 "$MODDIR/touchguard"
        BIN_OK=1; step_fixed "Filter binary" "No compiler available — restored the bundled binary (works, without the newest features)"
      else
        step_fail "Filter binary" "No compiler and no bundled binary. In Termux: pkg install clang, then run this fix again."
      fi
    fi
  fi
fi

# --- 3. configs -----------------------------------------------------
for pair in "max_fingers.conf:2" "stale_ms.conf:30000" "stale_px.conf:15" "max_block_ms.conf:4000" "stale_pause_s.conf:3" "top_zone_pct.conf:15" "top_zone_stale_ms.conf:1500" "wake_grace_ms.conf:6000" "theme.conf:glass" "verbose_log.conf:0" "update_dismissed.conf:0"; do
  _f="${pair%%:*}"; _d="${pair##*:}"
  if [ ! -f "$MODDIR/$_f" ]; then echo "$_d" > "$MODDIR/$_f"; step_fixed "Settings" "Recreated missing $_f with default $_d"; fi
done
step_ok "Settings" "All config files present"

# --- 4. uinput ------------------------------------------------------
if [ -e /dev/uinput ]; then
  step_ok "Virtual touchscreen" "/dev/uinput is present"
else
  step_fail "Virtual touchscreen" "/dev/uinput is missing — this kernel/ROM does not expose uinput, TouchGuard cannot run here"
fi

# --- 5. duplicate supervisors, disable flag, start ------------------
rm -f "$TMPD/touchguard_disable"
touch "$MODDIR/enabled"
# Kill duplicate launch.sh loops, keep at most one.
SUP_COUNT="$(pgrep -f "$MODDIR/launch.sh" 2>/dev/null | wc -l | tr -d ' ')"
if [ -n "$SUP_COUNT" ] && [ "$SUP_COUNT" -gt 1 ]; then
  pgrep -f "$MODDIR/launch.sh" 2>/dev/null | tail -n +2 | xargs kill 2>/dev/null
  step_fixed "Supervisor" "Removed duplicate supervisor loops (was $SUP_COUNT)"
fi
# Is the daemon actually alive? Prefer the pidfile, fall back to /proc scan.
RUNNING=0
if [ -f "$TMPD/touchguard.pid" ]; then
  _pid="$(cat "$TMPD/touchguard.pid" 2>/dev/null | tr -d ' ')"
  if [ -n "$_pid" ] && [ -d "/proc/$_pid" ] && grep -q touchguard "/proc/$_pid/cmdline" 2>/dev/null; then RUNNING=1; fi
fi
if [ "$RUNNING" = 0 ]; then
  for _p in /proc/[0-9]*; do
    if grep -q touchguard "$_p/cmdline" 2>/dev/null; then RUNNING=1; break; fi
  done
fi
if [ "$RUNNING" = 1 ]; then
  step_ok "Filter running" "Daemon is running (pidfile / /proc check passed)"
else
  # Start it the same way service.sh / the WebUI does, detached + root cgroup.
  CG=""
  for c in /sys/fs/cgroup/cgroup.procs /dev/cg2_bpf/cgroup.procs; do [ -w "$c" ] && CG="$c" && break; done
  (
    if command -v setsid >/dev/null 2>&1; then setsid sh "$MODDIR/launch.sh" >/dev/null 2>&1 & else sh "$MODDIR/launch.sh" >/dev/null 2>&1 & fi
    CPID=$!
    [ -n "$CG" ] && echo "$CPID" > "$CG" 2>/dev/null
  )
  sleep 2
  if [ -f "$TMPD/touchguard.pid" ] && [ -d "/proc/$(cat "$TMPD/touchguard.pid" 2>/dev/null | tr -d ' ')" ]; then
    step_fixed "Filter running" "Daemon was not running — started it, pidfile now present"
  else
    step_fail "Filter running" "Daemon still not running after start — open Logs and check touchguard.log for EVIOCGRAB / uinput errors"
    OK=1
  fi
fi

# --- 6. log errors --------------------------------------------------
if [ -f "$LOG" ]; then
  if grep -q "EVIOCGRAB failed" "$LOG" 2>/dev/null; then
    step_info "Log check" "Log shows EVIOCGRAB failed — another process is holding the touchscreen, or a second TouchGuard is running"
  elif grep -q "not found among input devices" "$LOG" 2>/dev/null; then
    step_info "Log check" "Log shows the touchscreen was not found — detection above should have fixed the name, try again"
  else
    step_ok "Log check" "No EVIOCGRAB / not-found errors in the log"
  fi
fi

if [ "$OK" = 0 ]; then
  echo "RESULT|TouchGuard is ready|The filter is running on the detected touchscreen"
else
  echo "RESULT|TouchGuard needs attention|See the failed step above"
fi
exit "$OK"
