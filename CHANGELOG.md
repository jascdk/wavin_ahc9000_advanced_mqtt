# Changelog

## [2.10.0]

- **Problem sensor for each room**, with the cause in the attribute `reason`:
  - "No contact with the thermostat" for 15 minutes.
  - "The target temperature is unusually high": 30 °C or more for 15 minutes, not counting boost and valve maintenance.
  - "The valve draws no current": the output has been on for 15 minutes, but the actuator draws less than 4 mA. It is then defective or disconnected.
  - "The room does not get warmer": the valve has been open for 24 hours, the room is at least 2.5 °C below the target and is no warmer than a day ago.
- The limits were tested on a month of data from ten rooms without false alarms. The time starts again when the gateway restarts.
- **Safer return from valve maintenance, boost and vacation**: the gateway now reads the setpoint for a minute after writing it back, and writes it again if the room is still at the temporary temperature. The room's own setpoint stays stored until then. With version 2.4 and older a room could be left at 40 °C if a single write was lost.

## [2.9.0]

- **Automatic restart**: the gateway restarts by itself if its program stops for 2 minutes, or after 30 minutes without WiFi (it first tries to reconnect every minute). Interrupted boost or maintenance is rolled back at start, as before.
- **Fixed**: a gateway that started before the router, e.g. after a power cut, stayed in setup mode until it was restarted by hand. It now tries the known WiFi again after 3 minutes.
- New entities: "Restart Gateway" button and "Last Restart", "Restart Reason" and "WiFi Signal" sensors.

## [2.8.0]

- **Firmware updates from Home Assistant**: a "Firmware" update entity shows the installed and the latest version and installs a new release with progress. A "Check for Updates" button asks GitHub right away; otherwise the gateway asks 2 minutes after start and then once a day. Nothing is installed unless you ask for it.
- New diagnostic sensors: "Firmware Version" (the gateway), "Controller Firmware" (the AHC 9000 itself) and "Update Status" (result and time of the latest check).
- The web interface and Home Assistant share the same update code.

## [2.7.1]

- State messages are only sent when something has changed, instead of about nine per room on every scan. All values are still sent every 10 minutes, after a reconnect and when Home Assistant starts. Small changes in signal strength (under 5 dB) and current (under 3 mA per room) are ignored. This also saves many rows in the Home Assistant database. `esp_time` in the Master attributes is the time of the last message.

## [2.7.0]

- Each room is now its own device in Home Assistant with thermostat, battery, valve and lock, connected through the gateway device. Entity IDs, unique IDs and history are kept, but display names get shorter ("Living Room" instead of "Wavin AHC 9000 Gateway Living Room"). Room devices start without an area. Older Home Assistant versions may need a reload of the MQTT integration before the entities move.
- **When upgrading from 2.6.x or earlier:** if you had placed a room's thermostat in an area, move that area to the new room device and remove it from the thermostat itself. See "Upgrading to 2.7" in the README.

## [2.6.1]

- "Off" is held by the setpoint alone, as in 2.5.1. Tests on a real AHC 9000 showed that the controller's own standby mode is dropped within seconds with the whole-register write as well, and repeating it only makes the thermostat switch back and forth. The attributes `native_standby` and `standby_retries` are gone.

## [2.6.0]

- **Off** uses the controller's own standby mode again, now written as a whole register (0x44) instead of with the masked write (0x45). If the standby mode is dropped, it is requested again up to 3 times, and the setpoint keeps the room at the standby temperature in any case. The attributes `native_standby` and `standby_retries` show what happens.
- **External room sensors** (off by default): chosen rooms can follow a temperature sent from Home Assistant instead of the wall thermostat. At most one correction per hour and 3 °C, and back to the wall thermostat after 30 minutes without a value.
- **Login** for the web interface (user `admin`, password chosen under Settings), also used for ArduinoOTA. Forms submitted from other web sites are refused. The backup only contains the MQTT password when login is on.
- Rooms are shown as unavailable when the thermostat is lost or the room cannot be read for a minute.
- Lost or damaged Modbus answers are tried once more, and a scan is skipped when the controller does not answer at all, so the gateway stays responsive.
- The lock is also written as a whole register.

## [2.5.2]

- "Check for Updates" reads the GitHub answer as HTTP/1.0, so a chunked answer cannot break the version check, uses 15 second timeouts (they were set to 15000 seconds), and only installs firmware from this project's own releases.
- Releases are now built and published automatically when `FIRMWARE_VERSION` in `src/AppConfig.h` is raised on `main`. The release tag always matches the version in the firmware. Pull requests are test-built.

## [2.5.1]

- "Off" is now implemented on the ESP32: the setpoint is held at the standby temperature and the old setpoint is restored when the room is turned on. The controller's own standby mode was dropped again within one scan. The state survives reboots; changing the setpoint on the thermostat turns the room on again.
- Setting a temperature on a room that is off now stores it for the next time the room is turned on, instead of changing the standby temperature.
- Added a "Master Clear Presets" button that ends Eco/Comfort/Away on the Master rooms.

## [2.5.0]

- Fixed `setMode()` clearing bit 14 (FLOOR ENA) in register 0x07, which turned off floor sensing. Only MODE and SCHED ENA (bits 0-3) are changed now.
- Valve maintenance, boost and vacation now share one saved state per room (`OverrideManager`), stored in flash. Maintenance no longer ends vacation, rooms that are off keep their setpoint and stay off, overlapping boost/maintenance no longer leaves rooms at 40°C, and interrupted maintenance or boost is rolled back after a reboot. Failed writes are retried.
- Lock now sets CTRL LOCK (bit 10) as well as INT LOCK (bit 11); the reported state follows CTRL LOCK.
- Maintenance schedule, boost temperature and last maintenance run are now actually stored when changed over MQTT.
- Fixed the ESP32 chip temperature being converted from Fahrenheit twice, and the floor temperature sensor never receiving a value.
- The controller's built-in valve exercise registers are read and shown under System Information (read only).
- Comfort / Eco / Away presets are now implemented purely on the ESP32 as setpoints. Applying a preset only writes the thermostat setpoint (register 0x02/0x00); the controller's own Eco/Comfort mode bits (register 0x07) are intentionally no longer written because the thermostats only support heat/off and the controller reverted them within one scan. The active preset is tracked per room (persisted across reboots), cleared when the setpoint no longer matches, and the previous manual setpoint is restored when leaving a preset. Added a `Master Away Temp` number entity (`set_master_away_temp`; `set_holiday_temp` is kept as an alias and now also sets this ESP32-side value). Fixed the scan log to print schedule bit 14 and removed the false "mode X -> Y" revert logging.
- Added a `firmware_version` field (sourced from `FIRMWARE_VERSION` in `src/AppConfig.h`) to the MQTT `attributes` payloads for both room channels and the master climate entity, so consumers like Home Assistant can read the ESP gateway firmware version.
- Made GitHub-based OTA updates more robust: `handleGitHubUpdate()` now retries failed downloads (up to 3 attempts with backoff), re-arms certificate/timeout handling on the `objects.githubusercontent.com` redirect on each attempt, and reports real success/failure status back to the web UI via a new `/ota_status` endpoint instead of silently leaving the user on "Updating...".

## [2.3.0] - 2026-09-02

- Aligned C3 Rev. 2 wiring and UART diagnostics with the supported hardware.
- Removed the hardcoded Pico OTA IP and `espota` upload configuration.
- Pinned `TelnetStream` to version `1.3.0`.
- Pointed GitHub release checks to `jascdk/wavin_ahc9000_advanced_mqtt`.
- Documented the bundled Wavin controller update files and clarified that they are not ESP32 gateway firmware.
