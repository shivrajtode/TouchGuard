#!/system/bin/sh
# Resolves the touchscreen's current /dev/input/eventN (numbers can shift
# between boots) and supervises the daemon, restarting it if it exits,
# until the disable flag shows up.
#
# v3.14: if TS_NAME is UNKNOWN / missing / not found, re-run
# detect-touch.sh and try candidates in score order, instead of exiting
# permanently. The supervisor writes its pid to
# /data/local/tmp/touchguard-supervisor.pid; the daemon writes its own
# pid + status file, which is what the WebUI reads.
#
# Exit code 75 from the daemon means "I stopped on purpose because a touch was
# stuck": the filter stays off for the configured number of seconds
# (stale_pause_s.conf, default 3) and then starts again. Any other exit is a
# normal restart after 2 s. TG_TMPDIR / TG_SYS_INPUT exist only so this script
# can be tested off a phone; the defaults are the real paths.
MODDIR="$(cd "$(dirname "$0")" && pwd)"
CONF="$MODDIR/touchguard.conf"
BIN="$MODDIR/touchguard"
LOG="$MODDIR/touchguard.log"
TMPD="${TG_TMPDIR:-/data/local/tmp}"
SYS_INPUT="${TG_SYS_INPUT:-/sys/class/input}"
DISABLE_FLAG="$TMPD/touchguard_disable"
PAUSED_FLAG="$TMPD/touchguard_paused"
SUP_PID_FILE="$TMPD/touchguard-supervisor.pid"

echo $$ > "$SUP_PID_FILE" 2>/dev/null

# Tell the OOM killer to never touch this process, regardless of what app
# forked it or what cgroup it's in -- oom_score_adj is a completely separate
# mechanism from the cgroup migration done elsewhere. Written once, here,
# before anything is forked: children inherit the parent's oom_score_adj at
# fork() time, so this protects every daemon restart for the supervisor's
# whole lifetime, not just this one process.
echo -1000 > /proc/$$/oom_score_adj 2>/dev/null

: > "$LOG"
rm -f "$PAUSED_FLAG"

binary_works() {
  [ -x "$1" ] || return 1
  # No arguments prints usage on stderr and exits nonzero. Only v3.13
  # is expected to lack the current feature marker.
  case "$("$1" 2>&1)" in
    *usage:*excess-quarantine*) return 0 ;;
    *usage:*) [ "$2" = touchguard-arm64-v313 ] ;;
    *) return 1 ;;
  esac
}

restore_binary() {
  echo "$(date): touchguard missing, not executable or missing excess-quarantine usage; checking bundled binaries" >> "$LOG"
  for candidate in touchguard-arm64 touchguard-arm64-v313; do
    # Check the copy before replacing a possibly running executable.
    if cp -f "$MODDIR/prebuilt/$candidate" "$BIN.new.$$" 2>> "$LOG" &&
       chmod 755 "$BIN.new.$$" 2>> "$LOG" && binary_works "$BIN.new.$$" "$candidate" &&
       mv -f "$BIN.new.$$" "$BIN" 2>> "$LOG"; then
      echo "$(date): restored touchguard from prebuilt/$candidate (usage verified)" >> "$LOG"
      return 0
    fi
    echo "$(date): prebuilt/$candidate unavailable, copy failed or usage check failed" >> "$LOG"
    rm -f "$BIN.new.$$"
  done
  return 1
}

if ! binary_works "$BIN" installed && ! restore_binary; then
  echo "$(date): cannot start touchguard: no working bundled binary found" >> "$LOG"
  rm -f "$SUP_PID_FILE"
  exit 1
fi

# Resolve the touchscreen by name, or by re-running detection.
# Prints the event node to try first, or empty.
resolve_evdev() {
  _name="$1"
  if [ -n "$_name" ] && [ "$_name" != "UNKNOWN" ]; then
    for n in "$SYS_INPUT"/event*; do
      NAME="$(cat "$n/device/name" 2>/dev/null)"
      if [ "$NAME" = "$_name" ]; then
        echo "/dev/input/$(basename "$n")"
        return 0
      fi
    done
  fi
  # Name did not match anything live: re-detect and take the best candidate.
  if [ -x "$MODDIR/detect-touch.sh" ]; then
    _cands="$(sh "$MODDIR/detect-touch.sh" 2>/dev/null)"
    if [ -n "$_cands" ]; then
      echo "$_cands" > "$MODDIR/touchguard.candidates"
      _best="$(echo "$_cands" | head -n 1)"
      _bname="$(echo "$_best" | cut -d'|' -f3)"
      _bnode="$(echo "$_best" | cut -d'|' -f2)"
      if [ -n "$_bname" ]; then
        echo "TS_NAME=\"$_bname\"" > "$CONF"
        echo "$_bnode"
        return 0
      fi
    fi
  fi
  return 1
}

# All candidate nodes, best first, for the supervisor to try in order.
candidate_nodes() {
  if [ -x "$MODDIR/detect-touch.sh" ]; then
    sh "$MODDIR/detect-touch.sh" 2>/dev/null | cut -d'|' -f2
  fi
}

TS_NAME=""
[ -f "$CONF" ] && . "$CONF"

while [ ! -f "$DISABLE_FLAG" ]; do
  EVDEV="$(resolve_evdev "$TS_NAME")"
  # If the named device is gone but other candidates exist, try them too.
  if [ -z "$EVDEV" ]; then
    for _cand in $(candidate_nodes); do
      [ -e "$_cand" ] && EVDEV="$_cand" && break
    done
  fi

  if [ -z "$EVDEV" ]; then
    echo "$(date): no touchscreen found among input devices, retrying detection in 5s" >> "$LOG"
    sleep 5
    continue
  fi
  # Refresh TS_NAME from the node we are about to use, so a later
  # resolve does not keep looking for a stale name.
  _live_name="$(cat "$SYS_INPUT/$(basename "$EVDEV")/device/name" 2>/dev/null)"
  if [ -n "$_live_name" ]; then
    TS_NAME="$_live_name"
    echo "TS_NAME=\"$_live_name\"" > "$CONF"
  fi

  echo "$(date): starting touchguard on $EVDEV" >> "$LOG"
  "$BIN" "$EVDEV" >> "$LOG" 2>&1
  RC=$?
  if [ "$RC" -eq 75 ]; then
    PAUSE_S="$(cat "$MODDIR/stale_pause_s.conf" 2>/dev/null)"
    case "$PAUSE_S" in ''|*[!0-9]*|?????*) PAUSE_S=3 ;; esac
    PAUSE_S=$(expr "$PAUSE_S" + 0)
    [ "$PAUSE_S" -lt 1 ] && PAUSE_S=1
    [ "$PAUSE_S" -gt 30 ] && PAUSE_S=3
    : > "$PAUSED_FLAG"
    echo "$(date): stuck touch, filter paused for ${PAUSE_S}s, restarting after that" >> "$LOG"
    i=0
    while [ "$i" -lt "$PAUSE_S" ] && [ ! -f "$DISABLE_FLAG" ]; do sleep 1; i=$((i + 1)); done
    rm -f "$PAUSED_FLAG"
  else
    echo "$(date): daemon exited, restarting in 2s" >> "$LOG"
    sleep 2
  fi
done

rm -f "$PAUSED_FLAG" "$SUP_PID_FILE"

echo "$(date): disable flag found, stopping supervisor" >> "$LOG"
