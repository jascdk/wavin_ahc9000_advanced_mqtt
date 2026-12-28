#ifndef APPCONFIG_H
#define APPCONFIG_H

#include <Arduino.h>
#define FIRMWARE_VERSION "2.10.0"

// Board Specific Configuration
#if defined(CONFIG_IDF_TARGET_ESP32C3) || defined(ESP32C3)
    // ESP32-C3 Rev. 2 Configuration
    #define RS485_RX_PIN 20
    #define RS485_TX_PIN 21
    #define RS485_DE_RE_PIN 3
    #define RS485_UART_NUM 0
    #define BOOT_BUTTON_PIN 9
    #define WAVIN_BAUD_RATE 38400
    #define WAVIN_CONFIG SERIAL_8N1
#else
    // ESP32 Pico / Standard ESP32 Configuration
    #define RS485_RX_PIN 13
    #define RS485_TX_PIN 14
    #define RS485_DE_RE_PIN 26
    #define STATUS_LED_PIN 33
    #define RS485_UART_NUM 2
    #define BOOT_BUTTON_PIN 0
    #define WAVIN_BAUD_RATE 38400
    #define WAVIN_CONFIG SERIAL_8N1
#endif

// MQTT Settings
#define MQTT_RECONNECT_DELAY 5000

// A room is shown as unavailable when it has not been read for this long
#define ROOM_TIMEOUT 60000UL

// State messages are sent when they change, and all of them at this interval
#define STATE_REFRESH_INTERVAL 600000UL
// After connecting, or when Home Assistant starts, everything is sent on every scan for a while
#define STATE_SETTLE_TIME 90000UL

// External room sensors
#define EXT_SENSOR_TIMEOUT 1800000UL   // Back to the wall thermostat after 30 minutes without a value
#define EXT_WRITE_INTERVAL 3600000UL   // At most one correction per hour, to spare the controller's memory
#define EXT_MAX_CORRECTION 3.0f        // Degrees C

// Room problems. The limits come from a month of data from a house with 11 rooms.
#define PROBLEM_NO_CONTACT_TIME 900000UL   // 15 minutes without an answer
#define PROBLEM_HIGH_TARGET 30.0f          // Degrees C. No normal room is set this high
#define PROBLEM_HIGH_TARGET_TIME 900000UL  // For 15 minutes, not counting boost and valve maintenance
#define PROBLEM_NO_CURRENT_TIME 900000UL   // 15 minutes with an open valve that draws no current
#define PROBLEM_MIN_CURRENT 4.0f           // mA. An open valve normally draws 9 mA or more
#define PROBLEM_MIN_MISSING 2.5f           // Degrees C below the target after a day with an open valve

// Automatic restart
#define WATCHDOG_TIMEOUT 120               // Seconds without a pass through the main loop. The longest normal pause is a slow connection to GitHub
#define WIFI_RETRY_INTERVAL 60000UL        // Ask for a new WiFi connection every minute while it is lost
#define WIFI_RESTART_TIME 1800000UL        // Restart after 30 minutes without WiFi
#define SETUP_PORTAL_TIMEOUT 180           // Seconds. When already set up, try the known WiFi again after this

// ESP32 Chip Temperature Monitoring
#define CHIP_TEMP_CHECK_INTERVAL 60000  // Check every 60 seconds (milliseconds)
#define CHIP_TEMP_WARN_THRESHOLD 65.0   // Degrees C - Log a warning above this
#define CHIP_TEMP_CRIT_THRESHOLD 75.0   // Degrees C - Log a critical alert above this

#define GITHUB_REPO "jascdk/wavin_ahc9000_advanced_mqtt"
// Only firmware from this project's own releases may be installed
#define RELEASE_FILE_URL "https://github.com/" GITHUB_REPO "/releases/download/"

// Looking for new firmware
#define UPDATE_FIRST_CHECK 120000UL        // 2 minutes after start
#define UPDATE_CHECK_INTERVAL 86400000UL   // Then once a day
#define UPDATE_RETRY_INTERVAL 3600000UL    // One hour after a failed check

#endif