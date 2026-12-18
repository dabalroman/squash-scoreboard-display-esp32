#!/usr/bin/env python3
"""Board conformance runner: checks a scoreboard's board side against spec 21 of
docs/garmin-protocol.md from a PC's Bluetooth adapter, as a black box.

Prints one line per check, `PASS|FAIL|NOT CHECKED  B<ids>  L<level>  <what>  [<why>]`, then a
verdict per compatibility level (21.0) and a MUST / SHOULD / MAY summary per B id.
Exit code: 0 = level 1 passed (no level-1 MUST failed), 1 = a level-1 MUST failed, 2 = could not
run (no board, a tournament on the board, pairing failed).

Needs `pip install bleak`; reuses helpers/garmin_client.py (its key store, ~/.scoreboard-garmin/
keys.json, or --keys). Never imported by the build.

Usage:
  python helpers/board_conformance.py                       the single board in range
  python helpers/board_conformance.py --board <id hex>      one board of several (ids from a run
                                                            without --board, or garmin_client scan)
  python helpers/board_conformance.py --sport squash padel  only these sports (default: every sport
                                                            the board's MENU lists; without a MENU
                                                            each sport is tried until one joins)
  python helpers/board_conformance.py --interactive         also the checks that need a person at
                                                            the board: open the pairing window,
                                                            leave the pairing screen, power-cycle,
                                                            and the games of a level-1 board that
                                                            scores only from its own input

Before a run: the board with no tournament, on any screen (leave one on the board, or restart it).
The level-1 checks run first on whatever screen the board shows; the level-2 section runs only when
the board shows MENU, else it prints "Level 2: NOT CHECKED".
Without a stored key the runner pairs once, taking one of the board's 8 pairing slots (the slot
used longest ago is re-issued when all are taken): open the pairing window first. A run lasts
5-10 minutes, plays one game per sport and leaves the board with no tournament.
What a PC cannot check (a second simultaneous connection, HCI reasons, overlays, a full change
log) is printed as NOT CHECKED with the reason.
"""

import argparse
import asyncio
import hmac
import os
import random
import re
import struct
import sys
import time
from collections import namedtuple
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import garmin_client as gc  # noqa: E402 (exits with a hint when bleak is missing)
from garmin_client import PROTO  # noqa: E402

SPEC_REVISION = 3
SPEC_DATE = "2026-12-18"
SPEC_PATH = Path(__file__).resolve().parent.parent / "docs" / "garmin-protocol.md"

# --- Spec 21 tags (21.0) ---

BULLET_RE = re.compile(r"^- \*\*B(\d+)\*\* \[(L[12])\] (MUST|SHOULD|MAY)\b")
ROW_RE = re.compile(r"^\| \*\*B(\d+)\*\* \| (L[12]) \|")
REVISION_RE = re.compile(r"^Spec revision: (\d+) \((\d{4}-\d{2}-\d{2})\)$")


def parse_spec(text):
    """(revision, date, {id: (level, keyword)}) from the spec text; ids only from section 21.
    A 21.2 row counts as MUST unless its text says MAY."""
    revision = date = None
    ids = {}
    in_21 = False
    for line in text.splitlines():
        m = REVISION_RE.match(line)
        if m and revision is None:
            revision, date = int(m[1]), m[2]
        if line.startswith("## "):
            in_21 = line.startswith("## 21.")
        if not in_21:
            continue
        m = BULLET_RE.match(line)
        if m:
            entry = (int(m[2][1]), m[3])
        else:
            m = ROW_RE.match(line)
            if not m:
                continue
            entry = (int(m[2][1]), "MAY" if re.search(r"\bMAY\b", line) else "MUST")
        bid = int(m[1])
        if bid in ids:
            raise ValueError(f"B{bid} tagged twice in section 21")
        ids[bid] = entry
    return revision, date, ids


# --- Check registry: every B id of spec 21 ---

AUTO, INTERACTIVE = "auto", "interactive"
Req = namedtuple("Req", "level keyword title plan")

MULTI = "needs a second simultaneous connection (one PC holds one link per board)"
REGISTRY = {
    1: Req(1, "MUST", "advertising present and well-formed", AUTO),
    2: Req(1, "MUST", "advertising changes only with the pairing window", AUTO),
    3: Req(1, "MUST", "board id and keys kept across a reboot", INTERACTIVE),
    4: Req(1, "SHOULD", "service UUID and name in SCAN_RSP", AUTO),
    5: Req(1, "MUST", "GATT characteristics and properties", AUTO),
    6: Req(1, "MUST", "no MTU exchange needed; oversize write", AUTO),
    7: Req(1, "MUST", "a connection beyond MAX_CONNECTIONS terminated", "needs 5 simultaneous connections"),
    8: Req(1, "MUST", "every connection starts fresh", AUTO),
    9: Req(1, "MUST", "behaviour before authentication", AUTO),
    10: Req(1, "SHOULD", "HCI reason 0x13 on board-side drops", "the HCI disconnect reason is not visible to bleak"),
    11: Req(1, "MUST", "unauthenticated connection dropped after 10 s", AUTO),
    12: Req(1, "MUST", "only the first well-formed proof counts", AUTO),
    13: Req(1, "MUST", "UNKNOWN_SLOT / BAD_PROOF, drop 2 s after a failed proof", AUTO),
    14: Req(1, "MUST", "forget all", "never run: it would drop every paired client's key"),
    15: Req(1, "MUST", "pairing window closes when the person leaves it", INTERACTIVE),
    16: Req(1, "MAY", "pairing window kept open for good", AUTO),
    17: Req(1, "MUST", "pairing answered within the write", AUTO),
    18: Req(1, "MUST", "at most one key per connection", AUTO),
    19: Req(1, "MUST", "key slot re-issue drops that slot's links", "needs a second connection and a re-issued slot"),
    20: Req(1, "MUST", "one command queue across connections", MULTI),
    21: Req(1, "MUST", "command framing, seq and UNKNOWN_CMD / MALFORMED", AUTO),
    22: Req(1, "MUST", "SYNC on every screen", AUTO),
    23: Req(1, "MUST", "status order BUSY, WRONG_SCREEN, INVALID", AUTO),
    24: Req(1, "MUST", "one ack per connection", AUTO),
    25: Req(2, "MUST", "screen change shown in the acking push", AUTO),
    26: Req(2, "SHOULD", "overlays held briefly", "overlays (low battery, unsynced warning) cannot be raised from a PC"),
    27: Req(1, "MUST", "STATE pushes", AUTO),
    28: Req(1, "MUST", "stateSeq numbering and chunk order", AUTO),
    29: Req(1, "MUST", "STATE read", AUTO),
    30: Req(2, "MUST", "roster published per screen", AUTO),
    31: Req(2, "SHOULD", "stored roster unchanged while links are up", "needs a profile edit on the board"),
    32: Req(2, "MUST", "RESULTS turn saturates at 127", "needs 128 games of one pair"),
    33: Req(2, "MUST", "HEART relay", AUTO),
    34: Req(1, "MUST", "RECORD merge, walks and ACK_CHANGES", AUTO),
    35: Req(2, "MUST", "a live record and a change seq kept free for a running game", "needs a full change log (65534 changes)"),
    36: Req(2, "MUST", "full change log refuses new changes", "needs a full change log (65534 changes)"),
    37: Req(1, "MUST", "tombstone of an unknown id stored", AUTO),
    38: Req(2, "MUST", "record created in the tick of CELEBRATION", AUTO),
    39: Req(1, "MUST", "roster stage cleared by BEGIN_TOURNAMENT", AUTO),
    40: Req(2, "MAY", "CHOOSE_PLAYERS pre-selection", "MAY: the pre-selection is the board's choice"),
    41: Req(2, "MUST", "MENU: SELECT_SPORT / FOCUS / BEGIN_TOURNAMENT", AUTO),
    42: Req(2, "MUST", "CHOOSE_PLAYERS: TOGGLE_PLAYER / FOCUS", AUTO),
    43: Req(2, "MUST", "CHOOSE_PLAYERS: START_TOURNAMENT / BACK", AUTO),
    44: Req(2, "MUST", "MATCH_START: SET_PAIR / SWAP_SIDES / START_MATCH / BACK", AUTO),
    45: Req(2, "MUST", "INTRO: SKIP / BACK / ends by itself", AUTO),
    46: Req(2, "MUST", "PLAYING: SCORE / UNDO", AUTO),
    47: Req(2, "MUST", "PLAYING: CELEBRATION at the winning commit, BACK refused", AUTO),
    48: Req(2, "MUST", "CELEBRATION: SKIP / BACK / ends by itself", AUTO),
    49: Req(2, "MUST", "GAME_OVER: NEXT_GAME / BACK", AUTO),
    50: Req(2, "MUST", "PROFILE: BACK / 15 min timeout", "PROFILE is entered only on the board; the timeout takes 15 min"),
    51: Req(2, "MUST", "no match end", AUTO),
    52: Req(2, "MAY", "an overlay closing ends INTRO / CELEBRATION", "MAY: needs an overlay"),
    53: Req(1, "MUST", "win rules", AUTO),
    54: Req(1, "MUST", "only legal finished games stored", AUTO),
    55: Req(1, "MUST", "4 s commit window; no point after a won held score", AUTO),
    56: Req(1, "MUST", "game ends at the winning commit with a legal record", AUTO),
    57: Req(2, "MUST", "GAME_BALL flags on the committed score", AUTO),
    58: Req(1, "MUST", "padel gems by rallies with advantage", AUTO),
    59: Req(1, "MUST", "padel tiebreak and UNDO into the previous gem", AUTO),
    60: Req(1, "MUST", "gem committed as gems + 1 and 0:0; CELEBRATION variant", AUTO),
    61: Req(1, "MUST", "PLAYING while a game runs, any 11.2 screen otherwise, full bodies; joined on any screen", AUTO),
    62: Req(1, "MUST", "record exists before the push after the winning commit", AUTO),
    63: Req(1, "MUST", "no tournament: ACK_CHANGES and SET_SIDE refused, nothing changed", AUTO),
    64: Req(1, "MUST", "ACK_CHANGES past changes_to or for another tournament: INVALID", AUTO),
    65: Req(1, "MUST", "BEGIN_TOURNAMENT with fewer than 2 entries: INVALID", AUTO),
}

# Parts of an otherwise checked id that one PC cannot reach.
PARTIAL = {
    1: "stop at 4 connections and advert timing: needs 4 links; Windows coalesces advert reports",
    6: "MTU 23 itself: Windows negotiates the MTU on its own",
    17: "notify only to the subscriber: " + MULTI,
    27: "several subscribers: " + MULTI,
    33: "relay to the other connections: " + MULTI,
}

KEYWORD_RANK = {"MAY": 0, "SHOULD": 1, "MUST": 2}
PASS, FAIL, NOT_CHECKED = "PASS", "FAIL", "NOT CHECKED"
Result = namedtuple("Result", "status ids level keyword what why")


def make_result(status, ids, what, why="", level=None):
    """`level` 2 marks a level-2 part of a level-1 id (B23's screen rules, a MENU-only B61 check)."""
    ids = tuple(sorted(set(ids)))
    level = max([REGISTRY[i].level for i in ids] + [level or 1])
    keyword = max((REGISTRY[i].keyword for i in ids), key=KEYWORD_RANK.get)
    return Result(status, ids, level, keyword, what, why)


def format_result(r):
    ids = ",".join(f"B{i}" for i in r.ids)
    line = f"{r.status:<12} {ids:<10} L{r.level}  {r.what}"
    return line + (f"  [{r.why}]" if r.why else "")


def level2_absent(menu_seen, remote, results_present):
    """The level-2 features a run found absent, by behaviour (21.0 Detection)."""
    return [name for name, present in (("MENU", menu_seen), ("watch remote control", remote),
                                       ("RESULTS", results_present)) if not present]


def sport_plan(menu_sports, wanted):
    """Sports to run, squash first: those the MENU lists (and were asked for), or without a MENU every
    asked-for sport, each tried until the board joins one (BEGIN INVALID = not played)."""
    if menu_sports:
        plan = [s for s in menu_sports if s in (wanted or menu_sports)]
        order = menu_sports
    else:
        plan = list(wanted or (1, 2, 3, 4))
        order = plan
    return sorted(plan, key=lambda s: (s != 1, order.index(s)))


def precondition(status, first):
    """Whether the board shows MENU; raises CannotRun while it holds a tournament (any screen)."""
    if status is None:
        raise CannotRun("TOURNAMENT STATUS unreadable")
    if status.tournament_id:
        raise CannotRun(f"the board holds a tournament ({status.tournament_id:08x}): leave the tournament on "
                        "the board or restart the board, then rerun")
    return first is not None and first.screen == MENU


def summarize(results, absent):
    """(lines, exit code) for the verdicts after the check lines; `absent` = level-2 features not found."""
    per_id = {}
    for r in results:
        for i in r.ids:
            prev = per_id.get(i, NOT_CHECKED)
            if r.status == FAIL or prev == FAIL:
                per_id[i] = FAIL
            elif r.status == PASS or prev == PASS:
                per_id[i] = PASS
            else:
                per_id[i] = NOT_CHECKED
    l1_fails = [r for r in results if r.status == FAIL and r.level == 1 and r.keyword == "MUST"]
    l2_fails = [r for r in results if r.status == FAIL and r.level == 2]
    l1_open = [i for i, req in REGISTRY.items() if req.level == 1 and req.keyword == "MUST"
               and per_id.get(i, NOT_CHECKED) == NOT_CHECKED]
    if l1_fails:
        lines = [f"Level 1: {len(l1_fails)} FAIL"]
    else:
        lines = ["Level 1: PASS" + (f" ({len(l1_open)} level-1 MUST not checked: "
                                    f"{', '.join(f'B{i}' for i in l1_open)})" if l1_open else "")]
    if absent:
        lines.append(f"Level 2: NOT CHECKED (level-2 features absent: {', '.join(absent)})")
    else:
        lines.append("Level 2: PASS" if not l2_fails else f"Level 2: {len(l2_fails)} FAIL")
    for keyword in ("MUST", "SHOULD", "MAY"):
        ids = [i for i, req in REGISTRY.items() if req.keyword == keyword]
        counts = {s: sum(1 for i in ids if per_id.get(i, NOT_CHECKED) == s) for s in (PASS, FAIL, NOT_CHECKED)}
        lines.append(f"{keyword}: {counts[PASS]} pass, {counts[FAIL]} fail, {counts[NOT_CHECKED]} not checked "
                     f"(of {len(ids)} B ids)")
    return lines, (1 if l1_fails else 0)


# --- Privacy ---

ADDRESS_RE = re.compile(r"BluetoothLE#\S+|dev_([0-9A-Fa-f]{2}_){5}[0-9A-Fa-f]{2}|([0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}"
                        r"|(?!0d7800)[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}")


def scrub(text):
    """Error text without BLE addresses (MAC or Windows device-id)."""
    return ADDRESS_RE.sub("<address>", text)


# --- Sport rules (21.3) ---

TARGET = {1: 11, 2: 25, 3: 15}
# The game each points sport plays: left to target, right to the loser's score.
# Squash 11:9 and volleyball 25:23 cross a game ball; short volleyball 15:0 is won to 0 (variant 1).
LOSER = {1: 9, 2: 23, 3: 0}
# Records written by the merge checks: legal, two legal edits, an illegal score.
RECORD_SCORES = {1: ((11, 7), (11, 6), (11, 5), (12, 9)), 2: ((25, 20), (25, 19), (25, 18), (27, 24)),
                 3: ((15, 10), (15, 9), (15, 8), (17, 14)), 4: ((6, 4), (6, 3), (6, 2), (8, 6))}


def won(sport, a, b):
    """Whether a game score (padel: a set's gems) is won by one side (21.3)."""
    hi, lo = max(a, b), min(a, b)
    if sport == 4:
        return (hi == 6 and hi - lo >= 2) or (hi == 7 and lo in (5, 6))
    return hi >= TARGET[sport] and hi - lo >= 2


def legal(sport, a, b):
    """B54: won, both at most 127, and the winner had not already won one point earlier."""
    if a > 127 or b > 127 or not won(sport, a, b):
        return False
    return not (won(sport, a - 1, b) if a > b else won(sport, a, b - 1))


def padel_points(a, b):
    """The PLAYING `*Point` pair for raw rally counts of a gem (B58)."""
    if a >= 3 and b >= 3:
        return (3, 3) if a == b else ((4, 3) if a > b else (3, 4))
    return min(a, 3), min(b, 3)


# --- State ---

SCREEN_IDS = set(gc.SCREENS)
MENU, CHOOSE, MATCH_START, INTRO, PLAYING, CELEBRATION, GAME_OVER = 0x01, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15
BODY_SIZE = {0x00: 8, 0x02: 8, 0x03: 8, CHOOSE: 16, MATCH_START: 21, INTRO: 17, PLAYING: 21,
             CELEBRATION: 23, GAME_OVER: 23}
APPLIED, WRONG_SCREEN, INVALID, UNKNOWN_CMD, BUSY, MALFORMED = range(6)
SLOT_COUNT = 8
CODES = 10000
UNCOMMITTED, TIEBREAK, BALL_L, BALL_R = 0x01, 0x02, 0x04, 0x08
CMD = {name: cid for name, (cid, _) in gc.COMMANDS.items()}
GATT = {  # characteristic: properties it MUST have (section 6)
    gc.VERSION: {"read"}, gc.COMMAND: {"write"}, gc.STATE: {"read", "notify"},
    gc.ROSTER: {"write", "read"}, gc.AUTH: {"read", "write"}, gc.PAIRING: {"write", "read", "notify"},
    gc.HEART: {"write", "notify"}, gc.TOURNAMENT: {"write", "read"}, gc.RESULTS: {"write", "read"},
}
GATT_NAMES = {gc.VERSION: "VERSION", gc.COMMAND: "COMMAND", gc.STATE: "STATE", gc.ROSTER: "ROSTER",
              gc.AUTH: "AUTH", gc.PAIRING: "PAIRING", gc.HEART: "HEART", gc.TOURNAMENT: "TOURNAMENT",
              gc.RESULTS: "RESULTS"}


def body_size(screen, sport):
    return 23 if screen == PLAYING and sport == 4 else BODY_SIZE.get(screen)


class St:
    """One published state body (11.2 / 11.3), with the time it arrived."""

    def __init__(self, body, seq=None, at=None):
        self.body, self.seq, self.at = bytes(body), seq, at if at is not None else time.monotonic()
        self.screen, self.sport, self.ack_seq, self.ack = self.body[0:4] if len(self.body) >= 4 else (None,) * 4
        self.roster_version = struct.unpack_from("<I", self.body, 4)[0] if len(self.body) >= 8 else None
        d = self.body[8:]
        self.entries, self.cursor = [], None
        self.left = self.right = self.flags = None
        self.lg = self.rg = self.ls = self.rs = self.lp = self.rp = self.winner = self.variant = None
        try:
            if self.screen == MENU:
                self.cursor, n = d[0], d[1]
                self.entries = list(d[2:2 + n])
            elif self.screen == CHOOSE:
                self.mask, self.cursor = struct.unpack_from("<II", d)
            elif self.screen == MATCH_START:
                self.mask, self.left, self.right, self.flags = struct.unpack_from("<IIIB", d)
            elif self.screen == INTRO:
                self.left, self.right = struct.unpack_from("<II", d)
            elif self.screen == PLAYING:
                self.left, self.right, self.flags, self.lg, self.rg, self.ls, self.rs = struct.unpack_from("<IIBBBBB", d)
                if len(d) >= 15:
                    self.lp, self.rp = d[13], d[14]
            elif self.screen in (CELEBRATION, GAME_OVER):
                (self.left, self.right, self.winner, self.ls, self.rs, self.lg, self.rg,
                 self.variant) = struct.unpack_from("<IIBBBBBB", d)
        except (struct.error, IndexError):
            pass

    def full(self):
        """Whether the screen id is one of 11.2 and the body carries its whole 11.3 layout."""
        if self.screen not in SCREEN_IDS:
            return False
        if self.screen == MENU:
            return len(self.body) >= 10 and len(self.body) >= 10 + self.body[9]
        return len(self.body) >= body_size(self.screen, self.sport)

    @property
    def held(self):
        return self.screen == PLAYING and bool((self.flags or 0) & UNCOMMITTED)

    def show(self):
        return gc.describe(self.body)


def ack_name(status):
    return gc.ACKS.get(status, str(status))


def screen_name(screen):
    return gc.SCREENS.get(screen, f"{screen:#04x}" if screen is not None else "none")


class CannotRun(Exception):
    """The run cannot go on: exit 2 with this message."""


# --- One BLE connection ---

class Conn:
    """Raw GATT access, STATE reassembly with numbering checks, numbered commands."""

    def __init__(self, device, debug):
        from bleak import BleakClient
        self.debug = debug
        self.client = BleakClient(device, disconnected_callback=self._dropped)
        self.dropped = asyncio.Event()
        self.dropped_at = None
        self.pushes = asyncio.Queue()
        self.history = []
        self.last = None
        self.cur = None  # (stateSeq, next index, count, chunks) of the push being assembled
        self.prev_seq = None
        self.seq_errors = []
        self.seq = random.randint(1, 200)
        self.t_start = self.t_up = None
        self.on_push = None

    def _dropped(self, _client):
        if self.dropped_at is None:
            self.dropped_at = time.monotonic()
        self.dropped.set()

    def log(self, text):
        if self.debug:
            print(f"    . {text}")

    async def open(self):
        self.t_start = time.monotonic()
        await self.client.connect()
        self.t_up = time.monotonic()

    async def close(self):
        try:
            await self.client.disconnect()
        except Exception:  # already gone
            pass

    @property
    def up(self):
        return self.client.is_connected and not self.dropped.is_set()

    async def read(self, uuid):
        value = bytes(await self.client.read_gatt_char(uuid))
        self.log(f"read {GATT_NAMES.get(uuid, uuid)} {len(value)} B")
        return value

    async def write(self, uuid, data):
        self.log(f"write {GATT_NAMES.get(uuid, uuid)} {len(data)} B")
        await self.client.write_gatt_char(uuid, data, response=True)

    def char(self, uuid):
        return self.client.services.get_characteristic(uuid)

    # STATE

    async def subscribe_state(self):
        await self.client.start_notify(gc.STATE, self._on_state)

    def _on_state(self, _char, data):
        frame = bytes(data)
        now = time.monotonic()
        if len(frame) < 4 or frame[0] != PROTO:
            return
        seq, index, count = frame[1], frame[2] >> 4, frame[2] & 0x0F
        if self.cur is not None and seq != self.cur[0]:
            self.seq_errors.append(f"push {self.cur[0]} incomplete ({self.cur[1]}/{self.cur[2]} chunks)")
            self.cur = None
        if count == 0:
            self.seq_errors.append(f"push {seq}: chunk count 0")
            return
        if self.cur is None:
            want = 1 if self.prev_seq is None else (self.prev_seq + 1) & 0xFF
            if seq != want:
                self.seq_errors.append(f"stateSeq {seq} after {self.prev_seq} (expected {want})")
            self.prev_seq = seq
            if index != 0:
                self.seq_errors.append(f"push {seq} starts at chunk {index}")
                self.cur = None
                return
            self.cur = [seq, 0, count, []]
        if index != self.cur[1] or count != self.cur[2]:
            self.seq_errors.append(f"push {seq}: chunk {index}/{count} out of order")
            self.cur = None
            return
        self.cur[3].append(frame[3:])
        self.cur[1] += 1
        if self.cur[1] == count:
            st = St(b"".join(self.cur[3]), seq, now)
            self.cur = None
            self.history.append(st)
            self.log(f"push {seq}: {st.show()}")
            if self.on_push:
                self.on_push(st)
            self.pushes.put_nowait(st)

    async def next_push(self, timeout):
        try:
            st = await asyncio.wait_for(self.pushes.get(), timeout)
        except asyncio.TimeoutError:
            return None
        self.last = st
        return st

    def drain(self):
        while not self.pushes.empty():
            self.last = self.pushes.get_nowait()

    async def wait_push(self, pred, timeout=3.0):
        """The first push (from now) that matches `pred`, or None after `timeout` seconds."""
        deadline = time.monotonic() + timeout
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            st = await self.next_push(left)
            if st is None:
                return None
            if pred(st):
                return st

    async def quiet(self, seconds):
        """Every push within `seconds`."""
        got = []
        deadline = time.monotonic() + seconds
        while (left := deadline - time.monotonic()) > 0:
            st = await self.next_push(left)
            if st is None:
                break
            got.append(st)
        return got

    # COMMAND

    def next_seq(self):
        self.seq = self.seq % 255 + 1
        return self.seq

    async def raw(self, frame):
        self.drain()
        await self.write(gc.COMMAND, frame)

    async def command(self, cmd, args=b"", seq=None, wait=3.0, retry_busy=True):
        """The push acking this command, or None; BUSY is retried with a new seq (B26)."""
        for _ in range(6):
            s = self.next_seq() if seq is None else seq
            await self.raw(bytes([PROTO, cmd, s]) + args)
            st = await self.wait_push(lambda p: p.ack_seq == s, wait)
            if st is None or st.ack != BUSY or not retry_busy or seq is not None:
                return st
            await asyncio.sleep(0.1)
        return st

    # TOURNAMENT

    async def status(self):
        await self.write(gc.TOURNAMENT, gc.build_cursor(gc.CUR_STATUS))
        frame = await self.read(gc.TOURNAMENT)
        status = gc.decode_status(frame)
        if status is None:
            raise CannotRun(f"TOURNAMENT STATUS read refused: {frame.hex(' ')}")
        return status

    async def walk(self, which, start):
        """([Record], END seq, lost_to) of a CHANGES / RECORDS walk; None when refused."""
        await self.write(gc.TOURNAMENT, gc.build_cursor(which, start))
        records = []
        for _ in range(400):
            item = gc.decode_walk(await self.read(gc.TOURNAMENT))
            if item is None:
                return None
            if item[0] == "end":
                return records, item[1], item[2]
            records.append(item[1])
        return None

    async def put(self, record):
        await self.write(gc.TOURNAMENT, gc.build_record(record))

    async def stage(self, roster):
        for i, entry in enumerate(roster):
            await self.write(gc.TOURNAMENT, gc.build_roster_entry(i, *entry))

    async def read_roster(self):
        await self.write(gc.ROSTER, bytes([PROTO, 0]))
        entries = []
        for _ in range(40):
            e = await self.read(gc.ROSTER)
            if len(e) < 19:
                break
            entries.append((struct.unpack_from("<I", e, 3)[0], e[7], e[8], e[9], e[10:19].split(b"\0")[0].decode("ascii", "replace")))
        return entries


# --- The run ---

class Runner:
    def __init__(self, opts):
        self.opts = opts
        self.results = []
        self.store = gc.load_keys(opts.keys)
        self.board = None  # advertised board id (hex)
        self.device = None
        self.adverts = []  # (time, payload) of the board
        self.pairing_seen = []  # (time, pairing flag) of the board
        self.key_taken = False
        self.results_present = None
        self.remote = None  # watch remote control (level 2), from the FOCUS probe
        self.menu_seen = False  # MENU at the start: the level-2 section runs
        self.sports = []
        self.conn = None
        self.ours = None  # tournament id this run created on the board
        self.sent = set()  # tournament ids of every BEGIN sent: a lost ack may still have joined the board
        self.expect_menu = False
        self.menu_in_tournament = []
        self.short_bodies = []
        self.commit_times = []
        self.acks_screen = {}  # B25: command -> whether its acking push showed the new screen
        self.sync_screens = {}
        self.end_seq = 0
        self.started = time.monotonic()
        self.conns = []

    # output

    def add(self, status, ids, what, why="", level=None):
        r = make_result(status, ids, what, why, level)
        self.results.append(r)
        print(format_result(r), flush=True)

    def check(self, ok, ids, what, why="", level=None):
        """`why` may be a callable, evaluated only on a FAIL (its values may be missing on a PASS)."""
        ok = bool(ok)
        self.add(PASS if ok else FAIL, ids, what, "" if ok else (why() if callable(why) else why), level)
        return ok

    def skip(self, ids, what, why):
        self.add(NOT_CHECKED, ids, what, why)

    def note(self, text):
        print(f"  {text}", flush=True)

    async def ask(self, prompt):
        print(f"\n>>> {prompt}", flush=True)
        return await asyncio.get_running_loop().run_in_executor(None, sys.stdin.readline)

    # advertising

    async def scan(self, seconds, until=None):
        """{board id: (device, [payload...])} seen within `seconds`; stops early once `until` holds."""
        from bleak import BleakScanner
        found = {}
        done = asyncio.Event()

        def seen(device, adv):
            parsed = gc.parse_adv(adv)
            if not parsed:
                return
            payload = bytes(adv.manufacturer_data.get(gc.COMPANY))
            if payload[2:6] == gc.MAGIC and payload[:2] == b"\xff\xff":
                payload = payload[2:]
            board = f"{parsed[1]:08x}"
            entry = found.setdefault(board, [device, [], set(), set()])
            entry[0] = device
            entry[1].append((time.monotonic(), payload))
            if adv.local_name:
                entry[2].add(adv.local_name)
            entry[3].update(u.lower() for u in adv.service_uuids)
            if board == self.board:
                self.adverts.append((time.monotonic(), payload))
                self.pairing_seen.append((time.monotonic(), bool(payload[9] & 1)))
            if until and until(board, parsed):
                done.set()

        async with BleakScanner(detection_callback=seen):
            try:
                await asyncio.wait_for(done.wait(), seconds)
            except asyncio.TimeoutError:
                pass
        return found

    async def pairing_window(self, seconds=4.0):
        """(open, code) from the board's adverts now."""
        latest = {}

        def stop(board, parsed):
            if board == self.board:
                latest["v"] = parsed
                return True
            return False

        found = await self.scan(seconds, until=stop)
        if self.board in found:
            self.device = found[self.board][0]
        if "v" not in latest:
            raise CannotRun(f"board {self.board} stopped advertising")
        return latest["v"][2], latest["v"][3]

    # connections

    async def connect(self):
        last = None
        for attempt in range(3):
            conn = Conn(self.device, self.opts.debug)
            conn.on_push = self.watch_menu
            self.conns.append(conn)
            try:
                await conn.open()
                return conn
            except Exception as err:  # WinRT reports a failed connect in several exception types
                last = err
                await conn.close()
                await asyncio.sleep(1.0 + attempt)
                found = await self.scan(6.0, until=lambda b, _: b == self.board)
                if self.board in found:
                    self.device = found[self.board][0]
        raise CannotRun(f"cannot connect to board {self.board}: {scrub(str(last))}")

    def key(self):
        return self.store["boards"].get(self.board)

    async def prove(self, conn, nb, slot=None, key=None, good=True):
        """Writes a proof; returns (status, result frame, nw, key)."""
        entry = self.key()
        slot = entry["slot"] if slot is None else slot
        key = bytes.fromhex(entry["key"]) if key is None else key
        nw = os.urandom(8)
        tag = gc.mac(key, 0x57, nb) if good else bytes(8)
        await conn.write(gc.AUTH, bytes([PROTO, 0x01, slot]) + nw + tag)
        result = await conn.read(gc.AUTH)
        status = result[2] if len(result) >= 3 and result[0] == PROTO and result[1] == 0x02 else None
        return status, result, nw, key

    async def challenge(self, conn):
        c = await conn.read(gc.AUTH)
        if len(c) >= 3 and c[0] == PROTO and c[1] == 0x02:
            return None  # a result: the OS reattached an authenticated link
        if len(c) < 10 or c[0] != PROTO or c[1] != 0x00:
            raise CannotRun(f"unexpected AUTH read {c.hex(' ')}")
        return bytes(c[2:10])

    async def fresh(self, old_nb=None, settle=0.0):
        """A connection on a fresh link (B8): (conn, Nb), or (None, None) when the OS keeps reattaching."""
        for wait in (settle, 15.0):
            if wait >= 1:
                self.note(f"waiting {wait:.0f} s for the OS to release the link")
            if wait:
                await asyncio.sleep(wait)
            conn = await self.connect()
            nb = await self.challenge(conn)
            # The same Nb again after the 15 s gap is the board's, not a reattached link: the caller's B8 FAIL.
            if nb is not None and (nb != old_nb or wait == 15.0):
                return conn, nb
            await conn.close()
        return None, None

    # --- phases ---

    async def discover(self):
        self.note(f"written for spec revision {SPEC_REVISION} ({SPEC_DATE})")
        if SPEC_PATH.exists():
            rev, date, _ = parse_spec(SPEC_PATH.read_text(encoding="utf-8"))
            if (rev, date) != (SPEC_REVISION, SPEC_DATE):
                self.note(f"WARNING: docs/garmin-protocol.md is revision {rev} ({date}): the checks may be out of date")
        self.note("scanning 10 s for scoreboards")
        t0 = time.monotonic()
        want = self.opts.board.lower() if self.opts.board else None
        if want:
            self.board = want
        found = await self.scan(10.0)
        if want:
            if want not in found:
                raise CannotRun(f"board {want} not advertising (company 0xFFFF + SCBD)")
        elif not found:
            raise CannotRun("no scoreboard advertising (company 0xFFFF + SCBD)")
        elif len(found) > 1:
            for board in sorted(found):
                print(f"  board {board}  (Scoreboard {board[4:].upper()})")
            raise CannotRun("several boards in range: pick one with --board <id>")
        else:
            self.board = next(iter(found))
            self.adverts = list(found[self.board][1])
            self.pairing_seen = [(t, bool(p[9] & 1)) for t, p in self.adverts]
        device, payloads, names, uuids = found[self.board]
        self.device = device
        self.note(f"board {self.board}")
        first = payloads[0][0] - t0
        layout = [p for _, p in payloads if len(p) != 12 or p[:4] != gc.MAGIC or p[4] != PROTO
                  or p[5:9] != bytes.fromhex(self.board)[::-1]]
        self.check(first <= 10.0 and not layout, [1],
                   f"advertising seen after {first:.1f} s, manufacturer data 12 B: magic, PROTO, board id, flags, code",
                   lambda: f"first advert after {first:.1f} s" if first > 10 else f"bad payload {layout[0].hex(' ')}")
        self.skip([1], "advertising stops at 4 connections; advert interval", PARTIAL[1])
        bad = [p for _, p in payloads if p[9] & 0xFE or (not p[9] & 1 and p[10:12] != b"\0\0")
               or (p[9] & 1 and struct.unpack_from("<H", p, 10)[0] > 9999)]
        self.check(not bad, [2], "advertised flags: only PAIRING; code 0 without it, 0-9999 with it",
                   f"payload {bad[0].hex(' ') if bad else ''}")
        name = f"Score-{self.board[4:].upper()}"
        self.check(name in names and gc.SERVICE in uuids, [4],
                   f"scan response: name {name} and the service UUID",
                   f"names {sorted(names)}, service UUID {'seen' if gc.SERVICE in uuids else 'missing'}")

    async def link_checks(self):
        """Phase 1: GATT, pre-auth behaviour, first proof, fresh-connection state, the tournament gate."""
        old_nb = await self.pair_new() if not self.key() else None
        conn, nb = await self.fresh(old_nb=old_nb)
        if conn is None:
            conn, nb = await self.fresh(settle=15.0)
        if conn is None:
            raise CannotRun("the OS keeps reattaching an authenticated link: turn Bluetooth off and on, then rerun")
        try:
            version = await conn.read(gc.VERSION)
            self.check(len(version) >= 2 and version[0] == PROTO, [5], f"VERSION: PROTO {version[:1].hex()} firmware "
                       f"{version[1:].decode('ascii', 'replace')}", f"read {version.hex(' ')}")
            missing, wrong = [], []
            for uuid, props in GATT.items():
                ch = conn.char(uuid)
                if ch is None:
                    if uuid != gc.RESULTS:
                        missing.append(GATT_NAMES[uuid])
                    continue
                have = set(ch.properties)
                if not props <= have or have & {"write-without-response", "indicate"}:
                    wrong.append(f"{GATT_NAMES[uuid]} {sorted(have)}")
            self.results_present = conn.char(gc.RESULTS) is not None
            self.check(not missing and not wrong, [5], "GATT: every characteristic of section 6, write with response, "
                       "notify, no indicate" + ("" if self.results_present else " (RESULTS absent: level 1)"),
                       f"missing {missing}, properties {wrong}")
            # Before the proof (B9): reads answer [PROTO], writes are discarded, no notifies.
            pre = {name: await conn.read(uuid) for uuid, name in ((gc.STATE, "STATE"), (gc.ROSTER, "ROSTER"),
                                                                  (gc.TOURNAMENT, "TOURNAMENT"), (gc.RESULTS, "RESULTS"))
                   if conn.char(uuid) is not None}
            pairing = await conn.read(gc.PAIRING)
            junk_seq = conn.next_seq()
            await conn.write(gc.COMMAND, bytes([PROTO, CMD["sync"], junk_seq]))
            await conn.write(gc.ROSTER, bytes([PROTO, 1]))
            await conn.write(gc.TOURNAMENT, gc.build_cursor(gc.CUR_CHANGES, 1))
            if self.results_present:
                await conn.write(gc.RESULTS, struct.pack("<BH", PROTO, 1))
            await conn.write(gc.HEART, bytes([PROTO, 70]))
            await conn.subscribe_state()
            early = await conn.quiet(1.0)
            bad = {k: v.hex(" ") for k, v in pre.items() if v != bytes([PROTO])}
            self.check(not bad and not early, [9], "before the proof: STATE / ROSTER / TOURNAMENT / RESULTS read "
                       "[PROTO], no STATE notify", f"reads {bad}, {len(early)} notifies")
            self.check(pairing == bytes([PROTO, 0]), [8], "fresh connection: PAIRING reads NONE",
                       f"read {pairing[:3].hex(' ')}")
            # B12: a malformed proof (short, foreign PROTO) does not use the one proof up.
            await conn.write(gc.AUTH, bytes([PROTO, 0x01, 0]) + bytes(8))
            await conn.write(gc.AUTH, bytes([PROTO ^ 0x03, 0x01, self.key()["slot"]]) + bytes(16))
            again = await self.challenge(conn)
            status, result, nw, key = await self.prove(conn, nb)
            if status in (1, 2):
                self.note("the stored key was refused: pairing again")
                await conn.close()
                del self.store["boards"][self.board]
                return await self.relink()
            board_mac_ok = status == 0 and len(result) >= 11 and hmac.compare_digest(result[3:11], gc.mac(key, 0x42, nw))
            self.check(again == nb and board_mac_ok, [12], "malformed proofs ignored, then the proof: OK with the "
                       "board's MAC", f"challenge after malformed {again.hex() if again else 'gone'}, result {result.hex(' ')}")
            if not board_mac_ok:
                raise CannotRun("authentication failed: " + result.hex(" "))
            first = await conn.next_push(4.0)
            self.check(first is not None and first.full(), [9, 27], "STATE CCCD written before the proof: full state "
                       "pushed after it", "no push within 4 s" if first is None else f"short body {first.body.hex(' ')}")
            if first is None:
                raise CannotRun("no state after authentication")
            self.check(first.ack_seq == 0 and first.ack == APPLIED and first.seq == 1, [8, 24, 28],
                       "first push: stateSeq 1, ack (0, APPLIED): the COMMAND written before the proof was discarded",
                       f"stateSeq {first.seq}, ack ({first.ack_seq}, {ack_name(first.ack)})")
            roster0 = await conn.read(gc.ROSTER)
            tour0 = await conn.read(gc.TOURNAMENT)
            res0 = await conn.read(gc.RESULTS) if self.results_present else None
            status0 = gc.decode_status(tour0)
            ok = (len(roster0) >= 3 and roster0[1] == 0 and status0 is not None
                  and (res0 is None or (len(res0) >= 9 and struct.unpack_from("<H", res0, 1)[0] == 0)))
            self.check(ok, [8, 9], "fresh connection: ROSTER" + (" / RESULTS" if res0 else "") + " cursor 0, "
                       "TOURNAMENT cursor STATUS (cursor writes before the proof discarded)",
                       f"ROSTER {roster0[:3].hex(' ')}, TOURNAMENT {tour0[:2].hex(' ')}"
                       + (f", RESULTS {res0[:3].hex(' ')}" if res0 else ""))
            if status0 is None:
                raise CannotRun(f"TOURNAMENT STATUS unreadable after authentication: {tour0.hex(' ')}")
            precondition(status0, first)
            # B12: a later proof on the same connection is ignored, the result stays readable.
            await conn.write(gc.AUTH, bytes([PROTO, 0x01, self.key()["slot"]]) + os.urandom(8) + bytes(8))
            after = await conn.read(gc.AUTH)
            await asyncio.sleep(2.6)
            alive = conn.up and (await conn.command(CMD["sync"])) is not None
            self.check(after == result and alive, [12], "a second proof on the connection is ignored: result kept, "
                       "link kept past 2 s", f"result {after.hex(' ')}, link {'up' if alive else 'dropped'}")
            await self.oversize(conn)
            return nb
        finally:
            await conn.close()

    async def relink(self):
        await self.pair_new()
        return await self.link_checks()

    async def oversize(self, conn):
        """B6: a write over MAX_FRAME may be refused at the ATT level; the link and commands go on."""
        frame = bytes([PROTO, CMD["sync"], conn.next_seq()]) + bytes(gc.RECORD_SIZE)
        refused = False
        try:
            await conn.write(gc.COMMAND, frame)
        except Exception:  # the ATT error surfaces as a WinRT / bleak exception
            refused = True
        st = await conn.command(CMD["sync"])
        self.check(st is not None and st.ack == APPLIED, [6], f"21 B COMMAND write {'refused at the ATT level' if refused else 'accepted'}"
                   f", link usable (MTU {conn.client.mtu_size})", "no ack for a SYNC after it")
        self.skip([6], "MTU 23 without an exchange", PARTIAL[6])

    async def proof_checks(self, nb_a):
        """Phases 2-4: fresh connection after a 15 s gap; failed proofs; unauthenticated timeout; pairing probes."""
        self.note("disconnected; 15 s without touching the board, then a fresh connection")
        await asyncio.sleep(15.0)
        conn, nb = await self.fresh(old_nb=nb_a)
        if conn is None:
            self.skip([8], "fresh connection after a 15 s gap: new Nb", "could not run: the OS kept the link")
            self.skip([13], "failed proofs", "could not run: no fresh link")
            self.skip([11], "unauthenticated timeout", "could not run: no fresh link")
            return
        self.check(nb != nb_a, [8], "fresh connection after a 15 s gap: new Nb, unauthenticated", "the same Nb")
        try:
            t0 = time.monotonic()
            status, *_ = await self.prove(conn, nb, slot=SLOT_COUNT)
            t = time.monotonic()
            dropped = await self.wait_drop(conn, 5.0)
            # the read's latency blurs the board's clock start: accept either anchor (as B11)
            took = conn.dropped_at - t if dropped else None
            took_max = conn.dropped_at - t0 if dropped else None
            self.check(status == 2 and dropped and took <= 2.5 and took_max >= 1.5, [13],
                       "proof with slot 8: UNKNOWN_SLOT, link dropped 2 s later" + (f" ({took:.1f} s)" if dropped else ""),
                       f"status {status}, " + (f"dropped after {took:.1f} s" if dropped else "not dropped within 5 s"))
        finally:
            await conn.close()
        conn, nb = await self.fresh(settle=0.5)
        if conn is None:
            self.skip([13], "BAD_PROOF", "could not run: no fresh link")
        else:
            try:
                t0 = time.monotonic()
                status, result, _, _ = await self.prove(conn, nb, good=False)
                t = time.monotonic()
                dropped = await self.wait_drop(conn, 5.0)
                # the read's latency blurs the board's clock start: accept either anchor (as B11)
                took = conn.dropped_at - t if dropped else None
                took_max = conn.dropped_at - t0 if dropped else None
                self.check(status == 1 and dropped and took <= 2.5 and took_max >= 1.5, [13],
                           "proof with a wrong MAC: BAD_PROOF, link dropped 2 s later" + (f" ({took:.1f} s)" if dropped else ""),
                           f"status {status}, " + (f"dropped after {took:.1f} s" if dropped else "not dropped within 5 s"))
            finally:
                await conn.close()
        await self.unauth_and_pairing_probe()
        if self.opts.interactive:
            await self.interactive_pairing()

    async def wait_drop(self, conn, seconds):
        try:
            await asyncio.wait_for(conn.dropped.wait(), seconds)
            return True
        except asyncio.TimeoutError:
            return False

    async def unauth_and_pairing_probe(self, first=True):
        """B17 on an unauthenticated link (BAD_CODE / WINDOW_CLOSED, no key), then B11 on the same link."""
        window, code = await self.pairing_window()
        conn, nb = await self.fresh(settle=0.5)
        if conn is None:
            self.skip([11, 17], "unauthenticated timeout; pairing probe", "could not run: no fresh link")
            return
        try:
            probe = (code + 1) % CODES if window else 0
            await conn.write(gc.PAIRING, bytes([PROTO, 0x01]) + struct.pack("<H", probe))
            answer = await conn.read(gc.PAIRING)
            status = answer[2] if len(answer) >= 3 and answer[:2] == bytes([PROTO, 0x02]) else None
            if status == 0:
                self.key_taken = True
                self.check(False, [17], "pairing request with a wrong code: no key", "answered OK, a key was issued")
                raise CannotRun("a pairing probe with a wrong code was answered OK (a key was issued)")
            want = 2 if window else 1
            self.check(status == want, [17], f"pairing request with a wrong code while the window is "
                       f"{'open' if window else 'closed'}: {'BAD_CODE' if window else 'WINDOW_CLOSED'} readable at the write response",
                       f"read {answer[:3].hex(' ')}")
            if window and first:
                self.skip([17], "WINDOW_CLOSED", "the pairing window is open" + (" for good (B16)" if self.window_for_good() else ""))
            dropped = await self.wait_drop(conn, 13.0)
            lo, hi = (conn.dropped_at - conn.t_up, conn.dropped_at - conn.t_start) if dropped else (None, None)
            self.check(dropped and lo <= 11.0 and hi >= 9.0, [11], "unauthenticated link dropped 10 s after connect, "
                       "a pairing refusal does not restart the timer" + (f" ({lo:.1f}-{hi:.1f} s)" if dropped else ""),
                       f"dropped {lo:.1f}-{hi:.1f} s after connect" if dropped else "not dropped within 13 s")
        finally:
            await conn.close()

    def window_for_good(self):
        return bool(self.pairing_seen) and all(flag for _, flag in self.pairing_seen)

    async def interactive_pairing(self):
        window, _ = await self.pairing_window()
        if not window:
            await self.ask("Open the pairing window on the board (e.g. CONFIG > BLUETOOTH > PAIR), then press Enter")
            window, code = await self.pairing_window(8.0)
            if not window:
                self.skip([17], "BAD_CODE", "the pairing window did not open")
            else:
                await self.unauth_and_pairing_probe(first=False)
        answer = (await self.ask("B15: if the board has a pairing screen, open it now (the window open), then press "
                                 "Enter; type s and Enter to skip")).strip().lower()
        if answer == "s":
            self.skip([15], "pairing window closes when the person leaves it", "skipped at the prompt")
            return
        window, code = await self.pairing_window(8.0)
        if not window:
            self.skip([15], "pairing window closes when the person leaves it", "the window is not open")
            return
        if self.key_taken:
            await self.ask("Leave the pairing screen now, then press Enter")
            window, _ = await self.pairing_window(6.0)
            self.check(not window, [15], "leaving the pairing screen clears the advertised PAIRING flag",
                       "flag still set")
            self.skip([15], "unread OK result wiped when the window closes", "this run already took its one key")
            return
        print("  This check takes one of the board's 8 pairing slots (the slot used longest ago is re-issued when "
              "all are taken); the key is never read.")
        await self.ask("Get ready to leave the pairing screen: press Enter, then leave it within 8 s")
        conn, _ = await self.fresh(settle=0.5)
        if conn is None:
            self.skip([15], "pairing window closes when the person leaves it", "could not run: no fresh link")
            return
        try:
            await conn.write(gc.PAIRING, bytes([PROTO, 0x01]) + struct.pack("<H", code))
            self.key_taken = True
            wiped = False
            deadline = time.monotonic() + 9.5
            while time.monotonic() < deadline and conn.up:
                read = await conn.read(gc.PAIRING)
                if read[:2] == bytes([PROTO, 0]):
                    wiped = True
                    break
                await asyncio.sleep(0.5)
        finally:
            await conn.close()
        window, _ = await self.pairing_window(6.0)
        self.check(wiped and not window, [15], "leaving the pairing screen: PAIRING flag cleared, the unread OK "
                   "result reads NONE", f"unread result {'wiped' if wiped else 'still readable or link gone'}, "
                   f"flag {'set' if window else 'cleared'}")

    async def pair_new(self):
        """Takes the run's one key (B17, B18); the stored key is used whenever the board accepts it."""
        if self.key_taken:
            raise CannotRun("pairing failed and this run already took its one key")
        window, code = await self.pairing_window()
        if not window and self.opts.interactive:
            await self.ask("No key for this board: open its pairing window, then press Enter")
            window, code = await self.pairing_window(8.0)
        if not window:
            raise CannotRun("no key for this board and its pairing window is closed: open it (e.g. CONFIG > "
                            "BLUETOOTH > PAIR) and rerun, or use --interactive")
        print("  Pairing: this takes one of the board's 8 pairing slots (the slot used longest ago is re-issued "
              "when all are taken).", flush=True)
        conn, nb = await self.fresh(settle=0.5)
        if conn is None:
            raise CannotRun("no fresh link to pair on")
        try:
            await conn.write(gc.PAIRING, bytes([PROTO, 0x01]) + struct.pack("<H", (code + 1) % CODES))
            bad = await conn.read(gc.PAIRING)
            self.check(bad[:3] == bytes([PROTO, 0x02, 2]), [17], "pairing with a wrong code: BAD_CODE, link stays open",
                       f"read {bad[:3].hex(' ')}")
            await conn.write(gc.PAIRING, bytes([PROTO, 0x01]) + struct.pack("<H", code))
            self.key_taken = True
            result = await conn.read(gc.PAIRING)
            if len(result) < 20 or result[:3] != bytes([PROTO, 0x02, 0]):
                self.check(False, [17], "pairing with the advertised code: OK readable at the write response",
                           f"read {result[:3].hex(' ')}")
                raise CannotRun("pairing refused")
            entry = {"slot": result[3], "key": bytes(result[4:20]).hex(), "address": self.device.address}
            self.store["boards"][self.board] = entry
            self.store["last"] = self.board
            gc.save_keys(self.opts.keys, self.store)
            self.note(f"paired: board slot {entry['slot']} (key in the key store)")
            self.check(True, [17], "pairing with the advertised code (a retry on the same link): OK readable at the "
                       "write response")
            await conn.write(gc.PAIRING, bytes([PROTO, 0x01]) + struct.pack("<H", code))
            again = await conn.read(gc.PAIRING)
            self.check(again == result, [18], "a second pairing request on the connection is ignored: the unread "
                       "OK result and its key survive", "result changed")
            status, *_ = await self.prove(conn, nb)
            if status != 0:
                raise CannotRun("the new key was refused")
            return nb
        finally:
            await conn.close()

    # --- main session ---

    async def session(self):
        conn, nb = await self.fresh(settle=0.5)
        if conn is None:
            conn, nb = await self.fresh(settle=15.0)
        if conn is None:
            raise CannotRun("no fresh link for the main session")
        self.conn = conn
        await conn.subscribe_state()
        status, result, nw, key = await self.prove(conn, nb)
        if status != 0 or not hmac.compare_digest(result[3:11], gc.mac(key, 0x42, nw)):
            raise CannotRun(f"authentication refused: {result.hex(' ')}")
        first = await conn.next_push(4.0)
        if first is None:
            raise CannotRun("no state push within 4 s of subscribing")
        self.menu_seen = precondition(await conn.status(), first)
        where = screen_name(first.screen)
        if self.menu_seen:
            self.sports = [s for s in first.entries if s in gc.SPORTS and s != 0]
            self.check(first.full() and self.sports, [61], f"MENU body {len(first.body)} B, sports "
                       f"{[gc.SPORTS[s] for s in self.sports]}", f"body {first.body.hex(' ')}")
        else:
            self.remote = False
            self.check(first.full(), [61], f"no tournament: {where} with its full body", f"body {first.body.hex(' ')}")
            self.note(f"the board shows {where}, not MENU: level-2 checks not run")
        roster = await conn.read_roster()
        crc = gc.roster_crc(roster)
        self.check(crc == first.roster_version, [61], "rosterVersion = CRC of the ROSTER entries read",
                   f"rosterVersion {first.roster_version:08x}, read entries give {crc:08x}")
        await self.state_read(conn)
        pushes = await conn.quiet(3.0)
        self.check(not pushes, [27], f"no periodic pushes (3 s idle on {where})", f"{len(pushes)} pushes")
        await self.command_checks(conn)
        wanted = self.opts.sport
        if self.menu_seen:
            unlisted = [s for s in wanted if s not in self.sports]
            if unlisted:
                self.note(f"not on this board's MENU, not checked: {[gc.SPORTS.get(s, s) for s in unlisted]}")
        # Squash first: its game is the shortest that crosses a game ball.
        plan = sport_plan(self.sports, wanted)
        if not plan:
            raise CannotRun("none of the requested sports is on the board's MENU")
        tried = []
        for n, sport in enumerate(plan):
            if self.ours is not None:
                rest = ", ".join(gc.SPORTS[s] for s in plan[n:])
                self.note(f"not run: {rest} (a level-1 board leaves a tournament only by a person: --interactive)")
                break
            first_run = not any(r for _, r in tried)
            ran = await self.sport_run(conn, sport, first=first_run)
            tried.append((sport, ran))
            if ran and first_run and self.remote:
                await self.menu_checks(conn)
        if not any(r for _, r in tried):
            names = ", ".join(gc.SPORTS[s] for s, _ in tried)
            self.check(False, [61], "BEGIN_TOURNAMENT with no tournament: APPLIED for a sport the board plays",
                       f"INVALID for {names}")
            raise CannotRun("the board joined no tournament")
        await self.final_checks(conn)

    async def state_read(self, conn):
        await asyncio.sleep(0.2)
        conn.drain()
        last = conn.last
        read = await conn.read(gc.STATE)
        ok = (len(read) >= 4 and read[0] == PROTO and read[1] == last.seq and read[3:] == last.body[:17]
              and read[2] >> 4 == 0)
        self.check(ok, [29], f"STATE read on {screen_name(last.screen)}: chunk 0 of the last body, its stateSeq, "
                   "this connection's ack", f"read {read.hex(' ')}, last push {last.seq}: {last.body[:17].hex(' ')}")
        nxt = await conn.command(CMD["sync"])
        self.check(nxt is not None and nxt.seq == (last.seq + 1) & 0xFF, [29], "a STATE read is not counted as a push",
                   f"next push stateSeq {nxt.seq if nxt else None}, expected {(last.seq + 1) & 0xFF}")

    async def command_checks(self, conn):
        """B21-B24 with no tournament; WRONG_SCREEN only on MENU (B23's screen rules are level 2)."""
        await conn.raw(bytes([PROTO, CMD["sync"]]))
        short = await conn.quiet(1.0)
        await conn.raw(bytes([0x01, CMD["sync"], conn.next_seq()]))
        foreign = await conn.quiet(1.0)
        self.check(not short and not foreign, [21], "COMMAND shorter than 3 B or with a foreign PROTO: dropped, no ack",
                   f"{len(short)} pushes after the short write, {len(foreign)} after the foreign one")
        bad = []
        for cid in (0x00, 0x0C, 0x12, 0x15, 0xFF):
            st = await conn.command(cid)
            if st is None or st.ack != UNKNOWN_CMD:
                bad.append(f"{cid:#04x}: {ack_name(st.ack) if st else 'no ack'}")
        self.check(not bad, [21, 24], "ids 0x00 0x0C 0x12 0x15 0xFF: UNKNOWN_CMD, pushed", "; ".join(bad))
        st = await conn.command(CMD["ack_changes"], b"\x01\x02")
        self.check(st is not None and st.ack == MALFORMED, [21], "ACK_CHANGES 2 B short of its size: MALFORMED",
                   f"{ack_name(st.ack) if st else 'no ack'}")
        st = await conn.command(CMD["sync"], b"\xAA\xBB\xCC\xDD")
        self.check(st is not None and st.ack == APPLIED, [21, 22], "SYNC with 4 bytes beyond its size: APPLIED",
                   f"{ack_name(st.ack) if st else 'no ack'}")
        self.sync_screens[conn.last.screen if conn.last else MENU] = st is not None and st.ack == APPLIED
        s = conn.next_seq()
        first = await conn.command(0x15, seq=s)
        dup = await conn.command(CMD["sync"], seq=s)
        ok = (first is not None and first.ack == UNKNOWN_CMD and dup is not None and dup.ack_seq == s
              and dup.ack == UNKNOWN_CMD)
        self.check(ok, [21, 24], "a rejected command's seq becomes the last one: the same seq again is a duplicate "
                   "(not applied, ack unchanged, state pushed)", f"first {ack_name(first.ack) if first else None}, "
                   f"repeat {ack_name(dup.ack) if dup else 'no push'}")
        side = await conn.command(CMD["set_side"], bytes([0]) + struct.pack("<I", 0x12345678))
        ack = await conn.command(CMD["ack_changes"], struct.pack("<IH", 0x12345678, 1))
        status = await conn.status()
        refused = (INVALID, WRONG_SCREEN)
        ok = (side is not None and side.ack in refused and ack is not None and ack.ack in refused
              and status.tournament_id == 0)
        self.check(ok, [63], "no tournament: SET_SIDE and ACK_CHANGES refused (INVALID or WRONG_SCREEN), "
                   "STATUS still shows none", f"SET_SIDE {ack_name(side.ack) if side else 'no ack'}, ACK_CHANGES "
                   f"{ack_name(ack.ack) if ack else 'no ack'}, STATUS id {status.tournament_id:08x}")
        if not self.menu_seen:
            return
        st = await conn.command(CMD["set_side"], bytes([9]) + struct.pack("<I", 1))
        self.check(st is not None and st.ack == WRONG_SCREEN, [23], "SET_SIDE with a bad side on MENU: WRONG_SCREEN "
                   "before INVALID", f"{ack_name(st.ack) if st else 'no ack'}", level=2)
        st = await conn.command(CMD["ack_changes"], struct.pack("<IH", 1, 1))
        self.check(st is not None and st.ack == WRONG_SCREEN, [23], "ACK_CHANGES on MENU: WRONG_SCREEN",
                   f"{ack_name(st.ack) if st else 'no ack'}", level=2)

    # --- tournaments ---

    def new_roster(self, n):
        names = ("ALFA", "BRAVO", "CHARLIE")
        colours = ((0xFF, 0x00, 0x00), (0x00, 0x40, 0xFF), (0x00, 0xC0, 0x30))
        uids = set()
        while len(uids) < n:
            uids.add(random.randint(0x10000000, 0xFFFFFFFE))
        return [(uid, *colours[i], names[i]) for i, uid in enumerate(sorted(uids))]

    async def begin(self, conn, tid, sport, roster, crc=None):
        await conn.stage(roster)
        self.sent.add(tid)
        st = await conn.command(CMD["begin_tournament"], struct.pack(
            "<IBBI", tid, sport, len(roster), gc.roster_crc(roster) if crc is None else crc))
        if st is not None and st.ack == APPLIED and self.ours is None:
            self.ours = tid
        return st

    async def sport_run(self, conn, sport, first):
        """One sport's tournament; False when a board without MENU answers its BEGIN INVALID (not played)."""
        name = gc.SPORTS[sport]
        self.note(f"--- {name} ---")
        tid = random.randint(1, 0xFFFFFFFF)
        roster = self.new_roster(3)
        two = roster[:2]
        where = screen_name(conn.last.screen) if conn.last else "?"
        stage_check = single = None
        if first:
            st = await self.begin(conn, tid, sport, roster[:1])
            single = st.ack if st else None
            if single == APPLIED:
                self.check(False, [65], "BEGIN_TOURNAMENT with 1 entry: INVALID", "APPLIED")
                raise CannotRun("the board took a tournament of 1 entry")
            st = await self.begin(conn, tid, sport, two, crc=gc.roster_crc(two) ^ 1)
            bad_crc = st is not None and st.ack == INVALID
            self.sent.add(tid)
            st = await conn.command(CMD["begin_tournament"], struct.pack("<IBBI", tid, sport, 2, gc.roster_crc(two)))
            if st is not None and st.ack == APPLIED and self.ours is None:
                self.ours = tid
            stage_check = (bad_crc and st is not None and st.ack == INVALID,
                           f"wrong crc {bad_crc}, then {ack_name(st.ack) if st else 'no ack'}")
        st = await self.begin(conn, tid, sport, two)
        if st is not None and st.ack in (WRONG_SCREEN, BUSY) and not self.menu_seen:
            raise CannotRun(f"BEGIN_TOURNAMENT on {where}: {ack_name(st.ack)}. A board with the level-2 screens joins on "
                            "MENU only: bring it to MENU, then rerun; a level-1 board must take it on any screen (B61)")
        if st is not None and st.ack == INVALID and not self.menu_seen:
            self.note(f"BEGIN_TOURNAMENT {name}: INVALID, taken as a sport this board does not play")
            return False
        if stage_check is not None:
            self.check(stage_check[0], [39], "BEGIN_TOURNAMENT with a wrong roster_crc: INVALID, the stage cleared "
                       "(a BEGIN without restaging: INVALID)", stage_check[1])
        if st is None or st.ack != APPLIED:
            self.check(False, [61], f"BEGIN_TOURNAMENT {name} with no tournament ({where}): APPLIED",
                       f"{ack_name(st.ack) if st else 'no ack'}")
            raise CannotRun(f"the board did not join a {name} tournament")
        self.ours = tid
        if first:
            # Reported only now: before a join of this sport, INVALID could be the sport's.
            self.check(single == INVALID, [65], "BEGIN_TOURNAMENT with 1 entry: INVALID",
                       ack_name(single) if single is not None else "no ack")
        if self.menu_seen:
            joined = st if st.screen != MENU else await conn.next_push(3.0)
            self.check(joined is not None and joined.screen != MENU, [61],
                       f"BEGIN_TOURNAMENT {name} on MENU: APPLIED, MENU left at once",
                       f"next push {screen_name(joined.screen) if joined else 'none'}", level=2)
            if joined is None or joined.screen == MENU:
                raise CannotRun("the board stayed on MENU after joining")
        else:
            self.check(True, [61], f"BEGIN_TOURNAMENT {name} with no tournament ({where}): APPLIED")
            # Its screen after a join is its own: PLAYING if it starts a game by itself, else anything.
            joined = await conn.wait_push(lambda p: p.screen == PLAYING, 2.0) or conn.last
        # Unbound until a STATUS read (section 20, Binding): a tombstone and an ACK are dropped.
        ghost = gc.Record(random.randint(1, 0xFFFFFFFF), 1, 1, 0, 0, 0, 0, gc.FLAG_DELETED)
        await conn.put(ghost)
        unbound_ack = await conn.command(CMD["ack_changes"], struct.pack("<IH", tid, 1))
        status = await conn.status()
        expect = dict(tournament_id=tid, sport=sport, roster_count=2, roster_crc=gc.roster_crc(two), changes_to=0,
                      games_count=0, games_crc=0xD202EF8D)
        diffs = {k: getattr(status, k) for k, v in expect.items() if getattr(status, k) != v}
        self.check(not diffs and status.log_epoch != 0, [61], "STATUS after the join: id, sport, "
                   "roster, no changes, no games, log_epoch set", f"differs: {diffs}")
        if first:
            self.check(unbound_ack is not None and unbound_ack.ack == INVALID and status.changes_to == 0, [37],
                       "unbound connection: a tombstone dropped, ACK_CHANGES INVALID",
                       f"changes_to {status.changes_to}, ACK {ack_name(unbound_ack.ack) if unbound_ack else None}")
        entries = await conn.read_roster()
        self.check(entries == two and joined.roster_version == gc.roster_crc(two), [61],
                   "ROSTER serves the staged roster, rosterVersion = roster_crc",
                   f"read {entries}, rosterVersion {joined.roster_version:08x}")
        self.full_bodies(conn)
        if first:
            st = await conn.command(CMD["focus"], struct.pack("<I", 0))
            self.remote = self.menu_seen and st is not None and st.ack == WRONG_SCREEN
            self.check(st is not None and st.ack in (WRONG_SCREEN, UNKNOWN_CMD), [23],
                       f"FOCUS on {screen_name(joined.screen)}: WRONG_SCREEN (level 2) or UNKNOWN_CMD (level 1)",
                       f"{ack_name(st.ack) if st else 'no ack'}")
            self.note("watch remote control present: level-2 screen checks run" if self.remote
                      else "level 1: the board's own screen flow, level-2 checks not checked")
            await self.adverts_in_tournament()
            st = await conn.command(CMD["begin_tournament"], struct.pack("<IBBI", tid, sport, 2, gc.roster_crc(two)))
            self.check(st is not None and st.ack == INVALID, [39], "BEGIN_TOURNAMENT APPLIED cleared the stage: a "
                       "BEGIN without restaging answers INVALID", f"{ack_name(st.ack) if st else 'no ack'}")
            st = await self.begin(conn, tid ^ 0x5A5A5A5A, sport, roster)
            same = await conn.status()
            self.check(st is not None and st.ack == INVALID and same.tournament_id == tid and same.roster_count == 2, [23],
                       "BEGIN_TOURNAMENT with another id in a tournament: INVALID, nothing changed",
                       f"{ack_name(st.ack) if st else 'no ack'}, STATUS id {same.tournament_id:08x} roster {same.roster_count}")
            st = await self.begin(conn, tid, sport, roster)
            grown = await conn.status()
            ok = (st is not None and st.ack == APPLIED and (st.screen == joined.screen or not self.menu_seen)
                  and grown.roster_count == 3 and grown.roster_crc == gc.roster_crc(roster))
            if ok and st.roster_version != gc.roster_crc(roster):
                nxt = await conn.wait_push(lambda p: p.roster_version == gc.roster_crc(roster), 2.0)
                ok = nxt is not None
            self.check(ok, [39], "roster growth: BEGIN_TOURNAMENT same id on a sport screen, the screen stays, "
                       "rosterVersion = the new roster_crc", f"{ack_name(st.ack) if st else 'no ack'}, roster "
                       f"{grown.roster_count}, screen {screen_name(st.screen) if st else None}")
            await self.set_side_checks(conn, roster)
        else:
            roster = two
        held = await self.record_checks(conn, tid, sport, roster, first)
        await self.ack_checks(conn, tid, first)
        if self.remote:
            await self.screens_to_playing(conn, sport, roster, first)
        elif not await self.level1_to_playing(conn, sport):
            await self.leave_level1(conn, tid)
            return True
        game = await self.play(conn, sport, first)
        if game is not None:
            await self.record_of_game(conn, sport, game, held)
        if self.remote:
            await self.screens_after_game(conn, sport, tid, roster, first)
        else:
            await self.leave_level1(conn, tid)
        return True

    async def adverts_in_tournament(self):
        found = await self.scan(4.0, until=lambda b, _: b == self.board)
        payloads = [p for _, p in found.get(self.board, [None, []])[1]]
        base = self.adverts[0][1] if self.adverts else None
        changed = [p for p in payloads if base is not None and (p[:9] != base[:9] or len(p) != len(base))]
        self.check(payloads and not changed, [2], "advertising unchanged in a tournament (no screen or tournament data)",
                   lambda: "no advert seen" if not payloads else f"payload {changed[0].hex(' ')}")

    def full_bodies(self, conn):
        bad = [st for st in conn.history if not st.full()]
        for st in bad:
            if st.body not in self.short_bodies:
                self.short_bodies.append(st.body)

    async def set_side_checks(self, conn, roster):
        a, b, c = (e[0] for e in roster)
        st = await conn.command(CMD["set_side"], bytes([0]) + struct.pack("<I", c))
        # A level-1 board's screen may not show the pair (B61); then only the acks are checked.
        shown = st is not None and st.screen in (MATCH_START, INTRO, PLAYING)
        moved = st is not None and st.ack == APPLIED and (not shown or (st.left == c and st.right == b))
        bad = []
        for side, uid, why in ((1, c, "the other side's uid"), (0, 0x0BADBEEF, "a uid not in the roster"),
                               (2, a, "side 2")):
            r = await conn.command(CMD["set_side"], bytes([side]) + struct.pack("<I", uid))
            if r is None or r.ack != INVALID:
                bad.append(f"{why}: {ack_name(r.ack) if r else 'no ack'}")
        same = await conn.command(CMD["set_side"], bytes([0]) + struct.pack("<I", c))
        back = await conn.command(CMD["set_side"], bytes([0]) + struct.pack("<I", a))
        ok = (moved and not bad and same is not None and same.ack == APPLIED and (not shown or same.left == c)
              and back is not None and back.ack == APPLIED and (not shown or back.left == a))
        self.check(ok, [23], "SET_SIDE (20.7): APPLIED moves the entry to that side; INVALID for the other side's "
                   "uid, an unknown uid, side 2; the current uid APPLIED with no change",
                   f"moved {moved}, {'; '.join(bad)}, repeat {ack_name(same.ack) if same else None}, "
                   f"back {ack_name(back.ack) if back else None}")

    async def record_checks(self, conn, tid, sport, roster, first):
        """B34 / B37 / B54: RECORD writes merged by the 20.2 rule; returns the records the board holds."""
        held = {}
        a, b = roster[0][0], roster[1][0]
        good, edit, tie, illegal = RECORD_SCORES[sport]
        status = await conn.status()
        changes = status.changes_to

        async def write(rec, should_change):
            nonlocal changes
            await conn.put(rec)
            st = await conn.status()
            if should_change:
                held[rec.id] = gc.merge(held.get(rec.id), rec)
            want_changes = changes + (1 if should_change else 0)
            count, crc = gc.games_crc(held.values())
            ok = st.changes_to == want_changes and st.games_count == count and st.games_crc == crc
            changes = st.changes_to
            return ok, f"changes_to {st.changes_to} (expected {want_changes}), games {st.games_count}/{count}"

        def order():
            return gc.next_order(held.values())

        ghost = gc.Record(random.randint(1, 0xFFFFFFFF), 3, order(), 0, 0, 0, 0, gc.FLAG_DELETED)
        ok, why = await write(ghost, True)
        if first:
            self.check(ok, [37], "tombstone of an unknown id (no roster or score check): stored, one change", why)
        r1 = gc.Record(random.randint(1, 0xFFFFFFFF), 0, order(), a, b, *good, 0)
        steps = [("a new record stored", r1, True)]
        if first:
            r1e = gc.edit_record(r1, score_a=edit[0], score_b=edit[1])
            r1t = r1e._replace(score_a=tie[0], score_b=tie[1])
            tie_wins = gc.merge(r1e, r1t) == r1t
            steps += [("rev + 1 replaces it", r1e, True), ("an older rev is a no-op", r1, False),
                      ("same rev: the larger image wins", r1t, tie_wins)]
            dead = gc.delete_record(r1t if tie_wins else r1e)
            steps += [("a tombstone replaces it", dead, True),
                      ("a live record over a tombstone is a no-op (delete sticky)",
                       gc.edit_record(dead)._replace(flags=0), False)]
        bad = []
        for what, rec, change in steps:
            ok, why = await write(rec, change)
            if not ok:
                bad.append(f"{what}: {why}")
        self.check(not bad, [34], "RECORD merge (20.2): " + ", ".join(w for w, _, _ in steps) + "; "
                   "STATUS right after each write shows the result", "; ".join(bad))
        if first:
            r2 = gc.Record(random.randint(1, 0xFFFFFFFF), 0, order(), b, a, *good, 0)
            ok, why = await write(r2, True)
            drops = [("id 0", r2._replace(id=0, rev=0)), ("order 0", gc.Record(random.randint(1, 0xFFFFFFFF), 0, 0, a, b, *good, 0)),
                     ("a reserved flag", gc.Record(random.randint(1, 0xFFFFFFFF), 0, order(), a, b, *good, 0x04)),
                     ("a changed order", gc.edit_record(r2)._replace(order=r2.order + 1)),
                     ("equal uids", gc.Record(random.randint(1, 0xFFFFFFFF), 0, order(), a, a, *good, 0)),
                     ("a uid not in the roster", gc.Record(random.randint(1, 0xFFFFFFFF), 0, order(), a, 0x0BADBEEF, *good, 0))]
            bad = [] if ok else [f"setup: {why}"]
            for what, rec in drops:
                ok, why = await write(rec, False)
                if not ok:
                    bad.append(f"{what}: {why}")
            self.check(not bad, [34], "RECORD writes dropped: " + ", ".join(w for w, _ in drops), "; ".join(bad))
            rec = gc.Record(random.randint(1, 0xFFFFFFFF), 0, order(), a, b, *illegal, 0)
            ok, why = await write(rec, False)
            self.check(ok, [54], f"a live RECORD with a score that is no legal finished game ({illegal[0]}:{illegal[1]}): "
                       "dropped", why)
        walked = await conn.walk(gc.CUR_RECORDS, 0)
        status = await conn.status()
        ok = walked is not None and sorted(r.wire() for r in walked[0]) == sorted(r.wire() for r in held.values())
        count, crc = gc.games_crc(walked[0]) if walked else (None, None)
        self.check(ok and walked[1] == len(held) and (count, crc) == (status.games_count, status.games_crc), [34],
                   "RECORDS walk: every stored record (tombstones too), END seq = their count, games_crc as STATUS",
                   f"walk {len(walked[0]) if walked else None} records, END {walked[1] if walked else None}, held {len(held)}")
        changes = await conn.walk(gc.CUR_CHANGES, 1)
        self.check(changes is not None and not changes[0] and changes[1] == status.changes_to, [34],
                   "CHANGES walk from 1: this connection's own writes skipped, END seq = changes_to",
                   f"{len(changes[0]) if changes else None} records, END {changes[1] if changes else None}, "
                   f"changes_to {status.changes_to}")
        self.end_seq = changes[1] if changes else 0
        return held

    async def ack_checks(self, conn, tid, first):
        if first:
            st = await conn.command(CMD["ack_changes"], struct.pack("<IH", tid ^ 1, self.end_seq))
            self.check(st is not None and st.ack == INVALID, [34, 64], "ACK_CHANGES for another tournament id: INVALID",
                       f"{ack_name(st.ack) if st else 'no ack'}")
            st = await conn.command(CMD["ack_changes"], struct.pack("<IH", tid, self.end_seq + 1))
            self.check(st is not None and st.ack == INVALID, [64],
                       f"ACK_CHANGES up to {self.end_seq + 1}, past changes_to {self.end_seq}: INVALID",
                       f"{ack_name(st.ack) if st else 'no ack'}")
        st = await conn.command(CMD["ack_changes"], struct.pack("<IH", tid, self.end_seq))
        self.check(st is not None and st.ack == APPLIED, [34], f"ACK_CHANGES up to END {self.end_seq}: APPLIED",
                   f"{ack_name(st.ack) if st else 'no ack'}")

    async def pull_ack(self, conn, tid):
        status = await conn.status()
        walked = await conn.walk(gc.CUR_CHANGES, self.end_seq + 1)
        if walked is None or status is None or status.tournament_id != tid:
            return None
        self.end_seq = walked[1]
        st = await conn.command(CMD["ack_changes"], struct.pack("<IH", tid, self.end_seq))
        return walked[0] if st is not None and st.ack == APPLIED else None

    # screens (level 2)

    def acked_shows(self, name, st, screen):
        """B25: the push acking an in-mode command shows its new screen."""
        self.acks_screen.setdefault(name, []).append(st is not None and st.ack == APPLIED and st.screen == screen)

    async def cmd_to(self, conn, name, screen, args=b""):
        st = await conn.command(CMD[name], args)
        self.acked_shows(name, st, screen)
        if st is not None and st.ack == APPLIED and st.screen != screen:
            st = await conn.wait_push(lambda p: p.screen == screen, 3.0) or st
        return st

    async def sync_on(self, conn):
        st = await conn.command(CMD["sync"])
        if conn.last is not None:
            self.sync_screens[conn.last.screen] = st is not None and st.ack == APPLIED

    async def screens_to_playing(self, conn, sport, roster, first):
        a, b = roster[0][0], roster[1][0]
        st = conn.last
        if first:
            self.check(st.screen == MATCH_START and st.left == a and st.right == b, [44],
                       "MATCH_START after the join: roster entries 0 (left) and 1 (right)",
                       f"{screen_name(st.screen)} {st.left and f'{st.left:08x}'} vs {st.right and f'{st.right:08x}'}")
            await self.sync_on(conn)
            quiet = await conn.quiet(2.0)
            self.check(not quiet, [27], "no periodic pushes (2 s idle on MATCH_START)", f"{len(quiet)} pushes")
            bad = []
            for args, why in ((struct.pack("<II", a, a), "the same uid twice"),
                              (struct.pack("<II", 0x0BADBEEF, b), "a uid not in the roster")):
                r = await conn.command(CMD["set_pair"], args)
                if r is None or r.ack != INVALID:
                    bad.append(f"{why}: {ack_name(r.ack) if r else 'no ack'}")
            r = await conn.command(CMD["set_pair"], struct.pack("<II", b, a))
            swapped = r is not None and r.ack == APPLIED and (r.left, r.right) == (b, a)
            r2 = await conn.command(CMD["swap_sides"])
            back = r2 is not None and r2.ack == APPLIED and (r2.left, r2.right) == (a, b)
            self.check(not bad and swapped and back, [44], "SET_PAIR: INVALID for equal or unknown uids, APPLIED sets "
                       "the pair; SWAP_SIDES swaps it", f"{'; '.join(bad)} set {swapped} swap {back}")
            st = await self.cmd_to(conn, "start_match", INTRO)
            st = await self.cmd_to(conn, "back", MATCH_START)
            ok_back = st is not None and st.screen == MATCH_START
            st = await self.cmd_to(conn, "start_match", INTRO)
            t = st.at if st else time.monotonic()
            await self.sync_on(conn)
            play = await conn.wait_push(lambda p: p.screen == PLAYING, 10.0)
            took = play.at - t if play else None
            self.check(ok_back and play is not None and play.ls == 0 and play.rs == 0, [45],
                       "INTRO: BACK -> MATCH_START; START_MATCH -> INTRO, which ends by itself -> PLAYING at 0:0"
                       + (f" after {took:.1f} s (ours 1.2-1.6 s)" if play else ""),
                       f"BACK {ok_back}, PLAYING {'never' if play is None else f'{play.ls}:{play.rs}'}")
            st = await conn.command(CMD["back"])
            self.check(st is not None and st.ack == WRONG_SCREEN and st.screen == PLAYING, [47],
                       "BACK on PLAYING: WRONG_SCREEN (no command discards a running game)",
                       f"{ack_name(st.ack) if st else 'no ack'}")
            await self.sync_on(conn)
            await self.state_read(conn)
            await self.heart_check(conn)
            st = await self.cmd_to(conn, "undo", MATCH_START, b"\x00")
            self.check(st is not None and st.screen == MATCH_START, [46] if sport != 4 else [59],
                       "UNDO at 0:0 (padel: at the set's start) -> MATCH_START, no record",
                       f"{screen_name(st.screen) if st else 'no ack'}")
            await self.cmd_to(conn, "start_match", INTRO)
        else:
            await self.cmd_to(conn, "start_match", INTRO)
        st = await self.cmd_to(conn, "skip", PLAYING)
        if st is None or st.screen != PLAYING:
            st = await conn.wait_push(lambda p: p.screen == PLAYING, 5.0)
        if first:
            self.check(st is not None and st.screen == PLAYING and st.ls == 0 and st.rs == 0, [45],
                       "SKIP on INTRO -> PLAYING at 0:0", f"{screen_name(st.screen) if st else 'no push'}")
        if st is None or st.screen != PLAYING:
            raise CannotRun("the board did not reach PLAYING")

    async def heart_check(self, conn):
        got = []
        try:
            await conn.client.start_notify(gc.HEART, lambda _c, d: got.append(bytes(d)))
            await conn.write(gc.HEART, bytes([PROTO, 72]))
            await asyncio.sleep(2.0)
            await conn.write(gc.HEART, bytes([PROTO, 0]))
            await conn.client.stop_notify(gc.HEART)
        except Exception as err:  # a refused HEART write or CCCD is the finding
            self.check(False, [33], "HEART write on PLAYING and CCCD accepted", scrub(str(err)))
            return
        own = [f.hex(" ") for f in got if len(f) < 4 or f[0] != PROTO or 72 in f[1:4]]
        self.check(not own, [33], "HEART on PLAYING: the own value never in the own list", f"notifies {own}")
        self.skip([33], "HEART relayed to the others", PARTIAL[33])

    async def screens_after_game(self, conn, sport, tid, roster, first):
        conn.drain()
        st = conn.last
        if st.screen == CELEBRATION and first:
            t = st.at
            over = await conn.wait_push(lambda p: p.screen == GAME_OVER, 10.0)
            took = over.at - t if over else None
            self.check(over is not None, [48], "CELEBRATION ends by itself -> GAME_OVER"
                       + (f" after {took:.1f} s (ours 3 s, 5 s for variant 1)" if over else ""), "no GAME_OVER within 10 s")
            await self.sync_on(conn)
            st = await self.cmd_to(conn, "next_game", MATCH_START)
            self.check(st is not None and st.screen == MATCH_START and {st.left, st.right} == {roster[0][0], roster[1][0]},
                       [49], "NEXT_GAME on GAME_OVER -> MATCH_START, same pair", f"{screen_name(st.screen) if st else 'no ack'}")
        elif st.screen == CELEBRATION:
            st = await self.cmd_to(conn, "skip", GAME_OVER)
            self.check(st is not None and st.screen == GAME_OVER, [48], "SKIP on CELEBRATION -> GAME_OVER",
                       f"{screen_name(st.screen) if st else 'no ack'}")
            st = await self.cmd_to(conn, "back", MATCH_START)
            self.check(st is not None and st.screen == MATCH_START, [49], "BACK on GAME_OVER -> MATCH_START",
                       f"{screen_name(st.screen) if st else 'no ack'}")
        status = await conn.status()
        self.check(conn.last.screen == MATCH_START and status.tournament_id == tid, [51],
                   "after the game: MATCH_START, the tournament still running (no match end)",
                   f"{screen_name(conn.last.screen)}, STATUS id {status.tournament_id:08x}")
        st = await self.cmd_to(conn, "back", CHOOSE)
        status = await conn.status()
        self.check(st is not None and st.screen == CHOOSE and status.tournament_id == tid, [44],
                   "BACK on MATCH_START -> CHOOSE_PLAYERS, tournament kept", f"{screen_name(st.screen) if st else 'no ack'}")
        if first:
            stored = await conn.read_roster()
            crc = gc.roster_crc(stored)
            ok = conn.last.roster_version == crc and crc != status.roster_crc
            self.check(ok, [30], "CHOOSE_PLAYERS in a tournament publishes the stored roster, not the tournament's",
                       f"rosterVersion {conn.last.roster_version:08x}, stored read {crc:08x}, tournament {status.roster_crc:08x}")
            r = await conn.command(CMD["toggle_player"], struct.pack("<I", roster[0][0]))
            self.check(r is not None and r.ack == INVALID, [42], "TOGGLE_PLAYER of a running tournament's entry: INVALID",
                       f"{ack_name(r.ack) if r else 'no ack'}")
            await self.sync_on(conn)
            r = await conn.command(CMD["back"])
            self.check(r is not None and r.ack == INVALID and conn.last.screen == CHOOSE, [43],
                       "BACK on CHOOSE_PLAYERS with un-ACKed changes (unsynced guard): INVALID",
                       f"{ack_name(r.ack) if r else 'no ack'}")
        if await self.pull_ack(conn, tid) is None:
            self.check(False, [34], "pull and ACK_CHANGES before leaving", "refused")
        self.expect_menu = True
        st = await conn.command(CMD["back"])
        menu = st if st is not None and st.screen == MENU else await conn.wait_push(lambda p: p.screen == MENU, 3.0)
        status = await conn.status()
        left = menu is not None and status.tournament_id == 0
        if first:
            self.check(st is not None and st.ack == APPLIED and left, [43],
                       "BACK on CHOOSE_PLAYERS after the ACK -> MENU, tournament left",
                       f"{ack_name(st.ack) if st else 'no ack'}, STATUS id {status.tournament_id:08x}")
        if left:
            self.ours = None
            self.expect_menu = False
        else:
            raise CannotRun("the board did not leave the tournament")

    async def menu_checks(self, conn):
        """B41 / B42 / B43 without a tournament; no profile is toggled (B40 pre-selection kept)."""
        menu = conn.last
        if menu.screen != MENU:
            return
        other = next((s for s in self.sports if s != menu.cursor), self.sports[0])
        st = await conn.command(CMD["focus"], struct.pack("<I", other))
        focus_ok = st is not None and st.ack == APPLIED and st.screen == MENU and st.cursor == other
        await conn.command(CMD["focus"], struct.pack("<I", menu.cursor))
        bad = []
        for name, args in (("focus", struct.pack("<I", 9)), ("select_sport", bytes([9]))):
            r = await conn.command(CMD[name], args)
            if r is None or r.ack != INVALID:
                bad.append(f"{name} 9: {ack_name(r.ack) if r else 'no ack'}")
        r = await self.begin(conn, random.randint(1, 0xFFFFFFFF), 9, self.new_roster(2))
        if r is None or r.ack != INVALID:
            bad.append(f"begin_tournament sport 9: {ack_name(r.ack) if r else 'no ack'}")
        sport = self.sports[0]
        st = await conn.command(CMD["select_sport"], bytes([sport]))
        chosen = st if st is not None and st.screen == CHOOSE else await conn.wait_push(lambda p: p.screen == CHOOSE, 3.0)
        status = await conn.status()
        self.check(focus_ok and not bad and chosen is not None and status.tournament_id == 0, [41],
                   "MENU: FOCUS moves the cursor; FOCUS / SELECT_SPORT / BEGIN_TOURNAMENT of an unlisted id INVALID; "
                   f"SELECT_SPORT {gc.SPORTS[sport]} -> CHOOSE_PLAYERS with no tournament",
                   f"focus {focus_ok}, {'; '.join(bad)}, CHOOSE_PLAYERS {chosen is not None}, STATUS id {status.tournament_id:08x}")
        if chosen is None:
            return
        await self.sync_on(conn)
        stored = {e[0] for e in await conn.read_roster()}
        bogus = next(u for u in (0xFFFFFFFF, 0xFFFFFFFE, 0x0BADBEEF) if u not in stored)
        r0 = await conn.command(CMD["focus"], struct.pack("<I", 0))
        r1 = await conn.command(CMD["focus"], struct.pack("<I", bogus))
        r2 = await conn.command(CMD["toggle_player"], struct.pack("<I", bogus))
        ok = (r0 is not None and r0.ack == APPLIED and r0.cursor == 0 and r1 is not None and r1.ack == INVALID
              and r2 is not None and r2.ack == INVALID)
        self.check(ok, [42], "CHOOSE_PLAYERS: FOCUS 0 -> START row; FOCUS / TOGGLE_PLAYER of a uid not stored: INVALID",
                   f"focus 0 {ack_name(r0.ack) if r0 else None}, focus other {ack_name(r1.ack) if r1 else None}, "
                   f"toggle {ack_name(r2.ack) if r2 else None}")
        r = await self.begin(conn, random.randint(1, 0xFFFFFFFF), sport, self.new_roster(2))
        self.check(r is not None and r.ack == WRONG_SCREEN, [23], "BEGIN_TOURNAMENT on CHOOSE_PLAYERS without a "
                   "tournament: WRONG_SCREEN", f"{ack_name(r.ack) if r else 'no ack'}", level=2)
        st = await conn.command(CMD["back"])
        menu = st if st is not None and st.screen == MENU else await conn.wait_push(lambda p: p.screen == MENU, 3.0)
        self.check(menu is not None, [43], "BACK on CHOOSE_PLAYERS without a tournament -> MENU",
                   f"{ack_name(st.ack) if st else 'no ack'}")

    # level 1

    async def level1_to_playing(self, conn, sport):
        """A level-1 board's own flow: PLAYING by START_MATCH if it takes it, else by the person."""
        if conn.last.screen == PLAYING or await conn.wait_push(lambda p: p.screen == PLAYING, 1.0):
            return True
        st = await conn.command(CMD["start_match"])
        if st is not None and st.ack == APPLIED:
            await conn.wait_push(lambda p: p.screen in (INTRO, PLAYING), 3.0)
            if conn.last.screen == INTRO:
                await conn.command(CMD["skip"])
            if await conn.wait_push(lambda p: p.screen == PLAYING, 5.0) or conn.last.screen == PLAYING:
                return True
        if not self.opts.interactive:
            self.skip([53, 55, 56, 62], f"{gc.SPORTS[sport]} game", "needs a person at the board (--interactive)")
            return False
        await self.ask(f"Start a {gc.SPORTS[sport]} game on the board (PLAYING), then press Enter")
        return await conn.wait_push(lambda p: p.screen == PLAYING, 30.0) is not None or conn.last.screen == PLAYING

    async def leave_level1(self, conn, tid):
        if await self.pull_ack(conn, tid) is None:
            self.check(False, [34], "pull and ACK_CHANGES before leaving", "refused")
        self.expect_menu = True
        st = await conn.command(CMD["back"])
        if st is not None and st.ack == APPLIED:
            await conn.wait_push(lambda p: p.screen == MENU, 3.0)
            if (await conn.status()).tournament_id != tid:
                self.ours = None
                self.expect_menu = False
                return
        self.expect_menu = False
        if self.opts.interactive:
            await self.wait_left(conn, tid)

    async def wait_left(self, conn, tid):
        self.expect_menu = True
        print("\n>>> Leave the tournament on the board (the runner keeps its link): it waits until STATUS shows no "
              "tournament (10 min)", flush=True)
        deadline = time.monotonic() + 600
        while time.monotonic() < deadline:
            if not conn.up:
                raise CannotRun("the link dropped while waiting for the board to leave the tournament")
            await conn.wait_push(lambda p: p.screen == MENU, 2.0)
            status = await conn.status()
            if status is not None and status.tournament_id != tid:
                self.ours = None
                self.expect_menu = False
                return
        raise CannotRun("the board did not leave the tournament within 10 min")

    # games

    async def score(self, conn, side, expect=APPLIED):
        st = await conn.command(CMD["score"], bytes([side]))
        if st is None:
            raise CannotRun(f"no ack for SCORE {side}")
        if expect is not None and st.ack != expect:
            raise CannotRun(f"SCORE {side}: {ack_name(st.ack)}, expected {ack_name(expect)} ({st.show()})")
        return st

    async def commit(self, conn, since):
        """The first push showing the commit (UNCOMMITTED clear or another screen), and its delay."""
        st = await conn.wait_push(lambda p: p.screen != PLAYING or not p.held, 8.0)
        if st is None:
            raise CannotRun("no commit within 8 s")
        self.commit_times.append(st.at - since)
        return st

    async def play(self, conn, sport, first):
        """One game; (left uid, right uid, left score, right score) of the winning commit, or None."""
        st = conn.last
        if st.screen != PLAYING:
            return None
        probe = await conn.command(CMD["score"], b"\x00")
        if probe is None:
            self.check(False, [24], "SCORE on PLAYING: acked", "no ack within 3 s")
            raise CannotRun("no ack to SCORE")
        if probe.ack == UNKNOWN_CMD:
            return await self.play_by_person(conn, sport)
        if probe.ack != APPLIED:
            self.check(False, [46], "SCORE on PLAYING: APPLIED", ack_name(probe.ack))
            raise CannotRun("the board refused a SCORE on PLAYING")
        if sport == 4:
            return await self.play_padel(conn, first)
        return await self.play_points(conn, sport)

    async def play_points(self, conn, sport):
        target, lo = TARGET[sport], LOSER[sport]
        name = gc.SPORTS[sport]
        st = conn.last
        for _ in range(2 * (target + lo) + 5):
            if st.ls is None:
                raise CannotRun(f"PLAYING body without scores: {st.body.hex(' ')}")
            if st.ls < target - 1:
                st = await self.score(conn, 0)
            elif st.rs < lo:
                st = await self.score(conn, 1)
            else:
                break
        else:
            raise CannotRun(f"{name}: the score did not advance ({st.show()})")
        self.check(st.held and st.screen == PLAYING, [55], f"{name}: points inside the window held (UNCOMMITTED)",
                   st.show())
        st = await self.commit(conn, st.at)
        ok = st.screen == PLAYING and not st.held and (st.ls, st.rs) == (target - 1, lo)
        self.check(ok, [53], f"{name} {target - 1}:{lo} committed: not won, still PLAYING", st.show())
        if self.remote:
            self.check(st.flags & (BALL_L | BALL_R) == BALL_L, [57], f"{name} {target - 1}:{lo}: GAME_BALL_LEFT only",
                       st.show())
        won_held = await self.score(conn, 0)
        refused = [await self.score(conn, side, expect=None) for side in (1, 0)]
        bad = [f"SCORE {side}: {ack_name(r.ack)} {r.ls}:{r.rs}" for side, r in zip((1, 0), refused)
               if r.ack != INVALID or (r.ls, r.rs) != (target, lo) or r.screen != PLAYING]
        undo = await conn.command(CMD["undo"], b"\x00")
        undo_ok = undo is not None and undo.ack == APPLIED and (undo.ls, undo.rs) == (target - 1, lo)
        again = await self.score(conn, 0)
        self.check(won_held.held and won_held.screen == PLAYING and not bad and undo_ok, [55, 56],
                   f"{name} {target}:{lo} held (won): still PLAYING; SCORE for either side INVALID, score kept; "
                   "UNDO still applies", "; ".join(bad) + ("" if undo_ok else f"; UNDO {undo.show() if undo else 'no ack'}"))
        end = await self.commit(conn, again.at)
        return await self.game_end(conn, sport, end, (target, lo))

    async def game_end(self, conn, sport, end, score):
        name = gc.SPORTS[sport]
        if self.remote:
            # The pair's games count its merged records too, so the tally is checked against the last PLAYING push.
            prev = next((p for p in reversed(conn.history) if p.screen == PLAYING), None)
            games = (prev.lg + 1, prev.rg) if prev else None
            ok = (end.screen == CELEBRATION and end.winner == 0 and (end.ls, end.rs) == score
                  and (end.lg, end.rg) == games)
            self.check(ok, [47], f"{name}: the winning commit -> CELEBRATION {score[0]}:{score[1]}, winner left, "
                       "left's games + 1", lambda: f"{end.show()}, games before {games and (games[0] - 1, games[1])}")
            self.check(end.variant == (1 if score[1] == 0 else 0), [60],
                       f"{name} CELEBRATION variant {1 if score[1] == 0 else 0} (loser's score {score[1]})", end.show())
        return end

    async def play_padel(self, conn, first):
        """A set to 7:6: a deuce gem, a gem to love, UNDO into it, gems to 6:6, the tiebreak to 7:5."""
        st = conn.last
        gems = [0, 0]
        problems = {58: [], 59: [], 60: [], 57: [], 53: []}

        async def rallies(side, n):
            nonlocal st
            for _ in range(n):
                st = await self.score(conn, side)
            return st

        async def commit():
            nonlocal st
            st = await self.commit(conn, st.at)
            return st

        def expect(label, ids, cond):
            if not cond:
                problems[ids].append(f"{label}: {st.show()}")

        def balls(a, b, tiebreak=False):
            need = 6 if tiebreak else 3
            return (BALL_L if a >= need and a > b else 0) | (BALL_R if b >= need and b > a else 0)

        async def gem(side):
            await rallies(side, 4)
            await commit()
            gems[side] += 1
            expect(f"gem to {'left' if side == 0 else 'right'}", 60,
                   st.screen == PLAYING and (st.ls, st.rs) == tuple(gems) and (st.lp, st.rp) == (0, 0) and not st.held)

        # The probe rally already gave left 1 point (held).
        await rallies(0, 2)
        await rallies(1, 3)
        await commit()
        expect("3:3 deuce", 58, (st.lp, st.rp) == padel_points(3, 3))
        expect("3:3 no gem ball", 57, not st.flags & (BALL_L | BALL_R))
        await rallies(0, 1)
        await commit()
        expect("4:3 advantage", 58, (st.lp, st.rp) == padel_points(4, 3))
        expect("advantage: gem ball left", 57, st.flags & (BALL_L | BALL_R) == BALL_L)
        await rallies(1, 1)
        await commit()
        expect("4:4 deuce again", 58, (st.lp, st.rp) == padel_points(4, 4))
        await rallies(0, 2)
        await commit()
        gems[0] += 1
        expect("deuce gem won 6:4", 60, (st.ls, st.rs) == (1, 0) and (st.lp, st.rp) == (0, 0) and not st.held)
        await rallies(1, 3)
        await commit()
        expect("0:3 -> 0:40", 58, (st.lp, st.rp) == padel_points(0, 3))
        expect("0:40: gem ball right", 57, st.flags & (BALL_L | BALL_R) == balls(0, 3))
        await rallies(1, 1)
        await commit()
        gems[1] += 1
        expect("gem to love", 60, (st.ls, st.rs) == (1, 1) and (st.lp, st.rp) == (0, 0))
        undo = await conn.command(CMD["undo"], b"\x00")
        st = undo or st
        expect("UNDO in an empty gem steps back into 0:40, committed at once", 59,
               undo is not None and (st.ls, st.rs) == (1, 0) and (st.lp, st.rp) == padel_points(0, 3) and not st.held)
        await rallies(1, 1)
        await commit()
        expect("the gem won again", 60, (st.ls, st.rs) == (1, 1) and (st.lp, st.rp) == (0, 0))
        for _ in range(5):
            await gem(0)
            if tuple(gems) == (6, 5):
                expect("6:5 not won, no tiebreak", 53, st.screen == PLAYING and not st.flags & TIEBREAK)
            await gem(1)
        expect("6:6: TIEBREAK set, points 0:0", 59, st.flags & TIEBREAK and (st.lp, st.rp) == (0, 0))
        for _ in range(5):
            await rallies(0, 1)
            await rallies(1, 1)
        await rallies(0, 1)
        await commit()
        expect("tiebreak 6:5: raw points, TIEBREAK", 59, st.flags & TIEBREAK and (st.lp, st.rp) == (6, 5))
        expect("tiebreak 6:5: gem ball left", 57, st.flags & (BALL_L | BALL_R) == BALL_L)
        await rallies(0, 1)
        end = await commit()
        expect("tiebreak 7:5 wins the set 7:6", 59, end.screen in (CELEBRATION, GAME_OVER) and (end.ls, end.rs) == (7, 6))
        texts = {58: "padel points: deuce 40:40, advantage, 0:40", 59: "padel UNDO into the previous gem, tiebreak at 6:6 "
                 "with raw points, 7:6", 60: "padel gem committed as gems + 1 and points 0:0 in one state",
                 57: "padel gem ball: none at deuce, advantage, 40:0, tiebreak 6:5", 53: "padel 6:5 not won"}
        for bid, items in problems.items():
            if bid == 57 and not self.remote:
                continue
            self.check(not items, [bid], texts[bid], "; ".join(items))
        return await self.game_end(conn, 4, end, (7, 6))

    async def play_by_person(self, conn, sport):
        """A level-1 board that scores only from its own input: the person plays, the runner watches."""
        name = gc.SPORTS[sport]
        if not self.opts.interactive:
            self.skip([53, 55, 56, 62], f"{name} game", "SCORE is UNKNOWN_CMD: needs a person at the board (--interactive)")
            return None
        example = "6:0" if sport == 4 else f"{TARGET[sport]}:0"
        print(f"\n>>> Play one {name} game on the board to a won score (e.g. {example}); the runner watches the "
              "board (10 min)", flush=True)
        deadline = time.monotonic() + 600
        last_held = None
        gem_problems = []
        prev = conn.last
        while time.monotonic() < deadline:
            st = await conn.next_push(max(0.1, deadline - time.monotonic()))
            if st is None:
                break
            if st.held:
                last_held = st.at
                prev = st
                continue
            if st.screen == PLAYING and last_held is not None:
                self.commit_times.append(st.at - last_held)
                last_held = None
            if sport == 4 and st.screen == PLAYING and prev.screen == PLAYING and (st.ls, st.rs) != (prev.ls, prev.rs):
                if (st.lp, st.rp) != (0, 0):
                    gem_problems.append(st.show())
            prev = st
            if st.screen in (CELEBRATION, GAME_OVER) or (st.screen == PLAYING and won(sport, st.ls, st.rs)):
                records = await conn.walk(gc.CUR_CHANGES, self.end_seq + 1)
                score = (st.ls, st.rs)
                found = [r for r in (records[0] if records else []) if not r.deleted
                         and {r.uid_a, r.uid_b} == {st.left, st.right}]
                self.check(bool(found), [62], f"{name}: the record exists when the first push after the winning commit "
                           "arrives", "no record in CHANGES")
                if sport == 4:
                    self.check(not gem_problems, [60], "padel gems committed with points 0:0", "; ".join(gem_problems))
                return self.check_record(sport, st, found, score)
        self.skip([53, 56, 62], f"{name} game", "no won score within 10 min")
        return None

    def check_record(self, sport, st, found, score):
        name = gc.SPORTS[sport]
        if not found:
            return None
        rec = found[0]
        mine = (rec.score_a, rec.score_b) if rec.uid_a == st.left else (rec.score_b, rec.score_a)
        self.check(mine == score and legal(sport, *score), [53, 54, 56], f"{name}: the record carries the won "
                   f"score {score[0]}:{score[1]}, a legal final score", f"record {mine[0]}:{mine[1]}")
        return st

    async def record_of_game(self, conn, sport, end, held):
        name = gc.SPORTS[sport]
        records = await conn.walk(gc.CUR_CHANGES, self.end_seq + 1)
        score = (end.ls, end.rs)
        found = [r for r in (records[0] if records else []) if not r.deleted and r.id not in held
                 and {r.uid_a, r.uid_b} == {end.left, end.right}]
        why = f"CHANGES from {self.end_seq + 1}: {len(records[0]) if records else None} records"
        if self.remote:
            self.check(bool(found), [38], f"{name}: the game's record exists at the first CELEBRATION push", why)
        # Level 1 asks the same of the push after the winning commit, which CELEBRATION is here.
        self.check(bool(found), [62], f"{name}: the record is there on a pull right after the push after the winning "
                   "commit", why)
        self.check_record(sport, end, found, score)

    # --- end ---

    async def final_checks(self, conn):
        self.full_bodies(conn)
        if self.commit_times:
            lo, hi = min(self.commit_times), max(self.commit_times)
            self.check(3.7 <= lo and hi <= 4.3, [55], f"commit {len(self.commit_times)} times, {lo:.2f}-{hi:.2f} s after "
                       "the last SCORE / UNDO (4000 +/- 300 ms)", f"{lo:.2f}-{hi:.2f} s")

    def aggregate(self, conns):
        errors = [e for c in conns for e in c.seq_errors]
        pushes = sum(len(c.history) for c in conns)
        self.check(pushes and not errors, [28], f"{pushes} pushes numbered from stateSeq 1, +1 each, chunks in order",
                   "; ".join(errors[:3]))
        for c in conns:
            self.full_bodies(c)
        self.check(not self.short_bodies, [61], "every pushed body: a screen id of 11.2 with its full 11.3 layout",
                   "; ".join(b.hex(" ") for b in self.short_bodies[:2]))
        if self.menu_in_tournament:
            self.check(False, [61], "MENU only without a tournament", self.menu_in_tournament[0], level=2)
        elif self.ours is None and self.menu_seen:
            self.check(True, [61], "MENU only without a tournament", level=2)
        if self.acks_screen:
            bad = [name for name, oks in self.acks_screen.items() if not all(oks)]
            self.check(not bad, [25], f"in-mode screen changes shown in the acking push: {', '.join(sorted(self.acks_screen))}",
                       f"not in the acking push: {bad}")
        if self.sync_screens:
            bad = [screen_name(s) for s, ok in self.sync_screens.items() if not ok]
            self.check(not bad, [22], "SYNC APPLIED with a push on " + ", ".join(screen_name(s) for s in self.sync_screens),
                       f"refused on {bad}")

    def watch_menu(self, st):
        """A MENU push while the board holds this run's tournament and nobody asked it to leave (level 2: MENU
        means left, 20.6)."""
        if st.screen == MENU and self.ours is not None and not self.expect_menu:
            self.menu_in_tournament.append(f"MENU pushed in tournament {self.ours:08x}: {st.show()}")

    async def cleanup(self):
        """Leaves the board with no tournament of this run; never raises."""
        try:
            await self.leave_ours()
        except Exception as err:  # the run's own error, if any, is the one to report
            print(f">>> cleanup failed ({type(err).__name__}: {scrub(str(err))})")
            if self.ours is not None:
                print(f">>> the board may hold tournament {self.ours:08x}: leave it on the board or restart the board")

    async def leave_ours(self):
        """Pull, ACK, play out a running game, BACK to MENU."""
        conn = self.conn
        tid = self.ours
        if tid is None and not self.sent:
            return
        self.note("cleanup: leaving this run's tournament")
        if conn is None or not conn.up:
            conn, nb = await self.fresh(settle=0.5)
            if conn is None:
                held = f"tournament {tid:08x}" if tid is not None else "a tournament this run began"
                print(f">>> could not reconnect: if the board holds {held}, leave it on the board (hold C) or restart it")
                return
            self.conn = conn
            await conn.subscribe_state()
            await self.prove(conn, nb)
            await conn.next_push(4.0)
        if tid is None:
            status = await conn.status()
            if status is None or status.tournament_id not in self.sent:
                return
            tid = self.ours = status.tournament_id
        if self.remote is not True:
            if self.opts.interactive:
                await self.wait_left(conn, tid)
            else:
                print(f">>> the board holds this run's tournament {tid:08x}: leave it on the board or restart the board")
            return
        for _ in range(16):
            status = await conn.status()
            st = conn.last
            if status is None or status.tournament_id != tid:
                break
            if st.screen == PLAYING:
                for _ in range(4):
                    r = await conn.command(CMD["score"], b"\x00")
                    if r is None or r.ack != APPLIED:
                        break
                await conn.wait_push(lambda p: p.screen != PLAYING or not p.held, 8.0)
                continue
            if st.screen == CHOOSE:
                await self.pull_ack(conn, tid)
                self.expect_menu = True
            r = await conn.command(CMD["back"])
            if r is not None and r.ack == UNKNOWN_CMD:
                break
            await conn.wait_push(lambda p: True, 1.0)
        status = await conn.status()
        if status is not None and status.tournament_id == tid:
            print(f">>> the board still holds tournament {tid:08x}: leave it on the board (hold C) or restart it")
        else:
            self.ours = None

    async def interactive_end(self):
        if not self.opts.interactive:
            self.skip([3], "board id and keys kept across a reboot", "needs --interactive (a power cycle)")
            self.skip([15], "pairing window closes when the person leaves it", "needs --interactive")
            return
        answer = (await self.ask("B3: power-cycle the board (off, then on), press Enter once it is back (advertising); "
                                 "type s and Enter to skip")).strip().lower()
        if answer == "s":
            self.skip([3], "board id and keys kept across a reboot", "skipped at the prompt")
            return
        found = await self.scan(30.0, until=lambda b, _: b == self.board)
        if self.board not in found:
            self.check(False, [3], "after a power cycle: the same board id advertised", "board id not seen within 30 s")
            return
        self.device = found[self.board][0]
        # Windows may still hold the pre-reboot link for a few seconds: its connect or first read fails
        # ("operation was canceled"); a new attempt after it lets go succeeds.
        deadline = time.monotonic() + 20.0
        while True:
            conn = None
            try:
                conn, nb = await self.fresh(settle=0.5)
                if conn is None:
                    self.skip([3], "key kept across a reboot", "could not run: no fresh link")
                    return
                status, *_ = await self.prove(conn, nb)
                break
            except Exception as err:  # WinRT reports a stale link in several exception types
                if time.monotonic() > deadline:
                    self.skip([3], "key kept across a reboot", f"could not run: {type(err).__name__}: {scrub(str(err))}")
                    return
                self.note(f"reconnect after the power cycle failed ({type(err).__name__}), retrying")
                await asyncio.sleep(2.0)
            finally:
                if conn is not None:
                    await conn.close()
        self.check(status == 0, [3], "after a power cycle: the same board id, the stored key still accepted",
                   f"AUTH status {status}")

    def fill_unchecked(self):
        done = {i for r in self.results for i in r.ids}
        for bid, req in REGISTRY.items():
            if bid in done:
                continue
            if req.plan not in (AUTO, INTERACTIVE):
                why = req.plan
            elif bid == 18 and not self.key_taken:
                why = "checked only when the run pairs (the board accepted the stored key)"
            elif req.level == 2 and self.remote is False:
                why = "level 2 feature absent"
            elif req.plan == INTERACTIVE and not self.opts.interactive:
                why = "needs --interactive"
            else:
                why = "not reached in this run"
            self.skip([bid], req.title, why)
        for bid, why in PARTIAL.items():
            if not any(r.status == NOT_CHECKED and bid in r.ids and r.why == why for r in self.results):
                self.skip([bid], REGISTRY[bid].title + " (part)", why)

    async def run(self):
        try:
            await self.discover()
            nb = await self.link_checks()
            await self.proof_checks(nb)
            await self.session()
        finally:
            try:
                await self.cleanup()
            finally:
                for conn in self.conns:
                    await conn.close()
        self.aggregate(self.conns)
        found = await self.scan(10.0, until=lambda b, _: b == self.board)
        self.check(self.board in found, [1], "advertising again within 10 s of the last disconnect", "no advert")
        if self.window_for_good() and time.monotonic() - self.started > 125:
            self.check(True, [16], "pairing window open for the whole run (> 120 s): kept open for good")
        elif self.pairing_seen and not self.window_for_good():
            self.skip([16], "pairing window kept open for good", "the board closes its window (allowed)")
        await self.interactive_end()


def parse_sports(names):
    out = []
    for name in names or []:
        sid = gc.SPORT_IDS.get(name.replace("_", " ").lower())
        if sid is None:
            try:
                sid = int(name, 0)
            except ValueError:
                raise SystemExit(f"--sport: unknown sport {name}; one of squash, volleyball, short_volleyball, padel")
        out.append(sid)
    return out


async def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--board", help="board id (hex), when several boards are in range")
    ap.add_argument("--sport", nargs="+", help="only these sports (squash, volleyball, short_volleyball, padel)")
    ap.add_argument("--interactive", action="store_true", help="also the checks that need a person at the board")
    ap.add_argument("--keys", default=str(gc.DEFAULT_KEYS), help="key store (default ~/.scoreboard-garmin/keys.json)")
    ap.add_argument("--debug", action="store_true", help="print every GATT access and push, and tracebacks")
    opts = ap.parse_args()
    gc.out = (lambda *a, **k: print("    .", *a, **k)) if opts.debug else (lambda *a, **k: None)
    try:  # a bad --sport or an unreadable key store is "could not run" (2), not a failed MUST (1)
        opts.sport = parse_sports(opts.sport)
        runner = Runner(opts)
    except SystemExit as err:
        print(f"COULD NOT RUN: {scrub(str(err))}")
        return 2
    code = 0
    try:
        await runner.run()
    except CannotRun as err:
        print(f"\nCOULD NOT RUN: {scrub(str(err))}")
        code = 2
    except Exception as err:
        if opts.debug:
            import traceback
            print(scrub(traceback.format_exc()))
        print(f"\nCOULD NOT RUN: {type(err).__name__}: {scrub(str(err))}")
        code = 2
    if code == 2:
        print(f"\nRun stopped after {len(runner.results)} checks.")
        _, failed = summarize(runner.results, [])
        if failed:
            print("Level 1: FAIL (a level-1 MUST failed before the stop)")
        return failed or 2
    runner.fill_unchecked()
    absent = level2_absent(runner.menu_seen, runner.remote, runner.results_present)
    lines, code = summarize(runner.results, absent)
    print()
    for line in lines:
        print(line)
    return code


if __name__ == "__main__":
    try:
        sys.exit(asyncio.run(main()))
    except KeyboardInterrupt:
        sys.exit(2)
