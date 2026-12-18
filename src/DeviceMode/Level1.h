#ifndef LEVEL1_H
#define LEVEL1_H

#include <stdint.h>

#include "Garmin/GarminProtocol.h"
#include "Garmin/WatchState.h"

/**
 * The level-1 reference board (spec 21.0, env v2_bench_l1): what it accepts and what its USB
 * serial keys do. Pure; the callers branch on Board::IS_LEVEL1.
 */
namespace Level1 {
    // Single characters, no Enter.
    enum class Key : uint8_t { None, PointLeft, PointRight, Undo, NextGame, Leave };

    inline Key keyOf(const int c) {
        switch (c) {
            case 'a': return Key::PointLeft;
            case 'l': return Key::PointRight;
            case 'u': return Key::Undo;
            case 'n': return Key::NextGame;
            case 'q': return Key::Leave;
            default: return Key::None;
        }
    }

    // Every other command id answers UNKNOWN_CMD.
    inline bool commandAllowed(const uint8_t id) {
        switch (static_cast<Garmin::CommandId>(id)) {
            case Garmin::CommandId::Sync:
            case Garmin::CommandId::BeginTournament:
            case Garmin::CommandId::AckChanges:
            case Garmin::CommandId::SetSide:
                return true;
            default:
                return false;
        }
    }

    constexpr bool sportListed(const uint8_t sport) {
        return sport == static_cast<uint8_t>(Garmin::SportId::Squash);
    }

    // The sport mode's state as the keys see it: NoGame = MATCH_START, Won = the finished game shown,
    // Other = a screen level 1 never stops on (CHOOSE_PLAYERS, INTRO).
    enum class Phase : uint8_t { NoGame, Running, Won, Other };
    enum class Step : uint8_t { Refused, Score, Undo, StartGame, Leave };

    inline Step stepFor(const Key key, const Phase phase) {
        switch (key) {
            case Key::PointLeft:
            case Key::PointRight:
                return phase == Phase::Running ? Step::Score : Step::Refused;
            case Key::Undo:
                return phase == Phase::Running ? Step::Undo : Step::Refused;
            case Key::NextGame:
                return phase == Phase::NoGame || phase == Phase::Won ? Step::StartGame : Step::Refused;
            case Key::Leave:
                return Step::Leave;
            default:
                return Step::Refused;
        }
    }

    // Spec B61 (revision 2): screen-free. PLAYING (always with a pair) is published as described;
    // every other state, the internal menu included, as BOOTING.
    inline void screenFree(WatchState &state) {
        if (state.getScreen() != Garmin::ScreenId::Playing) state.setBusy(Garmin::ScreenId::Booting);
    }

    // Spec 20.3: level 2 is joined on MENU only, level 1 on any screen while it holds no tournament.
    constexpr bool takesJoin(const bool onMenu, const bool holdsTournament, const bool level1) {
        return onMenu || (level1 && !holdsTournament);
    }

    // Round robin over roster index pairs: (0,1) (0,2) .. (0,n-1) (1,2) .. (n-2,n-1), then (0,1).
    // Either order in; out lower index first.
    inline void nextPair(const uint8_t count, uint8_t &first, uint8_t &second) {
        uint8_t i = first < second ? first : second;
        uint8_t j = first < second ? second : first;
        if (count < 2 || i == j || j >= count) {
            i = 0;
            j = 1;
        } else if (j + 1 < count) {
            j++;
        } else if (i + 2 < count) {
            i++;
            j = static_cast<uint8_t>(i + 1);
        } else {
            i = 0;
            j = 1;
        }
        first = i;
        second = j;
    }
}

#endif //LEVEL1_H
