#ifndef SQUASH_MODE__GAME_OVER_VIEW_H
#define SQUASH_MODE__GAME_OVER_VIEW_H

#include "Board.h"
#include "Strings.h"
#include "DeviceMode/View.h"
#include "DeviceMode/WatchSupport.h"
#include "DeviceMode/SquashMode/SquashModeState.h"
#include "Display/LedDisplay/LedDisplay.h"
#include "Tournament/Tournament.h"

class SquashGameOverView final : public View {
    const Match *match = nullptr;
    GameResult gameResult = {};
    bool hasResult = false;
    UserProfile *playerLeft = nullptr, *playerRight = nullptr;
    uint8_t leftScore = 0, rightScore = 0;
    std::function<void(SquashModeState)> onStateChange;

public:
    // `finished` = the celebrated game's match: a SET_SIDE on CELEBRATION moved the active match on.
    SquashGameOverView(const Match *finished, std::function<void(SquashModeState)> onStateChange)
        : match(finished), onStateChange(std::move(onStateChange)) {
        if (match == nullptr) {
            this->onStateChange(SquashModeState::MatchStartGame);
            return;
        }

        hasResult = match->lastGameResult(gameResult);
        if (!hasResult) {
            this->onStateChange(SquashModeState::MatchStartGame);
            return;
        }

        playerLeft  = &match->getLeftCourtSidePlayer();
        playerRight = &match->getRightCourtSidePlayer();
        leftScore   = playerLeft->getId()  == gameResult.playerAId ? gameResult.playerAScore : gameResult.playerBScore;
        rightScore  = playerRight->getId() == gameResult.playerAId ? gameResult.playerAScore : gameResult.playerBScore;
    }

    void handleInput(RemoteInputManager &remoteInputManager) override {
        if (remoteInputManager.buttonC.takeActionIfPossible() || remoteInputManager.buttonD.takeActionIfPossible()) {
            remoteInputManager.preventTriggerForMs();
            nextGame();
        }
    }

    // Same pair, back to MatchStartGame.
    void nextGame() {
        onStateChange(SquashModeState::MatchStartGame);

        queueRender();
    }

    Garmin::AckStatus handleWatchCommand(const WatchCommand &command) override {
        if (!hasResult) {
            return Garmin::AckStatus::Busy;
        }

        if (command.id != Garmin::CommandId::NextGame) {
            return Garmin::AckStatus::WrongScreen;
        }

        nextGame();
        return Garmin::AckStatus::Applied;
    }

    void initLedDisplay(LedDisplay &ledDisplay) override {
        if (!hasResult) return;

        const bool leftWon  = gameResult.winnerPlayerId == playerLeft->getId();
        const bool rightWon = gameResult.winnerPlayerId == playerRight->getId();

        ledDisplay.setColonAppearance();
        ledDisplay.setNumericValue(leftScore, rightScore);
        ledDisplay.setGlyphsAppearance(playerLeft->getColor(), playerRight->getColor());
        ledDisplay.setBorderEnabled(true);
        ledDisplay.setIndicatorAppearancePlayerA(playerLeft->getColor(), leftWon);
        ledDisplay.setIndicatorAppearancePlayerB(playerRight->getColor(), rightWon);
        ledDisplay.setBorderAppearance(playerLeft->getColor(), playerRight->getColor(), leftWon, rightWon);
        ledDisplay.stopCelebration();
        ledDisplay.setBreathing(0);
    }

    void renderLedDisplay(LedDisplay &ledDisplay) override {
        // blinking winner - update every tick
        if (!hasResult) return;

        ledDisplay.display();
    }

    void initBackDisplay(BackDisplay &backDisplay) override {
        if (!hasResult) return;

        backDisplay.initBigFont();
    }

    void renderEInkDisplay(EInkDisplay &einkDisplay) override {
        if (!einkDisplay.available()) {
            return;   // V1: constant false, the score lookups below fold away
        }

        if (match == nullptr || playerLeft == nullptr || playerRight == nullptr) {
            einkDisplay.showBlank();
            return;
        }

        const MatchResult result = match->getMatchResult();
        einkDisplay.showMatchScore(
            playerLeft->getName(), result.scoreOf(playerLeft->getId()),
            playerRight->getName(), result.scoreOf(playerRight->getId()),
            Str::MATCH_SCORE_LABEL_SETS
        );
    }

    void renderBackDisplay(BackDisplay &backDisplay) override {
        if (!hasResult || !shouldRenderBack) return;

        backDisplay.clear();
        backDisplay.renderScoreWidget(leftScore, rightScore);
        backDisplay.display();

        shouldRenderBack = false;
    }

    void describeForWatch(WatchState &state) const override {
        if (!hasResult) {
            View::describeForWatch(state);
            return;
        }

        if (Board::IS_LEVEL1) {
            state.setPlaying(WatchSupport::finalPlaying(*match, *playerLeft, *playerRight, leftScore, rightScore));
            return;
        }
        state.setGameOver(WatchSupport::result(*match, gameResult, *playerLeft, *playerRight, leftScore, rightScore));
    }
};

#endif //SQUASH_MODE__GAME_OVER_VIEW_H
