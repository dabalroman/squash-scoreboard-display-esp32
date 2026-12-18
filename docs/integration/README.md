# Integrator kit: a third-party scoreboard on our protocol

Written against Spec revision: 3 (2026-12-18) (`docs/garmin-protocol.md`, line 3).

For whoever builds the board side of a scoreboard (firmware, own toolchain, an ESP32-S3 or similar)
so that our tablet runs it in a tournament next to our boards. If you are a coding agent, read
[agent-prompt.md](agent-prompt.md) first.

## What the product is

A score display at a squash, volleyball or padel court: the players score points on the board (our
boards: buttons and a remote fob), and the board shows the live score. A tablet at the club (an
always-on Android kiosk app) runs a tournament: it holds the roster and the game list, extends the
tournament to up to 4 boards over Bluetooth LE, sets which pair plays on each board, and collects
every finished game into its results table. A Garmin watch can connect too, to show the score (and,
on a level-2 board, to score). Level 1 is the tablet part: your board joins the tablet's tournament,
shows the pair it is given, scores the game and hands the finished game back.

The spec is the only source of truth. This kit says where to look and how to test; it restates no
rule. Where this page and the spec differ, the spec wins.

## What you build: level 1

Level 1 is the least a board must do to take part in a tablet's tournament (spec 21.0). It is a
label only: nothing on the wire names a level. Everything marked `[L1]` in section 21 applies to you;
`[L2]` (our full board: menu and screen state machine, watch remote control, offline games, stored
profiles, RESULTS, HEART relay) is optional, and what you do build you build as written. Level 1
needs no menu and no screen flow: PLAYING with the live score while a game runs, any screen (e.g.
BOOTING) otherwise, and BEGIN_TOURNAMENT taken on any screen while the board holds no tournament.

| Area | Where |
|---|---|
| GATT: every characteristic of section 6 except RESULTS | 6, 21.0 (GATT), B5, B6 |
| Advertising, pairing, keys, authentication | 4, 8, 9, B1-B3, B7-B19 |
| Commands: framing, `seq`, acks, check order; only SYNC, BEGIN_TOURNAMENT, ACK_CHANGES, SET_SIDE answered | 10, 21.0 (Commands), B20-B24 |
| STATE: pushes, reads, PLAYING while a game runs (any screen otherwise), exact bodies | 11, 21.0 (STATE), B27-B29, B61 |
| TOURNAMENT: status, roster stage, BEGIN on any screen with no tournament, change log, record merge, `games_crc`, ACK | 12, 20.1-20.7, B34, B37, B39, B61, B62 |
| Sports: at least one (BEGIN for another sport INVALID), its win rules and legal final scores, the 4 s commit window | 21.0 (Sports), 21.3, B53-B56 (padel also B58-B60) |

The full list is every `[L1]` line of section 21 (B1-B24, B27-B29, B34, B37, B39, B53-B56, B58-B62).
The runner (see [test-setup.md](test-setup.md)) checks them from a PC and prints the B id of every
line.

## Reading order

1. `docs/garmin-protocol.md` sections 1-2 (model, conventions), 3 (constants), 4 (advertising),
   5 (versioning), 6 (GATT layout), 7 (connection sequence), 8 (authentication), 9 (pairing).
2. Sections 10 (commands), 11 (state), 12 (roster sync), 14 (limits).
3. Section 20 (tournament sync), in full.
4. Section 21.0 (levels), then 21.1-21.3 (every B id).
5. The wire facts, which are the same frames in machine-readable form: `docs/protocol/README.md`,
   `constants.yaml`, `commands.yaml`, `characteristics/*.yaml`, and `scenarios.yaml`, whose steps are
   exact bytes you can replay against your codecs (section 16 is the same text). Section 17 lists
   known open questions.

## Our source as a worked example

`src/Garmin/` (frames, link, service) and `src/DeviceMode/Level1.h` (what the level-1 reference
board accepts) show one working implementation. Read it for how, never for what: where the code and
the spec differ, the spec wins, and the difference is a gap to report (below).

## Off limits

- No wire change: no new command, field, characteristic, flag or id, and no reading of a frame
  that the spec does not define.
- Do not edit the spec, the runner or the test vectors to make a check pass.

## A gap in the spec

If something is unclear, contradicts itself or cannot be built as written, stop that part and write
it up: the spec section, the B id, what is unclear, the runner lines if any. Send it directly to the
person who gave you this kit. Do not open a public issue.

## A tip for the Arduino core 2.0.17 + NimBLE-Arduino 1.4 stack

Not a rule, one integrator's finding: NimBLE-Arduino 1.4 has no notify to one connection with a
return code (its `notify()` goes to every subscriber). For per-connection notifies (PAIRING, B17;
STATE to one client) call NimBLE's `ble_gattc_notify_custom(conn_handle, attr_handle, om)` directly.

## Files

| File | What |
|---|---|
| [test-setup.md](test-setup.md) | PC setup, our reference boards, the runner, the tablet |
| [checklist.md](checklist.md) | what "done" means |
| [agent-prompt.md](agent-prompt.md) | the file a coding agent reads first |
