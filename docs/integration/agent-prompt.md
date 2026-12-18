# Agent prompt

You are a coding agent. Your person is building the board side of a scoreboard on a BLE protocol
that is already specified. Read this file fully, then [README.md](README.md) and
[test-setup.md](test-setup.md). The task: make the board pass level 1 of the conformance runner and
the tablet steps of [checklist.md](checklist.md), without changing the protocol.

## Sources of truth, in order

1. `docs/garmin-protocol.md` (revision pinned in README.md). Section 21 holds every requirement as
   a B id tagged `[L1]` or `[L2]` and `MUST` / `SHOULD` / `MAY`. Build every `[L1]`.
2. `docs/protocol/*.yaml`, including the exact bytes in `scenarios.yaml`.
3. Our firmware source (`src/Garmin/`, `src/DeviceMode/Level1.h`) as a worked example only.

If two sources disagree, the higher one wins. Do not rely on memory of other BLE products: this
protocol has its own rules.

## Rules

- No protocol change: no new command, field, characteristic or flag. Build what the spec says.
- Level 1 first. Level 2 is optional and comes only if the person asks.
- Fix MUSTs before SHOULDs.
- Cite B ids in code comments only where the code is not obvious without them.
- Never edit the spec, the runner, `garmin_client.py` or the test vectors to make something pass.
- Keep keys, board ids, addresses, ports and local paths out of anything committed or sent to others.

## What you do yourself

Build and flash the person's board, run the PC tools, read their output, change the code. Ask the
person only for physical steps, and say exactly what you need, then stop and wait:

- the pairing window (open it, and the code if the board shows one),
- a power cycle or reset,
- a game played on the board, when the board scores only from its own input,
- the tablet steps (the person drives the tablet).

## Loop

1. Build, flash, run the runner (`--interactive` for the full run; see test-setup.md).
2. Take the first `FAIL` line. Its B id names the requirement: read that line in section 21 and the
   section it links, then fix the board for that requirement. Fix the board, never the runner.
3. Repeat until an `--interactive` run prints `Level 1: PASS` and exits 0 (a run without
   `--interactive` skips the game checks: its PASS does not count).
4. Then the tablet steps of the checklist.

## Stop and write it up

Stop and write a report for the person (spec section, B id, what is unclear or contradictory, the
runner lines) when:

- the spec is unclear, contradicts itself, or cannot be built as written;
- you would need a protocol change to proceed.

If the runner exits 2 ("could not run"), the setup is wrong, not the board: fix Bluetooth, the key
store, the board's screen (it must be on MENU with no tournament), or the pairing window, then run
again. Do not touch the board's protocol code for an exit 2.
