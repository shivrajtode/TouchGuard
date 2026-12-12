## v3.14.3: ghost fingers stay blocked after your finger lifts

At a limit of 1, TouchGuard blocked every extra finger perfectly
while your real finger stayed on the screen — but the moment you
removed your finger, touches started coming and going on their
own, tapping around the screen with nobody touching it.

The daemon decided which fingers were excess from scratch every
frame, and cleared the block as soon as the count fell back to
the limit. So when the real finger lifted first, a ghost finger
that was still down was promoted to "the 1 allowed finger": its
touch-down had been dropped, but its next move reached apps as a
brand-new touch. New fingers arriving during the burst were
admitted the same way.

v3.14.3 decides once, at touch-down. The first fingers up to
your limit are admitted and keep passing — a pinch is never
interrupted. Every later finger is quarantined for its whole
contact and is never promoted. Your real touch is never
blocked by ghosts: as soon as your finger lifts, your next
real finger is admitted and works while the quarantined
ghosts stay blocked until they lift. The
virtual touchscreen's touch button is now driven by admitted
fingers only, so a still-down ghost cannot hold it on either.

Updating also keeps your on/off state and every setting:
if the filter was on, it stays on after the update and
reboot — no need to open the WebUI and turn it on again.

The zip includes a ready arm64 binary — no Termux or compiler
needed. Just flash and reboot.

Plus everything in v3.14.2: excess fingers blocked on touch-down,
universal pinch fix, universal touchscreen detection, a status
that works on every ROM, and the Fix TouchGuard tab.
