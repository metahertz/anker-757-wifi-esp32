# Anker 757 PowerHouse ESP32 monitor

Remote monitoring for the Anker 757 PowerHouse (1229 Wh) portable power station, using an ESP32-S3 connected to an unused header inside the unit. The station's main controller prints a plain-text battery management log on that header. The ESP32 reads it, shows it on a local web dashboard, and publishes it to Home Assistant over MQTT.

> **Warning:** opening the unit voids the warranty and exposes a large lithium battery pack and mains-voltage inverter circuitry. Unplug AC input and all loads, switch the unit off, and work carefully. You do this at your own risk.

![The web dashboard](docs/images/15-web-dashboard.png)

*The local dashboard at `http://anker757.local/`, showing the decoded battery, status flags, inverter, events and temperatures (firmware v1.3.0).*

## What you get

Full remote **monitoring** with no changes to the station, plus optional remote **control** once the station's controller firmware is patched. The custom firmware, the exact differences, dependencies and flashing steps are documented in **[CUSTOM-FIRMWARE.md](CUSTOM-FIRMWARE.md)**.

### Without firmware changes (monitoring only)

Add the ESP32 to the UART header and read the controller's telemetry. The ESP32 never drives the station's RX line, so the station runs exactly as shipped:

- Battery %, remaining and full capacity (mAh and Wh), pack voltage, current, power, time to empty or full.
- Cell temperatures (9 NTC sensors), MOSFET temperature, highest and lowest cell voltage.
- Decoded system status flags: eco mode, AC output (actual vs requested), 12 V car output, USB-A and USB-C outputs, DC/solar input, AC charging, LCD on, LED light-bar mode, battery full, and per-channel NTC over-temperature (OTP) flags.
- Raw BMS state of charge alongside the LCD percentage, and the auto-standby countdown.
- Inverter temperatures and status codes, the last event and the last error, with a log of the last 10 errors.
- A web dashboard at `http://anker757.local/`, a JSON endpoint at `/api/state`, and firmware updates over Wi-Fi.
- Home Assistant MQTT auto-discovery, with everything grouped under one device, "Anker 757 PowerHouse".

### With firmware changes (monitoring + control)

Patch the station's STM32 controller over SWD — see **[CUSTOM-FIRMWARE.md](CUSTOM-FIRMWARE.md)** — to add a command parser, and the ESP32 can drive the station as well as read it:

- Toggle **AC output** on/off.
- Toggle the **LCD**.
- Cycle the **LED light bar**, and trigger the **SOS** pattern.
- Turn **Eco mode** on and off.
- **Ping** the controller as a health check (replies `RX_OK`).
- Exposed three ways: buttons and toggles on the web dashboard, an HTTP API (`POST /api/control?cmd=…`), and Home Assistant switches (AC, Eco) and buttons (LCD, LED, SOS, ping) over MQTT.
- Not available on this unit: the 12 V car output command (hardware fault) and AC output frequency switching (50/60 Hz is region-fixed).

## Hardware

- An Anker 757 PowerHouse.
- An ESP32-S3 board. This was built on a Waveshare ESP32-S3-Zero (4 MB flash, 2 MB PSRAM). Other ESP32-S3 boards should work with the pin numbers adjusted.
- Two resistors of 1 kΩ to 4.7 kΩ (1.2 kΩ was used), plus hookup wire.
- A USB-C cable to power and flash the ESP32.

## Finding the header

### Disassembly

These photos show how this unit was opened. They are not a complete step-by-step disassembly guide.

![Unit with the top cover removed](docs/images/01-opened-top.jpg)

*The unit with its top cover removed shows the upper Anker board. This is not the board used for the monitoring connection.*

![Screws along the front panel](docs/images/02-front-panel-side-screws.jpg)

*With the left side panel removed, the screws along the side of the front panel are visible.*

![Upper board connectors](docs/images/03-upper-board-connectors.jpg)

*Connectors along the edge of the upper board. Some plugs had been disconnected during disassembly.*

![Front panel with both side panels removed](docs/images/04-front-panel-side-panels-removed.jpg)

*Front of the unit with both side panels removed, exposing the fasteners on either side of the front panel.*

![Plastic housing clips](docs/images/05-housing-clips.jpg)

*Plastic clips along the inside edge of the housing, above the lower power board.*

![Removed front-panel assembly](docs/images/06-removed-front-panel.jpg)

*The removed front-panel assembly in front of the unit. The headers we need are on the board at the left of this assembly.*

### Header location

![Location of the UART3 WIFI and SWD headers](docs/images/07-front-panel-board-overview.jpg)

*The UART3 WIFI and SWD headers are along the edge of the front-panel board, beside the wide ribbon connector (highlighted).*

![UART3 WIFI and SWD headers](docs/images/08-uart3-wifi-and-swd-headers.jpg)

*The 5-pin UART3 WIFI header and the adjacent 4-pin SWD header, marked J6 Download. Both are unpopulated here.*

![Other headers not used for monitoring](docs/images/09-other-uart1-and-bms-headers.jpg)

*Do not confuse these with the UART3 WIFI header: the board also has a separate UART1 header (J15) and BMS pads.*

### Connecting the wires

![Wires connected to UART3 WIFI](docs/images/10-uart3-wifi-connection.jpg)

*Five wires connected to the UART3 WIFI header, with the SWD header left unconnected.*

![Taped wiring route](docs/images/11-taped-wiring-route.jpg)

*The yellow wires are routed along the edge of the board and secured with brown tape.*

![Wires exiting through the front panel](docs/images/12-wiring-through-panel-edge.jpg)

*Inside view of the yellow wires passing through holes in the front-panel housing.*

![Wires outside the reassembled unit](docs/images/13-wires-outside-unit.jpg)

*The reassembled unit, with the wires brought out through the front panel to connect to the ESP32.*

![ESP32-S3-Zero on a breadboard connected to the station](docs/images/14-esp32-breadboard-test.jpg)

*The test setup: the ESP32-S3-Zero on a breadboard, powered over USB, reading the station. The green LED means Wi-Fi, MQTT and station data are all working.*

> **Testbed vs permanent install:** the wires in these photos come out through holes drilled in the front panel, because this unit was used as a testbed for reverse-engineering. If you only want monitoring, there is no need to drill anything: keep the new wires inside the case and mount the ESP32 inside the unit too. A permanent install still needs a power source for the ESP32 (see Wiring).

### The headers

The front-panel board has two unpopulated headers next to each other:

| Header | Pins | Purpose |
|---|---|---|
| 4-pin (J6 Download) | 3.3V, GND, SWCLK, SWDIO | SWD debug and programming port of the main microcontroller. **Not needed for this project** - leave it unconnected. |
| 5-pin (UART3 WIFI) | RX, TX, GND, WIFI CTR1, WIFI CTR2 | UART for a Wi-Fi module that was never fitted. This is the one we use. |

On the 5-pin header, the labels are from the station's point of view:

- **TX** is the station's output. It is actively driven at 3.3 V when idle and carries the log at **115200 baud, 8N1**.
- **RX** is the station's input, with a weak (~45 kΩ) pull-up. Leave it unconnected or connect it as an input only.
- **WIFI CTR1 / CTR2** sit at about 0.3 V. Their purpose is not yet known.

The logic level is 3.3 V, so it connects directly to an ESP32.

## Wiring

| Station header | ESP32-S3-Zero | Notes |
|---|---|---|
| GND | GND | Connect this first |
| TX | GPIO1 | Through a 1–4.7 kΩ resistor |
| RX | GPIO2 | Optional, through a resistor; firmware keeps it as an input |
| WIFI CTR1 | GPIO4 | Optional, not used yet |
| WIFI CTR2 | GPIO5 | Optional, not used yet |
| 3.3V (4-pin header) | — | Do not connect. It can't supply enough current for the ESP32's Wi-Fi; power the ESP32 from USB (for example one of the station's USB outputs) or a suitable buck converter |

Check you are on the right pads: on the S3-Zero, use the pads marked **1** and **2**. A wrong pinout diagram showed only mains-hum noise during development.

## Building and flashing

You need [PlatformIO Core](https://platformio.org/install/cli), for example in a Python virtual environment:

```bash
python3 -m venv .venv
. .venv/bin/activate
pip install platformio
```

Then build and flash over USB:

```bash
cd firmware
pio run -t upload
```

The first build downloads the ESP32 toolchain and takes a few minutes. If more than one serial port is present, set `upload_port` in `platformio.ini`. To watch the serial log, run `pio device monitor`. It shows each raw station line (`RX ...`) and a parsed `STATE` line.

## First-time setup

1. After flashing, the ESP32 opens a Wi-Fi hotspot called **Anker757-Setup** and the LED blinks blue.
2. Join it and open `http://192.168.4.1`.
3. Choose **Configure WiFi**, pick your network and enter its password, and fill in your MQTT broker host, port, username and password. Leave the device name as `anker757` unless you have more than one.
4. Press **Save**. The ESP32 connects, saves the settings and reboots.

To change the settings later, use **Reconfigure Wi-Fi / MQTT** on the dashboard, or hold the BOOT button for 5 seconds just after the board starts. If it can't reach the saved Wi-Fi for 3 minutes, it reopens the setup hotspot by itself.

## LED colours

| Colour | Meaning |
|---|---|
| Blinking blue | Setup hotspot active |
| Blinking amber | Connecting to Wi-Fi |
| Red | No data from the station (check it is on and wired) |
| Purple | Wi-Fi OK, MQTT not connected (check broker login) |
| Green | Everything working |

## Home Assistant

With the Mosquitto broker (or any MQTT broker) and the MQTT integration set up, the station appears automatically as **Anker 757 PowerHouse**.

- State: `anker757/state` (retained JSON)
- Availability: `anker757/status` (`online` / `offline`)
- Discovery: `homeassistant/<sensor|binary_sensor>/anker757_<id>/<object>/config`

## Firmware updates over Wi-Fi

- Upload `firmware/.pio/build/esp32-s3-zero/firmware.bin` at `http://anker757.local/update`, or
- run `pio run -t upload --upload-port anker757.local`.

Neither is password-protected yet, so anyone on your network could flash the device.

## Protocol notes

The station prints one line per value, roughly every 1.7 seconds per full cycle:

```
FullCap = 23583 mAh
RemainCap = 18929 mAh
SOC = 82 80
packVolt = 52954 mV
curr = -42 mA
Battery = IDLE
SysSta:0x1010 [120]
bmsChg: 0
bmsDis: 0
NTC=[0:21 0] [1:22 0] ... [8:22 0]
T0=21 ℃
MinT=20 ℃ / MaxT=21 ℃ / Mos=24 ℃
CellMax=3315; CellMin=3306
```

The `℃` symbol is sent as GB2312 bytes `A1 E6`. `SOC`'s first value matches the LCD, the second is the raw BMS state of charge. Negative current means discharge. `SysSta:0x%X [%d]` prints the 32-bit status word followed by the auto-standby countdown in seconds (resets to 120 whenever any output, input, the LCD or charging is active).

With the inverter running, these lines are also seen:

```
invTemp:[180 180 180]
invStatusCode:[0x0 | 0x0 | 0x2 | 0x0]
```

When an output changes or fails, the station reports it, for example:

```
SysEvent=1294 car
carVout:0
ERROR:9 24
```

The hex number in `SysEvent=%0x <tag>` is **not** an event ID: it is the full `SysSta` snapshot at the moment the event fired, so `SysEvent=1210 lcd` is just idle `0x1010` with the LCD bit `0x0200` set. The `<tag>` names what changed (`car`, `lcd`, `portAcOut`, `portCOut`, `bmsEvt`, and so on). `ERROR:%d %d` is the current error code followed by the previous one (for example `9` = 12 V car output voltage fault, `10` = car output over-current, `24` = BMS I2C, `1` = DC input over/under-voltage).

The `SysSta` 32-bit status word was fully decoded by reverse-engineering the controller firmware. Idle is `0x1010` = USB-A output on (`0x10`) plus the AC-frequency bit (`0x1000`).

| Bit | Mask | Meaning |
|---|---|---|
| 0 | `0x00000001` | BMS communication fault |
| 1 | `0x00000002` | DC / solar (MPPT) input active |
| 2 | `0x00000004` | 12 V car output on |
| 3 | `0x00000008` | USB-C output active |
| 4 | `0x00000010` | USB-A output enabled (default on, part of idle `0x1010`) |
| 5 | `0x00000020` | AC output on (inverter actually running) |
| 6 | `0x00000040` | AC input (wall charging) active |
| 7 | `0x00000080` | 12 V car output requested (button state, paired with bit 2) |
| 8 | `0x00000100` | AC output requested (button state, paired with bit 5) |
| 9 | `0x00000200` | LCD / screen on |
| 10–11 | `0x00000C00` | Ambient LED light-bar mode (0–3) |
| 12 | `0x00001000` | AC frequency setting (set at boot; toggled by AC long-press). 50 vs 60 Hz polarity is unproven, so treat it as tentative |
| 13 | `0x00002000` | Eco / power-save mode on |
| 15 | `0x00008000` | NTC over-temp — car 12 V / DC board sensors |
| 16 | `0x00010000` | NTC over-temp — USB-C PD port 0 |
| 17 | `0x00020000` | NTC over-temp — USB-C PD port 1 |
| 18 | `0x00040000` | NTC over-temp — DC / MPPT input |
| 19 | `0x00080000` | NTC over-temp — system / fan |
| 22 | `0x00400000` | NTC over-temp — NTC channel 7 |
| 23 | `0x00800000` | Battery full (SOC ≥ 100%) |
| 25 | `0x02000000` | Firmware-version display toggled on |
| 26 | `0x04000000` | Inverter over-temperature protection |

Important: bit 5 (`0x20`) is the **actual** AC output, and bit 8 (`0x100`) is the AC output **request** (the button/indicator state). Earlier firmware here had these the wrong way round. Bit 2 (`0x04`) / bit 7 (`0x80`) are the matching pair for the 12 V car output.

Anything the firmware still doesn't recognise is shown under **Unknown lines** on the dashboard, so new fields are easy to spot.

## Repository layout

```
firmware/         PlatformIO project (src/main.cpp, platformio.ini)
tools/sniff.py    USB serial logger for the ESP32 (needs pyserial)
docs/images/      Disassembly and wiring photos
docs/blog-post.md Write-up of how the protocol was found
```

## Ideas and next steps

- Control: the stock firmware has **no** command parser on the UART3 WIFI RX line (it is only ever driven as output), so the station cannot be controlled over this header as shipped. Adding control means patching the controller firmware over its SWD port, which is a separate, higher-risk effort.
- Decode the inverter status-code words beyond the over-temp bit (they are defined in the separate inverter MCU firmware).
- Add a password for over-the-air updates.
