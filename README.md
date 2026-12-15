<p align="center"><img src="logo.svg" width="128" alt="TouchGuard"></p>

# TouchGuard v3.14.5

**Stops phantom touches on your screen — without you feeling a thing.**

Sometimes an Android touchscreen reports touches that never actually
happened: several fingers appearing out of nowhere, or one spot that
gets stuck and won't let go, usually needing a reboot to clear.
TouchGuard catches these the instant they happen and quietly discards
them before your apps ever see them. Everything you actually do with
your own fingers — tapping, swiping, holding, pinch-zooming —
passes through exactly as normal, completely untouched.

No background service draining your battery, no accessibility
permission watching what you do. It works at the lowest level Android
has for touch input, filtering right there before anything else even
gets a chance to see the fake touches.

## What's new in v3.14.5

- **Status shows the running filter.** Robust status reading
  on every root manager, truthful counters and start count.
- **Material navigation bar.** Opaque bar, one sliding pill
  indicator, no transparent blocks or page ghosting.
- **Self-healing filter program.** If the binary ever goes
  missing or breaks, TouchGuard restores the bundled one by
  itself at start and in Find & Fix — no Termux, no reinstall.
- **Truthful status.** Start and Find & Fix verify the daemon
  and virtual touchscreen are really running before saying
  the filter started or is ready.
- **Find & Fix progress.** Live progress bar and checklist
  while it checks and repairs, ending with a clear result.
- **Limit selector stays put.** The saved limit is read back
  and verified; the display no longer jumps back to 2.
- **Material Expressive by default.** Tuned to the Material 3
  Expressive look; all five themes kept, saved choice preserved.
- **Ghost fingers stay blocked after your finger lifts.** At a
  limit of 1, extra fingers were blocked while your finger stayed
  down, but when you removed it, still-down ghost fingers came
  alive and touches kept coming and going. Now admission is
  decided at touch-down: excess fingers are quarantined until
  they themselves lift, while your next real finger is
  admitted and works even with ghosts still down. Your
  admitted fingers — including a pinch — are never interrupted.
- **Excess fingers blocked on touch-down.** At a limit of 1, a 2nd
  finger used to reach apps until it started moving. Now the newest
  excess finger is blocked on the very first frame — at every limit.
- **Updates keep your state.** If the filter was on, it stays
  on after updating and rebooting, with your finger limit and
  every setting preserved.
- **No Termux needed.** The zip includes a ready arm64 binary;
  just flash and reboot.
- **Pinch zoom fixed, for everyone.** At a limit of 2, pinch used to
  wander on all devices. The daemon was sending the wrong slot before
  forwarding a frame, splitting pinches, and dropping moves. Now it
  resyncs to the first slot, re-asserts the slot per event, never
  splits a frame, and only suppresses the newest excess fingers.
- **Fix TouchGuard tab.** One tap in the control panel finds your
  touchscreen, checks the binary, settings, supervisor and virtual
  touchscreen, fixes what it can, and starts the filter again.
- **Universal touchscreen detection.** Detection now scores every
  input device from `/proc` + sysfs, including Type A panels, with a
  candidate list the supervisor retries at boot.
- **Status that works on every ROM.** Home now reads a pidfile first,
  then `pgrep`, then the virtual device — no more "starts but UI
  says off". The WebUI is fast again, too.

## Features

- Blocks touch bursts above a limit you choose (1-5 fingers)
- Auto-hides a single contact that's been stuck far longer than any real
  touch would be — no reboot needed
- Pinch zoom passes through cleanly at your chosen limit
- Live status, finger-count control, Fix TouchGuard, and logs, all from
  a clean in-app control panel — no terminal needed for day-to-day use
- Five themes: Liquid Glass, Material Expressive, Dark, Light, or follow
  your system setting
- No noticeable delay added to normal touches

## Requirements

- A rooted Android device (arm64) with Magisk or a KernelSU-family
  manager (KernelSU, SukiSU, etc.)
- That's it — no Termux, no compiler, nothing else to install first

## Install

1. Download `TouchGuard-v3.14.5.zip` from
   [Releases](../../releases)
2. Flash it from your root manager's Modules tab, same as any other
   module
3. Reboot
4. Open TouchGuard from your manager's module list — that opens the
   built-in control panel

## How to use it

Open the control panel and pick the highest number of fingers you'd
ever use at once — most people pick 1 or 2. Make sure it shows the
filter running. That's the whole job: no daily maintenance, and
changing your mind later is one tap, no reboot.

## If anything ever goes wrong

First, open the **Fix TouchGuard** tab and tap **Find & Fix
TouchGuard**. It finds your touchscreen, checks the binary, settings,
supervisor and virtual touchscreen, fixes what it can, and starts the
filter again — no reboot needed in most cases.

If it still doesn't work after a reboot, run this in Termux with root:
```
su -c sh /data/adb/modules/touchguard/build.sh
```
then reboot and check again.

Full log is at `/data/adb/modules/touchguard/touchguard.log` if you ever
need it outside the control panel's own Logs tab.

## Turning it off

Instantly, no reboot:
```
su -c "touch /data/local/tmp/touchguard_disable"
```
Or just hit Stop in the control panel.

To stop it from starting at boot entirely:
```
su -c "rm /data/adb/modules/touchguard/enabled"
```

Reboot and hold **Volume Down** at the boot logo for Magisk Safe Mode —
that disables every module, including this one, no touch input needed.

TouchGuard's grab on the real screen and the virtual one it creates both
live on its own running process. If it crashes or the phone reboots, the
kernel automatically closes both, and normal touch comes back on its
own — there's no state it can leave your touchscreen in that survives
a reboot.

## How it actually works

It opens the real touchscreen's input device and takes exclusive control
of it (`EVIOCGRAB`) — the same low-level mechanism that stops Android's
own input system from reading it directly. In its place, it creates a
second, virtual touchscreen device and relays every real touch through
to it — except frames with more fingers than your chosen limit, which
get dropped, with a clean synthetic "fingers up" sent instead so Android
treats it as a normal release rather than a stuck touch.

## Full version history

See [CHANGELOG.md](CHANGELOG.md) for the complete, warts-and-all
development history — every bug found, the fixes that didn't actually
work, and why the ones that stuck did.

## Credits

Built by Shivraj ([@Shivraj_editx](https://t.me/Shivraj_editx)) for the
tulip (Redmi Note 6 Pro) modding community.
