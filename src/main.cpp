#include <version.h>

#include <Arduino.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <FastLED.h>

#include "Strings.h"
#include "Board.h"
#include "Utils.h"

#include "DeviceMode/DeviceModeState.h"
#include "DeviceMode/Level1.h"
#include "Display/LedDisplay/LedDisplay.h"
#include "DeviceMode/DeviceMode.h"
#include "DeviceMode/ConfigMode/ConfigMode.h"
#include "DeviceMode/ModeSwitcherMode/ModeSwitchingMode.h"
#include "DeviceMode/SquashMode/SquashMode.h"
#include "DeviceMode/VolleyballMode/VolleyballMode.h"
#include "DeviceMode/PadelMode/PadelMode.h"
#include "DeviceMode/Celebration/CelebrationVariant.h"
#include "DeviceMode/PlayerSetupMode/PlayerSetupMode.h"
#include "DeviceMode/TournamentSync.h"
#include "Tournament/Rules/ShortVolleyballRules.h"
#include "Tournament/Rules/VolleyballRules.h"
#include "RemoteInput/RemoteInputManager.h"
#include "Buzzer.h"
#include "BatterySensor.h"
#include "BatteryMonitor.h"
#include "Display/Overlay.h"
#include "Display/EInk/EInkDisplay.h"
#include "Web/PlayerSetupWebUi.h"
#include "PlayerRoster.h"
#include "FactoryRosters.h"
#include <nvs.h>
#include "Garmin/GarminService.h"
#include "Garmin/WatchSport.h"
#include "RemoteDevelopmentService/RemoteDevelopmentService.h"
#include "RemoteDevelopmentService/LoggerHelper.h"
#include "ResetLog.h"

constexpr uint8_t OLED_SSD1106_SCREEN_WIDTH = 128;
constexpr uint8_t OLED_SSD1106_SCREEN_HEIGHT = 64;
constexpr uint8_t OLED_SSD1106_I2C_ADDRESS = 0x3C;
Adafruit_SSD1306 display(OLED_SSD1106_SCREEN_WIDTH, OLED_SSD1106_SCREEN_HEIGHT, &Wire);

RemoteInputManager remoteInputManager(
    Board::RF_D0,
    Board::RF_D1,
    Board::RF_D2,
    Board::RF_D3
);

CRGB pixels[Board::LED_COUNT];
LedDisplay ledDisplay(pixels);

// Need to wait for I2C init
std::unique_ptr<BackDisplay> backDisplay;

Buzzer gBuzzer(Board::BUZZER);
BatterySensor batterySensor;
BatteryMonitor batteryMonitor(batterySensor);
unsigned long lastBatteryLogMs = 0;

// Device-level message that takes the displays over and pauses the active mode.
Overlay overlay;
bool lowBatteryLatchActive = false;

// While the pack is low the LEDs are held at menu level 1, whatever the config says.
constexpr uint8_t LOW_BATTERY_BRIGHTNESS_CAP = 31;
constexpr uint32_t LOW_BATTERY_OVERLAY_MS = 10000;
constexpr uint32_t UNSYNCED_OVERLAY_MS = 4000;

// V2 e-paper; an empty stub on V1.
EInkDisplay einkDisplay;

RemoteDevelopmentService *gRemoteDevelopmentService = nullptr;
PreferencesManager preferencesManager;

volatile uint8_t interruptTriggeredGpio = 0;
#ifdef INPUT_DIAG
volatile uint32_t diagEdges[4] = {};
volatile uint32_t diagOverwrittenEdges = 0;

// An edge that finds another button's pin still in the slot drops that press before loop()
// reads it (the receiver's repeated edges on the same pin are harmless).
#define RF_EDGE(index, pin)                                         \
    do {                                                            \
        if (interruptTriggeredGpio != 0 && interruptTriggeredGpio != (pin)) \
            diagOverwrittenEdges = diagOverwrittenEdges + 1;        \
        diagEdges[index] = diagEdges[index] + 1;                    \
        interruptTriggeredGpio = (pin);                             \
    } while (0)
#else
#define RF_EDGE(index, pin) (interruptTriggeredGpio = (pin))
#endif
void IRAM_ATTR onRemoteReceiverInterrupt_d0() { RF_EDGE(0, Board::RF_D0); }
void IRAM_ATTR onRemoteReceiverInterrupt_d1() { RF_EDGE(1, Board::RF_D1); }
void IRAM_ATTR onRemoteReceiverInterrupt_d2() { RF_EDGE(2, Board::RF_D2); }
void IRAM_ATTR onRemoteReceiverInterrupt_d3() { RF_EDGE(3, Board::RF_D3); }

unsigned long lastUpdate = 0;

std::unique_ptr<DeviceMode> deviceMode;
DeviceModeState deviceState = DeviceModeState::Booting;

// A mode change is requested from inside the outgoing mode's own loop(), so the
// swap itself is deferred to one safe point in loop() - see requestDeviceMode().
DeviceModeState pendingMode = DeviceModeState::ModeSwitchingMode;
bool modeChangePending = false;
// The pending sport mode joins this tournament (BEGIN on MENU, spec 20.3).
TournamentJoin pendingJoin;
bool hasPendingJoin = false;

PlayerRoster playerRoster(FactoryRosters::PLAYERS_KEY);
PlayerRoster teamRoster(FactoryRosters::TEAMS_KEY);

// Garmin App Remote. Off by default; while off every hook below is a cheap no-op.
GarminService garminService;
class GarminTournamentLink final : public TournamentLink {
public:
    void takeRosterStage(const uint8_t count, uint8_t *out) override { garminService.takeRosterStage(count, out); }
};

GarminTournamentLink tournamentLink;
void showUnsyncedOverlay(uint16_t unsynced);
TournamentContext tournamentContext = {tournamentLink, showUnsyncedOverlay};

PlayerSetupWebUi playerSetupWebUi(playerRoster, teamRoster, preferencesManager, [](const uint8_t brightness) {
    ledDisplay.setBrightness(brightness);
});

// What PreferencesManager::save() applies. Dev Mode is deliberately absent: it is
// network topology, read at boot and by disablePlayerSetupAp() on PROFILE exit, and
// save() also runs inside POST /connect, where touching WiFi would race its restart.
void applySettings(const PrefsData &settings) {
    ledDisplay.setBrightness(settings.brightness);
    gBuzzer.setMode(settings.buzzerMode);
}

void initHardware() {
    Wire.begin(Board::OLED_SDA, Board::OLED_SCL);
    if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_SSD1106_I2C_ADDRESS)) {
        printLn("SSD1106 allocation failed!");
    }

    backDisplay = std::make_unique<BackDisplay>(&display);

    FastLED.addLeds<NEOPIXEL, Board::LED_DATA>(pixels, Board::LED_COUNT);
    FastLED.setMaxRefreshRate(400);
    FastLED.clear();
    FastLED.show();

    // Pull-down: unwired pins float and fire phantom presses; the receiver drives its output, so it wins.
    pinMode(Board::RF_D0, INPUT_PULLDOWN);
    pinMode(Board::RF_D1, INPUT_PULLDOWN);
    pinMode(Board::RF_D2, INPUT_PULLDOWN);
    pinMode(Board::RF_D3, INPUT_PULLDOWN);

    attachInterrupt(digitalPinToInterrupt(Board::RF_D0), onRemoteReceiverInterrupt_d0, RISING);
    attachInterrupt(digitalPinToInterrupt(Board::RF_D1), onRemoteReceiverInterrupt_d1, RISING);
    attachInterrupt(digitalPinToInterrupt(Board::RF_D2), onRemoteReceiverInterrupt_d2, RISING);
    attachInterrupt(digitalPinToInterrupt(Board::RF_D3), onRemoteReceiverInterrupt_d3, RISING);
}

// Anything but Valid/Seeded leaves NVS untouched and runs on a RAM-only factory list.
void logRosterLoad(const PlayerRoster &roster) {
    switch (roster.lastLoadResult()) {
        case PlayerRoster::LoadResult::Valid:
            break;
        case PlayerRoster::LoadResult::Seeded:
            printLn("Roster \"%s\": absent, factory list seeded", roster.nvsKey());
            break;
        case PlayerRoster::LoadResult::SeedFailed:
            printLn("Roster \"%s\": absent, seed write FAILED, factory list in RAM", roster.nvsKey());
            break;
        case PlayerRoster::LoadResult::Unreadable:
            printLn("Roster \"%s\": UNREADABLE, factory list in RAM, NVS untouched", roster.nvsKey());
            break;
    }
}

/**
 * What every mode's onDeviceModeChange callback calls. It only records the wish:
 * the call arrives from handleInput(), deep inside the outgoing mode's own loop(),
 * and building the new mode here would free `this` and the active view under the
 * three render calls that still follow. loop() applies it on the next frame.
 */
void requestDeviceMode(const DeviceModeState deviceModeState) {
    pendingMode = deviceModeState;
    hasPendingJoin = false;
    modeChangePending = true;
}

// Fired once per game from each sport's GameCelebration state.
void playMatchOver(const CelebrationVariant variant) {
    if (variant == CelebrationVariant::Bajgiel) {
        gBuzzer.playBajgiel();
    } else {
        gBuzzer.playCelebration();
    }
}

void buildDeviceMode(const DeviceModeState deviceModeState, const TournamentJoin *join = nullptr) {
    deviceState = deviceModeState;
    // A join has already taken it; anything staged since belongs to no BEGIN (spec 20.2).
    garminService.clearRosterStage();

    switch (deviceModeState) {
        default:
        case DeviceModeState::ModeSwitchingMode:
            deviceMode = std::make_unique<ModeSwitchingMode>(
                ledDisplay,
                *backDisplay,
                einkDisplay,
                remoteInputManager,
                [](const DeviceModeState state) { requestDeviceMode(state); },
                batteryMonitor
            );
            break;

        case DeviceModeState::ConfigMode:
            deviceMode = std::make_unique<ConfigMode>(
                ledDisplay,
                *backDisplay,
                einkDisplay,
                remoteInputManager,
                [](const DeviceModeState state) { requestDeviceMode(state); },
                preferencesManager,
                batteryMonitor,
                garminService,
                [](const uint8_t buzzerMode) { gBuzzer.playPairingOk(buzzerMode); }
            );
            break;

        case DeviceModeState::SquashMode:
            deviceMode = std::make_unique<SquashMode>(
                ledDisplay,
                *backDisplay,
                einkDisplay,
                remoteInputManager,
                [](const DeviceModeState state) { requestDeviceMode(state); },
                playerRoster.profiles(),
                playMatchOver,
                &tournamentContext,
                join
            );
            break;

        case DeviceModeState::VolleyballMode:
            deviceMode = std::make_unique<VolleyballMode>(
                ledDisplay,
                *backDisplay,
                einkDisplay,
                remoteInputManager,
                [](const DeviceModeState state) { requestDeviceMode(state); },
                teamRoster.profiles(),
                std::make_unique<VolleyballRules>(),
                playMatchOver,
                &tournamentContext,
                join
            );
            break;

        case DeviceModeState::ShortVolleyballMode:
            deviceMode = std::make_unique<VolleyballMode>(
                ledDisplay,
                *backDisplay,
                einkDisplay,
                remoteInputManager,
                [](const DeviceModeState state) { requestDeviceMode(state); },
                teamRoster.profiles(),
                std::make_unique<ShortVolleyballRules>(),
                playMatchOver,
                &tournamentContext,
                join,
                Garmin::SportId::ShortVolleyball
            );
            break;

        case DeviceModeState::PlayerSetupMode:
            deviceMode = std::make_unique<PlayerSetupMode>(
                ledDisplay,
                *backDisplay,
                einkDisplay,
                remoteInputManager,
                [](const DeviceModeState state) { requestDeviceMode(state); },
                *gRemoteDevelopmentService,
                playerSetupWebUi
            );
            break;

        case DeviceModeState::PadelMode:
            deviceMode = std::make_unique<PadelMode>(
                ledDisplay,
                *backDisplay,
                einkDisplay,
                remoteInputManager,
                [](const DeviceModeState state) { requestDeviceMode(state); },
                teamRoster.profiles(),
                playMatchOver,
                &tournamentContext,
                join
            );
            break;

    }
}

void setup() {
    // First thing on boot: drives the buzzer pad LOW and releases the hold safeRestart() set,
    // so the pin is never left floating while the rest of the hardware comes up.
    gBuzzer.init();
    ResetLog::record();

    Serial.begin(115200);

    preferencesManager.setApplyHandler(applySettings);
    const bool wifiSeeded = preferencesManager.read();
    // Before any mode is built: squash gets player profiles, padel and volleyball team profiles.
    playerRoster.load(FactoryRosters::PLAYERS, FactoryRosters::PLAYER_COUNT);
    teamRoster.load(FactoryRosters::TEAMS, FactoryRosters::TEAM_COUNT);
    garminService.load();
    garminService.setRoster(Garmin::RosterKind::Players, playerRoster.profiles());
    garminService.setRoster(Garmin::RosterKind::Teams, teamRoster.profiles());
    initHardware();
    // Stored brightness before the boot sweep, buzzer state before anything can sound.
    preferencesManager.apply();
    einkDisplay.begin();   // V2: blocks ~3 s once (initial full refresh), then the splash
    // begin() only queues the splash; the sweep below blocks before loop() can send it.
    einkDisplay.flushRefresh();
    ledDisplay.playBootSweep();
    batterySensor.begin();

    static RemoteDevelopmentService remoteDev;
    // Before init(): the routes are registered with the port-80 server whenever it
    // is created, which may be here or later, when the roster editor raises its AP.
    remoteDev.setExtraRouteRegistrar([](WebServer &server) { playerSetupWebUi.registerRoutes(server); });
    // Lets the web UI's gate open on Dev Mode + STA, not only PROFILE. `remoteDev`
    // has static storage duration, so capturing it by reference here is safe for
    // the lifetime of the callback.
    playerSetupWebUi.setStaConnectedCheck([&remoteDev] { return remoteDev.isStaConnected(); });
    // Same capture rule as above - file-scope globals only. It is here, and not in
    // RemoteDevelopmentService, so that class never learns about LedDisplay or
    // EInkDisplay: it reports a stage, main.cpp decides what the board shows.
    remoteDev.setUpdateStatusHandler([](const FirmwareUpdateStage stage, const char *detail) {
        // An upload is someone using the roster editor. Without this the 15-minute
        // idle close can drop the AP out from under a phone that is mid-update.
        playerSetupWebUi.noteActivity();

        // Nothing to paint on success: the board reboots a moment later and the
        // splash puts the panel back on its own.
        if (stage == FirmwareUpdateStage::Succeeded) {
            return;
        }

        const bool failed = stage == FirmwareUpdateStage::Failed;
        const Color color = failed ? Colors::Red : Colors::White;

        ledDisplay.resetAnimations();
        ledDisplay.setColonAppearance();
        ledDisplay.setGlyphsText(failed ? Str::LED_OTA_FAILED : Str::LED_OTA_PROGRESS);
        ledDisplay.setGlyphsColor(color, color);
        ledDisplay.setGlyphBlinking(false, false);
        ledDisplay.setPlayersIndicatorsState(true);
        ledDisplay.setIndicatorAppearancePlayerA(color, false);
        ledDisplay.setIndicatorAppearancePlayerB(color, false);
        ledDisplay.setBorderEnabled(true);
        ledDisplay.setBorderAppearance(color, color, false, false);
        ledDisplay.display();

        backDisplay->clear();
        backDisplay->initSmallFont();
        backDisplay->setCursorToLine();
        backDisplay->println(failed ? Str::OTA_OLED_FAILED : Str::OTA_OLED_STARTED);
        if (detail != nullptr) {
            backDisplay->setCursorToLine(0, 1);
            backDisplay->println(detail);
        }
        backDisplay->display();

        einkDisplay.dismissSplash();
        einkDisplay.showMessage(
            failed ? (detail != nullptr ? detail : Str::OTA_EINK_TITLE_ERROR) : Str::OTA_EINK_TITLE_STARTED,
            failed ? Str::OTA_EINK_LINE_FAILED : Str::OTA_EINK_LINE_STARTED,
            true);
        einkDisplay.flushRefresh();
    });
    remoteDev.init(preferencesManager, *backDisplay);
    gRemoteDevelopmentService = &remoteDev;

    // Any accepted press also skips the boot splash; it still does its normal job.
    remoteInputManager.setOnActionTaken([] {
        gBuzzer.trigger();
        einkDisplay.dismissSplash();
    });

    printLn("%s ready. FW version: %s, %s %s\n", Board::NAME, FW_VERSION, __DATE__, __TIME__);
    printLn("Boot #%lu, resets (newest first): %s", static_cast<ulong>(ResetLog::state().boots),
            ResetLog::recent().c_str());
    printLn("Read from config:");
    printLn("  enableDevMode: %d", preferencesManager.settings.enableDevMode);
    printLn("  buzzerMode: %d", preferencesManager.settings.buzzerMode);
    printLn("  brightness: %d", preferencesManager.settings.brightness);
    printLn("  garmin: %d", garminService.isEnabled() ? 1 : 0);
    printLn("  wifiSSID: %s", preferencesManager.settings.wifiSSID);
    if (wifiSeeded) {
        printLn("Bootstrap: empty NVS seeded with WiFi credentials, Dev Mode on");
    }
    printLn("Roster: %u players, %u teams", static_cast<unsigned>(playerRoster.size()),
            static_cast<unsigned>(teamRoster.size()));
    logRosterLoad(playerRoster);
    logRosterLoad(teamRoster);
    nvs_stats_t nvsStats;
    if (nvs_get_stats(nullptr, &nvsStats) == ESP_OK) {
        printLn("NVS: %u used, %u free, %u total entries, %u namespaces",
                static_cast<unsigned>(nvsStats.used_entries), static_cast<unsigned>(nvsStats.free_entries),
                static_cast<unsigned>(nvsStats.total_entries), static_cast<unsigned>(nvsStats.namespace_count));
    }

    printLn("Battery: %u mV raw, %.3f V%s", static_cast<unsigned>(batterySensor.rawMilliVolts()), batterySensor.volts(),
            batterySensor.available() ? "" : " (implausible, ignored)");

    buildDeviceMode(DeviceModeState::ModeSwitchingMode);

    // Last, after the web server and OTA are up: init runs in a core-0 task and never
    // blocks here, and a BLE failure only leaves the feature off.
    if (Board::IS_BENCH && !garminService.isEnabled()) {
        garminService.setEnabled(true);   // no fob reaches CONFIG > BLUETOOTH; starts BLE as well
    } else if (garminService.isEnabled()) {
        garminService.begin();
    }
}

/**
 * The one-shot low-battery message. Shown once per entry into the low state -
 * the monitor re-arms only above its exit threshold. #17 (3.3 V warn / 3.0 V
 * shutdown) will reuse the same Overlay with different content.
 */
void showLowBatteryOverlay() {
    char line[8];
    snprintf(line, sizeof(line), "%u%%", batteryMonitor.percent());

    const OverlayContent content = {
        Str::OVERLAY_LOW_BATTERY_TITLE,
        line,
        LedText::toWord(Str::LED_OVERLAY_LOW_BATTERY),
        Colors::Red,
        LOW_BATTERY_OVERLAY_MS
    };

    overlay.show(content, millis());
    gBuzzer.playLowBattery();
}

// The unsynced warning's long C: the tournament is left anyway (spec 20.6).
void leaveTournament() {
    requestDeviceMode(DeviceModeState::ModeSwitchingMode);
}

// Long C on CHOOSE_PLAYERS with changes no peer has ACKed (spec 20.6).
void showUnsyncedOverlay(const uint16_t unsynced) {
    char title[20];
    snprintf(title, sizeof(title), Str::OVERLAY_UNSYNCED_TITLE_FMT, static_cast<unsigned>(unsynced));

    const OverlayContent content = {
        title,
        Str::OVERLAY_UNSYNCED_LINE,
        LedText::toWord(Str::LED_OVERLAY_UNSYNCED),
        Colors::Yellow,
        UNSYNCED_OVERLAY_MS,
        leaveTournament
    };

    overlay.show(content, millis());
}

/**
 * One watch command per tick, through the active mode, with the sound a fob press makes
 * (the buzzer mode gates both alike), except FOCUS: a watch scrolling its list stays silent.
 * SYNC never gets here: the service answers it.
 */
void applyWatchCommand() {
    uint16_t handle;
    WatchCommand command;
    if (!deviceMode || !garminService.takeCommand(handle, command)) {
        return;
    }

    // Busy screens take nothing (spec 10.2): ConfigMode::goBack() saves and leaves, which a
    // watch must not trigger. PROFILE takes BACK only.
    const WatchModeInfo info = WatchSport::fromModeState(deviceState);
    const bool screenTakesIt =
        info.viewDescribes || (info.screen == Garmin::ScreenId::Profile && command.id == Garmin::CommandId::Back);
    Garmin::AckStatus status;
    const Tournament *held = deviceMode->getTournament();
    if (command.id == Garmin::CommandId::BeginTournament
        && Level1::takesJoin(info.screen == Garmin::ScreenId::Menu, held != nullptr && held->running(),
                             Board::IS_LEVEL1)) {
        // A join builds the sport's mode, which MENU's mode cannot do itself (spec 20.3).
        DeviceModeState mode;
        status = TournamentSync::checkJoin(tournamentLink, command, pendingJoin, mode);
        // A fob press already switching modes would win over the join the peer was told about.
        if (status == Garmin::AckStatus::Applied && modeChangePending) status = Garmin::AckStatus::Busy;
        if (status == Garmin::AckStatus::Applied) {
            requestDeviceMode(mode);
            hasPendingJoin = true;
        }
    } else {
        status = screenTakesIt ? deviceMode->handleWatchCommand(command) : Garmin::AckStatus::WrongScreen;
        // Ours clears the stage on every BEGIN answer; spec 20 lets BUSY / WRONG_SCREEN keep it.
        if (!screenTakesIt && command.id == Garmin::CommandId::BeginTournament) garminService.clearRosterStage();
    }
    garminService.acknowledge(handle, command.seq, status);

    if (status != Garmin::AckStatus::Applied) {
        return;
    }

    if (command.id == Garmin::CommandId::Back) {
        // What the long-C branch plays.
        gBuzzer.playBack();
        return;
    }

    // A client's record keeping: no sound; the ack pushes the state. A BEGIN on MENU changes
    // the screen, but nobody at the board pressed anything.
    if (command.id == Garmin::CommandId::AddOfflineGame || command.id == Garmin::CommandId::RemoveOfflineGame
        || WatchSupport::isTournamentCommand(command.id)) {
        return;
    }

    // What setOnActionTaken does for an accepted fob press.
    if (command.id != Garmin::CommandId::Focus) {
        gBuzzer.trigger();
    }
    einkDisplay.dismissSplash();
}

// The tournament roster last handed to the link: it is copied only when it changes.
uint32_t linkRosterTid = 0;
uint32_t linkRosterCrc = 0;

/**
 * The roster the published state's uids belong to (spec 12): the running tournament's, except
 * on CHOOSE_PLAYERS, whose picker lists the stored profiles.
 */
void useLinkRoster(const Tournament *tournament, const WatchModeInfo &info, const Garmin::ScreenId screen) {
    if (tournament == nullptr || !tournament->running() || screen == Garmin::ScreenId::ChoosePlayers) {
        garminService.useRoster(info.roster);
        return;
    }
    const TournamentRoster &roster = tournament->getRoster();
    if (tournament->getId() != linkRosterTid || roster.crc() != linkRosterCrc) {
        garminService.setTournamentRoster(roster.wire(), roster.committedCount());
        linkRosterTid = tournament->getId();
        linkRosterCrc = roster.crc();
    }
    garminService.useTournamentRoster();
}

void publishWatchState() {
    // A swap requested this pass: the outgoing view is stale (a winning commit freed its
    // Game), so the watches keep the last state until the next view describes itself.
    if (!deviceMode || deviceMode->viewChangePending()) {
        return;
    }

    WatchState state;
    const WatchModeInfo info = WatchSport::fromModeState(deviceState);
    if (info.viewDescribes) {
        deviceMode->describeForWatch(state);
    } else {
        state.setBusy(info.screen);
    }
    if (Board::IS_LEVEL1) Level1::screenFree(state);
    state.setSport(info.sport);
    const Tournament *tournament = deviceMode->getTournament();
    useLinkRoster(tournament, info, state.getScreen());
    garminService.publishResults(tournament);
    garminService.publishTournament(tournament);
    garminService.publish(state, lastUpdate);
}

/**
 * The watch badge on the OLED and the e-paper. Both draw it at their own choke point
 * (BackDisplay::display(), EInkDisplay's hash); this only feeds the count, and queues an
 * OLED render because event-driven views would otherwise keep the old badge. The e-paper
 * needs none: every view passes its values each frame.
 */
uint8_t shownWatchCount = 0;

void updateWatchBadge() {
    const uint8_t count = garminService.running() ? garminService.authedCount() : 0;
    if (count == shownWatchCount) {
        return;
    }

    shownWatchCount = count;
    // The OLED badge only where there is no e-paper, like the battery percent.
    backDisplay->setWatchCount(EInkDisplay::available() ? 0 : count);
    einkDisplay.setWatchCount(count);
    if (deviceMode) {
        deviceMode->queueBackRender();
    }
}

/**
 * A peer's RECORD write and re-paired slots (spec 20.2), every pass, overlay or not: the
 * write's response waits for recordApplied(). A record for no running tournament is dropped.
 */
void applyTournamentSync() {
    Tournament *tournament = deviceMode ? deviceMode->editTournament() : nullptr;
    const bool running = tournament != nullptr && tournament->running();
    const uint8_t repaired = garminService.takeRepairedSlots();
    if (repaired != 0 && running) {
        for (uint8_t slot = 0; slot < Garmin::SLOT_COUNT; slot++) {
            if (repaired & (1u << slot)) tournament->resetWriter(slot);
        }
        garminService.publishTournament(tournament, true);
    }

    uint32_t tid;
    uint8_t epoch;
    uint8_t writer;
    uint8_t image[GameRecord::SIZE];
    if (!garminService.takeRecord(tid, epoch, writer, image)) return;
    if (running && tournament->getId() == tid && tournament->status().logEpoch == epoch) {
        const TournamentLog::Merge merged = tournament->mergeRecord(image, writer);
        if (merged == TournamentLog::Merge::Stored || merged == TournamentLog::Merge::Replaced) {
            deviceMode->tournamentEdited();
            garminService.publishTournament(tournament);
        }
    }
    garminService.recordApplied();
}

// Level 1's own controls (#756): one key per pass from USB serial. available() and read() never
// wait, host or not.
static void applyLevel1Key() {
    // Left in the buffer until the swap lands, so a key is never answered "busy" and lost.
    if (modeChangePending || (deviceMode && deviceMode->viewChangePending())) return;
    while (Serial.available() > 0) {
        const int c = Serial.read();
        const Level1::Key key = Level1::keyOf(c);
        if (key == Level1::Key::None) continue;
        const char *outcome = deviceMode && deviceState == DeviceModeState::SquashMode
                                  ? static_cast<SquashMode *>(deviceMode.get())->level1Key(key)
                                  : "no tournament";
        printLn("Key %c: %s", static_cast<char>(c), outcome);
        return;
    }
}

#ifdef INPUT_DIAG
// The level poll and the one-slot ISR flag are both read once per pass, so a long pass is
// what delays or drops a press.
void logInputDiag() {
    static ulong lastPassMs = 0;
    static ulong maxPassMs = 0;
    static ulong windowStartMs = 0;
    const ulong now = millis();
    if (lastPassMs != 0 && now - lastPassMs > maxPassMs) maxPassMs = now - lastPassMs;
    lastPassMs = now;
    if (now - windowStartMs < 10000) return;
    windowStartMs = now;
    printLn("Input diag: loop max %lu ms, edges A%lu B%lu C%lu D%lu, overwritten %lu, BLE %s authed %u",
            maxPassMs, static_cast<ulong>(diagEdges[0]), static_cast<ulong>(diagEdges[1]),
            static_cast<ulong>(diagEdges[2]), static_cast<ulong>(diagEdges[3]),
            static_cast<ulong>(diagOverwrittenEdges), garminService.running() ? "on" : "off",
            garminService.authedCount());
    maxPassMs = 0;
}
#endif

void loop() {
#ifdef INPUT_DIAG
    logInputDiag();
#endif
    einkDisplay.update();
    garminService.loop(millis());
    if (garminService.running()) {
        applyTournamentSync();
    }
    // Bench: nobody opens the window, so it reopens (fresh code) whenever it expires.
    if (Board::IS_BENCH && garminService.isEnabled() && !garminService.pairingOpen()) {
        garminService.openPairing();
    }
    gRemoteDevelopmentService->loop();
    playerSetupWebUi.loop();
    remoteInputManager.handleInput(interruptTriggeredGpio);
    gBuzzer.loop();
    batterySensor.loop();
    batteryMonitor.loop(millis());

    if (!lowBatteryLatchActive && batteryMonitor.isLow()) {
        lowBatteryLatchActive = true;
        ledDisplay.setLowPowerMode(true);
        printLn("Battery LOW (%u%%)", batteryMonitor.percent());
    }

    if (batteryMonitor.takeLowWarning()) {
        showLowBatteryOverlay();
    }

    // Logged even when implausible: the raw value is what calibrating a divider needs.
    if (millis() - lastBatteryLogMs >= 10000) {
        lastBatteryLogMs = millis();
        printLn("Battery: %u mV raw, %.3f V, %u%%%s", static_cast<unsigned>(batterySensor.rawMilliVolts()),
                batterySensor.volts(), batteryMonitor.percent(), batterySensor.available() ? "" : " (implausible, ignored)");
    }

    // At most 20 fps, for now
    if (millis() - lastUpdate < 50) {
        return;
    }

    lastUpdate = millis();

    // Before the overlay gate, so an overlay frame shows the current count as well.
    updateWatchBadge();

    // While an overlay runs it owns all three displays and the active mode is
    // paused - no input, no rendering. Its state and timers are untouched, so a
    // pending score commit lands on the first frame after.
    if (overlay.active(lastUpdate)) {
        // An overlay that asks for long C ends on it; its callback may request a mode change.
        if (overlay.confirmsLongC() && remoteInputManager.buttonC.takeLongPressIfPossible()) {
            gBuzzer.playBack();
            overlay.confirmLongC();
        }
        overlay.render(ledDisplay, *backDisplay, einkDisplay);
        // Watch commands are not queued for later: each is answered BUSY at once.
        garminService.rejectQueued();
        garminService.publishAcks(lastUpdate);
        return;
    }

    // Applied here, not in the callback: the request arrives from inside the outgoing
    // mode's loop(), which would leave its own render calls running on a freed object.
    // After the overlay gate, because an overlay pauses the mode and owns all three
    // displays - the incoming constructor must not draw underneath it - and so the
    // restoreView() below lands on the new mode.
    if (modeChangePending) {
        // Cleared first, so a constructor that requests a change is honoured next frame.
        modeChangePending = false;
        // reset() before the build: the outgoing teardown (PlayerSetupMode drops its AP)
        // runs before the incoming constructor, and peak heap stays lower.
        deviceMode.reset();
        buildDeviceMode(pendingMode, hasPendingJoin ? &pendingJoin : nullptr);
        hasPendingJoin = false;
    }

    if (overlay.takeFinished()) {
        // Presses made while the message was up must not act on the view coming back.
        remoteInputManager.clearLatches();
        Overlay::resetLedState(ledDisplay);

        if (deviceMode) {
            deviceMode->restoreView();
        }
    }

    // Before the long-C beep and the view's own press handling: the gate judges a sound
    // by the mode that is on screen when it is requested.
    gBuzzer.setInMatch(deviceMode && deviceMode->isInMatch());

    // Handle long press C
    bool longPressHandled = false;
    if (remoteInputManager.buttonC.takeLongPressIfPossible()) {
        longPressHandled = deviceMode && deviceMode->goBack();

        if (longPressHandled) {
            gBuzzer.playBack();
            remoteInputManager.preventTriggerForMs();
        }
    }

    // After a long-C back the view on screen is about to be replaced; a watch command waits a
    // tick for its successor rather than act on the outgoing one. (A requested mode change was
    // already applied above, and one requested by this command lands before the next.)
    if (garminService.running() && !longPressHandled) {
        applyWatchCommand();
    }

    if (Board::IS_LEVEL1) {
        applyLevel1Key();
    }

    if (deviceMode) {
        deviceMode->loop();
    }

    if (garminService.running()) {
        publishWatchState();
    }
}
