#ifndef OVERRIDE_MANAGER_H
#define OVERRIDE_MANAGER_H

#include <Arduino.h>
#include "WavinController.h"

// Listed in priority order: if several overrides cover a room, the first one wins.
enum OverrideKind { OVR_MAINTENANCE = 0, OVR_BOOST = 1, OVR_VACATION = 2, OVR_COUNT = 3 };

// Owns every temporary change of room setpoints (valve maintenance, boost, vacation).
//
// The user's own settings for a room are captured once, when the first override takes the
// room, and written back when the last one lets go. Overlapping overrides can therefore
// never save each other's temperatures as "the original".
//
// State is stored in flash before the controller is touched. After a reboot vacation
// continues, while maintenance and boost (whose timers are lost) end and are rolled back.
// Failed Modbus writes are retried after each scan. A room is only let go when several scans
// have shown that the controller really uses the user's setpoint again.
class OverrideManager {
public:
    OverrideManager(WavinController& wavin) : _wavin(wavin) {}

    void begin();
    void service(); // Call after each Modbus scan

    bool start(OverrideKind kind, uint16_t mask, float temp);
    void stop(OverrideKind kind);
    void setTemp(OverrideKind kind, float temp); // Also updates rooms if active
    bool active(OverrideKind kind) const { return _active[kind]; }
    bool covers(OverrideKind kind, int ch) const { return (_rooms[kind] >> ch) & 1; }

    // Commands from the user. They take the room out of any override, and the new value stays.
    void userSetTemp(int ch, float temp);
    void userSetMode(int ch, const String& mode);
    void userSetPreset(int ch, const String& preset);
    // Ends the room's preset. Rooms that are off, and any running override, are left alone.
    void clearPreset(int ch);

private:
    struct Baseline {
        float setpoint;
        uint8_t off;
        uint8_t preset; // Index in PRESETS
        uint8_t reserved[2];
    };

    WavinController& _wavin;
    Baseline _base[WAVIN_CHANNELS] = {};
    uint16_t _rooms[OVR_COUNT] = {0, 0, 0};
    bool _active[OVR_COUNT] = {false, false, false};
    float _temps[OVR_COUNT] = {40.0f, 24.0f, 16.0f};
    uint16_t _held = 0;    // Rooms with a captured baseline
    uint16_t _pending = 0; // Rooms whose last write failed
    int _nextRetry = 0;
    uint16_t _verify = 0;                     // Rooms written back, waiting for the scans to confirm it
    float _expected[WAVIN_CHANNELS] = {};     // The setpoint that was written back
    float _overridden[WAVIN_CHANNELS] = {};   // The temporary setpoint before that
    uint8_t _confirmed[WAVIN_CHANNELS] = {};  // Scans that showed the expected setpoint

    bool isHeld(int ch) const { return (_held >> ch) & 1; }
    bool capture(int ch);
    bool apply(int ch);
    bool writeRoom(int ch);
    void release(int ch);
    void verify(int ch);
    void finish(int ch);
    void save();
};

#endif
