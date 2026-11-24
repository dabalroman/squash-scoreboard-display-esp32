#ifndef RESET_LOG_H
#define RESET_LOG_H

#include <Arduino.h>
#include <Preferences.h>
#include <esp_system.h>
#include <string>

/**
 * Boot count and the last reset reasons in NVS (own key "rst" in namespace "ns", never a
 * PrefsData field), so they survive the power cycle that clears esp_reset_reason(): a hang
 * shows one POWERON boot, a crash or brownout loop many boots with their reasons (#676).
 */
namespace ResetLog {
    constexpr const char *NAMESPACE = "ns";
    constexpr const char *KEY = "rst";
    constexpr uint8_t DEPTH = 8;

    struct Data {
        uint32_t boots;
        uint8_t next;
        uint8_t reasons[DEPTH];
    };

    inline Data &state() {
        static Data data = {};
        return data;
    }

    inline const char *name(const uint8_t reason) {
        switch (static_cast<esp_reset_reason_t>(reason)) {
            case ESP_RST_POWERON: return "POWERON";
            case ESP_RST_EXT: return "EXT";
            case ESP_RST_SW: return "SW";
            case ESP_RST_PANIC: return "PANIC";
            case ESP_RST_INT_WDT: return "INT_WDT";
            case ESP_RST_TASK_WDT: return "TASK_WDT";
            case ESP_RST_WDT: return "WDT";
            case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
            case ESP_RST_BROWNOUT: return "BROWNOUT";
            case ESP_RST_SDIO: return "SDIO";
            default: return "UNKNOWN";
        }
    }

    // Once, first thing in setup(). A failed read starts a fresh log; a failed write only
    // loses this boot's entry.
    inline void record() {
        Data &data = state();
        Preferences preferences;
        if (!preferences.begin(NAMESPACE, false)) {
            return;
        }
        if (preferences.getBytesLength(KEY) != sizeof(Data)
            || preferences.getBytes(KEY, &data, sizeof(Data)) != sizeof(Data)
            || data.next >= DEPTH) {
            data = {};
        }
        data.boots++;
        data.reasons[data.next] = static_cast<uint8_t>(esp_reset_reason());
        data.next = static_cast<uint8_t>((data.next + 1) % DEPTH);
        preferences.putBytes(KEY, &data, sizeof(Data));
        preferences.end();
    }

    // Newest first, comma-separated; empty slots of a young log are skipped.
    inline std::string recent() {
        const Data &data = state();
        std::string out;
        const uint8_t count = data.boots < DEPTH ? static_cast<uint8_t>(data.boots) : DEPTH;
        for (uint8_t i = 0; i < count; i++) {
            const uint8_t slot = static_cast<uint8_t>((data.next + DEPTH - 1 - i) % DEPTH);
            if (!out.empty()) out += ',';
            out += name(data.reasons[slot]);
        }
        return out;
    }
}

#endif //RESET_LOG_H
