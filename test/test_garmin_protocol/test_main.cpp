// Garmin App Remote wire format against docs/garmin-protocol.md section 16, byte for byte,
// plus command parsing, chunk boundaries and the CRC-32 check value. Board-agnostic.
#include <unity.h>

#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include "Garmin/GarminProtocol.h"
#include "Garmin/WatchCommand.h"
#include "Garmin/WatchState.h"
#include "Tournament/Game/GameRecord.h"
#include "../common/check.h"
#include "../common/host_globals.h"

using namespace Garmin;

void setUp() {}
void tearDown() {}

namespace {
    std::vector<uint8_t> hex(const char *text) {
        std::vector<uint8_t> out;
        int nibble = -1;
        for (const char *p = text; *p; p++) {
            int v;
            if (*p >= '0' && *p <= '9') v = *p - '0';
            else if (*p >= 'a' && *p <= 'f') v = *p - 'a' + 10;
            else if (*p >= 'A' && *p <= 'F') v = *p - 'A' + 10;
            else continue;
            if (nibble < 0) {
                nibble = v;
            } else {
                out.push_back(static_cast<uint8_t>(nibble << 4 | v));
                nibble = -1;
            }
        }
        return out;
    }

    std::string dump(const uint8_t *data, const size_t len) {
        std::string s;
        for (size_t i = 0; i < len; i++) s += strf(i ? " %02x" : "%02x", data[i]);
        return s;
    }

    void expectBytes(const char *expectedHex, const uint8_t *data, const size_t len, const char *what) {
        const std::vector<uint8_t> expected = hex(expectedHex);
        CHECK(expected.size() == len && memcmp(expected.data(), data, len) == 0,
              "%s: got [%s], expected [%s]", what, dump(data, len).c_str(),
              dump(expected.data(), expected.size()).c_str());
    }

    template<uint8_t N>
    void expectBuf(const char *expectedHex, const ByteBuf<N> &buf, const char *what) {
        expectBytes(expectedHex, buf.data, buf.len, what);
    }

    const uint32_t BOARD_ID = 0x12345678;

    // Spec 16.4 roster as wire entries.
    std::vector<uint8_t> roster() {
        std::vector<uint8_t> e(3 * ROSTER_ENTRY_SIZE);
        buildRosterEntry(0x0A0B0C0D, 0xff, 0x00, 0x00, "ANNA", &e[0]);
        buildRosterEntry(0x11223344, 0x00, 0x40, 0xff, "KRYSTIAN", &e[16]);
        buildRosterEntry(0x55667788, 0x00, 0xc0, 0x30, "OLA", &e[32]);
        return e;
    }

    uint32_t rosterVersion3() {
        return rosterVersion(3, roster().data());
    }

    std::vector<Frame> chunks(const uint8_t stateSeq, const WatchState &state, const uint8_t ackSeq,
                              const AckStatus ack) {
        uint8_t body[STATE_HEADER + WatchState::MAX_DATA];
        const uint8_t len = state.build(ackSeq, ack, rosterVersion3(), body);
        std::vector<Frame> out;
        for (uint8_t i = 0; i < chunkCount(len); i++) out.push_back(buildStateChunk(stateSeq, body, len, i));
        return out;
    }

    const uint32_t ANNA = 0x0A0B0C0D;
    const uint32_t KRYSTIAN = 0x11223344;
}

void test_crc32_check_value() {
    const char *text = "123456789";
    TEST_ASSERT_EQUAL_HEX32(0xCBF43926, crc32(reinterpret_cast<const uint8_t *>(text), 9));
    TEST_ASSERT_EQUAL_HEX32(0, crc32(nullptr, 0));
    // Chained calls equal one call.
    const uint32_t part = crc32(reinterpret_cast<const uint8_t *>(text), 4);
    TEST_ASSERT_EQUAL_HEX32(0xCBF43926, crc32(reinterpret_cast<const uint8_t *>(text) + 4, 5, part));
}

void test_advertising() {
    // spec: advertising/adv_normal
    expectBuf("0f ff ff ff 53 43 42 44 02 78 56 34 12 00 00 00 02 01 06",
              buildAdvertising(BOARD_ID, 0, 0), "16.1 normal");
    // spec: advertising/adv_pairing
    expectBuf("0f ff ff ff 53 43 42 44 02 78 56 34 12 01 af 10 02 01 06",
              buildAdvertising(BOARD_ID, ADV_FLAG_PAIRING, 4271), "16.1 pairing");
    // The code field is zero outside the window whatever the caller passes.
    expectBuf("0f ff ff ff 53 43 42 44 02 78 56 34 12 00 00 00 02 01 06",
              buildAdvertising(BOARD_ID, 0, 4271), "code ignored when not pairing");
}

void test_scan_response() {
    // spec: advertising/scan_rsp
    expectBuf("11 07 35 97 e2 c9 8d b7 b7 93 31 4f 44 2f 01 00 78 0d 0b 09 53 63 6f 72 65 2d 35 36 37 38",
              buildScanResponse(BOARD_ID), "16.1 scan rsp");
    const AdvData hexName = buildScanResponse(0x0000ABCD);
    TEST_ASSERT_EQUAL_MEMORY("Score-ABCD", hexName.data + 20, 10);
}

void test_version() {
    // spec: advertising/version
    expectBuf("02 30 2e 36 2e 31 38 37", buildVersion("0.6.187"), "16.1 version");
    const Frame longest = buildVersion("0123456789012345678901234");
    TEST_ASSERT_EQUAL_UINT8(MAX_FRAME, longest.len);
    TEST_ASSERT_EQUAL_MEMORY("0123456789012345678", longest.data + 1, 19);
}

void test_auth_frames() {
    const std::vector<uint8_t> nb = hex("a0 a1 a2 a3 a4 a5 a6 a7");
    // spec: auth/challenge
    expectBuf("02 00 a0 a1 a2 a3 a4 a5 a6 a7", buildAuthChallenge(nb.data()), "16.2 challenge");

    // spec: auth/proof
    const std::vector<uint8_t> proof = hex("02 01 02 b0 b1 b2 b3 b4 b5 b6 b7 4e 47 0a 94 b9 24 ac ae");
    AuthProof p{};
    TEST_ASSERT_TRUE(parseAuthProof(proof.data(), proof.size(), p));
    TEST_ASSERT_EQUAL_UINT8(2, p.slotId);
    expectBytes("b0 b1 b2 b3 b4 b5 b6 b7", p.nw, NONCE_SIZE, "proof Nw");
    expectBytes("4e 47 0a 94 b9 24 ac ae", p.mac, MAC_SIZE, "proof MAC");

    TEST_ASSERT_FALSE_MESSAGE(parseAuthProof(proof.data(), 18, p), "short proof");
    std::vector<uint8_t> foreign = proof;
    foreign[0] = 0x01;   // a v1 peer
    TEST_ASSERT_FALSE_MESSAGE(parseAuthProof(foreign.data(), foreign.size(), p), "foreign PROTO");
    std::vector<uint8_t> wrongType = proof;
    wrongType[1] = 0x00;
    TEST_ASSERT_FALSE_MESSAGE(parseAuthProof(wrongType.data(), wrongType.size(), p), "wrong type");

    const std::vector<uint8_t> boardMac = hex("18 57 e1 b4 a9 6e bf 5a");
    // spec: auth/result_ok
    expectBuf("02 02 00 18 57 e1 b4 a9 6e bf 5a", buildAuthResultOk(boardMac.data()), "16.2 result");
    // spec: auth/result_bad_proof
    expectBuf("02 02 01", buildAuthResultFail(AuthStatus::BadProof), "16.2 failure");
    expectBuf("02 02 02", buildAuthResultFail(AuthStatus::UnknownSlot), "unknown slot");
}

void test_pairing_frames() {
    // spec: pairing/request
    const std::vector<uint8_t> request = hex("02 01 af 10");
    uint16_t code = 0;
    TEST_ASSERT_TRUE(parsePairingRequest(request.data(), request.size(), code));
    TEST_ASSERT_EQUAL_UINT16(4271, code);
    TEST_ASSERT_FALSE_MESSAGE(parsePairingRequest(request.data(), 3, code), "short request");

    const std::vector<uint8_t> key = hex("00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f");
    // spec: pairing/result_ok
    expectBuf("02 02 00 02 00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f", buildPairingOk(2, key.data()),
              "16.3 result");
    // spec: pairing/result_bad_code
    expectBuf("02 02 02", buildPairingFail(PairingStatus::BadCode), "16.3 wrong code");
    expectBuf("02 02 01", buildPairingFail(PairingStatus::WindowClosed), "window closed");
    expectBuf("02 00", buildPairingNone(), "before any request");

    TEST_ASSERT_EQUAL_UINT16(4271, pairingCodeFrom(14271));
    TEST_ASSERT_EQUAL_UINT16(9999, pairingCodeFrom(9999));
    TEST_ASSERT_EQUAL_UINT16(0, pairingCodeFrom(10000));
}

void test_roster() {
    const std::vector<uint8_t> entries = roster();
    std::vector<uint8_t> input(1, 3);
    input.insert(input.end(), entries.begin(), entries.end());
    expectBytes("03 0d 0c 0b 0a ff 00 00 41 4e 4e 41 00 00 00 00 00 44 33 22 11 00 40 ff"
                "4b 52 59 53 54 49 41 4e 00 88 77 66 55 00 c0 30 4f 4c 41 00 00 00 00 00 00",
                input.data(), input.size(), "16.4 rosterVersion input");
    TEST_ASSERT_EQUAL_HEX32(0x150fe75b, rosterVersion(3, entries.data()));

    uint8_t cursor = 0xff;
    // spec: roster_read/write
    // spec: roster_read_teams/write
    const std::vector<uint8_t> write = hex("02 00");
    TEST_ASSERT_TRUE(parseRosterCursor(write.data(), write.size(), cursor));
    TEST_ASSERT_EQUAL_UINT8(0, cursor);
    TEST_ASSERT_FALSE_MESSAGE(parseRosterCursor(write.data(), 1, cursor), "short cursor write");

    // spec: roster_read/read_anna
    expectBuf("02 00 03 0d 0c 0b 0a ff 00 00 41 4e 4e 41 00 00 00 00 00", buildRosterRead(0, 3, entries.data()),
              "16.4 read 0");
    // spec: roster_read/read_krystian
    expectBuf("02 01 03 44 33 22 11 00 40 ff 4b 52 59 53 54 49 41 4e 00", buildRosterRead(1, 3, entries.data()),
              "16.4 read 1");
    // spec: roster_read/read_ola
    expectBuf("02 02 03 88 77 66 55 00 c0 30 4f 4c 41 00 00 00 00 00 00", buildRosterRead(2, 3, entries.data()),
              "16.4 read 2");
    // spec: roster_read/read_past_end
    expectBuf("02 03 03", buildRosterRead(3, 3, entries.data()), "16.4 past the end");
    expectBuf("02 c8 03", buildRosterRead(200, 3, entries.data()), "far past the end");

    // 16.4 teams roster.
    uint8_t teams[2 * ROSTER_ENTRY_SIZE];
    buildRosterEntry(0x21222324, 0xff, 0x80, 0x00, "ORLY", teams);
    buildRosterEntry(0x31323334, 0x00, 0xff, 0x80, "LISY", teams + 16);
    std::vector<uint8_t> teamInput(1, 2);
    teamInput.insert(teamInput.end(), teams, teams + sizeof(teams));
    expectBytes("02 24 23 22 21 ff 80 00 4f 52 4c 59 00 00 00 00 00 34 33 32 31 00 ff 80"
                "4c 49 53 59 00 00 00 00 00",
                teamInput.data(), teamInput.size(), "16.4 teams rosterVersion input");
    TEST_ASSERT_EQUAL_HEX32(0xdb5f702c, rosterVersion(2, teams));
    // spec: roster_read_teams/read_orly
    expectBuf("02 00 02 24 23 22 21 ff 80 00 4f 52 4c 59 00 00 00 00 00", buildRosterRead(0, 2, teams),
              "16.4 teams read 0");
    // spec: roster_read_teams/read_lisy
    expectBuf("02 01 02 34 33 32 31 00 ff 80 4c 49 53 59 00 00 00 00 00", buildRosterRead(1, 2, teams),
              "16.4 teams read 1");
    // spec: roster_read_teams/read_past_end
    expectBuf("02 02 02", buildRosterRead(2, 2, teams), "16.4 teams past the end");

    // A 9-character name fills the field with no NUL; a longer one is cut.
    uint8_t e[ROSTER_ENTRY_SIZE];
    buildRosterEntry(1, 0, 0, 0, "ABCDEFGHIJK", e);
    TEST_ASSERT_EQUAL_MEMORY("ABCDEFGHI", e + 7, 9);
}

void test_unauthenticated_read() {
    // spec: board_version/unauth_read
    // spec: results/unauth_read
    expectBuf("02", buildProtoOnly(), "16.8 unauthenticated read");
}

void test_menu_state() {
    WatchState s;
    const uint8_t entries[] = {0x04, 0x01, 0x02, 0x03};
    s.setMenu(0x04, entries, 4);
    TEST_ASSERT_EQUAL_UINT8(14, s.bodySize());
    const std::vector<Frame> c = chunks(1, s, 0, AckStatus::Applied);
    TEST_ASSERT_EQUAL(1, c.size());
    // spec: menu_state/menu
    expectBuf("02 01 01 01 00 00 00 5b e7 0f 15 04 04 04 01 02 03", c[0], "16.5 MENU");
}

// SportId none = BOOTING, whichever order the screen and the sport were set in (spec 11.2).
void test_booting_carries_no_sport() {
    WatchState s;
    s.setBusy(ScreenId::Booting);
    s.setSport(SportId::Squash);
    TEST_ASSERT_EQUAL(SportId::None, s.getSport());

    WatchState late;
    late.setSport(SportId::Padel);
    late.setBusy(ScreenId::Booting);
    TEST_ASSERT_EQUAL(SportId::None, late.getSport());

    WatchState playing;
    playing.setPlaying(WatchState::Playing{});
    playing.setSport(SportId::Volleyball);
    TEST_ASSERT_EQUAL(SportId::Volleyball, playing.getSport());
}

void test_squash_playing_state() {
    WatchState s;
    s.setSport(SportId::Squash);
    WatchState::Playing p{};
    p.leftUid = ANNA;
    p.rightUid = KRYSTIAN;
    p.uncommitted = true;
    p.leftGames = 1;
    p.leftScore = 5;
    p.rightScore = 3;
    p.lastKnown = true;   // the left's point is the newest
    s.setPlaying(p);
    TEST_ASSERT_EQUAL_UINT8(21, s.bodySize());

    // spec: score_confirm/score
    const std::vector<uint8_t> command = hex("02 08 07 00");
    WatchCommand cmd{};
    TEST_ASSERT_EQUAL(static_cast<int>(CommandParse::Ok),
                      static_cast<int>(parseCommand(command.data(), command.size(), cmd)));
    TEST_ASSERT_EQUAL(static_cast<int>(CommandId::Score), static_cast<int>(cmd.id));
    TEST_ASSERT_EQUAL_UINT8(7, cmd.seq);
    TEST_ASSERT_EQUAL_UINT8(0, cmd.side);

    const std::vector<Frame> c = chunks(0x2a, s, cmd.seq, AckStatus::Applied);
    TEST_ASSERT_EQUAL(2, c.size());
    // spec: score_confirm/state
    expectBuf("02 2a 02 13 01 07 00 5b e7 0f 15 0d 0c 0b 0a 44 33 22 11 11", c[0], "16.6 chunk 0");
    expectBuf("02 2a 12 01 00 05 03", c[1], "16.6 chunk 1");
}

void test_padel_playing_state() {
    WatchState s;
    s.setSport(SportId::Padel);
    WatchState::Playing p{};
    p.leftUid = ANNA;
    p.rightUid = KRYSTIAN;
    p.tiebreak = true;
    p.leftGames = 1;
    p.leftScore = 6;
    p.rightScore = 6;
    p.lastKnown = true;   // the left won the last rally
    s.setPadelPlaying(p, 3, 2);
    TEST_ASSERT_EQUAL_UINT8(23, s.bodySize());
    std::vector<Frame> c = chunks(0x2b, s, 12, AckStatus::Applied);
    TEST_ASSERT_EQUAL(2, c.size());
    // spec: padel_playing/tiebreak
    expectBuf("02 2b 02 13 04 0c 00 5b e7 0f 15 0d 0c 0b 0a 44 33 22 11 12", c[0], "16.7 tiebreak chunk 0");
    expectBuf("02 2b 12 01 00 06 06 03 02", c[1], "16.7 tiebreak chunk 1");

    p = WatchState::Playing{};
    p.leftUid = ANNA;
    p.rightUid = KRYSTIAN;
    p.uncommitted = true;
    p.leftScore = 2;
    p.rightScore = 1;
    p.lastKnown = true;
    p.lastRight = true;
    s.setPadelPlaying(p, 3, 4);
    c = chunks(0x2c, s, 13, AckStatus::Applied);
    // spec: padel_playing/ladder
    expectBuf("02 2c 02 13 04 0d 00 5b e7 0f 15 0d 0c 0b 0a 44 33 22 11 31", c[0], "16.7 ladder chunk 0");
    expectBuf("02 2c 12 00 00 02 01 03 04", c[1], "16.7 ladder chunk 1");
}

void test_other_screens() {
    WatchState s;
    uint8_t body[STATE_HEADER + WatchState::MAX_DATA];

    TEST_ASSERT_EQUAL(static_cast<int>(ScreenId::Booting), static_cast<int>(s.getScreen()));
    TEST_ASSERT_EQUAL_UINT8(8, s.build(0, AckStatus::Applied, 0x11223344, body));
    expectBytes("00 00 00 00 44 33 22 11", body, 8, "BOOTING");

    s.setBusy(ScreenId::Config);
    TEST_ASSERT_EQUAL_UINT8(8, s.bodySize());

    s.setSport(SportId::Volleyball);
    s.setChoosePlayers(0x80000005, 0);
    TEST_ASSERT_EQUAL_UINT8(16, s.build(9, AckStatus::Invalid, 0, body));
    expectBytes("10 02 09 02 00 00 00 00 05 00 00 80 00 00 00 00", body, 16, "CHOOSE_PLAYERS on START");

    s.setMatchStart(0x3, ANNA, KRYSTIAN, false);
    TEST_ASSERT_EQUAL_UINT8(21, s.build(0, AckStatus::Applied, 0, body));
    expectBytes("11 02 00 00 00 00 00 00 03 00 00 00 0d 0c 0b 0a 44 33 22 11 00", body, 21, "MATCH_START");

    s.setMatchStart(0x3, ANNA, KRYSTIAN, true);
    TEST_ASSERT_EQUAL_UINT8(21, s.build(0, AckStatus::Applied, 0, body));
    expectBytes("11 02 00 00 00 00 00 00 03 00 00 00 0d 0c 0b 0a 44 33 22 11 40", body, 21, "MATCH_START swapped");

    s.setIntro(ANNA, KRYSTIAN, false);
    TEST_ASSERT_EQUAL_UINT8(17, s.build(0, AckStatus::Applied, 0, body));
    expectBytes("12 02 00 00 00 00 00 00 0d 0c 0b 0a 44 33 22 11 00", body, 17, "INTRO");

    WatchState::Result r{};
    r.leftUid = ANNA;
    r.rightUid = KRYSTIAN;
    r.winnerSide = 1;
    r.leftScore = 0;
    r.rightScore = 25;
    r.leftGames = 0;
    r.rightGames = 2;
    r.bajgiel = true;
    s.setCelebration(r);
    TEST_ASSERT_EQUAL_UINT8(23, s.build(0, AckStatus::Applied, 0, body));
    expectBytes("14 02 00 00 00 00 00 00 0d 0c 0b 0a 44 33 22 11 01 00 19 00 02 01 00", body, 23, "CELEBRATION");
    s.setGameOver(r);
    TEST_ASSERT_EQUAL_UINT8(23, s.build(0, AckStatus::Applied, 0, body));
    TEST_ASSERT_EQUAL_HEX8(0x15, body[0]);

    // Game-ball flags.
    WatchState::Playing p{};
    p.gameBallLeft = true;
    p.gameBallRight = true;
    s.setPlaying(p);
    s.build(0, AckStatus::Applied, 0, body);
    TEST_ASSERT_EQUAL_HEX8(0x0c, body[16]);
}

// Spec 16.11: the pair now sits reversed against its first game.
void test_sides_swapped_state() {
    WatchState s;
    s.setSport(SportId::Squash);
    s.setIntro(ANNA, KRYSTIAN, true);
    TEST_ASSERT_EQUAL_UINT8(17, s.bodySize());
    std::vector<Frame> c = chunks(0x30, s, 0, AckStatus::Applied);
    TEST_ASSERT_EQUAL(1, c.size());
    // spec: sides_swapped/intro
    expectBuf("02 30 01 12 01 00 00 5b e7 0f 15 0d 0c 0b 0a 44 33 22 11 40", c[0], "16.11 INTRO");

    WatchState::Playing p{};
    p.leftUid = ANNA;
    p.rightUid = KRYSTIAN;
    p.rightGames = 1;
    p.leftScore = 2;
    p.rightScore = 1;
    p.sidesSwapped = true;
    p.lastKnown = true;   // the left's point is the newest
    s.setPlaying(p);
    TEST_ASSERT_EQUAL_UINT8(21, s.bodySize());
    c = chunks(0x31, s, 0, AckStatus::Applied);
    TEST_ASSERT_EQUAL(2, c.size());
    // spec: sides_swapped/playing
    expectBuf("02 31 02 13 01 00 00 5b e7 0f 15 0d 0c 0b 0a 44 33 22 11 50", c[0], "16.11 PLAYING chunk 0");
    expectBuf("02 31 12 00 01 02 01", c[1], "16.11 PLAYING chunk 1");

    // Bit 6 sits beside the other flags.
    p.uncommitted = true;
    p.gameBallLeft = true;
    s.setPlaying(p);
    c = chunks(0x31, s, 0, AckStatus::Applied);
    TEST_ASSERT_EQUAL_HEX8(0x55, c[0].data[19]);
    p.tiebreak = true;
    p.gameBallRight = true;
    p.lastRight = true;
    s.setPlaying(p);
    c = chunks(0x31, s, 0, AckStatus::Applied);
    TEST_ASSERT_EQUAL_HEX8_MESSAGE(0x7f, c[0].data[19], "bit 7 stays reserved 0");

    WatchState::Result r{};
    r.leftUid = ANNA;
    r.rightUid = KRYSTIAN;
    r.winnerSide = 0;
    r.leftScore = 11;
    r.rightScore = 7;
    r.leftGames = 1;
    r.rightGames = 1;
    r.sidesSwapped = true;
    s.setGameOver(r);
    TEST_ASSERT_EQUAL_UINT8(23, s.bodySize());
    c = chunks(0x32, s, 0, AckStatus::Applied);
    TEST_ASSERT_EQUAL(2, c.size());
    // spec: sides_swapped/game_over
    expectBuf("02 32 02 15 01 00 00 5b e7 0f 15 0d 0c 0b 0a 44 33 22 11 00", c[0], "16.11 GAME_OVER chunk 0");
    expectBuf("02 32 12 0b 07 01 01 00 40", c[1], "16.11 GAME_OVER chunk 1");

    // spec: sides_swapped/match_start
    s.setSport(SportId::Squash);
    s.setMatchStart(0x3, ANNA, KRYSTIAN, true);
    TEST_ASSERT_EQUAL_UINT8(21, s.bodySize());
    c = chunks(0x33, s, 0, AckStatus::Applied);
    TEST_ASSERT_EQUAL(2, c.size());
    expectBuf("02 33 02 11 01 00 00 5b e7 0f 15 03 00 00 00 0d 0c 0b 0a 44", c[0], "16.11 MATCH_START chunk 0");
    expectBuf("02 33 12 33 22 11 40", c[1], "16.11 MATCH_START chunk 1");

    s.setCelebration(r);
    c = chunks(0x33, s, 0, AckStatus::Applied);
    TEST_ASSERT_EQUAL(2, c.size());
    expectBuf("02 33 12 0b 07 01 01 00 40", c[1], "CELEBRATION chunk 1");
}

// Spec 16.12: the newest point's side, as the board's own history has it.
void test_last_point_state() {
    WatchState s;
    s.setSport(SportId::Squash);
    WatchState::Playing p{};
    p.leftUid = ANNA;
    p.rightUid = KRYSTIAN;
    p.uncommitted = true;
    p.rightScore = 1;
    p.lastKnown = true;
    p.lastRight = true;
    s.setPlaying(p);
    std::vector<Frame> c = chunks(0x40, s, 1, AckStatus::Applied);
    TEST_ASSERT_EQUAL(2, c.size());
    // spec: last_known/state
    expectBuf("02 40 02 13 01 01 00 5b e7 0f 15 0d 0c 0b 0a 44 33 22 11 31", c[0], "16.12 chunk 0");
    expectBuf("02 40 12 00 00 00 01", c[1], "16.12 chunk 1");

    // The flags of the walk in 16.12.
    struct Step { bool uncommitted, known, right; uint8_t flags; };
    const Step steps[] = {
        {false, false, false, 0x00},   // 0:0
        {false, true, true, 0x30},     // committed
        {true, true, false, 0x11},     // left scores
        {false, true, true, 0x30},     // undone at once
        {true, false, false, 0x01},    // the committed right point undone
    };
    for (const Step &step : steps) {
        p.uncommitted = step.uncommitted;
        p.lastKnown = step.known;
        p.lastRight = step.right;
        s.setPlaying(p);
        c = chunks(0x41, s, 0, AckStatus::Applied);
        TEST_ASSERT_EQUAL_HEX8(step.flags, c[0].data[19]);
    }

    // LAST_RIGHT is never sent without LAST_KNOWN.
    p.uncommitted = false;
    p.lastKnown = false;
    p.lastRight = true;
    s.setPlaying(p);
    c = chunks(0x42, s, 0, AckStatus::Applied);
    TEST_ASSERT_EQUAL_HEX8(0x00, c[0].data[19]);
}

void test_state_change_detection() {
    WatchState a;
    WatchState b;
    TEST_ASSERT_TRUE(a == b);
    a.setIntro(ANNA, KRYSTIAN, false);
    TEST_ASSERT_TRUE(a != b);
    b.setIntro(ANNA, KRYSTIAN, false);
    TEST_ASSERT_TRUE(a == b);
    b.setSport(SportId::Squash);
    TEST_ASSERT_TRUE_MESSAGE(a != b, "sport is part of the change");
    a.setSport(SportId::Squash);
    a.setIntro(ANNA, 1, false);
    TEST_ASSERT_TRUE_MESSAGE(a != b, "data is part of the change");

    // Stale bytes past the new length never matter.
    a.setMatchStart(1, 2, 3, false);
    a.setBusy(ScreenId::Profile);
    b.setBusy(ScreenId::Profile);
    TEST_ASSERT_TRUE(a == b);
}

void test_menu_clamped_to_buffer() {
    uint8_t many[40];
    for (uint8_t i = 0; i < 40; i++) many[i] = 0x01;
    WatchState s;
    s.setMenu(0, many, 40);
    TEST_ASSERT_EQUAL_UINT8(STATE_HEADER + WatchState::MAX_DATA, s.bodySize());
    uint8_t body[STATE_HEADER + WatchState::MAX_DATA];
    s.build(0, AckStatus::Applied, 0, body);
    TEST_ASSERT_EQUAL_UINT8(WatchState::MAX_DATA - 2, body[9]);
}

void test_chunk_boundaries() {
    uint8_t body[300];
    for (int i = 0; i < 300; i++) body[i] = static_cast<uint8_t>(i);

    const size_t sizes[] = {1, 17, 18, 34, 35, 255};
    const uint8_t counts[] = {1, 1, 2, 2, 3, 15};
    for (size_t k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
        const size_t len = sizes[k];
        TEST_ASSERT_EQUAL_UINT8(counts[k], chunkCount(len));
        std::vector<uint8_t> joined;
        for (uint8_t i = 0; i < counts[k]; i++) {
            const Frame f = buildStateChunk(5, body, len, i);
            CHECK(f.len <= MAX_FRAME && f.len > CHUNK_HEADER, "len %u chunk %u size %u", (unsigned) len, i, f.len);
            CHECK(f.data[0] == PROTO && f.data[1] == 5, "len %u chunk %u header", (unsigned) len, i);
            CHECK(f.data[2] == (i << 4 | counts[k]), "len %u chunk %u index/count 0x%02x", (unsigned) len, i,
                  f.data[2]);
            if (i + 1 < counts[k]) CHECK(f.len == MAX_FRAME, "len %u chunk %u not full", (unsigned) len, i);
            joined.insert(joined.end(), f.data + CHUNK_HEADER, f.data + f.len);
        }
        CHECK(joined.size() == len && memcmp(joined.data(), body, len) == 0, "len %u reassembly", (unsigned) len);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, buildStateChunk(5, body, len, counts[k]).len, "index past count");
    }

    // Last chunk sizes at the edges.
    TEST_ASSERT_EQUAL_UINT8(3 + 1, buildStateChunk(0, body, 18, 1).len);
    TEST_ASSERT_EQUAL_UINT8(3 + 17, buildStateChunk(0, body, 34, 1).len);
    TEST_ASSERT_EQUAL_UINT8(3 + 1, buildStateChunk(0, body, 35, 2).len);
    TEST_ASSERT_EQUAL_HEX8(0xEF, buildStateChunk(0, body, 255, 14).data[2]);

    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, chunkCount(0), "empty body");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, chunkCount(256), "over 15 chunks");
    TEST_ASSERT_EQUAL_UINT8(0, buildStateChunk(0, body, 256, 0).len);
}

void test_command_sizes() {
    struct Case {
        uint8_t id;
        uint8_t size;
    };
    const Case cases[] = {
        {0x01, 4}, {0x02, 3}, {0x03, 7}, {0x04, 3}, {0x05, 11}, {0x06, 3},
        {0x07, 3}, {0x08, 4}, {0x09, 4}, {0x0A, 3}, {0x0B, 3}, {0x0D, 3}, {0x0E, 7},
        {0x0F, 13}, {0x10, 11}, {0x11, 13}, {0x13, 9}, {0x14, 8},
    };
    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        uint8_t frame[MAX_FRAME] = {PROTO, cases[k].id, 42};
        WatchCommand cmd{};

        for (uint8_t len = 3; len < cases[k].size; len++) {
            const CommandParse r = parseCommand(frame, len, cmd);
            CHECK(r == CommandParse::Malformed, "id 0x%02x len %u should be malformed", cases[k].id, len);
            CHECK(cmd.seq == 42, "id 0x%02x malformed keeps seq", cases[k].id);
            CHECK(ackFor(r) == AckStatus::Malformed, "id 0x%02x ack", cases[k].id);
        }

        CHECK(parseCommand(frame, cases[k].size, cmd) == CommandParse::Ok, "id 0x%02x exact", cases[k].id);
        CHECK(static_cast<uint8_t>(cmd.id) == cases[k].id && cmd.seq == 42, "id 0x%02x fields", cases[k].id);
        CHECK(ackFor(CommandParse::Ok) == AckStatus::Applied, "ok ack");
        // Spec 2: trailing bytes are ignored.
        CHECK(parseCommand(frame, MAX_FRAME, cmd) == CommandParse::Ok, "id 0x%02x trailing", cases[k].id);
    }
}

void test_command_unknown_and_dropped() {
    WatchCommand cmd{};
    const uint8_t unknownIds[] = {0x00, 0x0C, 0x12, 0x15, 0x7F, 0xFF};
    for (size_t k = 0; k < sizeof(unknownIds); k++) {
        const uint8_t frame[] = {PROTO, unknownIds[k], 9, 0, 0, 0, 0, 0, 0, 0, 0};
        const CommandParse r = parseCommand(frame, sizeof(frame), cmd);
        CHECK(r == CommandParse::UnknownCmd, "id 0x%02x should be unknown", unknownIds[k]);
        CHECK(cmd.seq == 9 && ackFor(r) == AckStatus::UnknownCmd, "id 0x%02x ack", unknownIds[k]);
    }
    // 0x0C (dropped END_MATCH) is unknown even at its old size.
    const uint8_t endMatch[] = {PROTO, 0x0C, 3};
    TEST_ASSERT_TRUE(parseCommand(endMatch, 3, cmd) == CommandParse::UnknownCmd);

    const uint8_t foreign[] = {0x01, 0x02, 5};   // a v1 watch
    TEST_ASSERT_TRUE_MESSAGE(parseCommand(foreign, 3, cmd) == CommandParse::Drop, "foreign PROTO");
    const uint8_t noSeq[] = {PROTO, 0x02};
    TEST_ASSERT_TRUE_MESSAGE(parseCommand(noSeq, 2, cmd) == CommandParse::Drop, "no seq");
    TEST_ASSERT_TRUE_MESSAGE(parseCommand(noSeq, 0, cmd) == CommandParse::Drop, "empty");
}

// Level 1 (spec 21.0): SYNC and the tournament commands parse as at level 2; every other id,
// known or not, answers UNKNOWN_CMD with its seq. Unflagged parsing is level 2.
void test_level1_command_gating() {
    const uint8_t kept[] = {0x0D, 0x11, 0x13, 0x14};   // SYNC, BEGIN_TOURNAMENT, ACK_CHANGES, SET_SIDE
    for (size_t k = 0; k < sizeof(kept); k++) {
        CHECK(Level1::commandAllowed(kept[k]), "id 0x%02x kept", kept[k]);
    }
    WatchCommand full{}, level1{};
    unsigned allowed = 0;
    for (unsigned id = 0; id < 256; id++) {
        if (Level1::commandAllowed(static_cast<uint8_t>(id))) allowed++;
        const uint8_t frame[MAX_FRAME] = {PROTO, static_cast<uint8_t>(id), 9};
        const CommandParse two = parseCommand(frame, MAX_FRAME, full, false);
        const CommandParse one = parseCommand(frame, MAX_FRAME, level1, true);
        CHECK(parseCommand(frame, MAX_FRAME, full) == two, "id 0x%02x default", id);
        if (Level1::commandAllowed(static_cast<uint8_t>(id))) {
            CHECK(one == two && one == CommandParse::Ok && level1.id == full.id, "id 0x%02x as level 2", id);
        } else {
            CHECK(one == CommandParse::UnknownCmd && level1.seq == 9, "id 0x%02x unknown at level 1", id);
        }
    }
    TEST_ASSERT_EQUAL_UINT(sizeof(kept), allowed);
    // A short frame of a dropped id: unknown, never MALFORMED.
    const uint8_t shortScore[] = {PROTO, 0x08, 4};
    TEST_ASSERT_TRUE(parseCommand(shortScore, 3, level1, true) == CommandParse::UnknownCmd);
    TEST_ASSERT_TRUE(parseCommand(shortScore, 3, full, false) == CommandParse::Malformed);
}

void test_command_arguments() {
    WatchCommand cmd{};
    const std::vector<uint8_t> setPair = hex("02 05 11 0d 0c 0b 0a 44 33 22 11");
    TEST_ASSERT_TRUE(parseCommand(setPair.data(), setPair.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_EQUAL_HEX32(ANNA, cmd.leftUid);
    TEST_ASSERT_EQUAL_HEX32(KRYSTIAN, cmd.rightUid);
    TEST_ASSERT_EQUAL_UINT8(0x11, cmd.seq);

    const std::vector<uint8_t> toggle = hex("02 03 01 88 77 66 55");
    TEST_ASSERT_TRUE(parseCommand(toggle.data(), toggle.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_EQUAL_HEX32(0x55667788, cmd.uid);

    const std::vector<uint8_t> sport = hex("02 01 02 04");
    TEST_ASSERT_TRUE(parseCommand(sport.data(), sport.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(SportId::Padel), cmd.sport);

    const std::vector<uint8_t> undo = hex("02 09 03 01");
    TEST_ASSERT_TRUE(parseCommand(undo.data(), undo.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_TRUE(cmd.id == CommandId::Undo && cmd.side == 1 && cmd.hasValidSide());

    // Side is range-checked by the view (-> INVALID), not by the parser.
    const std::vector<uint8_t> badSide = hex("02 08 04 02");
    TEST_ASSERT_TRUE(parseCommand(badSide.data(), badSide.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_FALSE(cmd.hasValidSide());

    // spec: last_known/score_right
    const std::vector<uint8_t> scoreRight = hex("02 08 01 01");
    TEST_ASSERT_TRUE(parseCommand(scoreRight.data(), scoreRight.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_TRUE(cmd.id == CommandId::Score && cmd.seq == 1 && cmd.side == 1 && cmd.hasValidSide());

    // A previous parse never leaks into the next.
    const std::vector<uint8_t> sync = hex("02 0d 05");
    TEST_ASSERT_TRUE(parseCommand(sync.data(), sync.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_TRUE(cmd.side == 0 && cmd.uid == 0 && cmd.leftUid == 0 && cmd.target == 0);
}

void test_focus() {
    WatchCommand cmd{};

    // 16.9 MENU: focus squash, the state echoes the cursor.
    // spec: focus/focus_squash
    const std::vector<uint8_t> menuFocus = hex("02 0e 03 01 00 00 00");
    TEST_ASSERT_TRUE(parseCommand(menuFocus.data(), menuFocus.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_TRUE(cmd.id == CommandId::Focus);
    TEST_ASSERT_EQUAL_UINT8(3, cmd.seq);
    TEST_ASSERT_EQUAL_HEX32(0x01, cmd.target);
    TEST_ASSERT_EQUAL_HEX32(0, cmd.uid);

    WatchState s;
    const uint8_t entries[] = {0x04, 0x01, 0x02, 0x03};
    s.setMenu(0x01, entries, 4);
    std::vector<Frame> c = chunks(2, s, cmd.seq, AckStatus::Applied);
    TEST_ASSERT_EQUAL(1, c.size());
    // spec: focus/menu_state
    expectBuf("02 02 01 01 00 03 00 5b e7 0f 15 01 04 04 01 02 03", c[0], "16.9 MENU");

    // 16.9 CHOOSE_PLAYERS: focus KRYSTIAN with ANNA and OLA selected.
    // spec: focus/focus_krystian
    const std::vector<uint8_t> playerFocus = hex("02 0e 04 44 33 22 11");
    TEST_ASSERT_TRUE(parseCommand(playerFocus.data(), playerFocus.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_EQUAL_HEX32(KRYSTIAN, cmd.target);

    s.setSport(SportId::Squash);
    s.setChoosePlayers(0x5, cmd.target);
    TEST_ASSERT_EQUAL_UINT8(16, s.bodySize());
    c = chunks(0x10, s, cmd.seq, AckStatus::Applied);
    TEST_ASSERT_EQUAL(1, c.size());
    // spec: focus/choose_players_state
    expectBuf("02 10 01 10 01 04 00 5b e7 0f 15 05 00 00 00 44 33 22 11", c[0], "16.9 CHOOSE_PLAYERS");

    // spec: focus/focus_start
    const std::vector<uint8_t> startFocus = hex("02 0e 05 00 00 00 00");
    TEST_ASSERT_TRUE(parseCommand(startFocus.data(), startFocus.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_EQUAL_HEX32(0, cmd.target);

    // An unknown uid parses; the view answers INVALID.
    // spec: focus/focus_unknown_uid
    const std::vector<uint8_t> nobody = hex("02 0e 06 78 56 34 12");
    TEST_ASSERT_TRUE(parseCommand(nobody.data(), nobody.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_EQUAL_HEX32(0x12345678, cmd.target);

    // spec: focus/focus_malformed
    const std::vector<uint8_t> shortFocus = hex("02 0e 07 01");
    const CommandParse r = parseCommand(shortFocus.data(), shortFocus.size(), cmd);
    TEST_ASSERT_TRUE(r == CommandParse::Malformed);
    TEST_ASSERT_TRUE(cmd.seq == 7 && ackFor(r) == AckStatus::Malformed);
}

void test_service_uuid_bytes() {
    uint8_t le[16];
    serviceUuidLe(le);
    expectBytes("35 97 e2 c9 8d b7 b7 93 31 4f 44 2f 01 00 78 0d", le, 16, "service UUID LE");
    TEST_ASSERT_EQUAL_STRING("0d780001-2f44-4f31-93b7-b78dc9e29735", SERVICE_UUID);
}

// Spec 16.10.
void test_heart_frames() {
    uint8_t bpm = 0xff;
    // spec: heart/write_a
    const std::vector<uint8_t> write = hex("02 92");
    TEST_ASSERT_TRUE(parseHeartWrite(write.data(), write.size(), bpm));
    TEST_ASSERT_EQUAL_UINT8(146, bpm);
    // spec: heart/write_c
    const std::vector<uint8_t> writeC = hex("02 7c");
    TEST_ASSERT_TRUE(parseHeartWrite(writeC.data(), writeC.size(), bpm));
    TEST_ASSERT_EQUAL_UINT8(124, bpm);
    // spec: heart/write_c_clear
    const std::vector<uint8_t> clear = hex("02 00");
    TEST_ASSERT_TRUE(parseHeartWrite(clear.data(), clear.size(), bpm));
    TEST_ASSERT_EQUAL_UINT8(0, bpm);
    // spec: heart/discard_short
    const std::vector<uint8_t> oneByte = hex("02");
    TEST_ASSERT_FALSE_MESSAGE(parseHeartWrite(oneByte.data(), oneByte.size(), bpm), "1-byte write");
    TEST_ASSERT_FALSE_MESSAGE(parseHeartWrite(write.data(), 1, bpm), "short");
    // spec: heart/discard_v0
    const std::vector<uint8_t> foreign = hex("00 92");
    TEST_ASSERT_FALSE_MESSAGE(parseHeartWrite(foreign.data(), foreign.size(), bpm), "foreign PROTO");
    const std::vector<uint8_t> v1 = hex("01 92");
    TEST_ASSERT_FALSE_MESSAGE(parseHeartWrite(v1.data(), v1.size(), bpm), "a v1 peer");
    const std::vector<uint8_t> longer = hex("02 92 ff");
    TEST_ASSERT_TRUE_MESSAGE(parseHeartWrite(longer.data(), longer.size(), bpm) && bpm == 146, "trailing byte");

    // spec: heart/notify_a
    const uint8_t oneA[HEART_LIST] = {0x7c, 0, 0};
    expectBuf("02 7c 00 00", buildHeart(oneA), "16.10 A's notify");
    // spec: heart/notify_b
    const uint8_t both[HEART_LIST] = {0x92, 0x7c, 0};
    expectBuf("02 92 7c 00", buildHeart(both), "16.10 B's notify");
    // spec: heart/notify_c
    const uint8_t one[HEART_LIST] = {0x92, 0, 0};
    expectBuf("02 92 00 00", buildHeart(one), "16.10 C's notify");
    // spec: heart/notify_a_empty
    const uint8_t none[HEART_LIST] = {0, 0, 0};
    expectBuf("02 00 00 00", buildHeart(none), "16.10 none");
    TEST_ASSERT_EQUAL_STRING("0d780008-2f44-4f31-93b7-b78dc9e29735", HEART_UUID);
}

// Spec 16.13.
void test_results_frames() {
    uint8_t entries[3 * RESULT_ENTRY_SIZE];
    buildResultEntry(0x0A0B0C0D, 0x11223344, 11, 7, 1, entries);
    buildResultEntry(0x11223344, 0x55667788, 11, 4, 1, entries + RESULT_ENTRY_SIZE);
    buildResultEntry(0x0A0B0C0D, 0x11223344, 9, 11, 2, entries + 2 * RESULT_ENTRY_SIZE);
    const uint32_t tid = 0xC0FFEE01;
    // spec: results/read_1
    expectBuf("02 00 00 03 00 01 ee ff c0 0d 0c 0b 0a 44 33 22 11 0b 07 01", buildResultsRead(0, 3, tid, 0, entries), "game 0");
    // spec: results/read_2
    expectBuf("02 01 00 03 00 01 ee ff c0 44 33 22 11 88 77 66 55 0b 04 01", buildResultsRead(1, 3, tid, 0, entries), "game 1");
    // spec: results/read_3
    expectBuf("02 02 00 03 00 01 ee ff c0 0d 0c 0b 0a 44 33 22 11 09 0b 02", buildResultsRead(2, 3, tid, 0, entries), "game 2");
    // spec: results/read_past_end
    expectBuf("02 03 00 03 00 01 ee ff c0 00 00", buildResultsRead(3, 3, tid, 0, entries), "past the end");
    // spec: results/read_no_tournament
    expectBuf("02 03 00 00 00 00 00 00 00 00 00", buildResultsRead(3, 0, 0, 0, nullptr), "no tournament");
    TEST_ASSERT_EQUAL_UINT8(RESULTS_END_FRAME, buildResultsRead(3, 3, tid, 0, entries).len);

    uint16_t index = 0xffff;
    // spec: results/write
    const std::vector<uint8_t> writeZero = hex("02 00 00");
    TEST_ASSERT_TRUE(parseResultsCursor(writeZero.data(), writeZero.size(), index));
    TEST_ASSERT_EQUAL_UINT16(0, index);
    const std::vector<uint8_t> write = hex("02 03 00");
    TEST_ASSERT_TRUE(parseResultsCursor(write.data(), write.size(), index));
    TEST_ASSERT_EQUAL_UINT16(3, index);
    const std::vector<uint8_t> wide = hex("02 34 12 ff");
    TEST_ASSERT_TRUE_MESSAGE(parseResultsCursor(wide.data(), wide.size(), index) && index == 0x1234, "u16, trailing byte");
    // spec: results/discard_short
    const std::vector<uint8_t> shortWrite = hex("02 02");
    TEST_ASSERT_FALSE_MESSAGE(parseResultsCursor(shortWrite.data(), shortWrite.size(), index), "short");
    // spec: results/discard_v0
    const std::vector<uint8_t> foreign = hex("00 00 00");
    TEST_ASSERT_FALSE_MESSAGE(parseResultsCursor(foreign.data(), foreign.size(), index), "foreign PROTO");
    const std::vector<uint8_t> v1 = hex("01 00 00");
    TEST_ASSERT_FALSE_MESSAGE(parseResultsCursor(v1.data(), v1.size(), index), "a v1 peer");
    TEST_ASSERT_EQUAL_STRING("0d780009-2f44-4f31-93b7-b78dc9e29735", RESULTS_UUID);
}

// Spec 16.14: ADD / REMOVE_OFFLINE_GAME, the OFFLINE turn bit and rev on the end frame.
void test_offline_games() {
    WatchCommand cmd{};
    WatchState s;
    s.setSport(SportId::Squash);
    s.setMatchStart(0x3, ANNA, KRYSTIAN, false);

    // spec: offline_games/add
    const std::vector<uint8_t> add = hex("02 0f 05 0d 0c 0b 0a 44 33 22 11 0b 07");
    TEST_ASSERT_TRUE(parseCommand(add.data(), add.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_TRUE(cmd.id == CommandId::AddOfflineGame && cmd.seq == 5);
    TEST_ASSERT_EQUAL_HEX32(ANNA, cmd.uidA);
    TEST_ASSERT_EQUAL_HEX32(KRYSTIAN, cmd.uidB);
    TEST_ASSERT_TRUE(cmd.scoreA == 11 && cmd.scoreB == 7);
    std::vector<Frame> c = chunks(0x50, s, cmd.seq, AckStatus::Applied);
    TEST_ASSERT_EQUAL(2, c.size());
    // spec: offline_games/add_ack
    expectBuf("02 50 02 11 01 05 00 5b e7 0f 15 03 00 00 00 0d 0c 0b 0a 44", c[0], "16.14 add ack chunk 0");
    expectBuf("02 50 12 33 22 11 00", c[1], "16.14 add ack chunk 1");

    // spec: offline_games/add_illegal
    const std::vector<uint8_t> illegal = hex("02 0f 06 0d 0c 0b 0a 44 33 22 11 0f 03");
    TEST_ASSERT_TRUE(parseCommand(illegal.data(), illegal.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_TRUE(cmd.seq == 6 && cmd.scoreA == 15 && cmd.scoreB == 3);
    c = chunks(0x51, s, cmd.seq, AckStatus::Invalid);
    TEST_ASSERT_EQUAL(2, c.size());
    // spec: offline_games/add_illegal_ack
    expectBuf("02 51 02 11 01 06 02 5b e7 0f 15 03 00 00 00 0d 0c 0b 0a 44", c[0], "16.14 illegal ack chunk 0");
    expectBuf("02 51 12 33 22 11 00", c[1], "16.14 illegal ack chunk 1");

    uint8_t entry[RESULT_ENTRY_SIZE];
    buildResultEntry(ANNA, KRYSTIAN, 11, 7, 1 | TURN_OFFLINE, entry);
    // spec: offline_games/read_offline
    expectBuf("02 00 00 01 00 01 ee ff c0 0d 0c 0b 0a 44 33 22 11 0b 07 81", buildResultsRead(0, 1, 0xC0FFEE01, 0, entry),
              "16.14 offline game");

    // spec: offline_games/remove
    const std::vector<uint8_t> remove = hex("02 10 07 01 ee ff c0 00 00 00 00");
    TEST_ASSERT_TRUE(parseCommand(remove.data(), remove.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_TRUE(cmd.id == CommandId::RemoveOfflineGame && cmd.seq == 7);
    TEST_ASSERT_EQUAL_HEX32(0xC0FFEE01, cmd.tournamentId);
    TEST_ASSERT_TRUE(cmd.rev == 0 && cmd.index == 0);
    c = chunks(0x52, s, cmd.seq, AckStatus::Applied);
    TEST_ASSERT_EQUAL(2, c.size());
    // spec: offline_games/remove_ack
    expectBuf("02 52 02 11 01 07 00 5b e7 0f 15 03 00 00 00 0d 0c 0b 0a 44", c[0], "16.14 remove ack chunk 0");
    expectBuf("02 52 12 33 22 11 00", c[1], "16.14 remove ack chunk 1");

    // spec: offline_games/read_end_rev
    expectBuf("02 00 00 00 00 01 ee ff c0 01 00", buildResultsRead(0, 0, 0xC0FFEE01, 1, nullptr), "16.14 end with rev");

    // rev and index are u16 little-endian.
    const std::vector<uint8_t> wide = hex("02 10 08 01 ee ff c0 34 12 02 01");
    TEST_ASSERT_TRUE(parseCommand(wide.data(), wide.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_TRUE(cmd.rev == 0x1234 && cmd.index == 0x0102);

    // One byte short of each layout: MALFORMED with the seq.
    TEST_ASSERT_TRUE(parseCommand(add.data(), add.size() - 1, cmd) == CommandParse::Malformed && cmd.seq == 5);
    TEST_ASSERT_TRUE(parseCommand(remove.data(), remove.size() - 1, cmd) == CommandParse::Malformed && cmd.seq == 7);
}

namespace {
    const uint32_t OLA = 0x55667788;
    const uint32_t TID = 0x7AB1E001;
    const uint32_t GAME_1 = 0x5EED0001;
    const uint32_t GAME_2 = 0x5EED0002;
    const uint32_t GAME_3 = 0x5EED0003;

    WatchCommand parsed(const char *frameHex) {
        const std::vector<uint8_t> f = hex(frameHex);
        WatchCommand cmd{};
        TEST_ASSERT_TRUE(parseCommand(f.data(), f.size(), cmd) == CommandParse::Ok);
        return cmd;
    }

    void expectChunks(const std::vector<Frame> &c, const char *first, const char *second, const char *what) {
        TEST_ASSERT_EQUAL(2, c.size());
        expectBuf(first, c[0], what);
        expectBuf(second, c[1], what);
    }

    void expectOneChunk(const std::vector<Frame> &c, const char *only, const char *what) {
        TEST_ASSERT_EQUAL(1, c.size());
        expectBuf(only, c[0], what);
    }

    WatchState matchStart() {
        WatchState s;
        s.setSport(SportId::Squash);
        s.setMatchStart(0x7, ANNA, KRYSTIAN, false);
        return s;
    }

    WatchState choosePlayers() {
        WatchState s;
        s.setSport(SportId::Squash);
        s.setChoosePlayers(0x7, 0);
        return s;
    }

    GameRecord record(const uint32_t id, const uint8_t rev, const uint16_t order, const uint32_t uidA,
                      const uint32_t uidB, const uint8_t scoreA, const uint8_t scoreB, const uint8_t flags) {
        GameRecord r;
        r.id = id;
        r.rev = rev;
        r.order = order;
        r.uidA = uidA;
        r.uidB = uidB;
        r.scoreA = scoreA;
        r.scoreB = scoreB;
        r.flags = flags;
        return r;
    }

    Frame recordRead(const GameRecord &r) {
        uint8_t image[GameRecord::SIZE];
        r.toBytes(image);
        return buildRecordRead(image);
    }

    // A peer's RECORD write: parsed, and its 18 bytes decode to `expected`.
    void expectRecordWrite(const char *frameHex, const GameRecord &expected) {
        const std::vector<uint8_t> f = hex(frameHex);
        TournamentWriteFrame w;
        TEST_ASSERT_TRUE(parseTournamentWrite(f.data(), f.size(), w) && w.type == TournamentFrame::Record);
        uint8_t want[GameRecord::SIZE];
        expected.toBytes(want);
        TEST_ASSERT_EQUAL_MEMORY(want, w.body, GameRecord::SIZE);
    }

    void expectCursor(const char *frameHex, const TournamentCursor which, const uint16_t seq) {
        const std::vector<uint8_t> f = hex(frameHex);
        TournamentWriteFrame w;
        TEST_ASSERT_TRUE(parseTournamentWrite(f.data(), f.size(), w) && w.type == TournamentFrame::Cursor);
        TEST_ASSERT_TRUE(w.which == which && w.seq == seq);
    }

    // games_crc (20.1): CRC-32 over the live count byte and their 18-byte images in sort order.
    uint32_t gamesCrc(std::initializer_list<GameRecord> live) {
        uint32_t crc = 0;
        const uint8_t count = static_cast<uint8_t>(live.size());
        crc = crc32(&count, 1, crc);
        for (const GameRecord &r : live) {
            uint8_t image[GameRecord::SIZE];
            r.toBytes(image);
            crc = crc32(image, GameRecord::SIZE, crc);
        }
        return crc;
    }

    TournamentStatus status(const uint16_t changesTo, const uint8_t gamesCount, const uint32_t crc,
                            const uint8_t epoch) {
        return TournamentStatus{TID, static_cast<uint8_t>(SportId::Squash), 3, rosterVersion3(), changesTo,
                                gamesCount, crc, epoch};
    }

    const GameRecord ANNA_KRYSTIAN = record(GAME_1, 0, 1, ANNA, KRYSTIAN, 11, 7, 0);
    const GameRecord KRYSTIAN_OLA = record(GAME_2, 0, 2, KRYSTIAN, OLA, 11, 5, 0);
    const GameRecord ANNA_OLA = record(GAME_3, 0, 3, ANNA, OLA, 11, 6, GameRecord::OFFLINE);
}

// 16.15 sync_join: a tablet joins a board's tournament and pulls its log.
void test_sync_join() {
    // spec: sync_join/status
    expectBuf("02 00 01 e0 b1 7a 01 03 5b e7 0f 15 01 00 01 73 c6 15 d0 5a",
              buildTournamentStatus(status(1, 1, gamesCrc({ANNA_KRYSTIAN}), 0x5A)), "join status");
    // spec: sync_join/cursor_changes
    expectCursor("02 03 01 01 00", TournamentCursor::Changes, 1);
    // spec: sync_join/read_1
    expectBuf("02 02 01 00 ed 5e 00 01 00 0d 0c 0b 0a 44 33 22 11 0b 07 00", recordRead(ANNA_KRYSTIAN), "join read 1");
    // spec: sync_join/read_end
    expectBuf("02 04 01 00 00 00", buildTournamentEnd(1, 0), "join end");
    // spec: sync_join/ack
    const WatchCommand ack = parsed("02 13 01 01 e0 b1 7a 01 00");
    TEST_ASSERT_TRUE(ack.id == CommandId::AckChanges && ack.seq == 1 && ack.tournamentId == TID && ack.upTo == 1);
    // spec: sync_join/ack_ack
    expectChunks(chunks(0x60, matchStart(), 1, AckStatus::Applied),
                 "02 60 02 11 01 01 00 5b e7 0f 15 07 00 00 00 0d 0c 0b 0a 44",
                 "02 60 12 33 22 11 00", "join ack");
}

// 16.15 sync_begin: a tablet pushes its roster and BEGINs, then forwards a record.
void test_sync_begin() {
    // spec: sync_begin/status_none
    expectBuf("02 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00", buildTournamentStatus(TournamentStatus{}),
              "no tournament");

    const std::vector<uint8_t> r = roster();
    // spec: sync_begin/roster_anna
    const std::vector<uint8_t> anna = hex("02 01 00 0d 0c 0b 0a ff 00 00 41 4e 4e 41 00 00 00 00 00");
    // spec: sync_begin/roster_krystian
    const std::vector<uint8_t> krystian = hex("02 01 01 44 33 22 11 00 40 ff 4b 52 59 53 54 49 41 4e 00");
    // spec: sync_begin/roster_ola
    const std::vector<uint8_t> ola = hex("02 01 02 88 77 66 55 00 c0 30 4f 4c 41 00 00 00 00 00 00");
    const std::vector<uint8_t> *writes[] = {&anna, &krystian, &ola};
    for (uint8_t i = 0; i < 3; i++) {
        TournamentWriteFrame f;
        TEST_ASSERT_TRUE(parseTournamentWrite(writes[i]->data(), writes[i]->size(), f));
        TEST_ASSERT_TRUE(f.type == TournamentFrame::RosterEntry && f.index == i);
        TEST_ASSERT_EQUAL_MEMORY(&r[i * ROSTER_ENTRY_SIZE], f.body, ROSTER_ENTRY_SIZE);
    }

    // spec: sync_begin/begin
    const WatchCommand begin = parsed("02 11 01 01 e0 b1 7a 01 03 5b e7 0f 15");
    TEST_ASSERT_TRUE(begin.id == CommandId::BeginTournament && begin.seq == 1 && begin.tournamentId == TID);
    TEST_ASSERT_TRUE(begin.sport == static_cast<uint8_t>(SportId::Squash) && begin.count == 3);
    TEST_ASSERT_EQUAL_HEX32(rosterVersion3(), begin.crc);
    // spec: sync_begin/begin_ack
    expectChunks(chunks(0x70, matchStart(), 1, AckStatus::Applied),
                 "02 70 02 11 01 01 00 5b e7 0f 15 07 00 00 00 0d 0c 0b 0a 44",
                 "02 70 12 33 22 11 00", "begin ack");

    // The empty list's games_crc is the CRC of the count byte 0.
    TEST_ASSERT_EQUAL_HEX32(0xD202EF8D, gamesCrc({}));
    // spec: sync_begin/status_joined
    expectBuf("02 00 01 e0 b1 7a 01 03 5b e7 0f 15 00 00 00 8d ef 02 d2 c3",
              buildTournamentStatus(status(0, 0, gamesCrc({}), 0xC3)), "joined");
    // spec: sync_begin/push_1
    expectRecordWrite("02 02 01 00 ed 5e 00 01 00 0d 0c 0b 0a 44 33 22 11 0b 07 00", ANNA_KRYSTIAN);
    // spec: sync_begin/status_synced
    expectBuf("02 00 01 e0 b1 7a 01 03 5b e7 0f 15 01 00 01 73 c6 15 d0 c3",
              buildTournamentStatus(status(1, 1, gamesCrc({ANNA_KRYSTIAN}), 0xC3)), "synced");
    // spec: sync_begin/cursor_changes
    expectCursor("02 03 01 01 00", TournamentCursor::Changes, 1);
    // spec: sync_begin/read_end
    expectBuf("02 04 01 00 00 00", buildTournamentEnd(1, 0), "own push skipped");
}

// 16.15 sync_pull: a resumed pull after a drop.
void test_sync_pull() {
    // spec: sync_pull/status
    expectBuf("02 00 01 e0 b1 7a 01 03 5b e7 0f 15 03 00 03 79 2d 75 ef 5a",
              buildTournamentStatus(status(3, 3, gamesCrc({ANNA_KRYSTIAN, KRYSTIAN_OLA, ANNA_OLA}), 0x5A)), "pull");
    // spec: sync_pull/cursor_changes
    expectCursor("02 03 01 02 00", TournamentCursor::Changes, 2);
    // spec: sync_pull/read_2
    expectBuf("02 02 02 00 ed 5e 00 02 00 44 33 22 11 88 77 66 55 0b 05 00", recordRead(KRYSTIAN_OLA), "read 2");
    // spec: sync_pull/read_3
    expectBuf("02 02 03 00 ed 5e 00 03 00 0d 0c 0b 0a 88 77 66 55 0b 06 02", recordRead(ANNA_OLA), "read 3");
    // spec: sync_pull/read_end
    expectBuf("02 04 03 00 00 00", buildTournamentEnd(3, 0), "pull end");
    // spec: sync_pull/ack
    const WatchCommand ack = parsed("02 13 01 01 e0 b1 7a 03 00");
    TEST_ASSERT_TRUE(ack.id == CommandId::AckChanges && ack.tournamentId == TID && ack.upTo == 3);
    // spec: sync_pull/ack_ack
    expectChunks(chunks(0x61, matchStart(), 1, AckStatus::Applied),
                 "02 61 02 11 01 01 00 5b e7 0f 15 07 00 00 00 0d 0c 0b 0a 44",
                 "02 61 12 33 22 11 00", "pull ack");
}

// 16.15 sync_merge: rev order and the byte tie-break of two edits.
void test_sync_merge() {
    const GameRecord edit = record(GAME_1, 1, 1, ANNA, KRYSTIAN, 11, 8, 0);
    const GameRecord tie = record(GAME_1, 1, 1, ANNA, KRYSTIAN, 11, 9, 0);
    // spec: sync_merge/status
    expectBuf("02 00 01 e0 b1 7a 01 03 5b e7 0f 15 01 00 01 73 c6 15 d0 c3",
              buildTournamentStatus(status(1, 1, gamesCrc({ANNA_KRYSTIAN}), 0xC3)), "merge status");
    // spec: sync_merge/edit
    expectRecordWrite("02 02 01 00 ed 5e 01 01 00 0d 0c 0b 0a 44 33 22 11 0b 08 00", edit);
    // spec: sync_merge/stale
    expectRecordWrite("02 02 01 00 ed 5e 00 01 00 0d 0c 0b 0a 44 33 22 11 0b 07 00", ANNA_KRYSTIAN);
    // spec: sync_merge/tie
    expectRecordWrite("02 02 01 00 ed 5e 01 01 00 0d 0c 0b 0a 44 33 22 11 0b 09 00", tie);
    TEST_ASSERT_TRUE(edit.beats(ANNA_KRYSTIAN) && !ANNA_KRYSTIAN.beats(edit));
    TEST_ASSERT_TRUE(tie.beats(edit) && !edit.beats(tie));
    // spec: sync_merge/status_after
    expectBuf("02 00 01 e0 b1 7a 01 03 5b e7 0f 15 03 00 01 8b 0a 99 d3 c3",
              buildTournamentStatus(status(3, 1, gamesCrc({tie}), 0xC3)), "after merge");
    // spec: sync_merge/cursor_records
    expectCursor("02 03 02 00 00", TournamentCursor::Records, 0);
    // spec: sync_merge/read_0
    expectBuf("02 02 01 00 ed 5e 01 01 00 0d 0c 0b 0a 44 33 22 11 0b 09 00", recordRead(tie), "records 0");
    // spec: sync_merge/read_end
    expectBuf("02 04 01 00 00 00", buildTournamentEnd(1, 0), "records end");
}

// 16.15 sync_tombstone: REMOVE_OFFLINE_GAME turns a record into a tombstone.
void test_sync_tombstone() {
    // spec: sync_tombstone/remove
    const WatchCommand remove = parsed("02 10 01 01 e0 b1 7a 00 5a 02 00");
    TEST_ASSERT_TRUE(remove.id == CommandId::RemoveOfflineGame && remove.tournamentId == TID);
    TEST_ASSERT_TRUE(remove.rev == 0x5A00 && remove.index == 2);
    // spec: sync_tombstone/remove_ack
    expectChunks(chunks(0x62, matchStart(), 1, AckStatus::Applied),
                 "02 62 02 11 01 01 00 5b e7 0f 15 07 00 00 00 0d 0c 0b 0a 44",
                 "02 62 12 33 22 11 00", "remove ack");
    // spec: sync_tombstone/results_end
    expectBuf("02 02 00 02 00 01 e0 b1 7a 01 5a", buildResultsRead(2, 2, TID, 0x5A01, nullptr), "results end");
    // spec: sync_tombstone/status
    expectBuf("02 00 01 e0 b1 7a 01 03 5b e7 0f 15 04 00 02 44 60 80 a7 5a",
              buildTournamentStatus(status(4, 2, gamesCrc({ANNA_KRYSTIAN, KRYSTIAN_OLA}), 0x5A)), "tombstone status");
    // spec: sync_tombstone/cursor_changes
    expectCursor("02 03 01 04 00", TournamentCursor::Changes, 4);
    GameRecord tombstone = ANNA_OLA;
    tombstone.rev = 1;
    tombstone.flags |= GameRecord::DELETED;
    // spec: sync_tombstone/read_4
    expectBuf("02 02 03 00 ed 5e 01 03 00 0d 0c 0b 0a 88 77 66 55 0b 06 03", recordRead(tombstone), "tombstone");
    // spec: sync_tombstone/read_end
    expectBuf("02 04 04 00 00 00", buildTournamentEnd(4, 0), "tombstone end");
}

// 16.15 sync_leave: BACK out of the tournament, refused while unsynced.
void test_sync_leave() {
    // spec: sync_leave/back_1
    TEST_ASSERT_TRUE(parsed("02 02 03").id == CommandId::Back);
    // spec: sync_leave/back_1_ack
    expectOneChunk(chunks(0x71, choosePlayers(), 3, AckStatus::Applied),
                   "02 71 01 10 01 03 00 5b e7 0f 15 07 00 00 00 00 00 00 00", "back to picker");
    // spec: sync_leave/back_2
    TEST_ASSERT_TRUE(parsed("02 02 04").seq == 4);
    // spec: sync_leave/back_2_ack
    expectOneChunk(chunks(0x72, choosePlayers(), 4, AckStatus::Invalid),
                   "02 72 01 10 01 04 02 5b e7 0f 15 07 00 00 00 00 00 00 00", "unsynced refusal");
    // spec: sync_leave/cursor_changes
    expectCursor("02 03 01 02 00", TournamentCursor::Changes, 2);
    // spec: sync_leave/read
    expectBuf("02 02 01 00 ed 5e 01 01 00 0d 0c 0b 0a 44 33 22 11 0b 09 00",
              recordRead(record(GAME_1, 1, 1, ANNA, KRYSTIAN, 11, 9, 0)), "latest form");
    // spec: sync_leave/read_end
    expectBuf("02 04 03 00 00 00", buildTournamentEnd(3, 0), "leave end");
    // spec: sync_leave/ack
    const WatchCommand ack = parsed("02 13 05 01 e0 b1 7a 03 00");
    TEST_ASSERT_TRUE(ack.id == CommandId::AckChanges && ack.seq == 5 && ack.upTo == 3);
    // spec: sync_leave/ack_ack
    expectOneChunk(chunks(0x73, choosePlayers(), 5, AckStatus::Applied),
                   "02 73 01 10 01 05 00 5b e7 0f 15 07 00 00 00 00 00 00 00", "leave ack");
    // spec: sync_leave/back_3
    TEST_ASSERT_TRUE(parsed("02 02 06").seq == 6);
    WatchState menu;
    const uint8_t entries[] = {0x04, 0x01, 0x02, 0x03};
    menu.setMenu(0x04, entries, 4);
    // spec: sync_leave/back_3_ack
    expectOneChunk(chunks(0x74, menu, 6, AckStatus::Applied),
                   "02 74 01 01 00 06 00 5b e7 0f 15 04 04 04 01 02 03", "left to MENU");
    // spec: sync_leave/status_none
    expectBuf("02 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00", buildTournamentStatus(TournamentStatus{}),
              "left");
}

// Discards and lengths of the TOURNAMENT writes and the sync commands.
void test_sync_frame_edges() {
    TournamentWriteFrame f;
    const std::vector<uint8_t> anna = hex("02 01 00 0d 0c 0b 0a ff 00 00 41 4e 4e 41 00 00 00 00 00");
    TEST_ASSERT_FALSE_MESSAGE(parseTournamentWrite(anna.data(), anna.size() - 1, f), "short roster entry");
    std::vector<uint8_t> v = anna;
    v[0] = 0x01;
    TEST_ASSERT_FALSE_MESSAGE(parseTournamentWrite(v.data(), v.size(), f), "foreign PROTO");
    v = anna;
    v[2] = TOURNAMENT_ROSTER_MAX;
    TEST_ASSERT_FALSE_MESSAGE(parseTournamentWrite(v.data(), v.size(), f), "roster index past the stage");
    v[2] = TOURNAMENT_ROSTER_MAX - 1;
    TEST_ASSERT_TRUE(parseTournamentWrite(v.data(), v.size(), f) && f.index == TOURNAMENT_ROSTER_MAX - 1);
    v.push_back(0xEE);
    TEST_ASSERT_TRUE_MESSAGE(parseTournamentWrite(v.data(), v.size(), f), "trailing bytes ignored");

    const std::vector<uint8_t> rec = hex("02 02 01 00 ed 5e 00 01 00 0d 0c 0b 0a 44 33 22 11 0b 07 00");
    TEST_ASSERT_FALSE_MESSAGE(parseTournamentWrite(rec.data(), rec.size() - 1, f), "short record");

    const std::vector<uint8_t> cursor = hex("02 03 01 34 12");
    TEST_ASSERT_FALSE_MESSAGE(parseTournamentWrite(cursor.data(), 4, f), "short cursor");
    TEST_ASSERT_TRUE(parseTournamentWrite(cursor.data(), cursor.size(), f) && f.seq == 0x1234);
    const std::vector<uint8_t> badWhich = hex("02 03 03 00 00");
    TEST_ASSERT_FALSE_MESSAGE(parseTournamentWrite(badWhich.data(), badWhich.size(), f), "unknown cursor");
    // STATUS and END are the board's frames, never written.
    const std::vector<uint8_t> st = hex("02 00 00 00 00 00");
    TEST_ASSERT_FALSE_MESSAGE(parseTournamentWrite(st.data(), st.size(), f), "STATUS write");
    const std::vector<uint8_t> end = hex("02 04 01 00 00 00");
    TEST_ASSERT_FALSE_MESSAGE(parseTournamentWrite(end.data(), end.size(), f), "END write");
    TEST_ASSERT_FALSE_MESSAGE(parseTournamentWrite(end.data(), 1, f), "no type");

    TEST_ASSERT_EQUAL_UINT8(13, commandSize(static_cast<uint8_t>(CommandId::BeginTournament)));
    TEST_ASSERT_EQUAL_UINT8(9, commandSize(static_cast<uint8_t>(CommandId::AckChanges)));
    TEST_ASSERT_EQUAL_UINT8(8, commandSize(static_cast<uint8_t>(CommandId::SetSide)));
    WatchCommand cmd{};
    const std::vector<uint8_t> setSide = hex("02 14 05 01 88 77 66 55");
    TEST_ASSERT_TRUE(parseCommand(setSide.data(), setSide.size(), cmd) == CommandParse::Ok);
    TEST_ASSERT_TRUE(cmd.id == CommandId::SetSide && cmd.side == 1 && cmd.uid == OLA && cmd.hasValidSide());
    TEST_ASSERT_TRUE(parseCommand(setSide.data(), setSide.size() - 1, cmd) == CommandParse::Malformed && cmd.seq == 5);
    const std::vector<uint8_t> ack = hex("02 13 03 01 e0 b1 7a 34 12");
    TEST_ASSERT_TRUE(parseCommand(ack.data(), ack.size(), cmd) == CommandParse::Ok && cmd.upTo == 0x1234);
    TEST_ASSERT_TRUE(parseCommand(ack.data(), ack.size() - 1, cmd) == CommandParse::Malformed);
    TEST_ASSERT_EQUAL_UINT8(TOURNAMENT_STATUS_FRAME, buildTournamentStatus(TournamentStatus{}).len);
    TEST_ASSERT_EQUAL_UINT8(END_FRAME, buildTournamentEnd(0, 0).len);
    TEST_ASSERT_EQUAL_UINT8(RECORD_FRAME, recordRead(ANNA_KRYSTIAN).len);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_crc32_check_value);
    RUN_TEST(test_advertising);
    RUN_TEST(test_scan_response);
    RUN_TEST(test_version);
    RUN_TEST(test_auth_frames);
    RUN_TEST(test_pairing_frames);
    RUN_TEST(test_roster);
    RUN_TEST(test_unauthenticated_read);
    RUN_TEST(test_menu_state);
    RUN_TEST(test_booting_carries_no_sport);
    RUN_TEST(test_squash_playing_state);
    RUN_TEST(test_padel_playing_state);
    RUN_TEST(test_other_screens);
    RUN_TEST(test_sides_swapped_state);
    RUN_TEST(test_last_point_state);
    RUN_TEST(test_state_change_detection);
    RUN_TEST(test_menu_clamped_to_buffer);
    RUN_TEST(test_chunk_boundaries);
    RUN_TEST(test_command_sizes);
    RUN_TEST(test_command_unknown_and_dropped);
    RUN_TEST(test_command_arguments);
    RUN_TEST(test_focus);
    RUN_TEST(test_service_uuid_bytes);
    RUN_TEST(test_heart_frames);
    RUN_TEST(test_results_frames);
    RUN_TEST(test_offline_games);
    RUN_TEST(test_sync_join);
    RUN_TEST(test_sync_begin);
    RUN_TEST(test_sync_pull);
    RUN_TEST(test_sync_merge);
    RUN_TEST(test_sync_tombstone);
    RUN_TEST(test_sync_leave);
    RUN_TEST(test_sync_frame_edges);
    RUN_TEST(test_level1_command_gating);
    return UNITY_END();
}
