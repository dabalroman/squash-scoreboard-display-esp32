#ifndef GARMIN_LINK_H
#define GARMIN_LINK_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "Board.h"
#include "GarminData.h"
#include "GarminProtocol.h"
#include "HeartRelay.h"
#include "Sha256.h"
#include "WatchCommand.h"
#include "WatchState.h"

/**
 * The board's protocol state (spec 6-12, 18-20) without NimBLE: connection slots, auth, pairing,
 * dedupe, the command queue, acks, state pushes, timeouts, the HEART relay, the RESULTS mirror,
 * the TOURNAMENT stages and snapshot, and the in-RAM GarminData.
 * GarminService feeds it the host task's events and sends what it hands back, so the host
 * suites test the logic the board runs.
 *
 * Threading: host-task events and loop() calls meet here. Every public method holds `Guard`
 * (a portMUX spinlock on the device) for its whole body, except writeAuth(), which drops it
 * around the HMAC. Guarded sections only copy bytes: no allocation, no NVS, no NimBLE.
 */
template<class Guard>
class GarminLinkT {
public:
    typedef void (*RandomFill)(uint8_t *out, size_t len);

    enum : uint16_t { NO_HANDLE = 0xFFFF };

    enum : uint8_t {
        QUEUE_DEPTH = 8,
        MAX_BODY = Garmin::STATE_HEADER + WatchState::MAX_DATA,
    };

    enum : uint32_t {
        // A failed notify is retried this much later, as a full push under a new stateSeq.
        PUSH_RETRY_MS = 200,
        // A terminate that did not take is re-issued after this.
        TERMINATE_RETRY_MS = 1000,
    };

    enum class Sub : uint8_t { State, Pairing, Heart };

    struct Queued {
        uint16_t handle;
        // The sender's pairing slot: the writer of a change the command makes (spec 20.2).
        uint8_t slot;
        WatchCommand cmd;
    };

    struct Push {
        uint16_t handle;
        uint8_t stateSeq;
        uint8_t len;
        uint8_t body[MAX_BODY];
    };

    struct Notify {
        uint16_t handle;
        Garmin::Frame frame;
    };

    GarminLinkT(const RandomFill fill, const GarminPairingStore::RandomSource randomWord)
        : fill(fill), randomWord(randomWord) {
        GarminPairingStore::fresh(data);
    }

    // --- Persistent data (setup / loop) ---

    // Returns whether the stored blob was accepted (else fresh: off, no watches, no board id).
    bool loadData(const uint8_t *blob, const size_t len) {
        Guard g;
        dataDirty = false;
        return GarminPairingStore::load(blob, len, data);
    }

    bool enabled() const {
        Guard g;
        return data.enabled != 0;
    }

    uint32_t boardId() const {
        Guard g;
        return data.boardId;
    }

    // The first enable draws the board id (spec 3).
    void setEnabled(const bool on) {
        Guard g;
        if (on) GarminPairingStore::ensureBoardId(data, randomWord);
        data.enabled = on ? 1 : 0;
        dataDirty = true;
    }

    // For a blob that was stored enabled but carries no usable id. True when it changed.
    bool ensureBoardId() {
        Guard g;
        const bool changed = GarminPairingStore::ensureBoardId(data, randomWord);
        if (changed) dataDirty = true;
        return changed;
    }

    // loop() persists what this hands out; NVS is never written from the host task.
    bool takeDirtyData(GarminData &out) {
        Guard g;
        if (!dataDirty) return false;
        out = data;
        dataDirty = false;
        return true;
    }

    void markDataDirty() {
        Guard g;
        dataDirty = true;
    }

    uint8_t pairedCount() const {
        Guard g;
        return GarminPairingStore::pairedCount(data);
    }

    // Every authenticated connection loses its trust and is dropped: its key is gone.
    void forgetAll(const uint32_t now) {
        Guard g;
        GarminPairingStore::forgetAll(data);
        dataDirty = true;
        for (uint8_t i = 0; i < Garmin::MAX_CONNECTIONS; i++) {
            Conn &c = conns[i];
            if (c.handle == NO_HANDLE) continue;
            wipePairingReply(c);
            if (!c.authed) continue;
            c.authed = false;
            heart.reset(i);
            c.dropPending = true;
            c.dropAt = now;
        }
        // Its writer's slot is gone with the keys.
        recordQueued = false;
        recordTaken = false;
    }

    // --- Roster (both tables built in setup; they only change across a reboot) ---

    void setRoster(const Garmin::RosterKind kind, uint8_t count, const uint8_t *entries) {
        if (count > ROSTER_MAX) count = ROSTER_MAX;
        // The CRC is the slow part; it runs before the lock.
        const uint32_t version = Garmin::rosterVersion(count, entries);
        const uint8_t k = slotOf(kind);
        Guard g;
        rosterCount[k] = count;
        memcpy(roster[k], entries, static_cast<size_t>(count) * Garmin::ROSTER_ENTRY_SIZE);
        rosterVers[k] = version;
    }

    // Per mode change (spec 12): no copy, no CRC. Takes effect with the next published state, so
    // an ack-only push or a STATE read in between never pairs the old sport with the new version
    // (the watch would file the roster under the wrong kind). A read in flight across the switch
    // returns entries of the new roster; the watch's CRC check against the version it asked for rejects them.
    void useRoster(const Garmin::RosterKind kind) {
        const uint8_t k = slotOf(kind);
        Guard g;
        pendingRoster = k;
    }

    uint32_t rosterVersion() const {
        Guard g;
        return rosterVers[activeRoster];
    }

    // --- Tournament (loop; spec 20) ---

    // The running tournament's roster, in a slot of its own: the stored tables stay as they are.
    void setTournamentRoster(uint8_t count, const uint8_t *entries) {
        if (count > Garmin::TOURNAMENT_ROSTER_MAX) count = Garmin::TOURNAMENT_ROSTER_MAX;
        const uint32_t version = Garmin::rosterVersion(count, entries);
        Guard g;
        rosterCount[TOURNAMENT_ROSTER] = count;
        memcpy(roster[TOURNAMENT_ROSTER], entries, static_cast<size_t>(count) * Garmin::ROSTER_ENTRY_SIZE);
        rosterVers[TOURNAMENT_ROSTER] = version;
    }

    // Like useRoster(): effective with the next published state.
    void useTournamentRoster() {
        Guard g;
        pendingRoster = TOURNAMENT_ROSTER;
    }

    // BEGIN_TOURNAMENT answering APPLIED or INVALID: entries 0..count-1 into `out`
    // (count * 16 B), then the stage is cleared. A never-written entry reads as zeros.
    void takeRosterStage(uint8_t count, uint8_t *out) {
        if (count > Garmin::TOURNAMENT_ROSTER_MAX) count = Garmin::TOURNAMENT_ROSTER_MAX;
        Guard g;
        memcpy(out, rosterStage, static_cast<size_t>(count) * Garmin::ROSTER_ENTRY_SIZE);
        memset(rosterStage, 0, sizeof(rosterStage));
    }

    // Leaving the tournament.
    void clearRosterStage() {
        Guard g;
        memset(rosterStage, 0, sizeof(rosterStage));
    }

    /**
     * The STATUS / RECORD / END snapshot: `entryAt(i, image, seq, writer)` writes the i-th stored
     * record (sort order, tombstones included). Copied under one lock with its status, so a read
     * never sees a half-updated log. Skipped when nothing changed, unless `force` (writers
     * reset). All zero when no tournament runs.
     */
    template<class EntryAt>
    void syncTournament(const Garmin::TournamentStatus &status, const uint16_t lostTo, uint16_t count,
                        EntryAt entryAt, const bool force = false) {
        if (count > SNAPSHOT_MAX) count = SNAPSHOT_MAX;
        Guard g;
        if (!force && snapSynced && sameStatus(status, snapStatus) && count == snapCount && lostTo == snapLostTo) {
            return;
        }
        for (uint16_t i = 0; i < count; i++) {
            entryAt(i, snapRecords + static_cast<size_t>(i) * Garmin::RECORD_SIZE, snapSeqs[i], snapWriters[i]);
        }
        snapStatus = status;
        snapCount = count;
        snapLostTo = lostTo;
        snapSynced = true;
    }

    /**
     * A RECORD write waiting for loop(): the bound tournament id, the writer's pairing slot and
     * the 18 B image. Stays pending until recordApplied(), so the write's response follows the
     * merge.
     */
    bool takeRecord(uint32_t &tid, uint8_t &epoch, uint8_t &writer, uint8_t image[Garmin::RECORD_SIZE]) {
        Guard g;
        if (!recordQueued || recordTaken) return false;
        recordTaken = true;
        tid = recordTid;
        epoch = recordEpoch;
        writer = recordWriter;
        memcpy(image, recordImage, Garmin::RECORD_SIZE);
        return true;
    }

    void recordApplied() {
        Guard g;
        recordQueued = false;
        recordTaken = false;
    }

    bool recordPending() const {
        Guard g;
        return recordQueued;
    }

    // Slots paired since the last call, as a bitmask: their change-log writers reset (spec 20.2).
    uint8_t takeRepairedSlots() {
        Guard g;
        const uint8_t slots = repairedSlots;
        repairedSlots = 0;
        return slots;
    }

    // --- Tournament results (loop; spec 19) ---

    /**
     * Mirrors the tournament's listed games: `entryAt(i, out)` writes entry i's wire bytes.
     * Under one rev the list only grows, so only new games are copied; a new tournament id,
     * a new rev (a remove + add keeps the count) or a shorter list starts over. tid 0 /
     * count 0 outside the sport modes. Past RESULTS_MAX games are not listed. Entries are
     * built outside the lock, each lands under its own.
     */
    template<class EntryAt>
    void syncResults(const uint32_t tid, const uint16_t rev, uint16_t count, EntryAt entryAt) {
        if (count > Garmin::RESULTS_MAX) count = Garmin::RESULTS_MAX;
        uint16_t have;
        {
            Guard g;
            if (tid != resultsTid || rev != resultsRev || count < resultsCount) {
                resultsTid = tid;
                resultsRev = rev;
                resultsCount = 0;
            }
            have = resultsCount;
        }
        for (uint16_t i = have; i < count; i++) {
            uint8_t entry[Garmin::RESULT_ENTRY_SIZE];
            entryAt(i, entry);
            Guard g;
            memcpy(results + static_cast<size_t>(i) * Garmin::RESULT_ENTRY_SIZE, entry, sizeof(entry));
            resultsCount = static_cast<uint16_t>(i + 1);
        }
    }

    uint16_t resultCount() const {
        Guard g;
        return resultsCount;
    }

    // --- Pairing window (loop) ---

    // A fresh code on every open, also when re-opened while open.
    uint16_t openPairing(const uint32_t now) {
        const uint16_t code = Garmin::pairingCodeFrom(randomWord());
        Guard g;
        pairing = true;
        pairingOpenedAt = now;
        pairingCode_ = code;
        advChanged = true;
        return code;
    }

    void closePairing() {
        Guard g;
        closePairingLocked();
    }

    bool pairingOpen() const {
        Guard g;
        return pairing;
    }

    uint16_t pairingCode() const {
        Guard g;
        return pairing ? pairingCode_ : 0;
    }

    uint32_t pairingRemainingMs(const uint32_t now) const {
        Guard g;
        if (!pairing) return 0;
        const uint32_t elapsed = now - pairingOpenedAt;
        return elapsed >= Garmin::PAIRING_WINDOW_MS ? 0 : Garmin::PAIRING_WINDOW_MS - elapsed;
    }

    // The advertising payload must follow the window's flag and code.
    bool takeAdvChanged(uint8_t &flags, uint16_t &code) {
        Guard g;
        if (!advChanged) return false;
        advChanged = false;
        flags = advFlagsLocked();
        code = pairing ? pairingCode_ : 0;
        return true;
    }

    uint8_t advFlags() const {
        Guard g;
        return advFlagsLocked();
    }

    // --- Host task: connection events ---

    // False when every slot is taken (the caller terminates the connection).
    bool connect(const uint16_t handle, const uint32_t now) {
        uint8_t nb[Garmin::NONCE_SIZE];
        fill(nb, sizeof(nb));
        Guard g;
        Conn *c = find(handle);
        if (c == nullptr) c = find(NO_HANDLE);
        if (c == nullptr) return false;
        *c = Conn();
        heart.reset(indexOf(c));
        c->handle = handle;
        memcpy(c->nb, nb, sizeof(nb));
        c->unauthSince = now;
        return true;
    }

    void disconnect(const uint16_t handle) {
        Guard g;
        Conn *c = find(handle);
        if (c == nullptr) return;
        wipePairingReply(*c);
        heart.reset(indexOf(c));
        *c = Conn();
        for (uint8_t i = 0; i < QUEUE_DEPTH; i++) {
            if (queue[i].handle == handle) queue[i].handle = NO_HANDLE;
        }
    }

    void subscribe(const uint16_t handle, const Sub which, const bool on) {
        Guard g;
        Conn *c = find(handle);
        if (c == nullptr) return;
        if (which == Sub::Pairing) {
            c->pairingSub = on;
            return;
        }
        if (which == Sub::Heart) {
            c->heartSub = on;
            if (on) heart.subscribed(indexOf(c));
            return;
        }
        c->stateSub = on;
        // Spec 7 step 7: subscribing is what asks for the full current state.
        if (on) c->needPush = true;
    }

    // --- Host task: characteristic access ---

    Garmin::Frame readAuth(const uint16_t handle) {
        Guard g;
        const Conn *c = find(handle);
        if (c == nullptr) return Garmin::buildProtoOnly();
        return c->authReply.len ? c->authReply : Garmin::buildAuthChallenge(c->nb);
    }

    void writeAuth(const uint16_t handle, const uint8_t *in, const size_t len, const uint32_t now) {
        Garmin::AuthProof proof;
        if (!Garmin::parseAuthProof(in, len, proof)) return;

        uint8_t nb[Garmin::NONCE_SIZE];
        uint8_t key[Garmin::KEY_SIZE];
        bool haveKey;
        {
            Guard g;
            Conn *c = find(handle);
            // One proof per connection (spec 8): a second write is ignored.
            if (c == nullptr || c->proofUsed) return;
            c->proofUsed = true;
            memcpy(nb, c->nb, sizeof(nb));
            const uint8_t *stored = keyForLocked(proof.slotId);
            haveKey = stored != nullptr;
            if (haveKey) memcpy(key, stored, sizeof(key));
        }

        // Outside the spinlock: an HMAC is far too long to hold interrupts off for.
        bool ok = haveKey && GarminAuth::verifyWatchMac(key, nb, proof.mac);
        uint8_t boardMac[Garmin::MAC_SIZE];
        if (ok) GarminAuth::boardMac(key, proof.nw, boardMac);

        {
            Guard g;
            Conn *c = find(handle);
            if (c != nullptr && c->proofUsed && c->authReply.len == 0) {
                // The slot may have been forgotten or re-issued while the MAC was computed:
                // forgotten = UNKNOWN_SLOT, re-issued = BAD_PROOF (B13), as without the race.
                const uint8_t *stored = keyForLocked(proof.slotId);
                if (ok && (stored == nullptr || !GarminAuth::constantTimeEquals(stored, key, sizeof(key)))) {
                    ok = false;
                    haveKey = stored != nullptr;
                }

                if (ok) {
                    c->authed = true;
                    c->authSlot = static_cast<int8_t>(proof.slotId);
                    if (c->paired) completedPairings_++;
                    c->authReply = Garmin::buildAuthResultOk(boardMac);
                    c->needPush = true;
                    if (GarminPairingStore::touch(data, proof.slotId)) dataDirty = true;
                } else {
                    c->authReply = Garmin::buildAuthResultFail(haveKey ? Garmin::AuthStatus::BadProof
                                                                       : Garmin::AuthStatus::UnknownSlot);
                    c->dropPending = true;
                    c->dropAt = now + Garmin::FAILED_PROOF_DISCONNECT_MS;
                }
            }
        }
        memset(key, 0, sizeof(key));
    }

    Garmin::Frame readPairing(const uint16_t handle) {
        Guard g;
        const Conn *c = find(handle);
        if (c == nullptr || c->pairingReply.len == 0) return Garmin::buildPairingNone();
        return c->pairingReply;
    }

    void writePairing(const uint16_t handle, const uint8_t *in, const size_t len, const uint32_t now) {
        uint16_t code;
        if (!Garmin::parsePairingRequest(in, len, code)) return;

        uint8_t key[Garmin::KEY_SIZE];
        fill(key, sizeof(key));
        {
            Guard g;
            Conn *c = find(handle);
            if (c != nullptr) {
                if (c->paired) {
                    // One key per connection: a central must not mint keys and evict every slot.
                    // Checked first so a failed write cannot overwrite the unread OK reply.
                    return;
                } else if (!pairing || static_cast<int32_t>(now - pairingOpenedAt)
                                           >= static_cast<int32_t>(Garmin::PAIRING_WINDOW_MS)) {
                    c->pairingReply = Garmin::buildPairingFail(Garmin::PairingStatus::WindowClosed);
                } else if (code != pairingCode_) {
                    c->pairingReply = Garmin::buildPairingFail(Garmin::PairingStatus::BadCode);
                } else {
                    const uint8_t slot = GarminPairingStore::storeKey(data, key);
                    dataDirty = true;
                    repairedSlots |= static_cast<uint8_t>(1u << slot);
                    // Until loop() resets the writer, the new device must still get the old
                    // one's changes: they count as the board's.
                    for (uint16_t i = 0; i < snapCount; i++) {
                        if (snapWriters[i] == slot) snapWriters[i] = LOCAL_WRITER;
                    }
                    c->paired = true;
                    c->pairingReply = Garmin::buildPairingOk(slot, key);
                    // Spec 9: the unauthenticated timeout restarts when a key is delivered; a failed
                    // request must not let an idle central hold a connection slot forever.
                    c->unauthSince = now;
                    dropHoldersOf(slot, now, c);
                }
                c->pairingNotify = c->pairingSub;
            }
        }
        memset(key, 0, sizeof(key));
    }

    // Before authentication COMMAND writes are accepted and discarded (spec 6).
    void writeCommand(const uint16_t handle, const uint8_t *in, const size_t len) {
        WatchCommand cmd;
        const Garmin::CommandParse parse = Garmin::parseCommand(in, len, cmd, Board::IS_LEVEL1);
        if (parse == Garmin::CommandParse::Drop) return;

        Guard g;
        Conn *c = find(handle);
        if (c == nullptr || !c->authed) return;

        // A duplicate recovers a lost ack: not applied, ack unchanged, full re-push (spec 10.3).
        if (cmd.seq == c->lastSeq) {
            c->needPush = true;
            return;
        }
        c->lastSeq = cmd.seq;
        cmd.boundTid = c->boundTid;
        cmd.boundEpoch = c->boundEpoch;

        if (parse != Garmin::CommandParse::Ok) {
            ack(*c, cmd.seq, Garmin::ackFor(parse));
        } else if (cmd.id == Garmin::CommandId::Sync) {
            ack(*c, cmd.seq, Garmin::AckStatus::Applied);
        } else if (!enqueue(handle, cmd)) {
            ack(*c, cmd.seq, Garmin::AckStatus::Busy);
        }
    }

    // Spec 18: authenticated and on PLAYING only, else discarded. No seq, no ack, no state push.
    void writeHeart(const uint16_t handle, const uint8_t *in, const size_t len, const uint32_t now) {
        uint8_t bpm;
        if (!Garmin::parseHeartWrite(in, len, bpm)) return;
        Guard g;
        Conn *c = find(handle);
        if (c == nullptr || !c->authed || lastState.getScreen() != Garmin::ScreenId::Playing) return;
        heart.set(indexOf(c), bpm, now);
    }

    void writeRoster(const uint16_t handle, const uint8_t *in, const size_t len) {
        uint8_t index;
        if (!Garmin::parseRosterCursor(in, len, index)) return;
        Guard g;
        Conn *c = find(handle);
        if (c == nullptr || !c->authed) return;
        c->rosterCursor = index;
    }

    Garmin::Frame readRoster(const uint16_t handle) {
        Guard g;
        Conn *c = find(handle);
        if (c == nullptr || !c->authed) return Garmin::buildProtoOnly();
        const uint8_t count = rosterCount[activeRoster];
        const Garmin::Frame f = Garmin::buildRosterRead(c->rosterCursor, count, roster[activeRoster]);
        if (c->rosterCursor < count) c->rosterCursor++;
        return f;
    }

    void writeResults(const uint16_t handle, const uint8_t *in, const size_t len) {
        uint16_t index;
        if (!Garmin::parseResultsCursor(in, len, index)) return;
        Guard g;
        Conn *c = find(handle);
        if (c == nullptr || !c->authed) return;
        c->resultsCursor = index;
    }

    Garmin::Frame readResults(const uint16_t handle) {
        Guard g;
        Conn *c = find(handle);
        if (c == nullptr || !c->authed) return Garmin::buildProtoOnly();
        const Garmin::Frame f = Garmin::buildResultsRead(c->resultsCursor, resultsCount, resultsTid, resultsRev, results);
        if (c->resultsCursor < resultsCount) c->resultsCursor++;
        return f;
    }

    /**
     * Spec 20: the roster stage is shared by every connection; CURSOR is this connection's. True
     * when a RECORD write was queued for loop() (the caller waits for recordPending() to clear).
     */
    bool writeTournament(const uint16_t handle, const uint8_t *in, const size_t len) {
        Garmin::TournamentWriteFrame w;
        if (!Garmin::parseTournamentWrite(in, len, w)) return false;
        Guard g;
        Conn *c = find(handle);
        if (c == nullptr || !c->authed) return false;
        switch (w.type) {
            case Garmin::TournamentFrame::RosterEntry:
                memcpy(rosterStage + static_cast<size_t>(w.index) * Garmin::ROSTER_ENTRY_SIZE, w.body,
                       Garmin::ROSTER_ENTRY_SIZE);
                return false;
            case Garmin::TournamentFrame::Record:
                // A write meant for a tournament the board has left never lands in the next one.
                if (c->boundTid == 0 || c->boundTid != snapStatus.tid || c->boundEpoch != snapStatus.logEpoch
                    || recordQueued)
                    return false;
                recordQueued = true;
                recordTaken = false;
                recordTid = c->boundTid;
                recordEpoch = c->boundEpoch;
                recordWriter = static_cast<uint8_t>(c->authSlot);
                memcpy(recordImage, w.body, Garmin::RECORD_SIZE);
                return true;
            case Garmin::TournamentFrame::Cursor:
                c->tournamentRead = w.which;
                c->tournamentCursor = w.seq;
                return false;
            default:
                return false;
        }
    }

    Garmin::Frame readTournament(const uint16_t handle) {
        Guard g;
        Conn *c = find(handle);
        if (c == nullptr || !c->authed) return Garmin::buildProtoOnly();
        switch (c->tournamentRead) {
            case Garmin::TournamentCursor::Changes: {
                const uint8_t reader = static_cast<uint8_t>(c->authSlot);
                int best = -1;
                for (uint16_t i = 0; i < snapCount; i++) {
                    if (snapSeqs[i] < c->tournamentCursor || snapWriters[i] == reader) continue;
                    if (best < 0 || snapSeqs[i] < snapSeqs[best]) best = i;
                }
                if (best < 0) return Garmin::buildTournamentEnd(snapStatus.changesTo, snapLostTo);
                c->tournamentCursor = static_cast<uint32_t>(snapSeqs[best]) + 1;
                return Garmin::buildRecordRead(snapRecords + static_cast<size_t>(best) * Garmin::RECORD_SIZE);
            }
            case Garmin::TournamentCursor::Records: {
                if (c->tournamentCursor >= snapCount) return Garmin::buildTournamentEnd(snapCount, snapLostTo);
                const size_t at = c->tournamentCursor++;
                return Garmin::buildRecordRead(snapRecords + at * Garmin::RECORD_SIZE);
            }
            default:
                c->boundTid = snapStatus.tid;
                c->boundEpoch = snapStatus.logEpoch;
                return Garmin::buildTournamentStatus(snapStatus);
        }
    }

    // Chunk 0 of the last published state, with this connection's ack (spec 11.1).
    Garmin::Frame readState(const uint16_t handle) {
        Guard g;
        const Conn *c = find(handle);
        if (c == nullptr || !c->authed) return Garmin::buildProtoOnly();
        uint8_t body[MAX_BODY];
        const uint8_t len = lastState.build(c->ackSeq, c->ackStatus, rosterVers[activeRoster], body);
        return Garmin::buildStateChunk(c->stateSeq, body, len, 0);
    }

    // --- loop() ---

    void tick(const uint32_t now) {
        Guard g;
        if (pairing && now - pairingOpenedAt >= Garmin::PAIRING_WINDOW_MS) closePairingLocked();
    }

    // Connections to terminate now: unauthenticated past the timeout, a failed proof's delay
    // over, or trust withdrawn by forgetAll().
    uint8_t dueDisconnects(const uint32_t now, uint16_t out[Garmin::MAX_CONNECTIONS]) {
        Guard g;
        uint8_t n = 0;
        for (uint8_t i = 0; i < Garmin::MAX_CONNECTIONS; i++) {
            Conn &c = conns[i];
            if (c.handle == NO_HANDLE) continue;
            const bool due = (c.dropPending && static_cast<int32_t>(now - c.dropAt) >= 0)
                             || (!c.authed && static_cast<int32_t>(now - c.unauthSince)
                                                  >= static_cast<int32_t>(Garmin::UNAUTH_TIMEOUT_MS));
            if (!due) continue;
            if (c.terminateSent && now - c.terminateAt < TERMINATE_RETRY_MS) continue;
            c.terminateSent = true;
            c.terminateAt = now;
            out[n++] = c.handle;
        }
        return n;
    }

    uint8_t connectedHandles(uint16_t out[Garmin::MAX_CONNECTIONS]) const {
        Guard g;
        uint8_t n = 0;
        for (uint8_t i = 0; i < Garmin::MAX_CONNECTIONS; i++) {
            if (conns[i].handle != NO_HANDLE) out[n++] = conns[i].handle;
        }
        return n;
    }

    // Oldest first; commands of a connection that has gone are skipped.
    bool takeCommand(Queued &out) {
        Guard g;
        return takeLocked(out);
    }

    void acknowledge(const uint16_t handle, const uint8_t seq, const Garmin::AckStatus status) {
        Guard g;
        Conn *c = find(handle);
        if (c != nullptr) ack(*c, seq, status);
    }

    // Overlay: nothing is applied, every queued command is answered BUSY.
    uint8_t rejectQueued(const Garmin::AckStatus status) {
        Guard g;
        uint8_t n = 0;
        Queued q;
        while (takeLocked(q)) {
            Conn *c = find(q.handle);
            if (c != nullptr) ack(*c, q.cmd.seq, status);
            n++;
        }
        return n;
    }

    uint32_t completedPairings() const {
        Guard g;
        return completedPairings_;
    }

    uint8_t authedCount() const {
        Guard g;
        uint8_t n = 0;
        for (uint8_t i = 0; i < Garmin::MAX_CONNECTIONS; i++) {
            if (conns[i].handle != NO_HANDLE && conns[i].authed) n++;
        }
        return n;
    }

    /**
     * Bodies to notify: one per subscribed, authenticated connection whose state or ack
     * differs from what it was last sent, or that asked for a full push. `state` null
     * re-uses the last one (acks under an overlay). Each push takes a new stateSeq, so
     * after a failed chunk the watch discards the incomplete set.
     */
    uint8_t preparePushes(const WatchState *state, const uint32_t now, Push out[Garmin::MAX_CONNECTIONS]) {
        Guard g;
        if (state != nullptr) {
            lastState = *state;
            activeRoster = pendingRoster;
            // Spec 18: heart rates live only on PLAYING, judged by the published screen.
            if (lastState.getScreen() != Garmin::ScreenId::Playing) heart.clearValues();
        }
        uint8_t n = 0;
        for (uint8_t i = 0; i < Garmin::MAX_CONNECTIONS; i++) {
            Conn &c = conns[i];
            if (c.handle == NO_HANDLE || !c.authed || !c.stateSub) continue;
            if (c.retryPending && static_cast<int32_t>(now - c.retryAt) < 0) continue;
            const uint32_t version = rosterVers[activeRoster];
            const bool changed = c.needPush || !c.pushedOnce || c.pushed != lastState
                                 || c.pushedRosterVer != version
                                 || c.pushedAckSeq != c.ackSeq || c.pushedAckStatus != c.ackStatus;
            if (!changed) continue;

            c.stateSeq++;
            c.needPush = false;
            c.retryPending = false;
            c.pushedOnce = true;
            c.pushed = lastState;
            c.pushedRosterVer = version;
            c.pushedAckSeq = c.ackSeq;
            c.pushedAckStatus = c.ackStatus;

            Push &p = out[n++];
            p.handle = c.handle;
            p.stateSeq = c.stateSeq;
            p.len = lastState.build(c.ackSeq, c.ackStatus, version, p.body);
        }
        return n;
    }

    void pushFailed(const uint16_t handle, const uint32_t now) {
        Guard g;
        sendFailures++;
        Conn *c = find(handle);
        if (c == nullptr) return;
        c->needPush = true;
        c->retryPending = true;
        c->retryAt = now + PUSH_RETRY_MS;
    }

    uint32_t failedPushes() const {
        Guard g;
        return sendFailures;
    }

    // HEART notifies due now (spec 18): one per authenticated subscriber whose list changed,
    // at most one per HEART_MIN_INTERVAL_MS each.
    uint8_t takeHeartNotifies(const uint32_t now, Notify out[Garmin::MAX_CONNECTIONS]) {
        Guard g;
        uint8_t sources = 0;
        for (uint8_t i = 0; i < Garmin::MAX_CONNECTIONS; i++) {
            if (conns[i].handle != NO_HANDLE && conns[i].authed) sources |= static_cast<uint8_t>(1u << i);
        }
        uint8_t n = 0;
        for (uint8_t i = 0; i < Garmin::MAX_CONNECTIONS; i++) {
            const Conn &c = conns[i];
            if (c.handle == NO_HANDLE || !c.authed || !c.heartSub) continue;
            uint8_t list[Garmin::HEART_LIST];
            if (!heart.due(i, sources, now, list)) continue;
            out[n].handle = c.handle;
            out[n].frame = Garmin::buildHeart(list);
            n++;
        }
        return n;
    }

    void heartFailed(const uint16_t handle) {
        Guard g;
        Conn *c = find(handle);
        if (c != nullptr) heart.sendFailed(indexOf(c));
    }

    // A pairing result for a connection subscribed to PAIRING (only ever its own).
    bool takePairingNotify(Notify &out) {
        Guard g;
        for (uint8_t i = 0; i < Garmin::MAX_CONNECTIONS; i++) {
            Conn &c = conns[i];
            if (c.handle == NO_HANDLE || !c.pairingNotify) continue;
            c.pairingNotify = false;
            if (!c.pairingSub || c.pairingReply.len == 0) continue;
            out.handle = c.handle;
            out.frame = c.pairingReply;
            return true;
        }
        return false;
    }

    // After the stack is torn down: no connection survives it.
    void resetConnections() {
        Guard g;
        for (uint8_t i = 0; i < Garmin::MAX_CONNECTIONS; i++) {
            wipePairingReply(conns[i]);
            conns[i] = Conn();
            heart.reset(i);
        }
        queueHead = 0;
        queueCount = 0;
        recordQueued = false;
        recordTaken = false;
        closePairingLocked();
    }

private:
    enum : uint8_t { ROSTER_MAX = 32 };

    struct Conn {
        uint16_t handle = NO_HANDLE;
        uint8_t nb[Garmin::NONCE_SIZE] = {};
        bool authed = false;
        bool proofUsed = false;
        bool stateSub = false;
        bool pairingSub = false;
        bool heartSub = false;
        bool pairingNotify = false;
        bool needPush = false;
        bool pushedOnce = false;
        bool retryPending = false;
        bool dropPending = false;
        bool terminateSent = false;
        bool paired = false;
        // The slot this connection authenticated with; NO_SLOT before auth.
        int8_t authSlot = GarminPairingStore::NO_SLOT;
        Garmin::Frame authReply = {};
        Garmin::Frame pairingReply = {};
        uint8_t lastSeq = 0;
        uint8_t rosterCursor = 0;
        uint16_t resultsCursor = 0;
        Garmin::TournamentCursor tournamentRead = Garmin::TournamentCursor::Status;
        // 32-bit: past seq 0xFFFF (a full log) it must not wrap back to the start.
        uint32_t tournamentCursor = 0;
        // The tournament and change log its last STATUS read reported; RECORD writes and
        // ACK_CHANGES need both still running (a re-join of the same id starts a new log).
        uint32_t boundTid = 0;
        uint8_t boundEpoch = 0;
        uint8_t ackSeq = 0;
        Garmin::AckStatus ackStatus = Garmin::AckStatus::Applied;
        uint8_t stateSeq = 0;
        WatchState pushed;
        uint32_t pushedRosterVer = 0;
        uint8_t pushedAckSeq = 0;
        Garmin::AckStatus pushedAckStatus = Garmin::AckStatus::Applied;
        uint32_t unauthSince = 0;
        uint32_t dropAt = 0;
        uint32_t retryAt = 0;
        uint32_t terminateAt = 0;
    };

    // A re-issued slot no longer holds the key its live connection proved: drop that connection.
    void dropHoldersOf(const uint8_t slot, const uint32_t now, const Conn *except) {
        for (uint8_t i = 0; i < Garmin::MAX_CONNECTIONS; i++) {
            Conn &c = conns[i];
            if (&c == except || c.handle == NO_HANDLE || !c.authed || c.authSlot != slot) continue;
            c.authed = false;
            heart.reset(i);
            c.dropPending = true;
            c.dropAt = now;
        }
    }

    RandomFill fill;
    GarminPairingStore::RandomSource randomWord;

    GarminData data;
    bool dataDirty = false;
    // Watches that paired and then authenticated with the new key: a pairing that finished.
    uint32_t completedPairings_ = 0;

    Conn conns[Garmin::MAX_CONNECTIONS];

    Queued queue[QUEUE_DEPTH] = {};
    uint8_t queueHead = 0;
    uint8_t queueCount = 0;

    // Players, Teams, then the running tournament's roster (spec 12, 20).
    enum : uint8_t { ROSTER_SLOTS = 3, TOURNAMENT_ROSTER = 2 };
    enum : uint16_t { SNAPSHOT_MAX = Garmin::RESULTS_MAX + Garmin::TOMBSTONE_MAX };
    // TournamentLog::BOARD: a change no peer slot wrote.
    enum : uint8_t { LOCAL_WRITER = 0xFF };

    static uint8_t slotOf(const Garmin::RosterKind kind) {
        return kind == Garmin::RosterKind::Teams ? 1 : 0;
    }

    // Indexed by slot; `activeRoster` is what rosterVersion and ROSTER reads describe.
    uint8_t roster[ROSTER_SLOTS][ROSTER_MAX * Garmin::ROSTER_ENTRY_SIZE] = {};
    uint8_t rosterCount[ROSTER_SLOTS] = {};
    uint32_t rosterVers[ROSTER_SLOTS] = {Garmin::rosterVersion(0, nullptr), Garmin::rosterVersion(0, nullptr),
                                         Garmin::rosterVersion(0, nullptr)};
    uint8_t activeRoster = 0;
    uint8_t pendingRoster = 0;

    uint8_t results[Garmin::RESULTS_MAX * Garmin::RESULT_ENTRY_SIZE] = {};
    uint16_t resultsCount = 0;
    uint32_t resultsTid = 0;
    uint16_t resultsRev = 0;

    uint8_t rosterStage[Garmin::TOURNAMENT_ROSTER_MAX * Garmin::ROSTER_ENTRY_SIZE] = {};

    Garmin::TournamentStatus snapStatus = {};
    uint8_t snapRecords[SNAPSHOT_MAX * Garmin::RECORD_SIZE] = {};
    uint16_t snapSeqs[SNAPSHOT_MAX] = {};
    uint8_t snapWriters[SNAPSHOT_MAX] = {};
    uint16_t snapCount = 0;
    uint16_t snapLostTo = 0;
    bool snapSynced = false;

    bool recordQueued = false;
    bool recordTaken = false;
    uint32_t recordTid = 0;
    uint8_t recordEpoch = 0;
    uint8_t recordWriter = 0;
    uint8_t recordImage[Garmin::RECORD_SIZE] = {};
    uint8_t repairedSlots = 0;

    bool pairing = false;
    uint32_t pairingOpenedAt = 0;
    uint16_t pairingCode_ = 0;
    bool advChanged = false;

    WatchState lastState;
    uint32_t sendFailures = 0;
    HeartRelay heart;

    uint8_t indexOf(const Conn *c) const {
        return static_cast<uint8_t>(c - conns);
    }

    Conn *find(const uint16_t handle) {
        for (uint8_t i = 0; i < Garmin::MAX_CONNECTIONS; i++) {
            if (conns[i].handle == handle) return &conns[i];
        }
        return nullptr;
    }

    const Conn *find(const uint16_t handle) const {
        for (uint8_t i = 0; i < Garmin::MAX_CONNECTIONS; i++) {
            if (conns[i].handle == handle) return &conns[i];
        }
        return nullptr;
    }

    static void ack(Conn &c, const uint8_t seq, const Garmin::AckStatus status) {
        c.ackSeq = seq;
        c.ackStatus = status;
        // Also when the ack repeats an earlier one: every command answers with a push.
        c.needPush = true;
    }

    bool enqueue(const uint16_t handle, const WatchCommand &cmd) {
        if (queueCount >= QUEUE_DEPTH) return false;
        Queued &q = queue[(queueHead + queueCount) % QUEUE_DEPTH];
        q.handle = handle;
        q.slot = 0;
        q.cmd = cmd;
        queueCount++;
        return true;
    }

    bool takeLocked(Queued &out) {
        while (queueCount > 0) {
            const Queued q = queue[queueHead];
            queueHead = static_cast<uint8_t>((queueHead + 1) % QUEUE_DEPTH);
            queueCount--;
            if (q.handle == NO_HANDLE) continue;
            const Conn *c = find(q.handle);
            if (c == nullptr || !c->authed) continue;
            out = q;
            out.slot = static_cast<uint8_t>(c->authSlot);
            return true;
        }
        return false;
    }

    // A key is never readable outside the window (spec 9).
    static void wipePairingReply(Conn &c) {
        memset(&c.pairingReply, 0, sizeof(c.pairingReply));
    }

    uint8_t advFlagsLocked() const {
        return pairing ? Garmin::ADV_FLAG_PAIRING : 0;
    }

    const uint8_t *keyForLocked(const uint8_t slotId) const {
        return GarminPairingStore::keyFor(data, slotId);
    }

    static bool sameStatus(const Garmin::TournamentStatus &a, const Garmin::TournamentStatus &b) {
        return a.tid == b.tid && a.sport == b.sport && a.rosterCount == b.rosterCount && a.rosterCrc == b.rosterCrc
               && a.changesTo == b.changesTo && a.gamesCount == b.gamesCount && a.gamesCrc == b.gamesCrc
               && a.logEpoch == b.logEpoch;
    }

    void closePairingLocked() {
        if (!pairing) return;
        pairing = false;
        advChanged = true;
        for (uint8_t i = 0; i < Garmin::MAX_CONNECTIONS; i++) {
            if (conns[i].pairingReply.len > 2
                && conns[i].pairingReply.data[2] == static_cast<uint8_t>(Garmin::PairingStatus::Ok)) {
                wipePairingReply(conns[i]);
            }
        }
    }
};

#endif //GARMIN_LINK_H
