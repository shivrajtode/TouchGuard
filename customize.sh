#!/system/bin/sh
# TouchGuard installer. Silent on a normal successful install -- only
# prints anything if something actually needs your attention.

# Preserve the previous install's state across an update.
#
# The on/off state (the "enabled" flag service.sh checks at boot)
# and every setting live inside the module folder. An update is
# extracted into a fresh folder (modules_update/touchguard) and
# the old folder is replaced at reboot, so without this copy an
# update silently turned the filter fully off and reset every
# setting to defaults -- the user had to open the WebUI and turn
# it on again after every update. Copy the state files from the
# old module folder into the new one before anything writes
# defaults. A fresh install has no old folder, so it still
# starts off until the user turns it on in the WebUI, and an
# update of a filter that was off stays off (no "enabled" file
# to copy). The manager-level "disable" flag is preserved the
# same way; "remove" deliberately is not.
OLD_MODPATH=""
case "$MODPATH" in
  */modules_update/*)
    OLD_MODPATH="$(dirname "$(dirname "$MODPATH")")/modules/$(basename "$MODPATH")"
    ;;
esac
if [ -z "$OLD_MODPATH" ] || [ ! -d "$OLD_MODPATH" ]; then
  if [ -d "/data/adb/modules/touchguard" ] && [ "/data/adb/modules/touchguard" != "$MODPATH" ]; then
    OLD_MODPATH="/data/adb/modules/touchguard"
  fi
fi
PRESERVED_STATE=0
if [ -n "$OLD_MODPATH" ] && [ -d "$OLD_MODPATH" ] && [ "$OLD_MODPATH" != "$MODPATH" ]; then
  for f in enabled disable \
           max_fingers.conf stale_ms.conf stale_px.conf \
           max_block_ms.conf stale_pause_s.conf top_zone_pct.conf \
           top_zone_stale_ms.conf wake_grace_ms.conf theme.conf \
           verbose_log.conf update_dismissed.conf; do
    if [ -f "$OLD_MODPATH/$f" ]; then
      cp -f "$OLD_MODPATH/$f" "$MODPATH/$f" 2>/dev/null && PRESERVED_STATE=1
    fi
  done
  if [ "$PRESERVED_STATE" = "1" ]; then
    if [ -f "$MODPATH/enabled" ]; then
      ui_print "TouchGuard: update kept your settings — filter stays ON."
    else
      ui_print "TouchGuard: update kept your settings — filter stays OFF."
    fi
  fi
fi

# v3.14: universal detection lives in detect-touch.sh — /proc + sysfs
# scoring, not a hard-coded name list and not getevent alone. It prints
# best-first lines "score|/dev/input/eventN|Name|type". Keep the whole
# candidate list so launch.sh / fix-touchguard.sh can retry the next
# candidate at boot instead of giving up on one name.
FOUND_NAME=""
CANDIDATES=""
if [ -x "$MODPATH/detect-touch.sh" ]; then
  CANDIDATES="$(sh "$MODPATH/detect-touch.sh" 2>/dev/null)"
fi
if [ -n "$CANDIDATES" ]; then
  echo "$CANDIDATES" > "$MODPATH/touchguard.candidates"
  FOUND_NAME="$(echo "$CANDIDATES" | head -n 1 | cut -d'|' -f3)"
fi

if [ -z "$FOUND_NAME" ]; then
  ui_print "TouchGuard: could not auto-detect a touchscreen device."
  ui_print "  Open the Fix TouchGuard tab in the WebUI — it re-runs"
  ui_print "  detection and repairs this, or set TS_NAME in"
  ui_print "  $MODPATH/touchguard.conf by hand."
  FOUND_NAME="UNKNOWN"
fi

if [ "$FOUND_NAME" = "UNKNOWN" ] && [ -n "$OLD_MODPATH" ] && [ -f "$OLD_MODPATH/touchguard.conf" ]; then
  # Re-detection found nothing this time, but the previous install
  # already knew its touchscreen -- keep that instead of UNKNOWN.
  cp -f "$OLD_MODPATH/touchguard.conf" "$MODPATH/touchguard.conf"
  [ -f "$OLD_MODPATH/touchguard.candidates" ] && cp -f "$OLD_MODPATH/touchguard.candidates" "$MODPATH/touchguard.candidates"
  ui_print "TouchGuard: kept the touchscreen from your previous install."
else
  echo "TS_NAME=\"$FOUND_NAME\"" > "$MODPATH/touchguard.conf"
fi

# Precompiled binary first (when one is bundled in the zip) -- no compiler
# needed at all for the common case. touchguard.c hardcodes nothing
# device-specific (touchscreen path and axis ranges are both figured out
# at runtime), and the ioctl/libc surface it uses is stable across arm64
# Android devices, so one build covers effectively all of them. Verified
# before being trusted: running it with no arguments is a safe no-op that
# prints a usage line if the binary is valid for this device's
# architecture, or fails immediately (wrong ABI, corrupted file) if not --
# either way this costs nothing and can't leave a broken binary in place.
#
# The usage line also lists the daemon's feature markers. A bundled binary that
# runs fine but lacks "excess-quarantine" is older than v3.14.3: it is set
# aside, a fresh build from source is preferred when a compiler is already
# there, and the old binary is put back if not. So an upgrade can never
# leave a device without a working filter — but the old binary has the
# v3.14 excess bug (extra fingers leak through on touch-down) and, for
# v3.13, no pinch fix and no pidfile.
PREBUILT_OK=0
PREBUILT_OLD=0
if [ -f "$MODPATH/prebuilt/touchguard-arm64" ] && [ "$(uname -m)" = "aarch64" ]; then
  cp -f "$MODPATH/prebuilt/touchguard-arm64" "$MODPATH/touchguard"
  chmod 755 "$MODPATH/touchguard"
  PB_OUT="$("$MODPATH/touchguard" 2>&1)"
  case "$PB_OUT" in
    *usage:*excess-quarantine*)
      PREBUILT_OK=1 ;;
    *usage:*)
      PREBUILT_OLD=1
      mv -f "$MODPATH/touchguard" "$MODPATH/touchguard.bundled" ;;
    *)
      # Binary would not run at all on this device (wrong libc/linker,
      # corrupted file, etc.) — set it aside, try a source build, and
      # fall back to the old working binary below if that fails.
      PREBUILT_OLD=1
      mv -f "$MODPATH/touchguard" "$MODPATH/touchguard.bundled" ;;
  esac
fi

if [ "$PREBUILT_OK" = "0" ]; then
  # No usable precompiled binary for this device -- compile from source.
  # If Termux is present but clang isn't installed yet, try installing it
  # automatically instead of requiring a manual `pkg install clang` step.
  TERMUX_PREFIX="/data/data/com.termux/files/usr"
  # (Not for an old-but-working bundled binary: that isn't worth a big download.)
  if [ "$PREBUILT_OLD" = "0" ] && [ ! -x "$TERMUX_PREFIX/bin/clang" ] && [ -x "$TERMUX_PREFIX/bin/apt" ]; then
    HOME="/data/data/com.termux/files/home" \
    PREFIX="$TERMUX_PREFIX" \
    PATH="$TERMUX_PREFIX/bin:$PATH" \
    LD_LIBRARY_PATH="$TERMUX_PREFIX/lib" \
    "$TERMUX_PREFIX/bin/apt" install -y clang >/dev/null 2>&1
  fi

  CC=""
  for c in \
    /data/data/com.termux/files/usr/bin/clang \
    /data/data/com.termux/files/usr/bin/gcc \
    clang cc gcc
  do
    if [ -x "$c" ]; then CC="$c"; break; fi
    if command -v "$c" >/dev/null 2>&1; then CC="$c"; break; fi
  done

  if [ -n "$CC" ]; then
    if "$CC" -O2 -o "$MODPATH/touchguard" "$MODPATH/touchguard.c" 2>"$MODPATH/build.log"; then
      chmod 755 "$MODPATH/touchguard"
    else
      ui_print "TouchGuard: build FAILED -- see build.log in the module folder."
      ui_print "  Fix: from Termux run su -c 'sh $MODPATH/build.sh'"
    fi
  elif [ "$PREBUILT_OLD" = "0" ]; then
    ui_print "TouchGuard: no precompiled binary for this device, and no C"
    ui_print "  compiler found either. From Termux: pkg install clang"
    ui_print "  then: su -c 'sh $MODPATH/build.sh'"
  fi
fi

# A freshly built binary replaces the old bundled one; otherwise the old one
# goes back, so the filter always works.
if [ -f "$MODPATH/touchguard.bundled" ]; then
  if [ -x "$MODPATH/touchguard" ]; then
    rm -f "$MODPATH/touchguard.bundled"
  else
    # Only restore the set-aside binary if it actually runs — a
    # binary that would not run at all is worse than no binary.
    if "$MODPATH/touchguard.bundled" 2>&1 | grep -q "usage:"; then
      mv -f "$MODPATH/touchguard.bundled" "$MODPATH/touchguard"
      chmod 755 "$MODPATH/touchguard"
      ui_print "TouchGuard: using the bundled binary. It works, but it can't do the"
      ui_print "  stuck-touch pause yet. To enable that: su -c 'sh $MODPATH/build.sh'"
    else
      rm -f "$MODPATH/touchguard.bundled"
    fi
  fi
fi

# Last resort: if there is still no working binary at all, use the old
# v3.13 binary kept in the zip (prebuilt/touchguard-arm64-v313). It is
# known to run on Android — no Termux, no compiler needed. It works,
# just without the newest fixes, so the user is never left with
# no filter at all.
if [ ! -x "$MODPATH/touchguard" ] && [ -f "$MODPATH/prebuilt/touchguard-arm64-v313" ]; then
  cp -f "$MODPATH/prebuilt/touchguard-arm64-v313" "$MODPATH/touchguard"
  chmod 755 "$MODPATH/touchguard"
  ui_print "TouchGuard: using the old bundled binary as a fallback."
  ui_print "  To get the newest fix: from Termux run su -c 'sh $MODPATH/build.sh'"
fi

chmod 755 "$MODPATH/build.sh" "$MODPATH/launch.sh" "$MODPATH/service.sh" "$MODPATH/uninstall.sh" "$MODPATH/detect-touch.sh" "$MODPATH/fix-touchguard.sh" 2>/dev/null
chmod -R 755 "$MODPATH/webroot" 2>/dev/null

[ -f "$MODPATH/max_fingers.conf" ]  || echo "2"    > "$MODPATH/max_fingers.conf"
[ -f "$MODPATH/stale_ms.conf" ]     || echo "30000" > "$MODPATH/stale_ms.conf"
[ -f "$MODPATH/stale_px.conf" ]     || echo "15"   > "$MODPATH/stale_px.conf"
[ -f "$MODPATH/max_block_ms.conf" ] || echo "4000" > "$MODPATH/max_block_ms.conf"
[ -f "$MODPATH/stale_pause_s.conf" ] || echo "3"    > "$MODPATH/stale_pause_s.conf"
[ -f "$MODPATH/top_zone_pct.conf" ]      || echo "15"   > "$MODPATH/top_zone_pct.conf"
[ -f "$MODPATH/top_zone_stale_ms.conf" ] || echo "1500" > "$MODPATH/top_zone_stale_ms.conf"
[ -f "$MODPATH/wake_grace_ms.conf" ]     || echo "6000" > "$MODPATH/wake_grace_ms.conf"
[ -f "$MODPATH/theme.conf" ]             || echo "expressive" > "$MODPATH/theme.conf"
[ -f "$MODPATH/verbose_log.conf" ]       || echo "0" > "$MODPATH/verbose_log.conf"
[ -f "$MODPATH/update_dismissed.conf" ]  || echo "0" > "$MODPATH/update_dismissed.conf"

# Post-install message. Version is read from module.prop rather than
# hardcoded here -- this file drifting out of sync with module.prop is
# exactly what caused the WebUI to show a stale version number before.
TG_VERSION="$(grep '^version=' "$MODPATH/module.prop" | cut -d= -f2)"
ui_print ""
ui_print "╔════════════════════════════════════════════════════════════════╗"
ui_print "║              TouchGuard $TG_VERSION Installed                            ║"
ui_print "╠════════════════════════════════════════════════════════════════╣"
ui_print "║                                                                ║"
ui_print "║ ✓ No Termux/compiler needed for a fresh install               ║"
ui_print "║ ✓ Auto-recovers if the touch driver doesn't resume cleanly     ║"
ui_print "║ ✓ Survives the manager app being killed in the background      ║"
ui_print "║                                                                ║"
ui_print "║ Module by: Shivraj (@Shivraj_editx)                            ║"
ui_print "║ Updates & support: https://t.me/touchguard_shivrajtode         ║"
ui_print "║                                                                ║"
ui_print "║ Open TouchGuard in KSU manager to view the live log viewer     ║"
ui_print "║ and control the filter daemon without rebooting.              ║"
ui_print "║                                                                ║"
ui_print "╚════════════════════════════════════════════════════════════════╝"
ui_print ""

# Auto-open Telegram a few seconds after flashing finishes. Backgrounded
# and delayed so it doesn't fight the flasher's own UI while it's still
# showing progress -- fires once the manager app would reasonably have
# returned control to you. This depends on `am` working from a root shell
# outside a normal app context, which generally works on a booted device
# but isn't a fully guaranteed path across every ROM/manager combination --
# the same link is always available in the WebUI as a manual fallback.
(sleep 4; am start -a android.intent.action.VIEW -d "https://t.me/touchguard_shivrajtode" >/dev/null 2>&1) &
