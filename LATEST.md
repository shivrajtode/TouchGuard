## v3.14.5: status shows the running filter, Material navigation bar

The filter could be running and blocking ghost fingers while
Home said it could not check the filter. Status reading is now
robust on every root manager: it reads the daemon's own status
file and verifies the process directly, ignores stray output,
and retries with a simpler check before ever giving up.
Counters and the started count now reflect reality.

The Material theme gets a proper Material navigation bar:
an opaque bar with one sliding pill indicator behind the
selected tab. No transparent rectangle blocks, no page
ghosting when switching tabs.

Plus everything in v3.14.4: self-healing binary, verified
Start and Find & Fix with live progress, limit selector that
stays put, Material Expressive default theme, ghost fingers
quarantined until they lift, universal pinch fix and
touchscreen detection. Ready arm64 binary included — just
flash and reboot, no Termux needed. Updating keeps your
on/off state and settings.
