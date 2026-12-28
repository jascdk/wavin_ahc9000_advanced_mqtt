#ifndef ROOMMONITOR_H
#define ROOMMONITOR_H

#include <Arduino.h>

// What is known about a room after a scan
struct RoomReading {
    bool answering = false;  // The thermostat has been heard recently
    bool valveOpen = false;  // The controller's output for the valve is on
    float currentMa = 0.0;   // Current drawn by that output
    float temp = 0.0;
    float target = 0.0;
    bool override = false;   // Boost or valve maintenance is running, so the target is not a real wish
};

enum RoomProblem { ROOM_OK = 0, ROOM_NO_CONTACT, ROOM_HIGH_TARGET, ROOM_NO_CURRENT, ROOM_NOT_WARMING };

// Finds rooms where the heating does not work. Floor heating is slow and valves are normally
// open for days in cold weather, so the limits are meant to be exceeded only by real faults.
class RoomMonitor {
public:
    // Call for every room after each scan
    void update(int channel, const RoomReading& r, unsigned long now);
    RoomProblem problem(int channel) const { return _rooms[channel].problem; }
    static const char* describe(RoomProblem problem);

private:
    static const int ROOMS = 16;
    static const int HOURS = 24;

    struct Room {
        RoomProblem problem = ROOM_OK;
        bool silent = false, open = false, high = false, noCurrent = false, notWarming = false;
        unsigned long silentSince = 0, highSince = 0, noCurrentSince = 0, lastSample = 0;
        int samples = 0;             // Hourly temperatures since the valve opened
        float history[HOURS] = {};   // Ring buffer
        float reportedAt = 0.0;      // Temperature when the room was reported as not warming
    };

    Room _rooms[ROOMS];
    bool _currentSeen = false; // The controller reports current at all
};

#endif
