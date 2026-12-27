#ifndef WAVINCONTROLLER_H
#define WAVINCONTROLLER_H

#include <Arduino.h>

#define WAVIN_CHANNELS 16
#define WAVIN_MODBUS_ADDRESS 1

struct WavinChannel {
    bool isLost = false;
    bool outputActive = false;
    bool hasThermostat = false;
    bool dataValid = false;       // Settings have been read at least once
    bool actuatorCycling = false; // ACT ENAB: the controller's own periodic valve exercise
    float targetTemp = 0.0;
    float manualTemp = 0.0;
    float comfortTemp = 0.0;
    float ecoTemp = 0.0;
    float holidayTemp = 0.0;
    float minTemp = 0.0;
    float maxTemp = 0.0;
    float floorMinTemp = 0.0;
    float floorMaxTemp = 0.0;
    bool alarmLowTriggered = false;
    bool alarmHighTriggered = false;
    float alarmLowTemp = 0.0;
    float alarmHighTemp = 0.0;
    float standbyTemp = 0.0;
    String mode = "heat";
    uint16_t rawConfig = 0;
    // ESP32-side preset ("none", "eco", "comfort", "away"); never written to the controller
    String preset = "none";
    float presetRestoreTemp = 0.0;
    // "Off": the controller's own standby mode is used, and the setpoint is held at offTemp
    // as well, so the room stays off even if the standby mode is dropped. 0 = not off.
    float offTemp = 0.0;
    float offRestoreTemp = 0.0;
    bool nativeStandby = false;        // The controller reports standby mode
    uint8_t standbyRetries = 0;
    unsigned long standbyWrittenMs = 0;
    bool allLost = false;              // No thermostat in the room answers
    unsigned long lastReadMs = 0;
    // External room sensor. All setpoints in this struct are what the user asked for;
    // the correction is only added in the value written to the controller.
    bool externalActive = false;
    float externalTemp = 0.0;
    float correction = 0.0;
    bool locked = false;
    float hysteresis = 0.0;
    float currentTemp = 0.0;
    float floorTemp = 0.0;
    bool hasFloorTemp = false;
    int batteryLevel = 0;
    float rssi = 0.0;
};

struct WavinDeviceInfo {
    uint32_t address = 0;
    String hwVersion = "";
    String swVersion = "";
    String deviceName = "";
    // Built-in valve exercise (read only, raw register values)
    bool actuatorInfoValid = false;
    uint16_t actuatorInterval = 0;
    uint16_t actuatorDuration = 0;
};

class WavinController {
public:
    WavinController(HardwareSerial& serial, int dePin, int rePin);
    void begin(int rxPin, int txPin);
    bool loop();
    bool isInitialized() { return _initialized; }
    WavinChannel getChannelData(int channelIndex);
    WavinDeviceInfo getDeviceInfo() { return _deviceInfo; }
    
    bool setTargetTemp(int channelIndex, float temp);
    bool setComfortTemp(int channelIndex, float temp);
    bool setEcoTemp(int channelIndex, float temp);
    bool setHolidayTemp(int channelIndex, float temp);
    bool setMinTemp(int channelIndex, float temp);
    bool setMaxTemp(int channelIndex, float temp);
    bool setFloorMinTemp(int channelIndex, float temp);
    bool setFloorMaxTemp(int channelIndex, float temp);
    bool setAlarmLowTemp(int channelIndex, float temp);
    bool setAlarmHighTemp(int channelIndex, float temp);
    bool setStandbyTemp(int channelIndex, float temp);
    bool setHysteresis(int channelIndex, float temp);
    bool setMode(int channelIndex, String mode);
    // Setpoint to use the next time an "off" room is turned on
    bool setOffRestoreTemp(int channelIndex, float temp);
    // Presets and "off" are applied purely as setpoints on register 0x00.
    bool applyPreset(int channelIndex, String preset);
    void setPresetTemp(String preset, float temp);
    float getPresetTemp(String preset);
    bool setLock(int channelIndex, bool locked);
    bool isAvailable(int channelIndex);
    // External room sensors: rooms in the mask are controlled by the pushed temperature
    void setExternalMask(uint16_t mask) { _extMask = mask; }
    void setExternalTemp(int channelIndex, float temp); // NAN = sensor unavailable
    bool syncClock(uint16_t year, uint16_t month, uint16_t day, uint16_t weekday, uint16_t hour, uint16_t minute, uint16_t second);

private:
    HardwareSerial& _serial;
    int _dePin;
    int _rePin;
    unsigned long _lastReadTime;
    WavinChannel _channels[WAVIN_CHANNELS];
    WavinDeviceInfo _deviceInfo;
    bool _initialized = false;
    float _presetTemps[3] = {18.0, 22.0, 16.0}; // eco, comfort, away

    // What was last written to the setpoint register, split in the user's setpoint and the
    // correction. The previous values are kept until the write is confirmed.
    struct Written { float base; float corr; float prevBase; float prevCorr; };
    Written _written[WAVIN_CHANNELS] = {};
    bool _writtenKnown[WAVIN_CHANNELS] = {};
    float _corrWanted[WAVIN_CHANNELS] = {};
    float _extTemp[WAVIN_CHANNELS] = {};
    unsigned long _extSeenMs[WAVIN_CHANNELS] = {};
    bool _extSeen[WAVIN_CHANNELS] = {};
    bool _extValid[WAVIN_CHANNELS] = {};
    unsigned long _corrWrittenMs[WAVIN_CHANNELS] = {};
    bool _corrWritten[WAVIN_CHANNELS] = {};
    uint16_t _extMask = 0;
    bool _gotReply = false;
    bool _gotException = false;

    float clampCorrection(float temp, float corr);
    float resolveSetpoint(int channelIndex, float raw);
    void saveWritten();
    void updateExternal(int channelIndex);
    bool writeConfig(int channelIndex, uint16_t clearBits, uint16_t setBits);
    bool transact(uint8_t* frame, uint8_t len, uint8_t fnCode, uint8_t expectedBytes, uint16_t* dest);
    bool writeSetpoint(int channelIndex, float temp, bool exact = false);
    bool restoreManualSetpoint(int channelIndex);
    void loadPresets();
    void savePreset(int channelIndex);
    void saveOff(int channelIndex);
    bool turnOff(int channelIndex);

    void updateChannels();
    void updateDeviceInfo();
    uint16_t calculateCRC(const uint8_t* data, uint8_t len);
    void sendPacket(uint8_t* buffer, uint8_t len);
    bool readResponse(uint8_t fnCode, uint8_t expectedBytes, uint16_t* dataBuffer);
    bool readRegisters(uint8_t category, uint8_t page, uint8_t index, uint8_t qty, uint16_t* dest);
    bool writeRegister(uint8_t category, uint8_t page, uint8_t index, uint16_t value);
    bool writeRegisters(uint8_t category, uint8_t page, uint8_t index, uint8_t qty, uint16_t* data);
};

#endif