# Wavin AHC 9000 MQTT Gateway

**Developed by Jacob J. Scherrebeck**

This project connects your **Wavin AHC 9000** underfloor heating controller to **Home Assistant** via MQTT. It runs on an ESP32 and provides full control over your heating system, including advanced features like Boost, Vacation Mode, and Valve Maintenance.

## Features

### 🏠 Smart Home Integration
*   **Home Assistant Auto Discovery**: No YAML configuration needed. Devices appear automatically.
*   **Full Room Control**: View current temperature, set target temperature, and monitor battery levels for every room.
*   **Danish Language Support**: Correctly handles room names with Æ, Ø, Å.
*   **Telemetry**: Reports system health (Uptime, RSSI, IP, Heap) via MQTT in Tasmota-compatible format.

### 🚀 Advanced Features
*   **Boost Mode**: Quickly heat up the house (Rooms 2-16) to a configurable temperature (default 24°C) for 1 hour. Great for chilly mornings.
 *   **Vacation Mode**: Set the entire house to a low temperature (e.g., 15°C) using the "Away" preset.
*   **Valve Maintenance**: Automatically exercises the valves (opens them fully) once a week to prevent them from seizing up during summer.
*   **Granular Control**: Define exactly which rooms participate in Boost, Vacation, Maintenance, and Master Lock using flexible masks (e.g., "1, 2, 5-10").
*   **Power Monitoring**: Real-time monitoring of current draw (mA) for individual valves and the total system to detect faulty actuators.
*   **Master Limits**: Set global Minimum/Maximum temperature limits and Alarm thresholds for all rooms.
*   **Status LED**: Visual feedback on the device for WiFi/MQTT connection status.

### ⚙️ System Management
*   **Web Interface**: Built-in dashboard to view system status, signal strength, and perform OTA firmware updates.
*   **System Info**: Detailed view of network, MQTT, and hardware status.
*   **Easy Setup**: Connect to the "WavinGateway_Setup" WiFi network to configure MQTT and Room Names from your phone.
*   **Master Control**: A virtual "Master" thermostat to control global settings for the whole house.

## Hardware Required

1.  **ESP32 Development Board** (e.g., ESP32 Pico Kit, NodeMCU, Wemos D1 Mini ESP32).
2.  **RS485 to TTL Module** (Must be 3.3V compatible).

> **Tip:** A custom ESP32 Modbus Module designed specifically for this purpose is available from **Mogens Groth Nicolaisen**. It integrates the ESP32 and RS485 on a single board. Check it out here: [ESP32_Modbus_Module](https://github.com/nic6911/ESP32_Modbus_Module).

### Wiring

The project supports two hardware revisions. Please use the wiring diagram that matches your board.

#### Rev. 1 Board (ESP32-Pico)

| ESP32 Pin | RS485 Module | Description |
|-----------|--------------|-------------|
| **GPIO 13** | **RO** (RX) | Receive Data from Wavin |
| **GPIO 14** | **DI** (TX) | Transmit Data to Wavin |
| **GPIO 26** | **DE** & **RE** | Flow Control (Connect both pins to GPIO 26) |
| **3.3V**    | **VCC**     | Power (Do not use 5V) |
| **GND**     | **GND**     | Ground |

#### Rev. 2 Board (ESP32-C3)

This board does not have a status LED.

| ESP32 Pin | RS485 Module | Description |
|-----------|--------------|-------------|
| **GPIO 20** | **RO** (RX) | Receive Data from Wavin |
| **GPIO 21** | **DI** (TX) | Transmit Data to Wavin |
| **GPIO 3** | **DE** & **RE** | Flow Control |
| **3.3V**    | **VCC**     | Power |
| **GND**     | **GND**     | Ground |

*Note: Connect the RS485 module's A and B terminals to the Wavin AHC 9000 bus terminals.*

## Installation

1.  Open the project in **PlatformIO** (VS Code).
2.  Connect your ESP32 via USB.
3.  Upload the firmware.

## Setup & Configuration

### 1. First Boot
When powered on for the first time, the ESP32 will create a WiFi Hotspot named **`WavinGateway_Setup`**.

1.  Connect to this network with your phone or laptop.
2.  A configuration page should open automatically (if not, visit `192.168.4.1`).
3.  **Configure:**
    *   **WiFi**: Select your home network and enter the password.
    *   **MQTT**: Enter your Broker IP, Username, and Password.
    *   **Master Features**: Select which global controls to expose (Alarms, Hysteresis, Lock, Min/Max Limits).
    *   **Room Masks**: Define which rooms belong to specific features (e.g., "1-16" for Vacation, "2-16" for Boost).
    *   **Room Names**: Rename the channels (e.g., "Stue", "Køkken"). Default Danish names are pre-filled.
4.  Click **Save**. The device will reboot and connect.

> **Note on Masks:** You can enter ranges (`2-16`) or comma-separated lists (`1, 5, 7`) to define exactly which rooms are affected by specific features.

### 2. Home Assistant
Go to **Settings > Devices & Services > MQTT**. You will see a new device: **Wavin AHC 9000 Gateway**. Each room appears as its own device, connected through the gateway, so you can place the whole room in an area at once.

Inside, you will find:
*   **Climate Entities**: One for each active room.
*   **Sensors**: Battery levels, Valve status (Open/Closed), and Total System Current.
*   **Room problems**: A "Problem" sensor for each room, which turns on if the thermostat is lost, the target is left at 30 °C or more, the valve actuator draws no current, or the room does not get warmer although the valve has been open for a day. The attribute `reason` tells which one. A valve that is stuck mechanically still draws current, so it is only found by the temperature.
*   **Gateway**: Restart button, last restart and its reason, and WiFi signal. The gateway restarts by itself if it stops or loses WiFi for a long time.
*   **Firmware**: Versions of the gateway and the AHC 9000, a "Check for Updates" button and an update entity that installs new releases from GitHub. The gateway looks for a new release once a day, but only installs it when you press Install.
*   **Master Control**: A dedicated "Master Climate" entity and configuration controls for global settings.

#### Upgrading to 2.7 from an earlier version
From 2.7.0 each room is its own device, and the thermostat takes its name from that device. Entity IDs and history are kept. If you had placed the thermostats in areas yourself, do this once for each room:

1.  Open the room device under **Settings > Devices & Services > MQTT** and set its **area**.
2.  Open the settings of the room's **thermostat entity** and remove its own area, so it follows the device.
3.  If you use Google Assistant, say "Hey Google, sync my devices" to update the names.

Without step 2, recent Home Assistant versions (seen in 2026.12) show the repair "Entity ... has an area but no name of its own". The thermostat then has an empty name in voice assistants, which may make the Google Assistant sync fail.

## Web Interface

You can access the gateway's dashboard by visiting its IP address in a browser.

*   **Dashboard**: View Uptime, WiFi Signal (RSSI), MQTT Status, and System Time.
*   **Firmware Update**: Upload a `.bin` file to update the device over-the-air (OTA).
*   **Check for Updates**: One-click check against GitHub releases to download and install the latest firmware. A new release is published automatically when `FIRMWARE_VERSION` in `src/AppConfig.h` is raised on `main`.
*   **Settings**: Turn on login (user name `admin`) and choose rooms with external sensors. The connection is not encrypted, so use a password that you do not use elsewhere.
*   **Debug**: Toggle Telnet logging on/off to save resources when not debugging.
*   **System Control**: Reboot or Factory Reset the device.

## Status LED
If your board has a status LED (defaulting to GPIO 33 on the Rev. 1 board), it will indicate the following:
*   **Fast Blink (10Hz)**: AP Mode (Configuration Portal active).
*   **Medium Blink (2Hz)**: Connecting to WiFi.
*   **Slow Blink (0.5Hz)**: WiFi Connected, but MQTT disconnected.
*   **Heartbeat (Double Pulse)**: Normal Operation (WiFi & MQTT Connected).

*Note: This feature is automatically disabled when compiling for boards without an LED, like the Rev. 2 hardware.*

## Advanced Features

### 🎛️ Master Control
The **Master Climate** entity allows you to control multiple rooms at once.
*   **Target Temp**: Sets the setpoint for all "Master Rooms".
*   **Min/Max Limits**: Restricts the temperature range users can set on physical thermostats.
*   **Alarms**: Sets High/Low temperature alarm thresholds.
*   **Lock**: Blocks changes and the menu on the thermostats (CTRL LOCK + INT LOCK, configurable via "Lock Rooms Mask").

### 🌡️ Boost Mode
*   **What it does**: Sets selected rooms to a high temperature (configurable, default 24°C) for 1 hour.
*   **How to use**: Press the "Boost Heating" button in Home Assistant.
*   **Configuration**: Use the "Boost Rooms" mask in setup to exclude specific rooms (e.g., bedroom or workshop).

### 🌿 Comfort / Eco / Away Presets (implemented on the ESP32)
*   Presets are **setpoints stored on the ESP32** (`Master Eco Temp`, `Master Comfort Temp`, `Master Away Temp` number entities). Selecting a preset only writes the thermostat's normal setpoint register; the controller's own Eco/Comfort/Holiday mode bits and temperature registers are intentionally **not used**.
*   **Why**: the room thermostats only support heat/off, and the controller reverted Eco/Comfort mode bits within one scan.
*   The active preset is tracked per room on the ESP32 (and survives reboots). Changing a preset temperature updates the setpoint of rooms where that preset is active. If the setpoint is changed manually (thermostat or app) the preset is cleared and the room shows plain "heat"; selecting "none" restores the last manual setpoint.

*   The **Master Clear Presets** button ends the preset on all Master rooms. Rooms that are off stay off, and vacation keeps running.

### ⏻ Turning a room off
*   "Off" holds the room at the standby temperature (`Master Standby Temp`), which the wall thermostat shows as its setpoint. The old setpoint is remembered for when it is turned on again. Changing the setpoint on the wall thermostat turns the room on.
*   The controller's own standby mode is not used, because the system drops it again within seconds.

### 🌡️ External room sensors
*   Choose the rooms under **Settings** in the web interface, e.g. `2, 5-7`. Each room gets an **External Temp** number entity in Home Assistant. No rooms are chosen by default.
*   Send the temperature with an automation, at least every 30 minutes:

```yaml
triggers:
  - trigger: time_pattern
    minutes: "/5"
conditions:
  - condition: numeric_state
    entity_id: sensor.my_room_temperature
    above: 1
    below: 44
actions:
  - action: number.set_value
    target:
      entity_id: number.wavin_my_room_external_temp
    data:
      value: "{{ states('sensor.my_room_temperature') | float | round(1) }}"
```

*   The controller still regulates. The gateway moves the setpoint it writes by the difference between the wall thermostat and the sensor (at most 3 °C), so the wall thermostat may show another setpoint than Home Assistant.
*   The correction is written at most once per hour, because setpoints are kept in the controller's memory. After 30 minutes without a value the room follows the wall thermostat again.

### ✈️ Vacation Mode
*   **How to use**: Select the **"Away"** preset on the **Master Climate** entity in Home Assistant.
*   **Effect**: Sets all configured rooms to the "Master Away Temp" (default 16°C, stored on the ESP32).
*   **Configuration**: Use the "Vacation Rooms" mask in setup to define which rooms are affected.

### 🔁 How Boost, Vacation and Valve Maintenance interact
*   If several cover the same room, the priority is maintenance, then boost, then vacation. When one ends, the room goes to the next, and finally back to your own setpoint, preset and on/off state.
*   Setting a temperature, mode or preset on a room from Home Assistant takes that room out of them. Doing so on the Master entity ends vacation. Changes made on the wall thermostat are overwritten when boost, vacation or maintenance ends.
*   After a reboot, vacation continues, while boost and maintenance end and the rooms are restored.

### 🔧 Valve Maintenance
*   **What it does**: Prevents valves from getting stuck by opening them fully for a short period.
*   **Default**: Runs every Sunday at 03:00 AM for 15 minutes.
*   **Config**: You can change the Day, Time, and Duration in Home Assistant.

## Troubleshooting

**Q: Comfort/Eco preset shows "heat" again after a short while?**
A: Presets are ESP32-side setpoints. The preset is cleared when the setpoint read back from the controller no longer matches the preset temperature (e.g. it was changed on the thermostat or the preset temperature differs). Enable Telnet debugging (`nc <gateway-ip> 23`) and look for `preset '...' cleared` lines and `mode reg 0x07` (raw mode register: `sched` is bit 3, `floorEna` is bit 14).

**Q: I don't see all my rooms?**
A: The gateway only creates entities for channels that have a thermostat connected. Check your wiring or perform a new scan by rebooting the ESP32.

**Q: The Web UI is slow.**
A: The gateway prioritizes Modbus communication to ensure heating control is reliable. A slight delay in the Web UI is normal while it scans the Wavin controller.

**Q: How do I reset the WiFi settings?**
A: You can either:
1.  Use the "Factory Reset" button in the Web UI.
2.  Hold the **BOOT** button on the ESP32 for 3 seconds during startup.

**Q: Debugging?**
A: Connect via USB and use a Serial Monitor (115200 baud) or connect via Telnet to the device's IP to see live logs.

## License

MIT License