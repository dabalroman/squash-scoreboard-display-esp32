# Test setup

What you need to test a board against this repo's tools. Placeholders: `COMx` (Windows) or
`/dev/ttyACMx` (Linux) for a serial port, `<board-id>` for a board's id, `<serial>` for an adb
device. Use your own values locally; never commit them.

## 1. The PC

- Python 3 and a Bluetooth LE adapter. `pip install bleak` (all BLE tools). `pip install pyserial`
  for `level1_keys.py`. `pip install platformio` to build our reference boards.
- Windows 10 or later (the tools were tested there only) or Linux with BlueZ (expected to work,
  not tested).
- Run every tool from the repo root. Keys are stored in the user's home, in
  `~/.scoreboard-garmin/keys.json` (`--keys <file>` to choose another); never share that file.
- Run Python with `-B` to keep `__pycache__` out of the repo.

## 2. Our reference boards

Two bare ESP32-S3-DevKitC-1 (N16R8) boards, built from source; no binary is in git.

| Env | What | Scored by |
|---|---|---|
| `v2_bench_l1` | the level-1 reference board (spec 21.0): no menu or screen flow (BOOTING until a join, then PLAYING), squash only, no RESULTS | keys over its USB serial port |
| `v2_bench` | our full firmware (level 2) on the same hardware, pairing window always open | watch-style commands, e.g. `garmin_client.py send` |

```
pio run -e v2_bench_l1 -t upload --upload-port COMx
pio run -e v2_bench    -t upload --upload-port COMx
```

Always pass `--upload-port`. Flash only these two envs: the others target our own hardware. Use the
board's native USB port. Pairing: both reference boards keep the pairing window open for good (B16);
the code changes at each expiry.

### Scoring the level-1 reference board

```
python -B helpers/level1_keys.py COMx aaal          four keys, 0.2 s apart, then 1 s of log
python -B helpers/level1_keys.py COMx n --read 3    one key, then 3 s of log
```

Keys: `a` point left, `l` point right, `u` undo, `n` next game, `q` leave the tournament. One game
to a win needs the points, then the 4 s commit window (B55) before the game ends. The port is open
only while the command runs.

## 3. `garmin_client.py`: a client you can poke the board with

Plays a client's side of the spec from the PC. `python -B helpers/garmin_client.py --help` lists
everything; the ones you will use:

```
python -B helpers/garmin_client.py scan                list boards (shows a PAIRING code when the window is open)
python -B helpers/garmin_client.py pair <code>         pair with the board advertising that code
python -B helpers/garmin_client.py version             read VERSION (no auth)
python -B helpers/garmin_client.py state               authenticate, print the state read and pushes for 5 s
python -B helpers/garmin_client.py monitor             print every state push until Ctrl+C
python -B helpers/garmin_client.py --board <board-id> tstatus    one board of several; read TOURNAMENT status
```

Other subcommands (`roster`, `changes`, `records`, `put`, `ack`, `join`, `send ...`) exercise
single frames of section 20 and the commands of section 10. It is a test client, not a reference for
what your board must do: the spec is.

## 4. The conformance runner

```
python -B helpers/board_conformance.py                       the single board in range
python -B helpers/board_conformance.py --board <board-id>    one board of several
python -B helpers/board_conformance.py --sport squash padel  only these sports
python -B helpers/board_conformance.py --interactive         also the checks that need a person
python -B helpers/board_conformance.py --debug               every GATT access and push, tracebacks
```

Before a run: the board holds no tournament (any screen). If it holds one, leave it on the board (our
level-1 reference board: `python -B helpers/level1_keys.py <port> q`) or restart the board. With no stored key
the runner pairs once: open the pairing window first. A run takes 5-10 minutes and plays one game
per sport. A level-1 board that scores only from its own input needs `--interactive`: the runner
prints a line starting `>>>` asking for a step (play a game to a won score, power-cycle, leave the
pairing screen) and watches the board; do it, then the run goes on. Only an
`--interactive` run counts: without it, `Level 1: PASS` can be printed while the game checks were
never run (they show as `not checked`).

The `>>>` steps read stdin: a person presses Enter, or a script answers them by piping the runner's
stdin (for example a script that watches the runner's output, scores the board over its serial
port when asked to play a game, then writes a newline). For the power-cycle step, answer once the
board advertises again; the runner retries the reconnect for up to 20 s.

### Reading the output

One line per check:

```
PASS|FAIL|NOT CHECKED  B<ids>  L<level>  <what>  [<why>]
```

`<ids>` are B ids of spec 21 (more than one when a check covers several), `L<level>` the level of
the requirement. `[<why>]` appears on FAIL (what the board did instead) and NOT CHECKED (why the
runner could not check it, e.g. it needs a second connection). A `>>>` line is for the
person at the board: a step to do, or a note on what the run left behind.

Then the verdicts:

- `Level 1: PASS`, with `(n level-1 MUST not checked: B...)` when some could not be checked;
  `Level 1: n FAIL` when n level-1 MUSTs failed.
- `Level 2: ...` (`NOT CHECKED (level-2 features absent: ...)` for a level-1 board is expected; the
  level-2 checks run only on a board that shows MENU at the start).
- `MUST / SHOULD / MAY: n pass, n fail, n not checked (of n B ids)`.

Exit codes: `0` level 1 passed (no level-1 MUST failed); `1` a level-1 MUST failed; `2` could not
run (no board in range, a tournament on the board, pairing failed, a bad option): the message starts
`COULD NOT RUN:`. A run that stops after `Run stopped after n checks.` leaves the board possibly
inside the run's tournament: a message tells you to leave it on the board or restart it. A
level-1 board cannot be made to leave by the runner (BACK is level 2), so after any run on one
the runner may leave its tournament there: leave it on the board as above before the next run.

Fix the first FAIL by its B id, then run again.

## 5. The tablet

You were given an Android APK (a release build with no internet permission) and debug on a
real Android device over USB adb (no emulator: it has no route to a board's Bluetooth). Prefer USB
adb to wireless adb, which dropped during our tests.

1. Install: `adb -s <serial> install -r <the apk>`.
2. Pair: open the board's pairing window (the reference boards keep it open; for yours, how you open
   it is yours to build, B15-B16) and add the board in the app with the 4-digit code the board shows.
3. A 2-board tournament: your board and one reference board (`v2_bench_l1`, scored with
   `level1_keys.py`). Both boards must hold no tournament when the tablet starts; the tablet joins
   each on whatever screen it shows.
4. Protocol trace: in the app, Settings > Protocol trace (off after every app start). It writes
   the frames' hex, per board, to logcat only (AUTH and PAIRING bytes never). Read it with:

```
adb -s <serial> logcat --pid=$(adb -s <serial> shell pidof com.squashscoreboard.tablet) -s ScbdTrace board probe ble BluetoothGatt
```

`--pid` keeps other apps' `BluetoothGatt` lines out (restart the command after the app restarts).
`ScbdTrace` is the frame trace; the other tags carry the tablet's session decisions (a line
containing `violation ` means your board broke a rule) and Android's GATT errors.

A coding agent may drive the app itself over adb instead of asking a person: `adb shell input tap
<x> <y>` / `input text`, `adb shell uiautomator dump` (then `adb pull` the XML) to find the buttons
(a button with words by its `text`; an icon-only one has no text: in app 0.2.0 find it by its
`content-desc`, in later versions by its `resource-id`, such as `players`, `previous_turn`,
`next_turn` or `share_results`),
`adb exec-out screencap -p > screen.png` to look, `adb shell svc bluetooth disable` / `enable` for
the Bluetooth-toggle step, and the logcat line above. It never touches what is not its own: other
tournaments and saved players in the app stay as they are (delete only the test tournament it
started, from the app's History), and the app's data is never cleared (`pm clear`) nor the app
uninstalled.

Run the runner and the tablet one after the other, not at once: the runner needs the board with
no tournament. On Windows one link per board is shared between processes, so two PC tools
cannot hold the same board at once either. After the tablet steps, restart the board before the next
runner run.

### Reporting a problem with the tablet

If the app does something wrong with your board (or stops), send these directly to the person who
gave you this kit, never to a public issue:

- The app version: Settings, About column (each new APK comes with a short changelog).
- The app's log: Settings > Export log, a zip of the app's own log, which carries the version and
  the session decisions.
- After a crash: `adb -s <serial> logcat -d -b crash > crash.txt`. The stack trace is obfuscated;
  we decode it on our side.
- If it concerns frames: the Protocol trace lines from the logcat command above, around the moment
  it went wrong, and which board (yours or the reference board) it was.
- What you did, what you expected, what happened, and your board's firmware state if it matters.
