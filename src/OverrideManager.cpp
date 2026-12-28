#include "OverrideManager.h"
#include <Preferences.h>
#include <TelnetStream.h>

static const char* NVS_NAMESPACE = "wavin_ovr";
static const char* PRESETS[] = {"none", "eco", "comfort", "away"};
static const float MIN_SETPOINT = 5.0f;
static const float MAX_SETPOINT = 40.0f;
static const uint8_t CONFIRM_SCANS = 6; // About a minute

static uint8_t presetIndex(const String& preset) {
    for (uint8_t i = 1; i < 4; i++) if (preset == PRESETS[i]) return i;
    return 0;
}

static bool validSetpoint(float t) { return t >= MIN_SETPOINT && t <= MAX_SETPOINT; }

void OverrideManager::begin() {
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, true)) return; // Nothing stored yet
    uint16_t held = prefs.getUShort("held", 0);
    uint16_t vacation = prefs.getUShort("vac", 0);
    bool ok = prefs.getBytesLength("base") == sizeof(_base) &&
              prefs.getBytes("base", _base, sizeof(_base)) == sizeof(_base);
    prefs.end();
    if (!ok) return;

    for (int i = 0; i < WAVIN_CHANNELS; i++) {
        if (!validSetpoint(_base[i].setpoint) || _base[i].preset > 3) held &= ~(1 << i);
    }
    _held = held;
    _pending = held; // Bring every held room back to where it should be after the first scan
    _rooms[OVR_VACATION] = vacation & held;
    _active[OVR_VACATION] = _rooms[OVR_VACATION] != 0;
}

void OverrideManager::save() {
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        TelnetStream.println("WARNING: Could not store override state");
        return;
    }
    // Baselines first: "held" must never point at a baseline that is not stored
    prefs.putBytes("base", _base, sizeof(_base));
    prefs.putUShort("vac", _rooms[OVR_VACATION]);
    prefs.putUShort("held", _held);
    prefs.end();
}

bool OverrideManager::capture(int ch) {
    WavinChannel d = _wavin.getChannelData(ch);
    if (!d.hasThermostat || !d.dataValid) return false;
    if (isHeld(ch)) return true; // Keep the original values, also while they are being confirmed
    // manualTemp is the user's own setpoint, also while the room is off or in a preset
    if (!validSetpoint(d.manualTemp)) return false;
    _base[ch].setpoint = d.manualTemp;
    _base[ch].off = (d.mode == "off");
    _base[ch].preset = presetIndex(d.preset);
    _held |= (1 << ch);
    return true;
}

bool OverrideManager::writeRoom(int ch) {
    for (int k = 0; k < OVR_COUNT; k++) {
        if (!covers((OverrideKind)k, ch)) continue;
        if (_wavin.getChannelData(ch).mode == "off" && !_wavin.setMode(ch, "heat")) return false;
        return _wavin.setTargetTemp(ch, _temps[k]);
    }

    // No override left: write the user's own settings back
    const Baseline& b = _base[ch];
    if (!_wavin.setTargetTemp(ch, b.setpoint)) return false;
    if (b.off) return _wavin.setMode(ch, "off");
    if (_wavin.getChannelData(ch).mode == "off" && !_wavin.setMode(ch, "heat")) return false;
    if (b.preset != 0) return _wavin.applyPreset(ch, PRESETS[b.preset]);
    return true;
}

bool OverrideManager::apply(int ch) {
    if (!isHeld(ch)) return true;
    uint16_t bit = 1 << ch;
    if (!_wavin.getChannelData(ch).dataValid) { // Not scanned yet after boot; service() handles it
        _pending |= bit;
        return false;
    }
    bool overridden = ((_rooms[0] | _rooms[1] | _rooms[2]) & bit) != 0;
    // After a reboot the temporary setpoint is only known from the controller
    if (!overridden && _overridden[ch] == 0.0f) _overridden[ch] = _wavin.getChannelData(ch).targetTemp;
    bool ok = writeRoom(ch);
    delay(50);
    if (!ok) {
        _pending |= bit;
        TelnetStream.printf("CH%d override write failed, will retry\n", ch + 1);
        return false;
    }
    _pending &= ~bit;
    if (overridden) {
        _verify &= ~bit;
        _overridden[ch] = _wavin.getChannelData(ch).targetTemp;
    } else {
        _verify |= bit;
        _confirmed[ch] = 0;
        _expected[ch] = _wavin.getChannelData(ch).targetTemp;
    }
    return true;
}

// The room's own setpoint has been written back, and a scan has read what the controller uses now
void OverrideManager::verify(int ch) {
    if (!_wavin.isAvailable(ch)) return;
    float setpoint = _wavin.getChannelData(ch).targetTemp;
    if (fabsf(setpoint - _expected[ch]) < 0.06f) {
        if (++_confirmed[ch] >= CONFIRM_SCANS) finish(ch);
    } else if (_overridden[ch] > 0.0f && fabsf(setpoint - _overridden[ch]) < 0.06f) {
        TelnetStream.printf("CH%d is back at %.1f, writing %.1f again\n", ch + 1, setpoint, _expected[ch]);
        _verify &= ~(1 << ch);
        _pending |= (1 << ch);
    } else {
        finish(ch); // Changed on the wall thermostat
    }
}

void OverrideManager::finish(int ch) {
    _verify &= ~(1 << ch);
    _held &= ~(1 << ch);
}

void OverrideManager::service() {
    if (_pending == 0 && _verify == 0) return;
    uint16_t heldBefore = _held;
    for (int i = 0; i < WAVIN_CHANNELS; i++) {
        if ((_verify >> i) & 1) verify(i);
    }
    int failures = 0;
    int first = _nextRetry;
    // Rotate the start point and cap the failures, so a dead bus cannot block the main loop for long
    for (int n = 0; n < WAVIN_CHANNELS && failures < 3; n++) {
        int ch = (first + n) % WAVIN_CHANNELS;
        if (!((_pending >> ch) & 1)) continue;
        WavinChannel d = _wavin.getChannelData(ch);
        if (!d.hasThermostat || !d.dataValid) continue;
        if (!apply(ch)) {
            failures++;
            _nextRetry = (ch + 1) % WAVIN_CHANNELS;
        }
    }
    if (_held != heldBefore) save();
}

bool OverrideManager::start(OverrideKind kind, uint16_t mask, float temp) {
    uint16_t rooms = 0;
    for (int i = 0; i < WAVIN_CHANNELS; i++) {
        if (((mask >> i) & 1) && capture(i)) rooms |= (1 << i);
    }
    if (rooms == 0) return false;
    _temps[kind] = temp;
    _rooms[kind] = rooms;
    _active[kind] = true;
    save(); // Before the first write, so a power cut can always be rolled back
    for (int i = 0; i < WAVIN_CHANNELS; i++) {
        if ((rooms >> i) & 1) apply(i);
    }
    return true;
}

void OverrideManager::stop(OverrideKind kind) {
    uint16_t rooms = _rooms[kind];
    _rooms[kind] = 0;
    _active[kind] = false;
    for (int i = 0; i < WAVIN_CHANNELS; i++) {
        if ((rooms >> i) & 1) apply(i);
    }
    save();
}

void OverrideManager::setTemp(OverrideKind kind, float temp) {
    _temps[kind] = temp;
    for (int i = 0; i < WAVIN_CHANNELS; i++) {
        if (covers(kind, i)) apply(i);
    }
}

void OverrideManager::release(int ch) {
    for (int k = 0; k < OVR_COUNT; k++) {
        _rooms[k] &= ~(1 << ch);
        // Maintenance stays active until its timer ends, so "last run" is still recorded
        if (k != OVR_MAINTENANCE && _rooms[k] == 0) _active[k] = false;
    }
    save(); // The new baseline must survive if the write fails
    apply(ch);
    save();
}

void OverrideManager::userSetTemp(int ch, float temp) {
    if (!validSetpoint(temp)) {
        TelnetStream.printf("CH%d ignored invalid temperature %.1f\n", ch + 1, temp);
        return;
    }
    if ((_verify >> ch) & 1) finish(ch);
    if (isHeld(ch)) {
        _base[ch].setpoint = temp;
        _base[ch].off = 0;
        _base[ch].preset = 0;
        release(ch);
    } else if (_wavin.getChannelData(ch).mode == "off") {
        _wavin.setOffRestoreTemp(ch, temp); // The room stays off
    } else {
        _wavin.setTargetTemp(ch, temp);
    }
}

void OverrideManager::userSetMode(int ch, const String& mode) {
    if ((_verify >> ch) & 1) finish(ch);
    if (!isHeld(ch)) {
        _wavin.setMode(ch, mode);
        return;
    }
    if (mode != "heat" && mode != "off") return;
    _base[ch].off = (mode == "off");
    _base[ch].preset = 0;
    release(ch);
}

void OverrideManager::userSetPreset(int ch, const String& preset) {
    if (preset != "none" && presetIndex(preset) == 0) return;
    if ((_verify >> ch) & 1) finish(ch);
    if (!isHeld(ch)) {
        _wavin.applyPreset(ch, preset);
        return;
    }
    _base[ch].off = 0;
    _base[ch].preset = presetIndex(preset);
    release(ch);
}

void OverrideManager::clearPreset(int ch) {
    if ((_verify >> ch) & 1) finish(ch);
    if (isHeld(ch)) {
        if (_base[ch].preset == 0) return;
        _base[ch].preset = 0;
        save();
    } else if (_wavin.getChannelData(ch).preset != "none") {
        _wavin.applyPreset(ch, "none");
    }
}
