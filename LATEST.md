## v3.14.2: excess fingers blocked on touch-down, not only while moving

At a limit of 1, a 2nd finger touched down and stayed — it reached
apps until it started moving, then flickered in and out. Same at
every limit: 3rd and 4th fingers at a limit of 2 did the same.

It was in the daemon, not in one driver: v3.14 waited 2 frames
before suppressing an excess finger, so a still finger sent no
further frame to trigger it, and it counted visible fingers
excluding already-suppressed slots, so suppression cleared
itself the next frame and re-applied. v3.14.2 suppresses the
newest excess finger on the very first over-limit frame, keeps
it suppressed until a finger actually lifts, and suppresses a
new excess finger even while another is already suppressed.
The oldest fingers — the ones already down — always keep passing.

Plus everything in v3.14.1: universal pinch fix, universal
touchscreen detection, a status that works on every ROM, and
the Fix TouchGuard tab.

Tested in a VM only (compile, synthetic excess-finger harness:
1-finger, 2nd down still, 2nd moving, 3rd/4th at limit 2,
slot reuse — all passed). NOT yet run on a real device — please
test the test field at limit 1 and 2 and report back.
