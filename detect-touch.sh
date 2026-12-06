#!/system/bin/sh
# detect-touch.sh — universal touchscreen detection for TouchGuard.
#
# Prints one candidate per line, best first:
#   score|/dev/input/eventN|Name|type
# type is B (has ABS_MT_SLOT), A (no SLOT, Type A), or S (single-touch
# only, ABS_X/Y without MT axes — listed last, never chosen as best).
#
# It does NOT depend on getevent alone. Primary source is
# /proc/bus/input/devices plus /sys/class/input/event*/device/{
# name,capabilities/abs,properties}. getevent -pl is only a fallback
# when that path finds nothing usable.
#
# Testable: override the sources with env vars
#   TG_PROC_INPUT=/path/to/input-devices TG_SYS_INPUT=/path/to/sys/class/input
#   TG_GETEVENT=/path/to/getevent   (empty string disables the fallback)
#
# Exit 0 even when nothing is found (empty output); callers must check
# for empty output, not for the exit code.
PROC_INPUT="${TG_PROC_INPUT:-/proc/bus/input/devices}"
SYS_INPUT="${TG_SYS_INPUT:-/sys/class/input}"
GETEVENT="${TG_GETEVENT:-getevent}"
OWN_NAME="TouchGuard Virtual Touchscreen"

PATTERNS="nvt novatek goodix synaptics focaltech fts ft5 ft8719 gt9 cyttsp atmel ilitek himax elan silead chipone melfas zinitix mtk-tpd st sec touchscreen touch_dev touchpanel touch"
EXCLUDE="stylus pen eraser fingerprint fpc gpio keyboard mouse hall sensor proximity uinput virtual"

# --- helpers -------------------------------------------------------
lower() { echo "$1" | tr 'A-Z' 'a-z'; }

is_excluded() {
  # $1 = lower-case name. Returns 0 (true) if it must never be a touchscreen.
  [ "$1" = "$(lower "$OWN_NAME")" ] && return 0
  for w in $EXCLUDE; do
    case "$1" in *"$w"*) return 0 ;; esac
  done
  return 1
}

name_score() {
  # $1 = lower-case name. 50 for a known driver name, 10 for a generic
  # "touch" word, 0 otherwise. Name alone never qualifies a device.
  for p in $PATTERNS; do
    case "$1" in *"$p"*) echo 50; return ;; esac
  done
  case "$1" in *touch*) echo 10; return ;; esac
  echo 0
}

# bit_is_set HEXVALUE BIT — shell arithmetic on a 64-bit hex mask.
# ABS codes are all < 64, so one 64-bit word is enough for the ABS mask.
bit_is_set() {
  _hex="$1"; _bit="$2"
  [ -z "$_hex" ] && return 1
  # Strip spaces/commas and a leading 0x prefix only. Do NOT delete
  # every '0' — that corrupts the hex value (bug found in testing).
  _hex="$(echo "$_hex" | tr -d ' ,')"
  case "$_hex" in 0x*|0X*) _hex="${_hex#0x}"; _hex="${_hex#0X}" ;; esac
  [ -z "$_hex" ] && return 1
  _v=$((0x$_hex)) 2>/dev/null || return 1
  _m=$((1 << _bit)) 2>/dev/null || return 1
  [ $(( _v & _m )) -ne 0 ]
}

# --- pass 1: sysfs + /proc ----------------------------------------
# Build a per-event score from sysfs first, then add /proc evidence
# (INPUT_PROP_DIRECT, handlers) where we can match by event number.
TMP_LIST="$(mktemp /data/local/tmp/tg-detect.XXXXXX 2>/dev/null || mktemp /tmp/tg-detect.XXXXXX)"
trap 'rm -f "$TMP_LIST"' EXIT INT TERM

for dev in "$SYS_INPUT"/event*; do
  [ -f "$dev/device/name" ] || continue
  EVNODE="/dev/input/$(basename "$dev")"
  NAME="$(cat "$dev/device/name" 2>/dev/null)"
  [ -z "$NAME" ] && continue
  LOWER="$(lower "$NAME")"
  is_excluded "$LOWER" && continue

  SCORE=0
  TYPE="S"
  # sysfs ABS bitmask: ABS_MT_SLOT=47, X=53, Y=54, TRACKING_ID=57
  ABS_HEX="$(cat "$dev/device/capabilities/abs" 2>/dev/null)"
  HAS_SLOT=0; HAS_X=0; HAS_Y=0; HAS_TID=0
  if bit_is_set "$ABS_HEX" 47; then HAS_SLOT=1; SCORE=$((SCORE + 30)); fi
  if bit_is_set "$ABS_HEX" 53; then HAS_X=1; SCORE=$((SCORE + 30)); fi
  if bit_is_set "$ABS_HEX" 54; then HAS_Y=1; SCORE=$((SCORE + 30)); fi
  if bit_is_set "$ABS_HEX" 57; then HAS_TID=1; SCORE=$((SCORE + 20)); fi
  # INPUT_PROP_DIRECT is bit 0 of properties.
  PROP_HEX="$(cat "$dev/device/properties" 2>/dev/null)"
  if bit_is_set "$PROP_HEX" 0; then SCORE=$((SCORE + 40)); fi
  # Single-touch fallback axes ABS_X=0 / ABS_Y=1.
  if bit_is_set "$ABS_HEX" 0 && bit_is_set "$ABS_HEX" 1; then SCORE=$((SCORE + 5)); fi

  SCORE=$((SCORE + $(name_score "$LOWER")))

  if [ "$HAS_X" = 1 ] && [ "$HAS_Y" = 1 ]; then
    if [ "$HAS_SLOT" = 1 ]; then TYPE="B"; else TYPE="A"; fi
  else
    # No MT position axes in sysfs: keep the entry only if the name
    # is a known touch driver — /proc may still show MT axes.
    [ "$SCORE" -lt 50 ] && continue
    TYPE="S"
  fi
  # A real touchscreen needs position axes; without them it is not
  # usable as the filter input, whatever its name says.
  [ "$HAS_X" = 0 ] || [ "$HAS_Y" = 0 ] && continue
  echo "$SCORE|$EVNODE|$NAME|$TYPE" >> "$TMP_LIST"
done

# --- pass 2: /proc/bus/input/devices -------------------------------
# Only adds evidence for devices already listed, plus devices whose
# sysfs ABS file was missing/empty. It never creates a candidate on
# name alone: a device needs MT position axes in /proc too.
if [ -f "$PROC_INPUT" ]; then
  _name=""; _handlers=""; _ev=""; _abs=""; _props=""
  _flush() {
    [ -z "$_name" ] || [ -z "$_handlers" ] && return
    _evnode=""
    for h in $_handlers; do
      case "$h" in event*) _evnode="/dev/input/$h" ;; esac
    done
    [ -z "$_evnode" ] && return
    _lower="$(lower "$_name")"
    is_excluded "$_lower" && return
    # Already scored from sysfs? Then /proc only confirms it.
    if grep -q "|$_evnode|" "$TMP_LIST" 2>/dev/null; then return; fi
    _hasx=0; _hasy=0; _hasslot=0
    bit_is_set "$_abs" 53 && _hasx=1
    bit_is_set "$_abs" 54 && _hasy=1
    bit_is_set "$_abs" 47 && _hasslot=1
    [ "$_hasx" = 0 ] || [ "$_hasy" = 0 ] && return
    _score=$(( $(name_score "$_lower") ))
    [ "$_hasslot" = 1 ] && _score=$((_score + 30))
    _score=$((_score + 30 + 30))
    bit_is_set "$_abs" 57 && _score=$((_score + 20))
    bit_is_set "$_props" 0 && _score=$((_score + 40))
    if [ "$_hasslot" = 1 ]; then _type="B"; else _type="A"; fi
    echo "$_score|$_evnode|$_name|$_type" >> "$TMP_LIST"
  }
  while IFS= read -r _line || [ -n "$_line" ]; do
    case "$_line" in
      "") _flush; _name=""; _handlers=""; _ev=""; _abs=""; _props="" ;;
      N:\ Name=*) _name="$(echo "$_line" | sed 's/^N: Name="//; s/"$//')" ;;
      H:\ Handlers=*) _handlers="$(echo "$_line" | sed 's/^H: Handlers=//')" ;;
      B:\ EV=*) _ev="$(echo "$_line" | sed 's/^B: EV=//')" ;;
      B:\ ABS=*) _abs="$(echo "$_line" | sed 's/^B: ABS=//')" ;;
      B:\ PROP=*) _props="$(echo "$_line" | sed 's/^B: PROP=//')" ;;
    esac
  done < "$PROC_INPUT"
  _flush
fi

# --- pass 3: getevent fallback, only if nothing usable so far ------
if [ ! -s "$TMP_LIST" ] && [ -n "$GETEVENT" ] && command -v "$GETEVENT" >/dev/null 2>&1; then
  for dev in "$SYS_INPUT"/event*; do
    [ -f "$dev/device/name" ] || continue
    EVNODE="/dev/input/$(basename "$dev")"
    NAME="$(cat "$dev/device/name" 2>/dev/null)"
    [ -z "$NAME" ] && continue
    LOWER="$(lower "$NAME")"
    is_excluded "$LOWER" && continue
    CAPS="$("$GETEVENT" -pl "$EVNODE" 2>/dev/null)"
    [ -z "$CAPS" ] && continue
    _hasx=0; _hasy=0; _hasslot=0
    echo "$CAPS" | grep -q ABS_MT_POSITION_X && _hasx=1
    echo "$CAPS" | grep -q ABS_MT_POSITION_Y && _hasy=1
    echo "$CAPS" | grep -q ABS_MT_SLOT && _hasslot=1
    [ "$_hasx" = 0 ] || [ "$_hasy" = 0 ] && continue
    _score=$(( $(name_score "$LOWER") + 30 + 30 ))
    [ "$_hasslot" = 1 ] && _score=$((_score + 30))
    if [ "$_hasslot" = 1 ]; then _type="B"; else _type="A"; fi
    echo "$_score|$EVNODE|$NAME|$_type" >> "$TMP_LIST"
  done
fi

[ ! -s "$TMP_LIST" ] && exit 0
# Best first. sort -n on the score field, reverse; ties keep sysfs order.
sort -t'|' -k1,1nr "$TMP_LIST" | awk -F'|' '!seen[$2]++'
