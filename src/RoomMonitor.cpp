#include "RoomMonitor.h"
#include "AppConfig.h"

void RoomMonitor::update(int channel, const RoomReading& r, unsigned long now) {
    if (channel < 0 || channel >= ROOMS) return;
    Room& room = _rooms[channel];

    // 1. No contact with the thermostat
    if (r.answering) {
        room.silent = false;
    } else {
        if (!room.silent) { room.silent = true; room.silentSince = now; }
        // The other values are old, so nothing else can be judged
        if (now - room.silentSince >= PROBLEM_NO_CONTACT_TIME) room.problem = ROOM_NO_CONTACT;
        return;
    }

    // 2. The target is far above normal, e.g. left behind after valve maintenance
    if (r.target < PROBLEM_HIGH_TARGET || r.override) {
        room.high = false;
    } else if (!room.high) {
        room.high = true;
        room.highSince = now;
    }

    // 3. The valve should be open, but draws no current: defective or disconnected actuator
    if (r.currentMa >= PROBLEM_MIN_CURRENT) _currentSeen = true;
    if (r.valveOpen && r.currentMa < PROBLEM_MIN_CURRENT) {
        if (!room.noCurrent) { room.noCurrent = true; room.noCurrentSince = now; }
    } else {
        room.noCurrent = false;
    }

    // 4. The valve has been open for a day, but the room is cold and has not become warmer
    if (!r.valveOpen) {
        room.open = false;
        room.notWarming = false;
        room.samples = 0;
    } else if (!room.open || now - room.lastSample >= 3600000UL) {
        room.open = true;
        room.lastSample = now;
        float missing = r.target - r.temp;
        if (room.samples >= HOURS && !r.override) {
            float dayAgo = room.history[room.samples % HOURS];
            if (missing >= PROBLEM_MIN_MISSING && r.temp <= dayAgo) {
                if (!room.notWarming) room.reportedAt = r.temp;
                room.notWarming = true;
            }
        }
        room.history[room.samples % HOURS] = r.temp;
        // Kept in the range HOURS..2*HOURS-1, so the position in the buffer stays right
        if (++room.samples >= 2 * HOURS) room.samples = HOURS;
    }
    if (room.notWarming && !r.override &&
        (r.temp >= room.reportedAt + 0.5f || r.target - r.temp < PROBLEM_MIN_MISSING - 0.5f)) {
        room.notWarming = false;
    }

    if (room.high && now - room.highSince >= PROBLEM_HIGH_TARGET_TIME) room.problem = ROOM_HIGH_TARGET;
    else if (room.noCurrent && _currentSeen && now - room.noCurrentSince >= PROBLEM_NO_CURRENT_TIME) room.problem = ROOM_NO_CURRENT;
    else if (room.notWarming) room.problem = ROOM_NOT_WARMING;
    else room.problem = ROOM_OK;
}

const char* RoomMonitor::describe(RoomProblem problem) {
    switch (problem) {
        case ROOM_NO_CONTACT: return "No contact with the thermostat";
        case ROOM_HIGH_TARGET: return "The target temperature is unusually high";
        case ROOM_NO_CURRENT: return "The valve draws no current";
        case ROOM_NOT_WARMING: return "The room does not get warmer";
        default: return "None";
    }
}
