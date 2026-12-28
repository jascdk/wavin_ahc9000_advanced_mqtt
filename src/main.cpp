#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <WiFiManager.h>
#include <WebServer.h>
#include <Update.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <ArduinoOTA.h>
#include <Preferences.h>
#include <TelnetStream.h>
#include <time.h>
#include <esp_task_wdt.h>
#include "WavinController.h"
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <HTTPUpdate.h>
#include <Ticker.h>
#include "AppConfig.h"
#include "WebInterface.h"
#include "ConfigManager.h"
#include "OverrideManager.h"
#include "UpdateManager.h"
#include "RoomMonitor.h"


// Uncomment the line below to run a hardware loopback test on boot
// #define RUN_LOOPBACK_TEST 

// --- Globals ---
WiFiClient espClient;
WebInterface webInterface(80);
PubSubClient mqtt(espClient);
HardwareSerial RS485(RS485_UART_NUM); // Use UART2 for Pico, UART0 for C3
WavinController wavin(RS485, RS485_DE_RE_PIN, RS485_DE_RE_PIN);
#ifdef STATUS_LED_PIN
Ticker ledTicker;
#endif
Preferences preferences;
ConfigManager configManager;
OverrideManager overrides(wavin);
UpdateManager updater;
RoomMonitor roomMonitor;

extern float g_wavinChannelCurrent[];
extern float g_wavinTotalCurrent;

// State tracking
bool discovery_published = false;
bool clock_synced = false;
float dailyMinAvgTemp = 0.0;
float dailyMaxAvgTemp = 0.0;
int statsDay = -1;
int mqtt_reconnect_count = 0;

// Chip Temperature Monitoring
float chip_temperature = 0.0;
float chip_temp_max = 0.0;
unsigned long last_chip_temp_check = 0;

// Maintenance State
unsigned long maint_start_millis = 0;
int last_maint_day_triggered = -1;
const char* days_of_week[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Every Day", "Disabled"};

// Boost State
unsigned long boost_start_millis = 0;

unsigned long last_telemetry_time = 0;

// --- Function Prototypes ---
void setup_wifi();
void saveConfigCallback();
void mqtt_callback(char* topic, byte* payload, unsigned int length);
void reconnect_mqtt();
void publish_discovery();
void publish_status();
void publish_telemetry();
void publish_firmware();
void publish_gateway();
void check_wifi();
void check_rooms();
void restart_gateway();
static bool restart_requested = false;
static unsigned long settle_start = 0; // All states are sent on every scan for STATE_SETTLE_TIME after this
void check_maintenance();
void start_maintenance();
void stop_maintenance();
void check_boost();
void start_boost();
void stop_boost();
void start_vacation();
void stop_vacation();
void update_status_led();
void update_chip_temperature();
#ifdef STATUS_LED_PIN
void toggleLed() {
  digitalWrite(STATUS_LED_PIN, !digitalRead(STATUS_LED_PIN));
}
#endif

void perform_loopback_test() {
    TelnetStream.println("\n--- HARDWARE LOOPBACK TEST ---");
    TelnetStream.println("1. Disconnect the RS485 Module.");
    TelnetStream.printf("2. Connect a wire directly between GPIO %d and GPIO %d.\n", RS485_RX_PIN, RS485_TX_PIN);
    TelnetStream.println("Testing...");

    RS485.end();
    RS485.begin(WAVIN_BAUD_RATE, WAVIN_CONFIG, RS485_RX_PIN, RS485_TX_PIN);
    
    RS485.write(0x55); // Send 'U'
    RS485.flush();
    delay(50);

    if (RS485.available()) {
        int b = RS485.read();
        TelnetStream.printf("Result: Received %02X. ", b);
        if (b == 0x55) TelnetStream.println("SUCCESS! ESP32 UART is working.");
        else TelnetStream.println("FAILURE! Received wrong byte.");
    } else {
        TelnetStream.println("FAILURE! No data received. Check pins.");
    }
    TelnetStream.println("------------------------------\n");
    
    // Restore normal operation
    RS485.end();
}

// --- Setup ---
void setup() {
  // Serial.begin(115200); // UART logging disabled
  // Serial.println("\nStarting Wavin AHC 9000 Gateway...");

  // Check for Factory Reset (Hold Boot Button GPIO 0 on startup)
  pinMode(BOOT_BUTTON_PIN, INPUT_PULLUP);
  if (digitalRead(BOOT_BUTTON_PIN) == LOW) {
      #ifdef STATUS_LED_PIN
      pinMode(STATUS_LED_PIN, OUTPUT);
      digitalWrite(STATUS_LED_PIN, HIGH); // Solid ON during reset hold
      #endif
      delay(3000); // Wait 3 seconds to confirm hold
      if (digitalRead(BOOT_BUTTON_PIN) == LOW) {
          preferences.begin("wavin", false);
          preferences.clear();
          configManager.reset();
          ESP.restart();
      }
      #ifdef STATUS_LED_PIN
      digitalWrite(STATUS_LED_PIN, LOW);
      #endif
  }

  #ifdef STATUS_LED_PIN
  pinMode(STATUS_LED_PIN, OUTPUT);
  #endif

  // Initialize ConfigManager (loads settings from NVS)
  configManager.begin();
  
  setup_wifi();
  if (configManager.enable_telnet) {
      TelnetStream.begin();
      TelnetStream.println("\nStarting Wavin AHC 9000 Gateway...");
      TelnetStream.printf("RS485 Config: RX=%d, TX=%d, DE=%d\n", RS485_RX_PIN, RS485_TX_PIN, RS485_DE_RE_PIN);
      TelnetStream.println("Loaded Room Names:");
      for (int i = 0; i < WAVIN_CHANNELS; i++) {
          TelnetStream.printf("  CH %d: %s\n", i, configManager.room_names[i]);
      }
  }

  #ifdef RUN_LOOPBACK_TEST
  perform_loopback_test();
  #endif

  // Wavin Controller Init (Initialize Serial AFTER any loopback tests)
  wavin.begin(RS485_RX_PIN, RS485_TX_PIN);
  wavin.setExternalMask(configManager.ext_mask);
  overrides.begin(); // Resumes vacation / rolls back interrupted maintenance or boost
  overrides.setTemp(OVR_VACATION, configManager.master_away_temp);
  wavin.setPresetTemp("eco", configManager.master_eco_temp);
  wavin.setPresetTemp("comfort", configManager.master_comfort_temp);
  wavin.setPresetTemp("away", configManager.master_away_temp);

  // MQTT Setup
  if (strlen(configManager.mqtt_server) > 0) {
    mqtt.setServer(configManager.mqtt_server, atoi(configManager.mqtt_port));
    mqtt.setCallback(mqtt_callback);
    mqtt.setBufferSize(8192); // Increase buffer for large HA Discovery payloads
  }

  // OTA Setup
  ArduinoOTA.setHostname("WavinGateway");
  if (strlen(configManager.web_pass) > 0) ArduinoOTA.setPassword(configManager.web_pass);
  ArduinoOTA.onProgress([](unsigned int, unsigned int) { esp_task_wdt_reset(); });
  ArduinoOTA.begin();

  updater.onChange = publish_firmware;
  webInterface.begin();

  // Configure Time
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  setenv("TZ", configManager.timezone, 1);
  tzset();

  // Restart by itself if the main loop stops. Interrupted boost and maintenance are rolled back at start.
  esp_task_wdt_init(WATCHDOG_TIMEOUT, true);
  esp_task_wdt_add(NULL);
}

// --- Main Loop ---
void loop() {
  esp_task_wdt_reset();
  if (restart_requested) restart_gateway();
  check_wifi();
  ArduinoOTA.handle();
  webInterface.handleClient();
  
  if (!mqtt.connected()) {
    reconnect_mqtt();
  }
  mqtt.loop();

  #ifdef STATUS_LED_PIN
  update_status_led();
  #endif

  // Handle Wavin Communication & Publish on Update
  if (wavin.loop()) { // This runs every 10 seconds
      overrides.service();
      check_rooms();
      publish_status();
  }

  if (configManager.enable_maintenance) check_maintenance();
  if (configManager.enable_boost) check_boost();
  updater.service(mqtt.connected());

  // Publish Discovery only after first scan is complete and we know which channels are active
  if (mqtt.connected() && wavin.isInitialized() && !discovery_published) {
      publish_discovery();
      discovery_published = true;
  }

  if (mqtt.connected() && millis() - last_telemetry_time > 300000) { // 5 minutes
      last_telemetry_time = millis();
      publish_telemetry();
  }

  if (millis() - last_chip_temp_check > CHIP_TEMP_CHECK_INTERVAL) {
      last_chip_temp_check = millis();
      update_chip_temperature();
  }

  // Sync Clock once
  if (!clock_synced && WiFi.status() == WL_CONNECTED) {
      static unsigned long last_sync_attempt = 0;
      if (millis() - last_sync_attempt > 30000) { // Retry every 30s
          last_sync_attempt = millis();
          
          time_t now = time(nullptr);
          struct tm timeinfo;
          localtime_r(&now, &timeinfo);
          // Check if time is valid (e.g. > 2020)
          if (timeinfo.tm_year > (2020 - 1900)) {
              char timeStr[64];
              strftime(timeStr, sizeof(timeStr), "%A, %B %d %Y %H:%M:%S", &timeinfo);
              TelnetStream.print("Syncing Wavin Clock to: ");
              TelnetStream.println(timeStr);
              // tm_year is years since 1900, tm_mon is 0-11, tm_wday is 0-6 (Sun=0)
              // Wavin expects: Year (full), Month (1-12), Day (1-31), Wday (0-6, Mon=0..Sun=6)
              // Map tm_wday (Sun=0...Sat=6) to Wavin (Mon=0...Sun=6)
              uint16_t wday = (timeinfo.tm_wday + 6) % 7;
              if (wavin.syncClock(timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday, wday, timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec)) {
                  TelnetStream.println("Clock Synced Successfully");
                  clock_synced = true;
              } else {
                  TelnetStream.println("Clock Sync Failed");
              }
          }
      }
  }
}

// --- WiFiManager Implementation ---
bool shouldSaveConfig = false;
void saveConfigCallback() {
  shouldSaveConfig = true;
}

void configModeCallback(WiFiManager *myWiFiManager) {
  #ifdef STATUS_LED_PIN
  ledTicker.attach(0.1, toggleLed); // Fast blink (10Hz) for AP Mode
  #endif
}

void setup_wifi() {
  WiFiManager wm;
  wm.setDebugOutput(false); // Disable WiFiManager debug output
  wm.setSaveConfigCallback(saveConfigCallback);
  wm.setAPCallback(configModeCallback);

  // Custom CSS for nicer UI and Help Text
  const char* custom_css = "<meta charset='UTF-8'><style>"
    "body { font-family: sans-serif; background-color: #f0f2f5; padding: 20px; }"
    "h1 { color: #005eb8; }"
    "h2 { color: #005eb8; border-bottom: 1px solid #ccc; padding-bottom: 5px; margin-top: 25px; font-size: 1.2em; }"
    ".help { font-size: 0.85em; color: #666; margin-top: -12px; margin-bottom: 15px; display: block; line-height: 1.4; }"
    "input[type='text'], input[type='password'], input[type='number'] { width: 100%; padding: 8px; margin-bottom: 10px; border: 1px solid #ccc; border-radius: 4px; box-sizing: border-box; }"
    "button { background-color: #005eb8 !important; border-radius: 4px !important; }"
    "</style>";
  wm.setCustomHeadElement(custom_css);

  // --- MQTT Section ---
  WiFiManagerParameter p_mqtt_head("<h2>MQTT Configuration</h2>");
  WiFiManagerParameter custom_mqtt_server("server", "MQTT Broker IP", configManager.mqtt_server, 40);
  WiFiManagerParameter custom_mqtt_port("port", "MQTT Port", configManager.mqtt_port, 6);
  WiFiManagerParameter custom_mqtt_user("user", "MQTT Username", configManager.mqtt_user, 32);
  WiFiManagerParameter custom_mqtt_pass("pass", "MQTT Password", configManager.mqtt_pass, 32);
  WiFiManagerParameter custom_mqtt_disc("discovery", "MQTT Discovery Prefix", configManager.mqtt_discovery_prefix, 32);
  
  // --- System Section ---
  WiFiManagerParameter p_sys_head("<h2>System Settings</h2>");
  WiFiManagerParameter custom_timezone("timezone", "Timezone (POSIX)", configManager.timezone, 64);
  WiFiManagerParameter p_tz_help("<div class='help'>e.g., CET-1CEST,M3.5.0,M10.5.0/3 for Europe/Copenhagen</div>");
  
  char en_floor_str[2]; sprintf(en_floor_str, "%d", configManager.enable_floor_sensors);
  WiFiManagerParameter custom_en_floor("en_floor", "Enable Floor Sensors (0/1)", en_floor_str, 2);

  // --- Master Control Section ---
  WiFiManagerParameter p_master_head("<h2>Master Climate Entity</h2>");
  WiFiManagerParameter custom_master_rooms("master_rooms", "Master Rooms (e.g. 2-16)", configManager.master_rooms_str, 64);
  WiFiManagerParameter p_master_help("<div class='help'>Define which rooms are controlled by the Master Climate entity in Home Assistant.<br>Supports ranges (e.g., <b>2-16</b>) and lists (e.g., <b>1, 5, 7</b>).</div>");

  // --- Master Features Section ---
  WiFiManagerParameter p_mfeat_head("<h2>Master Features</h2>");
  WiFiManagerParameter p_mfeat_help("<div class='help'>Select which Master controls to expose to Home Assistant.</div>");
  
  char en_m_alarm_str[2]; sprintf(en_m_alarm_str, "%d", configManager.enable_master_alarm);
  WiFiManagerParameter custom_en_m_alarm("en_m_alarm", "Enable Master Alarms (0/1)", en_m_alarm_str, 2);
  
  char en_m_hyst_str[2]; sprintf(en_m_hyst_str, "%d", configManager.enable_master_hysteresis);
  WiFiManagerParameter custom_en_m_hyst("en_m_hyst", "Enable Master Hysteresis (0/1)", en_m_hyst_str, 2);
  
  char en_m_lock_str[2]; sprintf(en_m_lock_str, "%d", configManager.enable_master_lock);
  WiFiManagerParameter custom_en_m_lock("en_m_lock", "Enable Master Lock (0/1)", en_m_lock_str, 2);
  WiFiManagerParameter custom_lock_rooms("lock_rooms", "Lock Rooms Mask (e.g. 1-16)", configManager.lock_rooms_str, 64);
  WiFiManagerParameter custom_eco_rooms("eco_rooms", "Eco Rooms Mask (e.g. 1-16)", configManager.eco_rooms_str, 64);
  WiFiManagerParameter custom_comfort_rooms("comfort_rooms", "Comfort Rooms Mask (e.g. 1-16)", configManager.comfort_rooms_str, 64);
  
  char en_m_minmax_str[2]; sprintf(en_m_minmax_str, "%d", configManager.enable_master_minmax);
  WiFiManagerParameter custom_en_m_minmax("en_m_minmax", "Enable Master Min/Max Temp (0/1)", en_m_minmax_str, 2);

  char en_m_standby_str[2]; sprintf(en_m_standby_str, "%d", configManager.enable_master_standby);
  WiFiManagerParameter custom_en_m_standby("en_m_standby", "Enable Master Standby (0/1)", en_m_standby_str, 2);

  // --- Boost Section ---
  WiFiManagerParameter p_boost_head("<h2>Boost Feature</h2>");
  char en_boost_str[2]; sprintf(en_boost_str, "%d", configManager.enable_boost);
  WiFiManagerParameter custom_en_boost("en_boost", "Enable Boost (1=Yes, 0=No)", en_boost_str, 2);
  char boost_str[8]; sprintf(boost_str, "%.1f", configManager.boost_temp);
  WiFiManagerParameter custom_boost("boost", "Boost Target Temp (C)", boost_str, 6);
  WiFiManagerParameter custom_boost_rooms("boost_rooms", "Boost Rooms (e.g. 2-16)", configManager.boost_rooms_str, 64);
  WiFiManagerParameter p_boost_help("<div class='help'>Boost raises the temperature for 1 hour. Select which rooms should be boosted.</div>");

  // --- Vacation Section ---
  WiFiManagerParameter p_vac_head("<h2>Vacation Feature</h2>");
  char en_vac_str[2]; sprintf(en_vac_str, "%d", configManager.enable_vacation);
  WiFiManagerParameter custom_en_vac("en_vac", "Enable Vacation (1=Yes, 0=No)", en_vac_str, 2);
  WiFiManagerParameter custom_vac_rooms("vac_rooms", "Vacation Rooms (e.g. 1-16)", configManager.vacation_rooms_str, 64);
  WiFiManagerParameter p_vac_help("<div class='help'>Vacation mode lowers the temperature for a set period. Select which rooms are affected.</div>");

  // --- Maintenance Section ---
  WiFiManagerParameter p_maint_head("<h2>Valve Maintenance</h2>");
  char en_maint_str[2]; sprintf(en_maint_str, "%d", configManager.enable_maintenance);
  WiFiManagerParameter custom_en_maint("en_maint", "Enable Maintenance (1=Yes, 0=No)", en_maint_str, 2);
  WiFiManagerParameter custom_maint_rooms("maint_rooms", "Maintenance Rooms (e.g. 1-16)", configManager.maint_rooms_str, 64);
  WiFiManagerParameter p_maint_help("<div class='help'>Automatically exercises valves once a week to prevent sticking.</div>");

  // Add parameters in order
  wm.addParameter(&p_mqtt_head);
  wm.addParameter(&custom_mqtt_server);
  wm.addParameter(&custom_mqtt_port);
  wm.addParameter(&custom_mqtt_user);
  wm.addParameter(&custom_mqtt_pass);
  wm.addParameter(&custom_mqtt_disc);
  
  wm.addParameter(&p_sys_head);
  wm.addParameter(&custom_timezone);
  wm.addParameter(&p_tz_help);
  wm.addParameter(&custom_en_floor);
  
  wm.addParameter(&p_master_head);
  wm.addParameter(&custom_master_rooms);
  wm.addParameter(&p_master_help);
  
  wm.addParameter(&p_mfeat_head);
  wm.addParameter(&p_mfeat_help);
  wm.addParameter(&custom_en_m_alarm);
  wm.addParameter(&custom_en_m_hyst);
  wm.addParameter(&custom_en_m_lock);
  wm.addParameter(&custom_lock_rooms);
  wm.addParameter(&custom_eco_rooms);
  wm.addParameter(&custom_comfort_rooms);
  wm.addParameter(&custom_en_m_minmax);
  wm.addParameter(&custom_en_m_standby);

  wm.addParameter(&p_boost_head);
  wm.addParameter(&custom_en_boost);
  wm.addParameter(&custom_boost);
  wm.addParameter(&custom_boost_rooms);
  wm.addParameter(&p_boost_help);

  wm.addParameter(&p_vac_head);
  wm.addParameter(&custom_en_vac);
  wm.addParameter(&custom_vac_rooms);
  wm.addParameter(&p_vac_help);

  wm.addParameter(&p_maint_head);
  wm.addParameter(&custom_en_maint);
  wm.addParameter(&custom_maint_rooms);
  wm.addParameter(&p_maint_help);

  // Room Name Parameters
  WiFiManagerParameter p_rooms_head("<h2>Room Names</h2>");
  WiFiManagerParameter p_rooms_help("<div class='help'>Name your rooms (e.g., Living Room, Kitchen). Leave empty to keep current.</div>");
  wm.addParameter(&p_rooms_head);
  wm.addParameter(&p_rooms_help);

  WiFiManagerParameter* room_params[WAVIN_CHANNELS];
  char room_ids[WAVIN_CHANNELS][10];
  char room_labels[WAVIN_CHANNELS][20];

  for(int i=0; i<WAVIN_CHANNELS; i++) {
    sprintf(room_ids[i], "room_%d", i);
    sprintf(room_labels[i], "Room %d", i + 1);
    room_params[i] = new WiFiManagerParameter(room_ids[i], room_labels[i], configManager.room_names[i], 31);
    wm.addParameter(room_params[i]);
  }

  #ifdef STATUS_LED_PIN
  ledTicker.attach(0.5, toggleLed); // Medium blink (2Hz) while trying to connect
  #endif

  // After a power cut the router may start slower than the gateway. Without a limit the
  // gateway would stay in setup mode until somebody restarted it.
  if (strlen(configManager.mqtt_server) > 0) wm.setConfigPortalTimeout(SETUP_PORTAL_TIMEOUT);

  if (!wm.autoConnect("WavinGateway_Setup")) {
    // Serial.println("Failed to connect and hit timeout");
    ESP.restart();
  }

  #ifdef STATUS_LED_PIN
  ledTicker.detach(); // Stop blinking, loop() will take over
  #endif

  // Save settings if changed
  if (shouldSaveConfig) {
    strcpy(configManager.mqtt_server, custom_mqtt_server.getValue());
    strcpy(configManager.mqtt_port, custom_mqtt_port.getValue());
    strcpy(configManager.mqtt_user, custom_mqtt_user.getValue());
    strcpy(configManager.mqtt_pass, custom_mqtt_pass.getValue());
    strcpy(configManager.mqtt_discovery_prefix, custom_mqtt_disc.getValue());
    strcpy(configManager.timezone, custom_timezone.getValue());
    configManager.enable_floor_sensors = atoi(custom_en_floor.getValue());

    strcpy(configManager.master_rooms_str, custom_master_rooms.getValue());
    strcpy(configManager.boost_rooms_str, custom_boost_rooms.getValue());
    strcpy(configManager.vacation_rooms_str, custom_vac_rooms.getValue());
    strcpy(configManager.maint_rooms_str, custom_maint_rooms.getValue());
    strcpy(configManager.lock_rooms_str, custom_lock_rooms.getValue());
    strcpy(configManager.eco_rooms_str, custom_eco_rooms.getValue());
    strcpy(configManager.comfort_rooms_str, custom_comfort_rooms.getValue());
    
    configManager.boost_temp = atof(custom_boost.getValue());
    
    configManager.enable_maintenance = atoi(custom_en_maint.getValue());
    configManager.enable_boost = atoi(custom_en_boost.getValue());
    configManager.enable_vacation = atoi(custom_en_vac.getValue());
    
    configManager.enable_master_alarm = atoi(custom_en_m_alarm.getValue());
    configManager.enable_master_hysteresis = atoi(custom_en_m_hyst.getValue());
    configManager.enable_master_lock = atoi(custom_en_m_lock.getValue());
    configManager.enable_master_minmax = atoi(custom_en_m_minmax.getValue());
    configManager.enable_master_standby = atoi(custom_en_m_standby.getValue());

    for(int i=0; i<WAVIN_CHANNELS; i++) {
      if (strlen(room_params[i]->getValue()) > 0) {
        strcpy(configManager.room_names[i], room_params[i]->getValue());
      }
    }
    configManager.save();
  }

  // Serial.println("Connected to WiFi");

  // Cleanup heap
  for(int i=0; i<WAVIN_CHANNELS; i++) delete room_params[i];
}

// --- MQTT Logic ---
void reconnect_mqtt() {
  static unsigned long lastReconnectAttempt = 0;
  if (millis() - lastReconnectAttempt < MQTT_RECONNECT_DELAY) return;
  lastReconnectAttempt = millis();
  
  if (strlen(configManager.mqtt_server) == 0) return;

  String mac = WiFi.macAddress();
  String lwt_topic = "wavin/" + mac + "/LWT";
  String clientId = "WavinGateway-" + WiFi.macAddress();
  if (mqtt.connect(clientId.c_str(), configManager.mqtt_user, configManager.mqtt_pass, lwt_topic.c_str(), 0, true, "Offline")) {
    mqtt_reconnect_count++;
    TelnetStream.println("MQTT Connected");
    mqtt.publish(lwt_topic.c_str(), "Online", true);
    
    // Subscribe to all commands
    String baseTopic = "wavin/" + WiFi.macAddress() + "/+/";
    mqtt.subscribe((String(configManager.mqtt_discovery_prefix) + "/status").c_str());
    mqtt.subscribe((baseTopic + "set_temp").c_str());
    mqtt.subscribe((baseTopic + "set_mode").c_str());
    mqtt.subscribe((baseTopic + "set_preset").c_str());
    mqtt.subscribe((baseTopic + "set_master_comfort_temp").c_str());
    mqtt.subscribe((baseTopic + "set_master_eco_temp").c_str());
    mqtt.subscribe((baseTopic + "set_master_away_temp").c_str());
    mqtt.subscribe((baseTopic + "set_holiday_temp").c_str());
    mqtt.subscribe((baseTopic + "set_lock").c_str());
    mqtt.subscribe((baseTopic + "set_external_temp").c_str());
    mqtt.subscribe((baseTopic + "set_min_temp").c_str());
    mqtt.subscribe((baseTopic + "set_max_temp").c_str());
    mqtt.subscribe((baseTopic + "set_alarm_low").c_str());
    mqtt.subscribe((baseTopic + "set_alarm_high").c_str());
    mqtt.subscribe((baseTopic + "set_standby").c_str());
    mqtt.subscribe((baseTopic + "set_hysteresis").c_str());
    mqtt.subscribe((baseTopic + "set_defaults").c_str());
    mqtt.subscribe((baseTopic + "clear_presets").c_str());
    mqtt.subscribe((baseTopic + "restart").c_str());
    mqtt.subscribe((baseTopic + "check_update").c_str());
    mqtt.subscribe((baseTopic + "install_update").c_str());
    
    if (configManager.enable_maintenance) {
        mqtt.subscribe((baseTopic + "set_maint_day").c_str());
        mqtt.subscribe((baseTopic + "set_maint_hour").c_str());
        mqtt.subscribe((baseTopic + "set_maint_minute").c_str());
        mqtt.subscribe((baseTopic + "set_maint_dur").c_str());
        mqtt.subscribe((baseTopic + "run_maint").c_str());
    }
    if (configManager.enable_boost) {
        mqtt.subscribe((baseTopic + "run_boost").c_str());
        mqtt.subscribe((baseTopic + "set_boost_temp").c_str());
    }
    
    publish_discovery();
    publish_status(); // Force immediate update
    publish_telemetry(); // Send initial telemetry
  }
}

void mqtt_callback(char* topic, byte* payload, unsigned int length) {
  const size_t MAX_MSG_LEN = 256;
  size_t safeLen = (length < MAX_MSG_LEN) ? length : MAX_MSG_LEN - 1;
  char messageBuf[MAX_MSG_LEN];
  memcpy(messageBuf, payload, safeLen);
  messageBuf[safeLen] = '\0';
  String message = String(messageBuf);
  String strTopic = String(topic);
  
  // Home Assistant has (re)started and needs all values again
  if (strTopic == String(configManager.mqtt_discovery_prefix) + "/status") {
      if (message == "online") settle_start = millis();
      return;
  }

  // Parse: wavin/<MAC>/<CHANNEL>/<COMMAND>
  int firstSlash = strTopic.indexOf('/');
  int secondSlash = strTopic.indexOf('/', firstSlash + 1);
  int thirdSlash = strTopic.indexOf('/', secondSlash + 1);
  
  if (thirdSlash == -1) return;
  
  String channelStr = strTopic.substring(secondSlash + 1, thirdSlash);
  String command = strTopic.substring(thirdSlash + 1);

  // Ignored right after start, so a stored message cannot keep restarting the gateway
  if (channelStr == "master" && command == "restart") {
      if (message == "PRESS" && millis() > 60000UL) restart_requested = true;
      return;
  }

  // Firmware (done from the main loop, as it takes a while)
  if (channelStr == "master" && command == "check_update") {
      if (message == "PRESS") updater.requestCheck();
      return;
  }
  if (channelStr == "master" && command == "install_update") {
      if (message == "INSTALL") updater.requestInstall();
      return;
  }

  // Handle Master Entity
  if (channelStr == "master") {
      bool roomCommand = (command == "set_temp" || command == "set_mode" || command == "set_preset");

      // Vacation is started and ended once for the whole house, not per master room
      if (command == "set_preset" && message == "away") {
          start_vacation();
          roomCommand = false;
      } else if (roomCommand && overrides.active(OVR_VACATION)) {
          stop_vacation();
          // "none" only ends vacation; rooms that were off before must stay off
          if (command == "set_preset" && message == "none") roomCommand = false;
      }

      for (int i = 0; i < WAVIN_CHANNELS; i++) {
          if (!((configManager.master_mask >> i) & 1)) continue;
          // Only control active thermostats
          WavinChannel data = wavin.getChannelData(i);
          if (!data.hasThermostat) continue;

          bool cmdSent = false;

          if (command == "clear_presets") {
              if (message == "PRESS") { overrides.clearPreset(i); cmdSent = true; }
          }
          else if (roomCommand) {
              if (command == "set_temp") overrides.userSetTemp(i, message.toFloat());
              else if (command == "set_mode") overrides.userSetMode(i, message);
              else if (message == "eco" && !((configManager.eco_mask >> i) & 1)) continue;
              else if (message == "comfort" && !((configManager.comfort_mask >> i) & 1)) continue;
              else overrides.userSetPreset(i, message);
              cmdSent = true;
          }
          else if (configManager.enable_master_minmax && command == "set_min_temp") { wavin.setMinTemp(i, message.toFloat()); cmdSent = true; }
          else if (configManager.enable_master_minmax && command == "set_max_temp") { wavin.setMaxTemp(i, message.toFloat()); cmdSent = true; }
          else if (configManager.enable_master_alarm && command == "set_alarm_low") { wavin.setAlarmLowTemp(i, message.toFloat()); cmdSent = true; }
          else if (configManager.enable_master_alarm && command == "set_alarm_high") { wavin.setAlarmHighTemp(i, message.toFloat()); cmdSent = true; }
          else if (configManager.enable_master_standby && command == "set_standby") { wavin.setStandbyTemp(i, message.toFloat()); cmdSent = true; }
          else if (configManager.enable_master_hysteresis && command == "set_hysteresis") { wavin.setHysteresis(i, message.toFloat()); cmdSent = true; }
          
          if (cmdSent) delay(50); // Only delay if we actually sent a command
      }

      // Handle global commands that apply to all channels (run exactly once, not per master thermostat)
      // Preset temperatures live on the ESP32; if the preset is active on a room its setpoint is updated immediately
      if (command == "set_master_eco_temp") {
          configManager.master_eco_temp = message.toFloat();
          configManager.save();
          wavin.setPresetTemp("eco", configManager.master_eco_temp);
      }
      else if (command == "set_master_comfort_temp") {
          configManager.master_comfort_temp = message.toFloat();
          configManager.save();
          wavin.setPresetTemp("comfort", configManager.master_comfort_temp);
      }
      else if (command == "set_master_away_temp" || command == "set_holiday_temp") {
          configManager.master_away_temp = message.toFloat();
          configManager.save();
          wavin.setPresetTemp("away", configManager.master_away_temp);
          overrides.setTemp(OVR_VACATION, configManager.master_away_temp);
      }

      // Handle Lock separately due to custom mask
      if (configManager.enable_master_lock && command == "set_lock") {
          for (int i = 0; i < WAVIN_CHANNELS; i++) {
              if (!((configManager.lock_mask >> i) & 1)) continue;
              WavinChannel data = wavin.getChannelData(i);
              if (data.hasThermostat) {
                  wavin.setLock(i, (message == "ON"));
                  delay(50);
              }
          }
      }
      
      // Maintenance Commands
      if (configManager.enable_maintenance && command == "set_maint_day") {
          for (int i=0; i<9; i++) {
              if (message == days_of_week[i]) {
                  configManager.maint_day = i;
                  configManager.saveRuntimeSettings();
                  publish_status(); // Update attributes/state
                  break;
              }
          }
      }
      else if (configManager.enable_maintenance && command == "set_maint_hour") {
          configManager.maint_hour = message.toInt();
          if (configManager.maint_hour < 0) configManager.maint_hour = 0;
          if (configManager.maint_hour > 23) configManager.maint_hour = 23;
          configManager.saveRuntimeSettings();
          publish_status();
      }
      else if (configManager.enable_maintenance && command == "set_maint_minute") {
          configManager.maint_minute = message.toInt();
          if (configManager.maint_minute < 0) configManager.maint_minute = 0;
          if (configManager.maint_minute > 59) configManager.maint_minute = 59;
          configManager.saveRuntimeSettings();
          publish_status();
      }
      else if (configManager.enable_maintenance && command == "set_maint_dur") {
          configManager.maint_duration = message.toInt();
          if (configManager.maint_duration < 1) configManager.maint_duration = 1;
          if (configManager.maint_duration > 60) configManager.maint_duration = 60;
          configManager.saveRuntimeSettings();
          publish_status();
      }
      else if (configManager.enable_maintenance && command == "run_maint") {
          if (message == "PRESS") start_maintenance();
      }
      else if (configManager.enable_boost && command == "run_boost") {
          if (message == "PRESS") start_boost();
      }
      else if (configManager.enable_boost && command == "set_boost_temp") {
          configManager.boost_temp = message.toFloat();
          if (configManager.boost_temp < 6.0) configManager.boost_temp = 6.0;
          if (configManager.boost_temp > 40.0) configManager.boost_temp = 40.0;
          configManager.saveRuntimeSettings();
          overrides.setTemp(OVR_BOOST, configManager.boost_temp);
          publish_status();
      }
      else if (command == "set_defaults") {
          if (message == "PRESS") {
              TelnetStream.println("Resetting Master channels to defaults...");
              for (int i = 0; i < WAVIN_CHANNELS; i++) {
                   if (!((configManager.master_mask >> i) & 1)) continue;
                   WavinChannel data = wavin.getChannelData(i);
                   if (!data.hasThermostat) continue;
                   
                   wavin.setHysteresis(i, 0.2); delay(50);
                   wavin.setStandbyTemp(i, 6.0); delay(50);
                   wavin.setMinTemp(i, 6.0); delay(50);
                   wavin.setMaxTemp(i, 40.0); delay(50);
                   wavin.setAlarmLowTemp(i, 3.0); delay(50);
                   wavin.setAlarmHighTemp(i, 50.0); delay(50);
              }
              publish_status();
          }
      }
      TelnetStream.println("Master command received: " + command);
      publish_status();
      return;
  }

  int channel = channelStr.toInt() - 1; // Convert 1-based topic to 0-based index
  
  if (channel < 0 || channel >= WAVIN_CHANNELS) return;

  if (command == "set_temp") {
      overrides.userSetTemp(channel, message.toFloat());
  }
  else if (command == "set_mode") overrides.userSetMode(channel, message);
  else if (command == "set_preset") {
      overrides.userSetPreset(channel, message);
  }
  else if (command == "set_external_temp") {
      // Anything that is not a number (e.g. "unavailable") counts as a missing sensor
      bool number = message.length() > 0 && (isDigit(message[0]) || message[0] == '-');
      wavin.setExternalTemp(channel, number ? message.toFloat() : NAN);
  }
  else if (command == "set_lock") wavin.setLock(channel, (message == "ON"));
  else if (command == "set_min_temp") wavin.setMinTemp(channel, message.toFloat());
  else if (command == "set_max_temp") wavin.setMaxTemp(channel, message.toFloat());
  else if (command == "set_alarm_low") wavin.setAlarmLowTemp(channel, message.toFloat());
  else if (command == "set_alarm_high") wavin.setAlarmHighTemp(channel, message.toFloat());
  else if (command == "set_standby") wavin.setStandbyTemp(channel, message.toFloat());
  else if (command == "set_hysteresis") wavin.setHysteresis(channel, message.toFloat());
  
  TelnetStream.println("Command received: " + command + " for channel " + String(channel + 1));
  // Force immediate update
  publish_status();
}

// --- State messages are only sent when they have changed ---
struct SentState { uint32_t topic; uint32_t payload; };
static SentState sent_states[240];
static int sent_state_count = 0;
static bool publish_everything = true;
static unsigned long last_full_publish = 0;

static uint32_t text_hash(const char* text) { // FNV-1a
  uint32_t h = 2166136261u;
  while (*text) h = (h ^ (uint8_t)*text++) * 16777619u;
  return h;
}

static bool state_changed(const char* topic, const char* payload) {
  if (publish_everything) return true;
  uint32_t t = text_hash(topic);
  for (int i = 0; i < sent_state_count; i++) {
    if (sent_states[i].topic == t) return sent_states[i].payload != text_hash(payload);
  }
  return true;
}

static void remember_state(const char* topic, uint32_t payload) {
  uint32_t t = text_hash(topic);
  for (int i = 0; i < sent_state_count; i++) {
    if (sent_states[i].topic == t) { sent_states[i].payload = payload; return; }
  }
  if (sent_state_count < (int)(sizeof(sent_states) / sizeof(sent_states[0]))) {
    sent_states[sent_state_count++] = {t, payload};
  }
}

static void publish_state(const char* topic, const char* payload, bool retained = false) {
  if (!state_changed(topic, payload)) return;
  if (mqtt.publish(topic, payload, retained)) remember_state(topic, text_hash(payload));
}

// Keeps the shown value until the real one has moved clearly, or gone to or from zero
static int steady(int& shown, int value, int step) {
  if (abs(value - shown) >= step || (value == 0) != (shown == 0)) shown = value;
  return shown;
}

// Firmware versions and the state of the update entity
void publish_firmware() {
  if (!mqtt.connected()) return;
  String base = "wavin/" + WiFi.macAddress() + "/master";

  StaticJsonDocument<512> doc;
  doc["installed_version"] = FIRMWARE_VERSION;
  if (updater.latestVersion() != "") doc["latest_version"] = updater.latestVersion();
  if (updater.releaseUrl() != "") doc["release_url"] = updater.releaseUrl();
  if (updater.percentage() >= 0) doc["update_percentage"] = updater.percentage();
  else doc["update_percentage"] = nullptr;
  doc["in_progress"] = updater.inProgress();
  String jsonOutput;
  serializeJson(doc, jsonOutput);
  publish_state((base + "/firmware").c_str(), jsonOutput.c_str());
  publish_state((base + "/update_status").c_str(), updater.status().substring(0, 250).c_str());

  WavinDeviceInfo info = wavin.getDeviceInfo();
  if (info.address != 0) publish_state((base + "/controller_firmware").c_str(), info.swVersion.c_str());
}

static const char* restart_reason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "Power on";
    case ESP_RST_EXT: return "Reset button";
    case ESP_RST_SW: return "Normal restart";
    case ESP_RST_PANIC: return "Program error";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "Watchdog";
    case ESP_RST_BROWNOUT: return "Low voltage";
    default: return "Unknown";
  }
}

// The state of the gateway itself
void publish_gateway() {
  String base = "wavin/" + WiFi.macAddress() + "/master";
  publish_state((base + "/restart_reason").c_str(), restart_reason());

  static int shownSignal;
  int signal = WiFi.RSSI();
  if (signal < 0) publish_state((base + "/wifi_signal").c_str(), String(steady(shownSignal, signal, 5)).c_str());

  // Worked out once, when the clock is known, so it does not move around
  static time_t started = 0;
  time_t now = time(nullptr);
  if (started == 0 && now > 1600000000) started = now - (time_t)(esp_timer_get_time() / 1000000);
  if (started != 0) {
      struct tm t;
      gmtime_r(&started, &t);
      char buf[32];
      strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S+00:00", &t);
      publish_state((base + "/last_restart").c_str(), buf);
  }
}

void restart_gateway() {
  TelnetStream.println("Restarting...");
  if (mqtt.connected()) {
      mqtt.publish(("wavin/" + WiFi.macAddress() + "/LWT").c_str(), "Offline", true);
      mqtt.disconnect();
  }
  delay(500);
  ESP.restart();
}

// Looks for rooms where the heating does not work
void check_rooms() {
  for (int i = 0; i < WAVIN_CHANNELS; i++) {
    WavinChannel data = wavin.getChannelData(i);
    if (!data.hasThermostat || !data.dataValid) continue;
    RoomReading r;
    r.answering = wavin.isAvailable(i);
    r.valveOpen = data.outputActive;
    r.currentMa = g_wavinChannelCurrent[i];
    r.temp = data.externalActive ? data.externalTemp : data.currentTemp;
    r.target = data.targetTemp;
    r.override = overrides.covers(OVR_BOOST, i) || overrides.covers(OVR_MAINTENANCE, i);

    RoomProblem before = roomMonitor.problem(i);
    roomMonitor.update(i, r, millis());
    RoomProblem now = roomMonitor.problem(i);
    if (now != before) TelnetStream.printf("Room %d (%s): problem: %s\n", i + 1, configManager.room_names[i], RoomMonitor::describe(now));
  }
}

void check_wifi() {
  static unsigned long lost_since = 0, last_retry = 0;
  static bool lost = false;
  if (WiFi.status() == WL_CONNECTED) { lost = false; return; }
  if (!lost) { lost = true; lost_since = last_retry = millis(); return; }

  // Boost and maintenance are timed here and would be cut short by a restart
  bool busy = overrides.active(OVR_BOOST) || overrides.active(OVR_MAINTENANCE);
  if (!busy && millis() - lost_since >= WIFI_RESTART_TIME) restart_gateway();
  if (millis() - last_retry >= WIFI_RETRY_INTERVAL) {
      last_retry = millis();
      WiFi.reconnect();
  }
}

void publish_status() {
  if (!mqtt.connected()) return;
  // Send everything now and then, and while Home Assistant is setting up its entities
  bool settling = millis() - settle_start < STATE_SETTLE_TIME;
  publish_everything = settling || millis() - last_full_publish >= STATE_REFRESH_INTERVAL;
  if (publish_everything) last_full_publish = millis();
  publish_firmware();
  publish_gateway();

  String mac = WiFi.macAddress();
  WavinDeviceInfo info = wavin.getDeviceInfo();

  for (int i = 0; i < WAVIN_CHANNELS; i++) {
    WavinChannel data = wavin.getChannelData(i);
    // Only publish if channel is active/assigned
    if (!data.hasThermostat) continue;

    String base = "wavin/" + mac + "/" + String(i + 1);
    
    publish_state((base + "/availability").c_str(), wavin.isAvailable(i) ? "online" : "offline", true);
    // Signal strength and current always jitter a little; that is not worth a message
    static int shownRssi[WAVIN_CHANNELS], shownCurrent[WAVIN_CHANNELS];
    int rssi = steady(shownRssi[i], (int)data.rssi, 5);
    int currentDraw = steady(shownCurrent[i], (int)g_wavinChannelCurrent[i], 3);
    float roomTemp = data.externalActive ? data.externalTemp : data.currentTemp;
    publish_state((base + "/current_temp").c_str(), String(roomTemp, 1).c_str());
    if ((configManager.ext_mask >> i) & 1) {
        publish_state((base + "/external_temp").c_str(), data.externalActive ? String(data.externalTemp, 1).c_str() : "None");
    }
    publish_state((base + "/target_temp").c_str(), String(data.targetTemp, 1).c_str());
    publish_state((base + "/battery").c_str(), String(data.batteryLevel).c_str());
    publish_state((base + "/rssi").c_str(), String(rssi).c_str());
    publish_state((base + "/current_draw").c_str(), String(currentDraw).c_str());
    publish_state((base + "/valve").c_str(), data.outputActive ? "ON" : "OFF");
    publish_state((base + "/lock").c_str(), data.locked ? "ON" : "OFF");
    RoomProblem problem = roomMonitor.problem(i);
    publish_state((base + "/problem").c_str(),
                  (String("{\"state\":\"") + (problem == ROOM_OK ? "OFF" : "ON") + "\",\"reason\":\"" + RoomMonitor::describe(problem) + "\"}").c_str());
    
    if (configManager.enable_floor_sensors && data.hasFloorTemp) {
        publish_state((base + "/floor_temp").c_str(), String(data.floorTemp, 1).c_str());
    }

    DynamicJsonDocument doc(2048);
    doc["firmware_version"] = FIRMWARE_VERSION;
    doc["room"] = configManager.room_names[i];
    
    // Map Wavin modes to HA Mode + Preset, with vacation taking precedence
    if (overrides.covers(OVR_VACATION, i)) {
        doc["mode"] = "heat"; // Vacation is a low-heat mode
        doc["preset_mode"] = "away";
    } else if (data.mode == "off") {
        doc["mode"] = "off";
        doc["preset_mode"] = "none";
    } else {
        doc["mode"] = "heat";
        doc["preset_mode"] = data.preset; // ESP32-side preset state
    }

    doc["min_temp"] = data.minTemp;
    doc["max_temp"] = data.maxTemp;
    doc["temp_low"] = data.minTemp;
    doc["temp_high"] = data.maxTemp;
    doc["alarm_low"] = data.alarmLowTemp;
    doc["alarm_high"] = data.alarmHighTemp;
    doc["standby"] = data.standbyTemp;
    doc["hysteresis"] = round(data.hysteresis * 10.0) / 10.0;
    doc["lost"] = data.isLost;
    doc["battery_level"] = data.batteryLevel;
    doc["rssi"] = rssi;
    doc["valve_active"] = data.outputActive;
    doc["alarm_low_triggered"] = data.alarmLowTriggered;
    doc["alarm_high_triggered"] = data.alarmHighTriggered;
    doc["current_temp"] = round(roomTemp * 10.0) / 10.0;
    if ((configManager.ext_mask >> i) & 1) {
        doc["thermostat_temp"] = data.currentTemp;
        doc["external_sensor_active"] = data.externalActive;
        doc["setpoint_correction"] = data.correction;
    }
    doc["available"] = wavin.isAvailable(i);
    doc["target_temp"] = data.targetTemp;
    doc["comfort_temp"] = configManager.master_comfort_temp;
    doc["eco_temp"] = configManager.master_eco_temp;
    doc["away_temp"] = configManager.master_away_temp;
    doc["valve_current_ma"] = currentDraw;

    if (configManager.enable_floor_sensors) {
        doc["floor_temp"] = data.floorTemp;
    }

    if (info.address != 0) {
        doc["device_name"] = info.deviceName;
        doc["hw_version"] = info.hwVersion;
        doc["sw_version"] = info.swVersion;
        doc["device_address"] = info.address;
        doc["ip_address"] = WiFi.localIP().toString();
    }
    
    String jsonOutput;
    serializeJson(doc, jsonOutput);
    publish_state((base + "/attributes").c_str(), jsonOutput.c_str());
  }

  // Publish Master Status
  float sumCurrent = 0;
  float sumTarget = 0;
  float sumMin = 0;
  float sumMax = 0;
  float sumAlarmLow = 0;
  float sumAlarmHigh = 0;
  float sumStandby = 0;
  float sumHysteresis = 0;
  int count = 0;
  int countEco = 0;
  int countComfort = 0;
  bool anyHeat = false;
  bool anyValve = false;
  bool anyLock = false;
  int activeValves = 0;
  int assignedChannels = 0;

  for (int i = 0; i < WAVIN_CHANNELS; i++) {
      if (!((configManager.master_mask >> i) & 1)) continue;
      WavinChannel data = wavin.getChannelData(i);
      if (!wavin.isAvailable(i)) continue;
      
      sumCurrent += data.externalActive ? data.externalTemp : data.currentTemp;
      sumTarget += data.targetTemp;
      sumMin += data.minTemp;
      sumMax += data.maxTemp;
      sumAlarmLow += data.alarmLowTemp;
      sumAlarmHigh += data.alarmHighTemp;
      sumStandby += data.standbyTemp;
      sumHysteresis += data.hysteresis;
      if (data.preset == "eco") countEco++;
      if (data.preset == "comfort") countComfort++;
      if (data.mode != "off") anyHeat = true;
      if (data.outputActive) anyValve = true;
      if (data.locked) anyLock = true;
      
      assignedChannels++;
      if (data.outputActive) activeValves++;
      count++;
  }

  if (count > 0) {
      String base = "wavin/" + mac + "/master";
      
      // Calculate averages and round Target to nearest 0.5 for cleaner UI
      float avgCurrent = sumCurrent / count;
      float avgTarget = round((sumTarget / count) * 2.0) / 2.0;

      // --- Daily Statistics ---
      time_t now = time(nullptr);
      struct tm timeinfo;
      localtime_r(&now, &timeinfo);

      if (timeinfo.tm_mday != statsDay) {
          dailyMinAvgTemp = avgCurrent;
          dailyMaxAvgTemp = avgCurrent;
          statsDay = timeinfo.tm_mday;
      } else {
          if (avgCurrent < dailyMinAvgTemp) dailyMinAvgTemp = avgCurrent;
          if (avgCurrent > dailyMaxAvgTemp) dailyMaxAvgTemp = avgCurrent;
      }

      // Calculate Heat Demand % (Active Valves / Total Assigned Valves)
      float heatDemand = (assignedChannels > 0) ? ((float)activeValves / assignedChannels) * 100.0 : 0.0;
      publish_state((base + "/heat_demand").c_str(), String(heatDemand, 0).c_str());

      publish_state((base + "/current_temp").c_str(), String(avgCurrent, 1).c_str());
      publish_state((base + "/target_temp").c_str(), String(avgTarget, 1).c_str());
      static int shownTotalCurrent;
      int totalCurrent = steady(shownTotalCurrent, (int)g_wavinTotalCurrent, 5);
      publish_state((base + "/total_current").c_str(), String(totalCurrent).c_str());
      publish_state((base + "/lock").c_str(), anyLock ? "ON" : "OFF");
      
      DynamicJsonDocument doc(2048);
      doc["firmware_version"] = FIRMWARE_VERSION;
      doc["mode"] = anyHeat ? "heat" : "off";
      
      String masterPreset = "none";
      if (overrides.active(OVR_VACATION)) {
          masterPreset = "away";
      } else if (count > 0 && countEco == count) {
          masterPreset = "eco";
      } else if (count > 0 && countComfort == count) {
          masterPreset = "comfort";
      }
      doc["preset_mode"] = masterPreset;
      
      doc["min_temp"] = round((sumMin / count) * 2.0) / 2.0;
      doc["max_temp"] = round((sumMax / count) * 2.0) / 2.0;
      doc["temp_low"] = round((sumMin / count) * 2.0) / 2.0;
      doc["temp_high"] = round((sumMax / count) * 2.0) / 2.0;
      doc["alarm_low"] = round((sumAlarmLow / count) * 2.0) / 2.0;
      doc["alarm_high"] = round((sumAlarmHigh / count) * 2.0) / 2.0;
      doc["standby"] = round((sumStandby / count) * 2.0) / 2.0;
      doc["hysteresis"] = round((sumHysteresis / count) * 10.0) / 10.0;
      doc["current_temp"] = round(avgCurrent * 10.0) / 10.0;
      doc["target_temp"] = avgTarget;
      doc["master_eco_temp"] = configManager.master_eco_temp;
      doc["master_comfort_temp"] = configManager.master_comfort_temp;
      doc["holiday_temp"] = configManager.master_away_temp;
      doc["master_away_temp"] = configManager.master_away_temp;
      doc["daily_min_avg"] = round(dailyMinAvgTemp * 10.0) / 10.0;
      doc["daily_max_avg"] = round(dailyMaxAvgTemp * 10.0) / 10.0;
      doc["valve_active"] = anyValve;
      doc["heat_demand"] = round(heatDemand);
      doc["total_current_ma"] = totalCurrent;
      
      if (configManager.enable_maintenance) {
          doc["maint_day"] = days_of_week[configManager.maint_day];
          doc["maint_hour"] = configManager.maint_hour;
          doc["maint_minute"] = configManager.maint_minute;
          doc["maint_duration"] = configManager.maint_duration;
          doc["maint_active"] = overrides.active(OVR_MAINTENANCE);
      }
      if (configManager.enable_boost) {
          doc["boost_active"] = overrides.active(OVR_BOOST);
          doc["boost_temp"] = configManager.boost_temp;
      }
      if (configManager.enable_vacation) {
          doc["vacation_active"] = overrides.active(OVR_VACATION);
      }
      
      doc["esp_chip_temp"] = round(chip_temperature * 10.0) / 10.0;
      doc["esp_chip_temp_max"] = round(chip_temp_max * 10.0) / 10.0;

      if (info.address != 0) {
          doc["device_name"] = info.deviceName;
          doc["hw_version"] = info.hwVersion;
          doc["sw_version"] = info.swVersion;
          doc["device_address"] = info.address;
          doc["ip_address"] = WiFi.localIP().toString();
      }

      String jsonOutput;
      serializeJson(doc, jsonOutput);
      String attributesTopic = base + "/attributes";
      if (state_changed(attributesTopic.c_str(), jsonOutput.c_str())) {
          // The time is added afterwards, as it would otherwise make every message a new one
          uint32_t compared = text_hash(jsonOutput.c_str());
          char time_buf[32];
          strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", &timeinfo);
          doc["esp_time"] = time_buf;
          jsonOutput = "";
          serializeJson(doc, jsonOutput);
          if (mqtt.publish(attributesTopic.c_str(), jsonOutput.c_str())) remember_state(attributesTopic.c_str(), compared);
      }
  }

  // Publish Last Maintenance Sensor State
  if (configManager.enable_maintenance) {
      String maint_base = "wavin/" + mac + "/master/maintenance";
      publish_state((maint_base + "/last_run").c_str(), configManager.last_maint_str.c_str(), true);
  }

  TelnetStream.println("Status published");
}

String createObjectId(String name) {
    String id = "wavin_" + name;
    // Transliterate Danish characters (UTF-8)
    id.replace("\xC3\xA6", "ae"); // æ
    id.replace("\xC3\x86", "ae"); // Æ
    id.replace("\xC3\xB8", "o");  // ø
    id.replace("\xC3\x98", "o");  // Ø
    id.replace("\xC3\xA5", "a");  // å
    id.replace("\xC3\x85", "a");  // Å
    
    id.toLowerCase();
    id.replace(" ", "_");
    String out = "";
    for(unsigned int i=0; i<id.length(); i++) {
        char c = id.charAt(i);
        if(isAlphaNumeric(c) || c == '_') out += c;
    }
    return out;
}

// A room entity is available when both the gateway and the room's thermostat are
static void add_room_availability(JsonDocument& doc, const String& lwt_topic, const String& base_topic) {
    doc["avty_mode"] = "all";
    JsonArray list = doc.createNestedArray("avty");
    JsonObject gateway = list.createNestedObject();
    gateway["t"] = lwt_topic;
    gateway["pl_avail"] = "Online";
    gateway["pl_not_avail"] = "Offline";
    JsonObject room = list.createNestedObject();
    room["t"] = base_topic + "/availability";
    room["pl_avail"] = "online";
    room["pl_not_avail"] = "offline";
}

// Each room is its own device in Home Assistant, connected through the gateway.
// Unique IDs and default entity IDs do not depend on this, so existing entities are kept.
static void add_room_device(JsonDocument& doc, int channelIndex, const String& device_id, const String& main_device_id) {
    JsonObject device = doc.createNestedObject("dev");
    device["ids"] = device_id;
    device["name"] = String(configManager.room_names[channelIndex]);
    device["mdl"] = "AHC 9000 room " + String(channelIndex + 1);
    device["mf"] = "Wavin";
    device["via_device"] = main_device_id;
}

void publish_discovery() {
  // Entities that Home Assistant is about to create have not seen any earlier message
  settle_start = millis();
  String mac = WiFi.macAddress();
  String cleanMac = mac;
  cleanMac.replace(":", "");
  String lwt_topic = "wavin/" + mac + "/LWT";

  for (int i = 0; i < WAVIN_CHANNELS; i++) {
    // Check if channel is valid (simple check: has target temp)
    WavinChannel data = wavin.getChannelData(i);
    if (!data.hasThermostat) continue;

    String channel = String(i + 1);
    String device_id = "wavin_" + cleanMac + "_ch" + channel;
    String main_device_id = "wavin_" + cleanMac; // The gateway, which the rooms belong to
    String base_topic = "wavin/" + mac + "/" + channel;
    
    // Device Info
    DynamicJsonDocument doc(8192);

    // 1. Climate
    add_room_device(doc, i, device_id, main_device_id);

    doc["name"] = nullptr; // The thermostat is the main entity and is named after the room device
    doc["default_entity_id"] = "climate." + createObjectId(String(configManager.room_names[i]));
    doc["uniq_id"] = device_id + "_climate";
    add_room_availability(doc, lwt_topic, base_topic);
    doc["dev_cla"] = "climate";
    doc["mode_cmd_t"] = base_topic + "/set_mode";
    doc["mode_stat_t"] = base_topic + "/attributes";
    doc["mode_stat_tpl"] = "{{ value_json.mode }}";
    doc["action_topic"] = base_topic + "/attributes";
    doc["action_template"] = "{{ 'heating' if value_json.mode == 'heat' and value_json.target_temp > value_json.current_temp else 'idle' if value_json.mode == 'heat' else 'off' }}";
    
    doc["pr_mode_cmd_t"] = base_topic + "/set_preset";
    doc["pr_mode_stat_t"] = base_topic + "/attributes";
    doc["pr_mode_val_tpl"] = "{{ value_json.preset_mode }}";
    JsonArray presets = doc.createNestedArray("pr_modes");
    presets.add("eco");
    presets.add("comfort");
    presets.add("away");

    doc["json_attr_t"] = base_topic + "/attributes"; // Tie attributes to Climate Entity
    doc["temp_cmd_t"] = base_topic + "/set_temp";
    doc["temp_stat_t"] = base_topic + "/target_temp";
    doc["curr_temp_t"] = base_topic + "/current_temp";
    doc["min_temp"] = 6;
    doc["max_temp"] = 40;
    doc["temp_step"] = 0.5;
    JsonArray modes = doc.createNestedArray("modes");
    modes.add("heat");
    modes.add("off");
    
    String jsonOutput;
    if (doc.overflowed()) {
        TelnetStream.println("ERROR: JSON Discovery payload overflowed! Increase buffer size.");
    }
    serializeJson(doc, jsonOutput);
    
    String topic = String(configManager.mqtt_discovery_prefix) + "/climate/" + device_id + "/config";
    if (mqtt.publish(topic.c_str(), jsonOutput.c_str(), true)) {
        TelnetStream.println("Climate Discovery OK: " + device_id + " (" + String(jsonOutput.length()) + " bytes)");
    } else {
        TelnetStream.println("Climate Discovery FAILED: " + device_id + " (" + String(jsonOutput.length()) + " bytes)");
        TelnetStream.println("Payload: " + jsonOutput); // Print payload to debug
    }
    delay(50); // Give broker a moment

    // 2. Battery
    doc.clear();
    add_room_device(doc, i, device_id, main_device_id);

    doc["name"] = "Battery";
    doc["default_entity_id"] = "sensor." + createObjectId(String(configManager.room_names[i]) + " Battery");
    doc["uniq_id"] = device_id + "_battery";
    add_room_availability(doc, lwt_topic, base_topic);
    doc["dev_cla"] = "battery";
    doc["unit_of_meas"] = "%";
    doc["stat_t"] = base_topic + "/battery";
    doc["ent_cat"] = "diagnostic";
    jsonOutput = "";
    serializeJson(doc, jsonOutput);
    mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/sensor/" + device_id + "_bat/config").c_str(), jsonOutput.c_str(), true);

    // 3. Valve
    doc.clear();
    add_room_device(doc, i, device_id, main_device_id);

    doc["name"] = "Valve";
    doc["default_entity_id"] = "binary_sensor." + createObjectId(String(configManager.room_names[i]) + " Valve");
    doc["uniq_id"] = device_id + "_valve";
    add_room_availability(doc, lwt_topic, base_topic);
    doc["dev_cla"] = "opening";
    doc["stat_t"] = base_topic + "/valve";
    jsonOutput = "";
    serializeJson(doc, jsonOutput);
    mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/binary_sensor/" + device_id + "_valve/config").c_str(), jsonOutput.c_str(), true);

    // 3b. Problem Binary Sensor. Also available when the thermostat is not, as that is one of the problems
    doc.clear();
    add_room_device(doc, i, device_id, main_device_id);

    doc["name"] = "Problem";
    doc["default_entity_id"] = "binary_sensor." + createObjectId(String(configManager.room_names[i]) + " Problem");
    doc["uniq_id"] = device_id + "_problem";
    doc["avty_t"] = lwt_topic;
    doc["pl_avail"] = "Online";
    doc["pl_not_avail"] = "Offline";
    doc["dev_cla"] = "problem";
    doc["stat_t"] = base_topic + "/problem";
    doc["val_tpl"] = "{{ value_json.state }}";
    doc["json_attr_t"] = base_topic + "/problem";
    doc["json_attr_tpl"] = "{{ {'reason': value_json.reason} | tojson }}";
    doc["ent_cat"] = "diagnostic";
    jsonOutput = "";
    serializeJson(doc, jsonOutput);
    mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/binary_sensor/" + device_id + "_problem/config").c_str(), jsonOutput.c_str(), true);

    // 4. Lock Switch
    doc.clear();
    add_room_device(doc, i, device_id, main_device_id);

    doc["name"] = "Lock";
    doc["default_entity_id"] = "switch." + createObjectId(String(configManager.room_names[i]) + " Lock");
    doc["uniq_id"] = device_id + "_lock";
    add_room_availability(doc, lwt_topic, base_topic);
    doc["ic"] = "mdi:lock";
    doc["cmd_t"] = base_topic + "/set_lock";
    doc["stat_t"] = base_topic + "/lock";
    doc["ent_cat"] = "config";
    jsonOutput = "";
    serializeJson(doc, jsonOutput);
    mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/switch/" + device_id + "_lock/config").c_str(), jsonOutput.c_str(), true);

    // 5. Floor Temp Sensor (Optional)
    if (configManager.enable_floor_sensors) {
        doc.clear();
        add_room_device(doc, i, device_id, main_device_id);

        doc["name"] = "Floor Temp";
        doc["default_entity_id"] = "sensor." + createObjectId(String(configManager.room_names[i]) + " Floor Temp");
        doc["uniq_id"] = device_id + "_floor_temp";
        add_room_availability(doc, lwt_topic, base_topic);
        doc["dev_cla"] = "temperature";
        doc["unit_of_meas"] = "°C";
        doc["stat_t"] = base_topic + "/floor_temp";
        jsonOutput = "";
        serializeJson(doc, jsonOutput);
        mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/sensor/" + device_id + "_floor/config").c_str(), jsonOutput.c_str(), true);
    }

    // 6. External Temperature (only for rooms chosen under Settings; an empty config removes it)
    String extTopic = String(configManager.mqtt_discovery_prefix) + "/number/" + device_id + "_external_temp/config";
    if ((configManager.ext_mask >> i) & 1) {
        doc.clear();
        add_room_device(doc, i, device_id, main_device_id);

        doc["name"] = "External Temp";
        doc["default_entity_id"] = "number." + createObjectId(String(configManager.room_names[i]) + " External Temp");
        doc["uniq_id"] = device_id + "_external_temp";
        add_room_availability(doc, lwt_topic, base_topic);
        doc["dev_cla"] = "temperature";
        doc["unit_of_meas"] = "°C";
        doc["cmd_t"] = base_topic + "/set_external_temp";
        doc["stat_t"] = base_topic + "/external_temp";
        doc["min"] = 1; doc["max"] = 44; doc["step"] = 0.1;
        doc["mode"] = "box";
        doc["ent_cat"] = "config";
        jsonOutput = "";
        serializeJson(doc, jsonOutput);
        mqtt.publish(extTopic.c_str(), jsonOutput.c_str(), true);
    } else {
        mqtt.publish(extTopic.c_str(), "", true);
    }
  }

  {
      String device_id = "wavin_" + cleanMac + "_master";
      String base_topic = "wavin/" + mac + "/master";
      
      DynamicJsonDocument doc(8192);
      JsonObject device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      device["name"] = "Wavin AHC 9000 Gateway";
      device["mdl"] = "AHC 9000";
      device["mf"] = "Wavin";
      device["sw"] = wavin.getDeviceInfo().swVersion;
      device["hw"] = wavin.getDeviceInfo().hwVersion;

      doc["name"] = "Master Climate";
      doc["default_entity_id"] = "climate." + createObjectId("Master Climate");
      doc["uniq_id"] = device_id + "_climate";
      doc["avty_t"] = lwt_topic;
      doc["pl_avail"] = "Online";
      doc["pl_not_avail"] = "Offline";
      doc["dev_cla"] = "climate";
      doc["mode_cmd_t"] = base_topic + "/set_mode";
      doc["mode_stat_t"] = base_topic + "/attributes";
      doc["mode_stat_tpl"] = "{{ value_json.mode }}";
      doc["action_topic"] = base_topic + "/attributes";
      doc["action_template"] = "{{ 'heating' if value_json.mode == 'heat' and value_json.target_temp > value_json.current_temp else 'idle' if value_json.mode == 'heat' else 'off' }}";
      
      doc["pr_mode_cmd_t"] = base_topic + "/set_preset";
      doc["pr_mode_stat_t"] = base_topic + "/attributes";
      doc["pr_mode_val_tpl"] = "{{ value_json.preset_mode }}";
      JsonArray presets = doc.createNestedArray("pr_modes");
      presets.add("eco");
      presets.add("comfort");
      presets.add("away");

      doc["json_attr_t"] = base_topic + "/attributes";
      doc["temp_cmd_t"] = base_topic + "/set_temp";
      doc["temp_stat_t"] = base_topic + "/target_temp";
      doc["curr_temp_t"] = base_topic + "/current_temp";
      doc["min_temp"] = 6;
      doc["max_temp"] = 40;
      doc["temp_step"] = 0.5;
      JsonArray modes = doc.createNestedArray("modes");
      modes.add("heat");
      modes.add("off");

      String jsonOutput;
      if (doc.overflowed()) {
          TelnetStream.println("ERROR: Master JSON Discovery payload overflowed!");
      }
      serializeJson(doc, jsonOutput);
      
      String topic = String(configManager.mqtt_discovery_prefix) + "/climate/" + device_id + "/config";
      if (mqtt.publish(topic.c_str(), jsonOutput.c_str(), true)) {
          TelnetStream.println("Master Climate Discovery OK (" + String(jsonOutput.length()) + " bytes)");
      } else {
          TelnetStream.println("Master Climate Discovery FAILED (" + String(jsonOutput.length()) + " bytes)");
          TelnetStream.println("Payload: " + jsonOutput);
      }
      delay(50);

      // Master Holiday Temp
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      device["name"] = "Wavin AHC 9000 Gateway";
      device["mdl"] = "AHC 9000";
      device["mf"] = "Wavin";

      doc["name"] = "Master Holiday Temp";
      doc["default_entity_id"] = "number." + createObjectId("Master Holiday Temp");
      doc["uniq_id"] = device_id + "_holiday_temp";
      doc["ic"] = "mdi:airplane-takeoff";
      doc["cmd_t"] = base_topic + "/set_holiday_temp";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.holiday_temp }}";
      doc["min"] = 6; doc["max"] = 20; doc["step"] = 0.5;
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/number/" + device_id + "_holiday_temp/config").c_str(), jsonOutput.c_str(), true);

      // Master Min Temp
      if (configManager.enable_master_minmax) {
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      device["name"] = "Wavin AHC 9000 Gateway";
      device["mdl"] = "AHC 9000";
      device["mf"] = "Wavin";

      doc["name"] = "Master Min Temp Limit";
      doc["default_entity_id"] = "number." + createObjectId("Master Min Temp Limit");
      doc["uniq_id"] = device_id + "_min_temp";
      doc["ic"] = "mdi:thermometer-chevron-down";
      doc["cmd_t"] = base_topic + "/set_min_temp";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.min_temp }}";
      doc["min"] = 6; doc["max"] = 40; doc["step"] = 0.5;
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/number/" + device_id + "_min_temp/config").c_str(), jsonOutput.c_str(), true);

      // Master Max Temp
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      device["name"] = "Wavin AHC 9000 Gateway";
      device["mdl"] = "AHC 9000";
      device["mf"] = "Wavin";

      doc["name"] = "Master Max Temp Limit";
      doc["default_entity_id"] = "number." + createObjectId("Master Max Temp Limit");
      doc["uniq_id"] = device_id + "_max_temp";
      doc["ic"] = "mdi:thermometer-chevron-up";
      doc["cmd_t"] = base_topic + "/set_max_temp";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.max_temp }}";
      doc["min"] = 6; doc["max"] = 40; doc["step"] = 0.5;
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/number/" + device_id + "_max_temp/config").c_str(), jsonOutput.c_str(), true);
      }

      // Master Alarm Low Temp
      if (configManager.enable_master_alarm) {
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      device["name"] = "Wavin AHC 9000 Gateway";
      device["mdl"] = "AHC 9000";
      device["mf"] = "Wavin";

      doc["name"] = "Master Alarm Low Temp";
      doc["default_entity_id"] = "number." + createObjectId("Master Alarm Low Temp");
      doc["uniq_id"] = device_id + "_alarm_low";
      doc["ic"] = "mdi:thermometer-low";
      doc["cmd_t"] = base_topic + "/set_alarm_low";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.alarm_low }}";
      doc["min"] = -9; doc["max"] = 20; doc["step"] = 0.5;
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/number/" + device_id + "_alarm_low/config").c_str(), jsonOutput.c_str(), true);

      // Master Alarm High Temp
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      device["name"] = "Wavin AHC 9000 Gateway";
      device["mdl"] = "AHC 9000";
      device["mf"] = "Wavin";

      doc["name"] = "Master Alarm High Temp";
      doc["default_entity_id"] = "number." + createObjectId("Master Alarm High Temp");
      doc["uniq_id"] = device_id + "_alarm_high";
      doc["ic"] = "mdi:thermometer-high";
      doc["cmd_t"] = base_topic + "/set_alarm_high";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.alarm_high }}";
      doc["min"] = 30; doc["max"] = 70; doc["step"] = 0.5;
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/number/" + device_id + "_alarm_high/config").c_str(), jsonOutput.c_str(), true);
      }

      // Master Standby Temp
      if (configManager.enable_master_standby) {
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      device["name"] = "Wavin AHC 9000 Gateway";
      device["mdl"] = "AHC 9000";
      device["mf"] = "Wavin";

      doc["name"] = "Master Standby Temp";
      doc["default_entity_id"] = "number." + createObjectId("Master Standby Temp");
      doc["uniq_id"] = device_id + "_standby";
      doc["ic"] = "mdi:thermometer-low";
      doc["cmd_t"] = base_topic + "/set_standby";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.standby }}";
      doc["min"] = 6; doc["max"] = 40; doc["step"] = 0.5;
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/number/" + device_id + "_standby/config").c_str(), jsonOutput.c_str(), true);
      }

      // Master Hysteresis
      if (configManager.enable_master_hysteresis) {
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      device["name"] = "Wavin AHC 9000 Gateway";
      device["mdl"] = "AHC 9000";
      device["mf"] = "Wavin";

      doc["name"] = "Master Hysteresis";
      doc["default_entity_id"] = "number." + createObjectId("Master Hysteresis");
      doc["uniq_id"] = device_id + "_hysteresis";
      doc["ic"] = "mdi:arrow-expand-vertical";
      doc["cmd_t"] = base_topic + "/set_hysteresis";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.hysteresis }}";
      doc["min"] = 0.1; doc["max"] = 1.0; doc["step"] = 0.1;
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/number/" + device_id + "_hysteresis/config").c_str(), jsonOutput.c_str(), true);
      }

      // Master Lock Switch
      if (configManager.enable_master_lock) {
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      device["name"] = "Wavin AHC 9000 Gateway";
      device["mdl"] = "AHC 9000";
      device["mf"] = "Wavin";

      doc["name"] = "Master Lock";
      doc["default_entity_id"] = "switch." + createObjectId("Master Lock");
      doc["uniq_id"] = device_id + "_lock";
      doc["ic"] = "mdi:lock";
      doc["cmd_t"] = base_topic + "/set_lock";
      doc["stat_t"] = base_topic + "/lock";
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/switch/" + device_id + "_lock/config").c_str(), jsonOutput.c_str(), true);
      }
      
      // Master Comfort Temp
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      device["name"] = "Wavin AHC 9000 Gateway";
      device["mdl"] = "AHC 9000";
      device["mf"] = "Wavin";

      doc["name"] = "Master Comfort Temp";
      doc["default_entity_id"] = "number." + createObjectId("Master Comfort Temp");
      doc["uniq_id"] = device_id + "_comfort_temp";
      doc["ic"] = "mdi:sun-thermometer";
      doc["cmd_t"] = base_topic + "/set_master_comfort_temp";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.master_comfort_temp }}";
      doc["min"] = 6; doc["max"] = 40; doc["step"] = 0.5;
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/number/" + device_id + "_comfort_temp/config").c_str(), jsonOutput.c_str(), true);

      // Master Eco Temp
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      device["name"] = "Wavin AHC 9000 Gateway";
      device["mdl"] = "AHC 9000";
      device["mf"] = "Wavin";

      doc["name"] = "Master Eco Temp";
      doc["default_entity_id"] = "number." + createObjectId("Master Eco Temp");
      doc["uniq_id"] = device_id + "_eco_temp";
      doc["ic"] = "mdi:leaf";
      doc["cmd_t"] = base_topic + "/set_master_eco_temp";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.master_eco_temp }}";
      doc["min"] = 6; doc["max"] = 40; doc["step"] = 0.5;
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/number/" + device_id + "_eco_temp/config").c_str(), jsonOutput.c_str(), true);

      // Master Away Temp
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      device["name"] = "Wavin AHC 9000 Gateway";
      device["mdl"] = "AHC 9000";
      device["mf"] = "Wavin";

      doc["name"] = "Master Away Temp";
      doc["default_entity_id"] = "number." + createObjectId("Master Away Temp");
      doc["uniq_id"] = device_id + "_away_temp";
      doc["ic"] = "mdi:airplane";
      doc["cmd_t"] = base_topic + "/set_master_away_temp";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.master_away_temp }}";
      doc["min"] = 6; doc["max"] = 40; doc["step"] = 0.5;
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/number/" + device_id + "_away_temp/config").c_str(), jsonOutput.c_str(), true);

      // --- Maintenance Entities ---
      
      if (configManager.enable_maintenance) {
      // 1. Maintenance Day Select
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      device["name"] = "Wavin AHC 9000 Gateway";
      device["mdl"] = "AHC 9000";
      device["mf"] = "Wavin";

      doc["name"] = "Valve Maintenance Day";
      doc["default_entity_id"] = "select." + createObjectId("Valve Maintenance Day");
      doc["uniq_id"] = device_id + "_maint_day";
      doc["ic"] = "mdi:calendar-clock";
      doc["cmd_t"] = base_topic + "/set_maint_day";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.maint_day }}";
      JsonArray options = doc.createNestedArray("options");
      for(int k=0; k<9; k++) options.add(days_of_week[k]);
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/select/" + device_id + "_maint_day/config").c_str(), jsonOutput.c_str(), true);

      // 2. Maintenance Hour Number
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      
      doc["name"] = "Valve Maintenance Hour";
      doc["default_entity_id"] = "number." + createObjectId("Valve Maintenance Hour");
      doc["uniq_id"] = device_id + "_maint_hour";
      doc["ic"] = "mdi:clock-outline";
      doc["cmd_t"] = base_topic + "/set_maint_hour";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.maint_hour }}";
      doc["min"] = 0; doc["max"] = 23; doc["step"] = 1;
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/number/" + device_id + "_maint_hour/config").c_str(), jsonOutput.c_str(), true);

      // 2b. Maintenance Minute Number
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      
      doc["name"] = "Valve Maintenance Minute";
      doc["default_entity_id"] = "number." + createObjectId("Valve Maintenance Minute");
      doc["uniq_id"] = device_id + "_maint_minute";
      doc["ic"] = "mdi:clock-outline";
      doc["cmd_t"] = base_topic + "/set_maint_minute";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.maint_minute }}";
      doc["min"] = 0; doc["max"] = 59; doc["step"] = 1;
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/number/" + device_id + "_maint_minute/config").c_str(), jsonOutput.c_str(), true);

      // 3. Maintenance Duration Number
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      
      doc["name"] = "Valve Maintenance Duration";
      doc["default_entity_id"] = "number." + createObjectId("Valve Maintenance Duration");
      doc["uniq_id"] = device_id + "_maint_dur";
      doc["ic"] = "mdi:timer-sand";
      doc["cmd_t"] = base_topic + "/set_maint_dur";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.maint_duration }}";
      doc["unit_of_meas"] = "min";
      doc["min"] = 1; doc["max"] = 60; doc["step"] = 1;
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/number/" + device_id + "_maint_dur/config").c_str(), jsonOutput.c_str(), true);

      // 4. Run Maintenance Button
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      
      doc["name"] = "Run Valve Maintenance";
      doc["default_entity_id"] = "button." + createObjectId("Run Valve Maintenance");
      doc["uniq_id"] = device_id + "_run_maint";
      doc["ic"] = "mdi:play-circle-outline";
      doc["cmd_t"] = base_topic + "/run_maint";
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/button/" + device_id + "_run_maint/config").c_str(), jsonOutput.c_str(), true);

      // 5. Last Run Sensor
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      
      doc["name"] = "Last Valve Maintenance";
      doc["default_entity_id"] = "sensor." + createObjectId("Last Valve Maintenance");
      doc["uniq_id"] = device_id + "_last_maint";
      doc["ic"] = "mdi:history";
      doc["stat_t"] = base_topic + "/maintenance/last_run";
      doc["ent_cat"] = "diagnostic";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/sensor/" + device_id + "_last_maint/config").c_str(), jsonOutput.c_str(), true);
      }

      // 6. Boost Button
      if (configManager.enable_boost) {
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      
      doc["name"] = "Boost Heating (1h)";
      doc["default_entity_id"] = "button." + createObjectId("Boost Heating");
      doc["uniq_id"] = device_id + "_boost";
      doc["ic"] = "mdi:fire";
      doc["cmd_t"] = base_topic + "/run_boost";
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/button/" + device_id + "_boost/config").c_str(), jsonOutput.c_str(), true);

      // 6b. Boost Temperature Number
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      
      doc["name"] = "Boost Temperature";
      doc["default_entity_id"] = "number." + createObjectId("Boost Temperature");
      doc["uniq_id"] = device_id + "_boost_temp";
      doc["ic"] = "mdi:thermometer-plus";
      doc["cmd_t"] = base_topic + "/set_boost_temp";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.boost_temp }}";
      doc["min"] = 6; doc["max"] = 40; doc["step"] = 0.5;
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/number/" + device_id + "_boost_temp/config").c_str(), jsonOutput.c_str(), true);
      }

      // 13. Reset Defaults Button
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      
      doc["name"] = "Master Reset Defaults";
      doc["default_entity_id"] = "button." + createObjectId("Master Reset Defaults");
      doc["uniq_id"] = device_id + "_reset_defaults";
      doc["ic"] = "mdi:restore";
      doc["cmd_t"] = base_topic + "/set_defaults";
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/button/" + device_id + "_reset_defaults/config").c_str(), jsonOutput.c_str(), true);

      // 13b. Clear Presets Button (Master rooms only)
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;

      doc["name"] = "Master Clear Presets";
      doc["default_entity_id"] = "button." + createObjectId("Master Clear Presets");
      doc["uniq_id"] = device_id + "_clear_presets";
      doc["ic"] = "mdi:playlist-remove";
      doc["cmd_t"] = base_topic + "/clear_presets";
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/button/" + device_id + "_clear_presets/config").c_str(), jsonOutput.c_str(), true);

      // 14. Heat Demand Sensor
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      
      doc["name"] = "System Heat Demand";
      doc["default_entity_id"] = "sensor." + createObjectId("System Heat Demand");
      doc["uniq_id"] = device_id + "_heat_demand";
      doc["ic"] = "mdi:gauge";
      doc["stat_t"] = base_topic + "/heat_demand";
      doc["unit_of_meas"] = "%";
      doc["ent_cat"] = "diagnostic";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/sensor/" + device_id + "_heat_demand/config").c_str(), jsonOutput.c_str(), true);

      // 15. Total System Current Sensor
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;
      
      doc["name"] = "Total System Current";
      doc["default_entity_id"] = "sensor." + createObjectId("Total System Current");
      doc["uniq_id"] = device_id + "_total_current";
      doc["dev_cla"] = "current";
      doc["unit_of_meas"] = "mA";
      doc["stat_t"] = base_topic + "/total_current";
      doc["ent_cat"] = "diagnostic";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/sensor/" + device_id + "_total_current/config").c_str(), jsonOutput.c_str(), true);

      // 16. ESP32 Chip Temperature Sensor
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;

      doc["name"] = "ESP32 Chip Temperature";
      doc["default_entity_id"] = "sensor." + createObjectId("ESP32 Chip Temperature");
      doc["uniq_id"] = device_id + "_chip_temp";
      doc["dev_cla"] = "temperature";
      doc["unit_of_meas"] = "°C";
      doc["stat_t"] = base_topic + "/attributes";
      doc["val_tpl"] = "{{ value_json.esp_chip_temp }}";
      doc["ent_cat"] = "diagnostic";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/sensor/" + device_id + "_chip_temp/config").c_str(), jsonOutput.c_str(), true);

      // 17. Firmware
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;

      doc["name"] = "Firmware";
      doc["default_entity_id"] = "update." + createObjectId("Firmware");
      doc["uniq_id"] = device_id + "_update";
      doc["avty_t"] = lwt_topic;
      doc["pl_avail"] = "Online";
      doc["pl_not_avail"] = "Offline";
      doc["dev_cla"] = "firmware";
      doc["title"] = "Wavin AHC 9000 Gateway";
      doc["stat_t"] = base_topic + "/firmware";
      doc["cmd_t"] = base_topic + "/install_update";
      doc["pl_inst"] = "INSTALL";
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/update/" + device_id + "_update/config").c_str(), jsonOutput.c_str(), true);

      // 18. Check for Updates
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;

      doc["name"] = "Check for Updates";
      doc["default_entity_id"] = "button." + createObjectId("Check for Updates");
      doc["uniq_id"] = device_id + "_check_update";
      doc["avty_t"] = lwt_topic;
      doc["pl_avail"] = "Online";
      doc["pl_not_avail"] = "Offline";
      doc["ic"] = "mdi:cloud-search-outline";
      doc["cmd_t"] = base_topic + "/check_update";
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/button/" + device_id + "_check_update/config").c_str(), jsonOutput.c_str(), true);

      // 19. Firmware Version
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;

      doc["name"] = "Firmware Version";
      doc["default_entity_id"] = "sensor." + createObjectId("Firmware Version");
      doc["uniq_id"] = device_id + "_firmware_version";
      doc["ic"] = "mdi:chip";
      doc["stat_t"] = base_topic + "/firmware";
      doc["val_tpl"] = "{{ value_json.installed_version }}";
      doc["ent_cat"] = "diagnostic";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/sensor/" + device_id + "_firmware_version/config").c_str(), jsonOutput.c_str(), true);

      // 20. Controller Firmware
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;

      doc["name"] = "Controller Firmware";
      doc["default_entity_id"] = "sensor." + createObjectId("Controller Firmware");
      doc["uniq_id"] = device_id + "_controller_firmware";
      doc["ic"] = "mdi:chip";
      doc["stat_t"] = base_topic + "/controller_firmware";
      doc["ent_cat"] = "diagnostic";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/sensor/" + device_id + "_controller_firmware/config").c_str(), jsonOutput.c_str(), true);

      // 21. Update Status
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;

      doc["name"] = "Update Status";
      doc["default_entity_id"] = "sensor." + createObjectId("Update Status");
      doc["uniq_id"] = device_id + "_update_status";
      doc["ic"] = "mdi:cloud-check-outline";
      doc["stat_t"] = base_topic + "/update_status";
      doc["ent_cat"] = "diagnostic";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/sensor/" + device_id + "_update_status/config").c_str(), jsonOutput.c_str(), true);

      // 22. Restart Gateway
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;

      doc["name"] = "Restart Gateway";
      doc["default_entity_id"] = "button." + createObjectId("Restart Gateway");
      doc["uniq_id"] = device_id + "_restart";
      doc["avty_t"] = lwt_topic;
      doc["pl_avail"] = "Online";
      doc["pl_not_avail"] = "Offline";
      doc["dev_cla"] = "restart";
      doc["cmd_t"] = base_topic + "/restart";
      doc["ent_cat"] = "config";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/button/" + device_id + "_restart/config").c_str(), jsonOutput.c_str(), true);

      // 23. Last Restart
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;

      doc["name"] = "Last Restart";
      doc["default_entity_id"] = "sensor." + createObjectId("Last Restart");
      doc["uniq_id"] = device_id + "_last_restart";
      doc["dev_cla"] = "timestamp";
      doc["stat_t"] = base_topic + "/last_restart";
      doc["ent_cat"] = "diagnostic";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/sensor/" + device_id + "_last_restart/config").c_str(), jsonOutput.c_str(), true);

      // 24. Restart Reason
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;

      doc["name"] = "Restart Reason";
      doc["default_entity_id"] = "sensor." + createObjectId("Restart Reason");
      doc["uniq_id"] = device_id + "_restart_reason";
      doc["ic"] = "mdi:restart-alert";
      doc["stat_t"] = base_topic + "/restart_reason";
      doc["ent_cat"] = "diagnostic";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/sensor/" + device_id + "_restart_reason/config").c_str(), jsonOutput.c_str(), true);

      // 25. WiFi Signal
      doc.clear();
      device = doc.createNestedObject("dev");
      device["ids"] = "wavin_" + cleanMac;

      doc["name"] = "WiFi Signal";
      doc["default_entity_id"] = "sensor." + createObjectId("WiFi Signal");
      doc["uniq_id"] = device_id + "_wifi_signal";
      doc["avty_t"] = lwt_topic;
      doc["pl_avail"] = "Online";
      doc["pl_not_avail"] = "Offline";
      doc["dev_cla"] = "signal_strength";
      doc["stat_cla"] = "measurement";
      doc["unit_of_meas"] = "dBm";
      doc["stat_t"] = base_topic + "/wifi_signal";
      doc["ent_cat"] = "diagnostic";
      jsonOutput = "";
      serializeJson(doc, jsonOutput);
      mqtt.publish((String(configManager.mqtt_discovery_prefix) + "/sensor/" + device_id + "_wifi_signal/config").c_str(), jsonOutput.c_str(), true);
  } // End of master entity scope
}

void update_chip_temperature() {
    // temperatureRead() already returns degrees Celsius
    float temp = temperatureRead();
    if (isnan(temp)) return;
    chip_temperature = temp;

    if (chip_temperature > chip_temp_max) {
        chip_temp_max = chip_temperature;
    }

    if (chip_temperature > CHIP_TEMP_CRIT_THRESHOLD) {
        TelnetStream.printf("ALERT: ESP32 chip temperature CRITICAL: %.1f C\n", chip_temperature);
    } else if (chip_temperature > CHIP_TEMP_WARN_THRESHOLD) {
        TelnetStream.printf("WARNING: ESP32 chip temperature elevated: %.1f C\n", chip_temperature);
    }
}

void publish_telemetry() {
    String mac = WiFi.macAddress();
    String topic = "wavin/" + mac + "/tele";
    
    DynamicJsonDocument doc(1024);
    
    time_t now = time(nullptr);
    struct tm timeinfo;
    localtime_r(&now, &timeinfo);
    char timeStr[32];
    strftime(timeStr, sizeof(timeStr), "%Y-%m-%dT%H:%M:%S", &timeinfo);
    doc["Time"] = timeStr;
    
    long uptime = millis() / 1000;
    int d = uptime / 86400;
    int h = (uptime % 86400) / 3600;
    int m = (uptime % 3600) / 60;
    int s = uptime % 60;
    char uptimeStr[32];
    sprintf(uptimeStr, "%dT%02d:%02d:%02d", d, h, m, s);
    doc["Uptime"] = uptimeStr;
    doc["UptimeSec"] = uptime;
    doc["Heap"] = ESP.getFreeHeap() / 1024;
    doc["ChipTemp"] = round(chip_temperature * 10.0) / 10.0;
    doc["ChipTempMax"] = round(chip_temp_max * 10.0) / 10.0;
    doc["MqttCount"] = mqtt_reconnect_count;
    doc["POWER"] = "ON";
    
    JsonObject wifi = doc.createNestedObject("Wifi");
    wifi["AP"] = 1;
    wifi["SSID"] = WiFi.SSID();
    wifi["BSSId"] = WiFi.BSSIDstr();
    wifi["Channel"] = WiFi.channel();
    int rssi = WiFi.RSSI();
    wifi["RSSI"] = (rssi <= -100) ? 0 : (rssi >= -50) ? 100 : 2 * (rssi + 100);
    wifi["Signal"] = rssi;
    
    const char* hostname = WiFi.getHostname();
    doc["Hostname"] = (hostname && strlen(hostname) > 0) ? hostname : "WavinGateway";
    doc["IPAddress"] = WiFi.localIP().toString();
    
    String jsonOutput;
    serializeJson(doc, jsonOutput);
    mqtt.publish(topic.c_str(), jsonOutput.c_str());
}

void check_maintenance() {
    // Check Stop Condition first: it only needs millis(), not a synced clock
    if (overrides.active(OVR_MAINTENANCE) &&
        millis() - maint_start_millis > (configManager.maint_duration * 60000UL)) {
        stop_maintenance();
    }

    if (!clock_synced || !wavin.isInitialized()) return;
    
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);

    // Debug logging every minute to help troubleshoot scheduling
    static int last_debug_min = -1;
    if (t.tm_min != last_debug_min) {
        last_debug_min = t.tm_min;
        TelnetStream.printf("Maint Check: Now=%02d:%02d Day=%d | Cfg: Day=%d Time=%02d:%02d | LastTrig=%d Active=%d\n", 
            t.tm_hour, t.tm_min, t.tm_wday, configManager.maint_day, configManager.maint_hour, configManager.maint_minute, last_maint_day_triggered, overrides.active(OVR_MAINTENANCE));
    }

    // Check Start Condition (Day match, Hour match, Minute 0, Not already run today)
    if (!overrides.active(OVR_MAINTENANCE) && configManager.maint_day < 8) {
        bool day_match = (configManager.maint_day == 7) || (t.tm_wday == configManager.maint_day);
        if (day_match && t.tm_hour == configManager.maint_hour && t.tm_min == configManager.maint_minute && last_maint_day_triggered != t.tm_yday) {
            start_maintenance();
            last_maint_day_triggered = t.tm_yday;
        }
    }
}

void start_maintenance() {
    if (overrides.active(OVR_MAINTENANCE)) return;
    TelnetStream.println("Starting Valve Maintenance (40C)...");
    maint_start_millis = millis();
    if (!overrides.start(OVR_MAINTENANCE, configManager.maint_mask, 40.0)) {
        TelnetStream.println("Valve Maintenance not started: no rooms available");
    }
    publish_status();
}

void update_status_led() {
    #ifdef STATUS_LED_PIN
    static unsigned long lastLedUpdate = 0;
    static int ledState = 0; 
    unsigned long now = millis();

    if (!mqtt.connected()) {
        // Slow Blink (0.5Hz) if WiFi connected but MQTT lost
        if (now - lastLedUpdate > 1000) {
            lastLedUpdate = now;
            digitalWrite(STATUS_LED_PIN, !digitalRead(STATUS_LED_PIN));
        }
    } else {
        // Heartbeat Pattern: ON(50ms) - OFF(150ms) - ON(50ms) - OFF(2000ms)
        long interval = 0;
        switch(ledState) {
            case 0: interval = 50; break;   // First Pulse
            case 1: interval = 150; break;  // Gap
            case 2: interval = 50; break;   // Second Pulse
            case 3: interval = 2000; break; // Rest
        }
        
        if (now - lastLedUpdate > interval) {
            lastLedUpdate = now;
            ledState++;
            if (ledState > 3) ledState = 0;
            
            // Set LED based on new state (Active HIGH assumed)
            bool on = (ledState == 0 || ledState == 2);
            digitalWrite(STATUS_LED_PIN, on ? HIGH : LOW);
        }
    }
    #endif
}

void stop_maintenance() {
    if (!overrides.active(OVR_MAINTENANCE)) return;
    TelnetStream.println("Stopping Valve Maintenance...");
    overrides.stop(OVR_MAINTENANCE);
    
    // Update Last Run String
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &t);
    configManager.last_maint_str = String(buf);
    configManager.saveRuntimeSettings();
    
    publish_status();
}

void check_boost() {
    // 1 Hour Duration (3600000 ms)
    if (overrides.active(OVR_BOOST) && millis() - boost_start_millis > 3600000UL) stop_boost();
}

void start_boost() {
    if (overrides.active(OVR_VACATION)) {
        TelnetStream.println("Cannot start Boost: Vacation Mode is active");
        return;
    }
    if (overrides.active(OVR_BOOST)) return;
    TelnetStream.printf("Starting Boost (%.1fC)...\n", configManager.boost_temp);
    boost_start_millis = millis();
    if (!overrides.start(OVR_BOOST, configManager.boost_mask, configManager.boost_temp)) {
        TelnetStream.println("Boost not started: no rooms available");
    }
    publish_status();
}

void stop_boost() {
    if (!overrides.active(OVR_BOOST)) return;
    TelnetStream.println("Stopping Boost...");
    overrides.stop(OVR_BOOST);
    publish_status();
}

void start_vacation() {
    if (overrides.active(OVR_VACATION)) return;
    if (overrides.active(OVR_BOOST)) stop_boost();
    TelnetStream.printf("Starting Vacation Mode (%.1fC)...\n", configManager.master_away_temp);
    if (!overrides.start(OVR_VACATION, configManager.vacation_mask, configManager.master_away_temp)) {
        TelnetStream.println("Vacation Mode not started: no rooms available");
    }
    publish_status();
}

void stop_vacation() {
    if (!overrides.active(OVR_VACATION)) return;
    TelnetStream.println("Stopping Vacation Mode...");
    overrides.stop(OVR_VACATION);
    publish_status();
}
