#ifndef GARMIN_WATCH_COMMAND_H
#define GARMIN_WATCH_COMMAND_H

#include <stddef.h>
#include <stdint.h>

#include "GarminProtocol.h"
#include "DeviceMode/Level1.h"

/**
 * A parsed COMMAND write (spec 10). Views get only well-formed commands with a known id;
 * argument checks that need the screen (side, uid, sport) are theirs.
 */
struct WatchCommand {
    Garmin::CommandId id;
    uint8_t seq;
    uint8_t sport;      // SELECT_SPORT, BEGIN_TOURNAMENT
    uint8_t side;       // SCORE, UNDO, SET_SIDE
    uint32_t uid;       // TOGGLE_PLAYER, SET_SIDE
    uint32_t leftUid;   // SET_PAIR
    uint32_t rightUid;  // SET_PAIR
    uint32_t target;    // FOCUS: a sport id on MENU, a uid (0 = START) on CHOOSE_PLAYERS
    uint32_t uidA;      // ADD_OFFLINE_GAME
    uint32_t uidB;      // ADD_OFFLINE_GAME
    uint8_t scoreA;     // ADD_OFFLINE_GAME
    uint8_t scoreB;     // ADD_OFFLINE_GAME
    uint32_t tournamentId; // REMOVE_OFFLINE_GAME, BEGIN_TOURNAMENT, ACK_CHANGES
    uint16_t rev;          // REMOVE_OFFLINE_GAME
    uint16_t index;        // REMOVE_OFFLINE_GAME: a listed RESULTS index
    uint8_t count;         // BEGIN_TOURNAMENT: staged entries to take
    uint32_t crc;          // BEGIN_TOURNAMENT: roster_crc
    uint16_t upTo;         // ACK_CHANGES
    // Not on the wire: the tournament and change log the sender's connection is bound to (its last
    // TOURNAMENT STATUS read, spec 20); ACK_CHANGES counts only against that log.
    uint32_t boundTid;
    uint8_t boundEpoch;
    // Not on the wire: the sender's pairing slot, the writer of a change the command makes
    // (spec 20.2). Set by GarminService::takeCommand().
    uint8_t writer;

    bool hasValidSide() const {
        return side <= 1;
    }
};

namespace Garmin {
    enum class CommandParse : uint8_t {
        Ok,
        Drop,       // foreign PROTO, or no seq to acknowledge: no ack at all
        Malformed,  // ack MALFORMED with `seq`
        UnknownCmd, // ack UNKNOWN_CMD with `seq`
    };

    // Full frame size per id, 0 = unknown.
    inline uint8_t commandSize(const uint8_t id) {
        switch (static_cast<CommandId>(id)) {
            case CommandId::SelectSport:
            case CommandId::Score:
            case CommandId::Undo:
                return 4;
            case CommandId::TogglePlayer:
            case CommandId::Focus:
                return 7;
            case CommandId::SetPair:
            case CommandId::RemoveOfflineGame:
                return 11;
            case CommandId::AddOfflineGame:
            case CommandId::BeginTournament:
                return 13;
            case CommandId::AckChanges:
                return 9;
            case CommandId::SetSide:
                return 8;
            case CommandId::Back:
            case CommandId::StartTournament:
            case CommandId::SwapSides:
            case CommandId::StartMatch:
            case CommandId::Skip:
            case CommandId::NextGame:
            case CommandId::Sync:
                return 3;
        }
        return 0;
    }

    // Shorter than the id's layout -> Malformed; longer is fine (spec 2: trailing bytes are
    // ignored, room for compatible additions). `out.seq` is set whenever the result is acked.
    // `level1`: the level-2 commands are unknown (spec 21.0); GarminLink passes Board::IS_LEVEL1.
    inline CommandParse parseCommand(const uint8_t *in, const size_t len, WatchCommand &out,
                                     const bool level1 = false) {
        out = WatchCommand{};
        if (len < 3 || in[0] != PROTO) return CommandParse::Drop;
        out.seq = in[2];
        const uint8_t size = level1 && !Level1::commandAllowed(in[1]) ? 0 : commandSize(in[1]);
        if (size == 0) return CommandParse::UnknownCmd;
        if (len < size) return CommandParse::Malformed;

        out.id = static_cast<CommandId>(in[1]);
        switch (out.id) {
            case CommandId::SelectSport:
                out.sport = in[3];
                break;
            case CommandId::Score:
            case CommandId::Undo:
                out.side = in[3];
                break;
            case CommandId::TogglePlayer:
                out.uid = getU32(in + 3);
                break;
            case CommandId::Focus:
                out.target = getU32(in + 3);
                break;
            case CommandId::SetPair:
                out.leftUid = getU32(in + 3);
                out.rightUid = getU32(in + 7);
                break;
            case CommandId::AddOfflineGame:
                out.uidA = getU32(in + 3);
                out.uidB = getU32(in + 7);
                out.scoreA = in[11];
                out.scoreB = in[12];
                break;
            case CommandId::RemoveOfflineGame:
                out.tournamentId = getU32(in + 3);
                out.rev = getU16(in + 7);
                out.index = getU16(in + 9);
                break;
            case CommandId::BeginTournament:
                out.tournamentId = getU32(in + 3);
                out.sport = in[7];
                out.count = in[8];
                out.crc = getU32(in + 9);
                break;
            case CommandId::AckChanges:
                out.tournamentId = getU32(in + 3);
                out.upTo = getU16(in + 7);
                break;
            case CommandId::SetSide:
                out.side = in[3];
                out.uid = getU32(in + 4);
                break;
            default:
                break;
        }
        return CommandParse::Ok;
    }

    inline AckStatus ackFor(const CommandParse parse) {
        return parse == CommandParse::Malformed ? AckStatus::Malformed
               : parse == CommandParse::UnknownCmd ? AckStatus::UnknownCmd
               : AckStatus::Applied;
    }
}

#endif //GARMIN_WATCH_COMMAND_H
