#!/usr/bin/env python3
"""Offline tests of helpers/board_conformance.py: the check registry against spec 21, sport rules,
result lines and verdicts, address scrubbing. No board, no Bluetooth: bleak is stubbed.

Run: python helpers/test_board_conformance.py
"""

import os
import sys
import types
import unittest

sys.dont_write_bytecode = True
sys.modules.setdefault("bleak", types.SimpleNamespace(BleakClient=object, BleakScanner=object))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import board_conformance as bc  # noqa: E402


class SpecDrift(unittest.TestCase):
    """The registry holds exactly spec 21's B ids, with their levels and keywords."""

    @classmethod
    def setUpClass(cls):
        cls.revision, cls.date, cls.spec = bc.parse_spec(bc.SPEC_PATH.read_text(encoding="utf-8"))

    def test_revision_matches(self):
        self.assertEqual((self.revision, self.date), (bc.SPEC_REVISION, bc.SPEC_DATE),
                         "spec revision changed: review the checks, then bump SPEC_REVISION / SPEC_DATE")

    def test_same_ids(self):
        self.assertEqual(sorted(self.spec), sorted(bc.REGISTRY))

    def test_levels_and_keywords(self):
        for bid, (level, keyword) in self.spec.items():
            req = bc.REGISTRY[bid]
            self.assertEqual((req.level, req.keyword), (level, keyword), f"B{bid}")

    def test_ids_contiguous(self):
        self.assertEqual(sorted(self.spec), list(range(1, len(self.spec) + 1)))

    def test_every_id_has_a_plan(self):
        for bid, req in bc.REGISTRY.items():
            self.assertTrue(req.title and req.plan, f"B{bid}")
        for bid in bc.PARTIAL:
            self.assertEqual(bc.REGISTRY[bid].plan, bc.AUTO, f"B{bid} partial but not automatic")


class ParseSpec(unittest.TestCase):
    TEXT = "\n".join([
        "Spec revision: 3 (2027-01-02)",
        "## 20. Other",
        "- **B9** [L1] MUST not counted outside 21",
        "## 21. Conformance",
        "- **B1** [L1] MUST do this.",
        "- **B2** [L2] SHOULD do that.",
        "| **B3** | L2 | a row |",
        "| **B4** | L1 | a row that MAY do it |",
        "## 22. After",
        "- **B5** [L1] MUST not counted either",
    ])

    def test_parse(self):
        rev, date, ids = bc.parse_spec(self.TEXT)
        self.assertEqual((rev, date), (3, "2027-01-02"))
        self.assertEqual(ids, {1: (1, "MUST"), 2: (2, "SHOULD"), 3: (2, "MUST"), 4: (1, "MAY")})

    def test_duplicate_refused(self):
        with self.assertRaises(ValueError):
            bc.parse_spec("## 21. C\n- **B1** [L1] MUST a\n- **B1** [L1] MUST b")


class SportRules(unittest.TestCase):
    def test_points(self):
        self.assertTrue(bc.won(1, 11, 9))
        self.assertFalse(bc.won(1, 11, 10))
        self.assertTrue(bc.won(1, 12, 10))
        self.assertTrue(bc.won(2, 25, 23))
        self.assertTrue(bc.won(3, 15, 0))
        self.assertFalse(bc.won(3, 14, 0))

    def test_padel(self):
        self.assertTrue(bc.won(4, 6, 4))
        self.assertFalse(bc.won(4, 6, 5))
        self.assertTrue(bc.won(4, 7, 5))
        self.assertTrue(bc.won(4, 7, 6))
        self.assertFalse(bc.won(4, 8, 6))

    def test_legal(self):
        self.assertTrue(bc.legal(1, 11, 9))
        self.assertTrue(bc.legal(1, 9, 11))
        self.assertTrue(bc.legal(1, 13, 11))
        self.assertFalse(bc.legal(1, 12, 9))  # won at 11:9 already
        self.assertFalse(bc.legal(1, 11, 10))
        self.assertFalse(bc.legal(1, 128, 126))
        self.assertTrue(bc.legal(4, 7, 6))
        self.assertFalse(bc.legal(4, 7, 4))  # won at 6:4

    def test_record_scores(self):
        for sport, (good, edit, tie, illegal) in bc.RECORD_SCORES.items():
            for score in (good, edit, tie):
                self.assertTrue(bc.legal(sport, *score), (sport, score))
            self.assertFalse(bc.legal(sport, *illegal), (sport, illegal))

    def test_played_games_legal(self):
        for sport, target in bc.TARGET.items():
            lo = bc.LOSER[sport]
            self.assertFalse(bc.won(sport, target - 1, lo))
            self.assertTrue(bc.legal(sport, target, lo))

    def test_padel_points(self):
        self.assertEqual(bc.padel_points(3, 3), (3, 3))
        self.assertEqual(bc.padel_points(5, 4), (4, 3))
        self.assertEqual(bc.padel_points(4, 5), (3, 4))
        self.assertEqual(bc.padel_points(0, 3), (0, 3))


class Lines(unittest.TestCase):
    def test_level_and_keyword_of_a_check(self):
        r = bc.make_result(bc.PASS, [9, 46], "x")
        self.assertEqual((r.ids, r.level, r.keyword), ((9, 46), 2, "MUST"))
        r = bc.make_result(bc.PASS, [16, 4], "x")
        self.assertEqual(r.keyword, "SHOULD")

    def test_format(self):
        line = bc.format_result(bc.make_result(bc.FAIL, [13], "proof", "status 0"))
        self.assertEqual(line, "FAIL         B13        L1  proof  [status 0]")
        line = bc.format_result(bc.make_result(bc.NOT_CHECKED, [7], "x", "why"))
        self.assertTrue(line.startswith("NOT CHECKED  B7 "))

    def test_summary_pass(self):
        results = [bc.make_result(bc.PASS, [i], "x") for i in bc.REGISTRY]
        lines, code = bc.summarize(results, [])
        self.assertEqual(code, 0)
        self.assertEqual(lines[:2], ["Level 1: PASS", "Level 2: PASS"])
        must = sum(1 for req in bc.REGISTRY.values() if req.keyword == "MUST")
        self.assertIn(f"MUST: {must} pass, 0 fail, 0 not checked (of {must} B ids)", lines)

    def test_summary_names_unchecked_level1_musts(self):
        results = [bc.make_result(bc.PASS, [i], "x") for i in bc.REGISTRY if i not in (3, 7)]
        lines, code = bc.summarize(results, [])
        self.assertEqual((code, lines[0]), (0, "Level 1: PASS (2 level-1 MUST not checked: B3, B7)"))

    def test_summary_level1_fail(self):
        results = [bc.make_result(bc.FAIL, [13], "x"), bc.make_result(bc.PASS, [13], "y"),
                   bc.make_result(bc.FAIL, [4], "should")]
        lines, code = bc.summarize(results, [])
        self.assertEqual(code, 1)
        self.assertEqual(lines[0], "Level 1: 1 FAIL")
        self.assertTrue(any(l.startswith("MUST: 0 pass, 1 fail") for l in lines))

    def test_summary_should_and_level2_do_not_fail_level1(self):
        results = [bc.make_result(bc.FAIL, [4], "x"), bc.make_result(bc.FAIL, [46], "y")]
        lines, code = bc.summarize(results, [])
        self.assertEqual(code, 0)
        self.assertTrue(lines[0].startswith("Level 1: PASS ("))
        self.assertEqual(lines[1], "Level 2: 1 FAIL")

    def test_summary_level2_absent(self):
        lines, _ = bc.summarize([], ["RESULTS"])
        self.assertEqual(lines[1], "Level 2: NOT CHECKED (level-2 features absent: RESULTS)")


class ScreenFree(unittest.TestCase):
    """Revision 2: a level-1 board needs no MENU; the level-2 section runs only when MENU shows."""

    BOOTING = bc.St(bytes([0x00, 0, 0, 0]) + bytes(4))
    MENU = bc.St(bytes([bc.MENU, 0, 0, 0]) + bytes(4) + bytes([1, 1, 1]))

    def test_precondition_any_screen_without_a_tournament(self):
        none = types.SimpleNamespace(tournament_id=0)
        self.assertFalse(bc.precondition(none, self.BOOTING))
        self.assertTrue(bc.precondition(none, self.MENU))
        for first in (self.BOOTING, self.MENU):
            with self.assertRaises(bc.CannotRun):
                bc.precondition(types.SimpleNamespace(tournament_id=0x1234), first)
        with self.assertRaises(bc.CannotRun):
            bc.precondition(None, self.MENU)

    def test_sport_plan(self):
        self.assertEqual(bc.sport_plan([4, 1, 2], []), [1, 4, 2])
        self.assertEqual(bc.sport_plan([4, 1, 2], [2, 3]), [2])
        self.assertEqual(bc.sport_plan([], []), [1, 2, 3, 4])
        self.assertEqual(bc.sport_plan([], [4, 1]), [1, 4])

    def test_level2_not_checked_without_menu(self):
        absent = bc.level2_absent(False, False, False)
        self.assertEqual(absent, ["MENU", "watch remote control", "RESULTS"])
        results = [bc.make_result(bc.PASS, [i], "x") for i, req in bc.REGISTRY.items() if req.level == 1]
        lines, code = bc.summarize(results, absent)
        self.assertEqual(code, 0)
        self.assertEqual(lines[:2], ["Level 1: PASS", "Level 2: NOT CHECKED (level-2 features absent: MENU, "
                                     "watch remote control, RESULTS)"])
        self.assertEqual(bc.level2_absent(True, True, True), [])

    def test_screen_rules_reported_at_level_2(self):
        r = bc.make_result(bc.FAIL, [23], "ACK_CHANGES on MENU: WRONG_SCREEN", "INVALID", level=2)
        self.assertEqual(r.level, 2)
        lines, code = bc.summarize([r], [])
        self.assertEqual((code, lines[1]), (0, "Level 2: 1 FAIL"))
        self.assertEqual(bc.make_result(bc.PASS, [23], "x").level, 1)


class Scrub(unittest.TestCase):
    def test_addresses(self):
        self.assertEqual(bc.scrub("could not connect to AA:BB:CC:DD:EE:0F now"), "could not connect to <address> now")
        self.assertEqual(bc.scrub("dev BluetoothLE#BluetoothLEaa:bb-11:22:33:44:55:66 gone"), "dev <address> gone")
        self.assertEqual(bc.scrub("aa-bb-cc-dd-ee-ff"), "<address>")
        self.assertEqual(bc.scrub("board 1a2b3c4d"), "board 1a2b3c4d")
        self.assertEqual(bc.scrub("/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF"), "/org/bluez/hci0/<address>")
        self.assertEqual(bc.scrub("peer 1F2E3D4C-5B6A-7980-A1B2-C3D4E5F60718"), "peer <address>")
        self.assertEqual(bc.scrub("char 0d780003-2f44-4f31-93b7-b78dc9e29735"), "char 0d780003-2f44-4f31-93b7-b78dc9e29735")


class StateBodies(unittest.TestCase):
    def test_menu(self):
        st = bc.St(bytes([0x01, 0, 0, 0]) + bytes(4) + bytes([4, 4, 4, 1, 2, 3]))
        self.assertTrue(st.full())
        self.assertEqual((st.cursor, st.entries), (4, [4, 1, 2, 3]))
        self.assertFalse(bc.St(bytes([0x01, 0, 0, 0]) + bytes(4) + bytes([4, 4, 4])).full())

    def test_playing_lengths(self):
        self.assertTrue(bc.St(bytes([bc.PLAYING, 1, 0, 0]) + bytes(17)).full())
        self.assertFalse(bc.St(bytes([bc.PLAYING, 4, 0, 0]) + bytes(17)).full())
        st = bc.St(bytes([bc.PLAYING, 4, 0, 0]) + bytes(12) + bytes([bc.UNCOMMITTED, 1, 0, 3, 2, 4, 3]))
        self.assertTrue(st.full() and st.held)
        self.assertEqual((st.lg, st.rg, st.ls, st.rs, st.lp, st.rp), (1, 0, 3, 2, 4, 3))

    def test_unknown_screen(self):
        self.assertFalse(bc.St(bytes([0x30, 0, 0, 0]) + bytes(4)).full())


class Chunks(unittest.TestCase):
    """STATE reassembly and its stateSeq / chunk-order findings (B28)."""

    def conn(self):
        c = bc.Conn.__new__(bc.Conn)
        c.debug, c.cur, c.prev_seq, c.seq_errors, c.history, c.on_push = False, None, None, [], [], None
        c.pushes = types.SimpleNamespace(put_nowait=lambda st: None)
        return c

    @staticmethod
    def frames(seq, body, count=2):
        size = -(-len(body) // count)
        return [bytes([bc.PROTO, seq, (i << 4) | count]) + body[i * size:(i + 1) * size] for i in range(count)]

    BODY = bytes([bc.MATCH_START, 1, 0, 0]) + bytes(17)

    def feed(self, c, frames):
        for f in frames:
            c._on_state(None, f)

    def test_in_order_and_wrap(self):
        c = self.conn()
        c.prev_seq = 254
        self.feed(c, self.frames(255, self.BODY) + self.frames(0, self.BODY) + self.frames(1, self.BODY))
        self.assertEqual((c.seq_errors, len(c.history)), ([], 3))
        self.assertEqual(c.history[0].body, self.BODY)

    def test_first_push_is_seq_1(self):
        c = self.conn()
        self.feed(c, self.frames(2, self.BODY))
        self.assertEqual(len(c.seq_errors), 1)

    def test_skipped_seq(self):
        c = self.conn()
        self.feed(c, self.frames(1, self.BODY) + self.frames(3, self.BODY))
        self.assertIn("stateSeq 3 after 1", c.seq_errors[0])

    def test_truncated_push(self):
        c = self.conn()
        self.feed(c, self.frames(1, self.BODY)[:1] + self.frames(2, self.BODY))
        self.assertIn("push 1 incomplete", c.seq_errors[0])
        self.assertEqual(len(c.history), 1)

    def test_chunk_out_of_order(self):
        c = self.conn()
        f = self.frames(1, self.BODY, 3)
        self.feed(c, [f[0], f[2], f[1]])
        self.assertTrue(c.seq_errors and not c.history)


class Check(unittest.TestCase):
    def test_callable_why_only_on_fail(self):
        r = bc.Runner.__new__(bc.Runner)
        r.results = []
        self.assertTrue(r.check(True, [1], "x", lambda: [][0]))
        self.assertFalse(r.check(False, [1], "x", lambda: "why"))
        self.assertEqual(r.results[-1].why, "why")


if __name__ == "__main__":
    unittest.main()
