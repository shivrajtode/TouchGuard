## v3.14.1: same as v3.14, re-released immutable for KernelSU Modules listing. No code changes.

## v3.14: pinch zoom, detection and status — fixed for everyone, plus Fix TouchGuard

Pinch-zoom at a limit of 2 used to wander on all devices. It was not a
3rd ghost touch: the daemon sent the wrong slot before forwarding a
frame, split pinches with its own SYN in the middle, stalled on log
flushes, and dropped moves when uinput was briefly busy. v3.14 fixes
all of that, and only suppresses the newest excess fingers — the first
two keep working, and the filter resumes the moment the extra finger
lifts.

Touchscreen detection is now universal, from /proc + sysfs, with a
candidate list the supervisor retries at boot, including Type A panels
with no slot axis. The Home status no longer depends on pgrep or on
parsing /proc/<pid>/stat, so "starts but UI says off" should not
happen on any ROM.

New in the WebUI: a **Fix TouchGuard** tab. One tap finds your
touchscreen, checks the binary, settings, supervisor and virtual
touchscreen, fixes what it can, and starts the filter again.

Tested in a VM only (compile, shell syntax, synthetic detection
fixtures, slot logic traced). NOT yet run on a real device — please
test pinch, Start/Stop, and the Fix tab, and report back.
