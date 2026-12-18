# Done checklist

Written against Spec revision: 2 (2026-12-18).

## 1. The runner

- [ ] `python -B helpers/board_conformance.py --interactive` on your board prints `Level 1: PASS`
  and exits `0`.
- [ ] Every level-1 MUST named in `(n level-1 MUST not checked: ...)`, if any, is explained in
  your report: the runner prints why each could not be checked.
- [ ] No spec section was changed, no check skipped, to get there.

## 2. The tablet

Your board plus one of our reference boards, as in [test-setup.md](test-setup.md), section 6.
Protocol trace on, the logcat filter running.

- [ ] Pairing: the tablet pairs with your board and connects.
- [ ] A 2-board tournament starts and both boards join it.
- [ ] A bounded game (one game, to a won score) is played on your board; it lands in the
  tablet's table within seconds, once.
- [ ] Bluetooth toggled on the tablet: both boards come back with no tap.
- [ ] Your board rebooted in the middle of the tournament: the tablet re-joins it with no tap and
  the games already played are still there.
- [ ] A link drop (switch your board's Bluetooth off or walk it out of range, then back): same
  recovery.
- [ ] End the tournament in the app: it ends cleanly and the games stay.
- [ ] Your board's games show in the table with no edits.
- [ ] The logcat filter, saved over the whole run, contains no line with `violation `.

When every box is ticked, send the person who gave you this kit your report: runner output,
the logcat file, and any spec gaps (README.md, "A gap in the spec").
