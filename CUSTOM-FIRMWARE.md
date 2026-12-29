# Custom firmware for the Anker 757 PowerHouse

## 1. Overview

This document describes the three firmware components used to monitor and remotely control an **Anker 757 PowerHouse (1229 Wh)**. The IP addresses are those of the reference installation and may differ on another network.

| Component | Hardware | Purpose | Files |
|---|---|---|---|
| (a) Monitor firmware, v1.4.1 | ESP32-S3-Zero | Permanently reads station telemetry and provides a web dashboard, HTTP API, MQTT/Home Assistant integration, and output control | [custom-anker-firmware/monitor/](custom-anker-firmware/monitor/) |
| (b) Controller patch | Station's STM32 controller | Adds handling of inbound control commands to the station's own firmware | [custom-anker-firmware/controller-patch/](custom-anker-firmware/controller-patch/) |
| (c) SWD probe firmware | ESP32-WROOM-32 | Temporary Wi-Fi debug adapter, used once to flash the controller patch; also usable for later reads or recovery | [custom-anker-firmware/swd-probe/](custom-anker-firmware/swd-probe/) |

In normal operation, only the ESP32-S3-Zero monitor and the patched station controller are needed. The monitor communicates with the controller over the station's UART. The SWD probe can remain disconnected after the controller has been patched.

The repository contains source and documentation only. Controller firmware images, extracted flash pages, and compiled binaries are kept outside the repository; see the README in each subdirectory. Paths under `/workspace` refer to the maintainer's working machine.

## 2. Monitor firmware (ESP32-S3-Zero)

### What it is

The monitor firmware is a custom firmware written from scratch for the ESP32-S3-Zero. It is not a modification of Anker firmware. It reads the plain-text telemetry that the station's controller prints on its internal USART3 at 115200 baud, 8N1, about every 1.7 seconds, and exposes that data through:

- a local web dashboard at `http://anker757.local/` (reference address `http://10.30.5.110/`);
- a JSON API at `GET /api/state`, which includes decoded values and the recent raw station log;
- MQTT with Home Assistant auto-discovery, under the device **Anker 757 PowerHouse**.

Version 1.4.1 also sends control commands back to the patched controller. Monitoring works with the stock controller; control requires the patch in section 3.

### Wiring

The labels on the station's five-pin UART3 WIFI header are from the station's point of view. All signals are 3.3 V.

| Station header | ESP32-S3-Zero | Notes |
|---|---|---|
| GND | GND | Common ground |
| TX | GPIO1 | Station output to ESP32 input; 1.2 kΩ series resistor used |
| RX | GPIO2 | ESP32 output to station input; 1.2 kΩ series resistor used; required for control |
| WIFI CTR1 | GPIO4 | Optional; high-impedance input at boot |
| WIFI CTR2 | GPIO5 | Optional; high-impedance input at boot |

Power the monitor from a separate 5 V supply. If it is powered from the station's own USB output, it goes offline whenever the controller resets or the station enters standby.

### Version history

| Version | Changes |
|---|---|
| 1.0.0 | Initial monitoring firmware: UART telemetry, web dashboard, `/api/state`, WiFiManager setup portal, firmware updates, and Home Assistant MQTT discovery. |
| 1.1.x | Added inverter, error, and output-status reporting (1.1.0), followed by fixes to saving Wi-Fi settings and to the dashboard. 1.1.3 was the stable monitoring release before transmit support. |
| 1.2.x | 1.2.0 added raw UART transmission through `/api/tx` and `/api/tx/enable`, a web station console, and USB serial commands. 1.2.1 added diagnostic control of the WIFI CTR1 and CTR2 lines. |
| 1.3.0 | Full telemetry decoding based on the controller firmware, including readable error text such as the I2C dev5/BMS error (`ERROR:24`), the auto-standby countdown, and the raw BMS state of charge. Corrected the AC output decode to SysSta bit 5 (`0x20`). |
| 1.4.0 | Added the control layer: web buttons, `/api/control`, inbound MQTT commands, and Home Assistant switches and buttons. |
| 1.4.1 | Removed the no-op 50/60 Hz control and relabeled SysSta bit b12. All monitoring features from earlier versions remain. |

### Features and control protocol in v1.4.1

The monitor boots with its transmitter disabled. `sendControlCmd()` enables transmission automatically when a control command is sent, then writes a four-byte frame:

```text
[0xAA, 0x55, CMD, CMD ^ 0xFF]
```

No line ending is sent. For example, a ping is `AA 55 00 FF`, and the controller responds by printing `RX_OK` in its normal log.

| CMD | Frame | HTTP `cmd` | Action |
|---|---|---|---|
| `0x00` | `AA 55 00 FF` | `ping` | Ping station; logs `RX_OK` without changing outputs |
| `0x02` | `AA 55 02 FD` | `ac` | Toggle AC output |
| `0x03` | `AA 55 03 FC` | `lcd` | Toggle LCD |
| `0x04` | `AA 55 04 FB` | `eco_on` | Turn Eco mode on |
| `0x05` | `AA 55 05 FA` | `eco_off` | Turn Eco mode off |
| `0x06` | `AA 55 06 F9` | `led` | Cycle the LED bar |
| `0x07` | `AA 55 07 F8` | `sos` | Set the LED bar to SOS |

The omitted commands are:

- `0x01` (12 V car output) is not exposed by the monitor because this unit's 12 V output has a hardware fault (`ERROR:9`).
- `0x08` (AC button long-press, intended to switch between 50 and 60 Hz) was removed from the monitor in 1.4.1. This unit's AC frequency is fixed by region (50 Hz on the reference unit). Neither the remote long-press nor a physical long-press changed it.

The controller patch itself still implements commands `0x00` through `0x08`; only the monitor's interface excludes `0x01` and `0x08`.

SysSta bit **b12 (`0x1000`)** was previously mislabeled as a 60 Hz indicator. It is an always-set capability/region flag, present even at idle (`SysSta = 0x1010`), while the LCD shows 50 Hz. The dashboard now labels it "Status bit b12 (always set)". For compatibility, the underlying JSON key is still named `ac_freq_60hz`; do not treat that field as a live frequency reading.

#### HTTP and web control

Send `POST /api/control?cmd=<id>` with one of the HTTP identifiers above:

```bash
curl -X POST "http://<device-ip>/api/control?cmd=ping"
```

The response is JSON containing `ok`, the command name, and the transmitted bytes in `sent_hex`. A successful response means the frame was transmitted; check `/api/state` for the resulting station state. Unknown commands return HTTP 400, and cross-origin browser requests are rejected.

The dashboard has a **Station control** panel with a button for each command in the table.

For diagnostics, the lower-level raw transmit interface remains available:

```bash
curl -X POST "http://<device-ip>/api/tx/enable?on=1"
curl -X POST "http://<device-ip>/api/tx" --data "hex=AA5500FF&eol=none"
curl "http://<device-ip>/api/state"
```

#### MQTT and Home Assistant

The monitor subscribes to `<devname>/cmd/#`. The default device name is `anker757`, so commands go to `<devname>/cmd/<obj>`, for example `anker757/cmd/ctl_ac`. State is published to `<devname>/state` and availability to `<devname>/status`.

| Object | Home Assistant entity | Payload |
|---|---|---|
| `ctl_ac` | Switch: AC output | `ON` or `OFF`. Sends the AC toggle only if the reported state differs from the requested state. |
| `ctl_eco` | Switch: Eco mode | `ON` or `OFF`, mapped to the dedicated Eco on and Eco off commands. |
| `ctl_lcd` | Button: LCD toggle | Any payload triggers the button, for example `PRESS` |
| `ctl_led` | Button: LED bar cycle | Any payload triggers the button, for example `PRESS` |
| `ctl_sos` | Button: LED SOS | Any payload triggers the button, for example `PRESS` |
| `ctl_ping` | Button: Ping station | Any payload triggers the button, for example `PRESS` |

Discovery messages are retained and published under `homeassistant/switch/anker757_<id>/<obj>/config` and `homeassistant/button/anker757_<id>/<obj>/config`.

```bash
mosquitto_pub -h <broker> -u anker -P anker -t anker757/cmd/ctl_ac -m ON
mosquitto_pub -h <broker> -u anker -P anker -t anker757/cmd/ctl_ping -m PRESS
```

Installations upgraded from 1.4.0 may still have the retained discovery message for the removed `ctl_acfreq` button on the broker. Publishing an empty retained message to that discovery topic removes it.

### Dependencies and build

The monitor is built with PlatformIO Core. The first build downloads the platform, toolchain, and libraries. The contents of [custom-anker-firmware/monitor/platformio.ini](custom-anker-firmware/monitor/platformio.ini) are:

```ini
[env:esp32-s3-zero]
platform = espressif32
board = esp32-s3-devkitc-1
framework = arduino
board_upload.flash_size = 4MB
board_build.partitions = default.csv
board_build.flash_mode = qio
upload_port = /dev/cu.usbmodem1201
monitor_port = /dev/cu.usbmodem1201
monitor_speed = 115200
build_flags =
    -DARDUINO_USB_MODE=1
    -DARDUINO_USB_CDC_ON_BOOT=1
    -DBOARD_HAS_PSRAM
lib_deps =
    tzapu/WiFiManager@^2.0.17
    knolleary/PubSubClient@^2.8
```

PlatformIO expects source files in a `src/` directory by default, whereas this directory stores `main.cpp` next to `platformio.ini`. Build a copy in the standard layout, starting from the repository root:

```bash
mkdir -p /tmp/anker757-monitor/src
cp custom-anker-firmware/monitor/platformio.ini /tmp/anker757-monitor/
cp custom-anker-firmware/monitor/main.cpp /tmp/anker757-monitor/src/main.cpp
cd /tmp/anker757-monitor
pio run
```

Alternatively, if the repository's existing `firmware/` project has been updated with the same files, run `pio run` inside `firmware/`. The compiled image is `.pio/build/esp32-s3-zero/firmware.bin`.

### Flashing the monitor

**Over the air (OTA).** Open `http://<device-ip>/update` (reference device: `http://10.30.5.110/update`) and upload the compiled `firmware.bin`, or use curl from the build directory:

```bash
curl -F "firmware=@.pio/build/esp32-s3-zero/firmware.bin" http://<device-ip>/update
```

The device replies `Update OK, rebooting` and restarts. Verify the update by checking the `fw` field of `/api/state`, which should report `1.4.1`.

**Over USB.** Use USB for the first installation or if OTA is unavailable. Connect the ESP32-S3-Zero and run the following from the build directory:

```bash
pio run -t upload
pio device monitor
```

`upload_port` and `monitor_port` are set to the S3's USB CDC port, `/dev/cu.usbmodem1201`. Change them if your board enumerates differently. The serial monitor runs at 115200 baud.

### First-boot Wi-Fi and MQTT setup

If no Wi-Fi credentials are saved, the monitor starts a WiFiManager captive portal named **Anker757-Setup**.

1. Join the `Anker757-Setup` network and open `http://192.168.4.1`.
2. Select your 2.4 GHz Wi-Fi network and enter its password.
3. Enter the MQTT broker host and port (default `1883`), MQTT username and password, and the device/topic name (default `anker757`).
4. Save. The monitor connects and reboots with the new settings.

The reference installation uses MQTT username `anker` and password `anker`; keep those on this installation. These credentials are entered in the portal and stored on the device. The source file itself leaves the MQTT username and password fields empty until they are configured.

To reopen the portal later, use **Reconfigure Wi-Fi / MQTT** on the dashboard, or hold the board's BOOT button for 5 seconds while the board starts.

## 3. STM32 controller patch

### Target

- STM32F103-class Cortex-M3 (or compatible clone), SWD DPIDR `0x1ba01477`, DBGMCU DEV_ID `0x410`.
- 128 KB flash starting at `0x08000000`, organized as 128 pages of 1 KB, and 20 KB SRAM. The reference chip was not read-protected.
- Independent watchdog (IWDG) timeout of about 410 ms, plus a window watchdog (WWDG).
- The patch is specific to the stock controller build dated **Jul 13 2022 18:05:49**. Its addresses must not be assumed to apply to any other stock build.

### What the patch changes

The stock controller uses USART3 (PC10 TX, PC11 RX) only to print telemetry and has no parser for incoming commands. The patch adds receive handling:

- A wrapper replaces the USART3 interrupt vector. It stores received bytes in a 32-byte ring buffer and then continues into the original interrupt handler, preserving normal telemetry output.
- A hook in the main loop enables receive interrupts on first run, drains up to 32 bytes per iteration, validates the four-byte frames, and dispatches valid commands. It then calls the original standby/sleep check.
- The dispatcher calls the controller's existing button callbacks and events to toggle AC, the LCD, and the 12 V car output, set Eco mode, cycle the LED bar, and start SOS. A ping prints `RX_OK`. Sending a command also wakes the station from standby.
- The application length and Modbus CRC-16 checked by the bootloader are updated so that the bootloader accepts the patched application.

Only four flash pages change:

| Write order | Page | Address | Change |
|---|---|---|---|
| 1 | 78 | `0x08013800` | New interrupt wrapper and command dispatcher, in previously unused flash |
| 2 | 20 | `0x08005000` | Application vector table: USART3 vector redirected to the new wrapper |
| 3 | 65 | `0x08010400` | Main-loop call at `0x08010510` redirected to the new hook |
| 4 | 18 | `0x08004800` | Bootloader metadata: new application length and CRC-16, written last |

The bootloader pages 0–16 are never written. See [control-patch-design.md](custom-anker-firmware/controller-patch/control-patch-design.md) for the full design. That document was written before the patch was installed; the patch has since been flashed and verified.

### Building the patched image

The patch source `patch.s` and build script `build_patch.py` are on the maintainer's working machine in `/workspace/anker757-fw/`, together with the stock backup. The script uses the `arm-none-eabi` assembler and binutils:

```bash
python3 /workspace/anker757-fw/build_patch.py
```

The script uses absolute paths under `/workspace/anker757-fw/`. The four extracted page images are in `/workspace/anker757-fw/pages/`. Before writing, verify the images:

| Image | SHA-256 |
|---|---|
| Stock `anker757-controller.bin` | `5944c10ef9af880a843555a6224fd4d649e2bac7782c8815ef46a10bcaeb752d` |
| Patched `anker757-controller-patched.bin` | `58e4f8ad274bab4ca42b59d5bd88543913fb988cf6523ada148801404eea97f9` |

> **Deployed image:** the patched controller firmware now running on the reference unit is included in this repo at [`custom-anker-firmware/controller-patch/anker757-controller-patched.bin`](custom-anker-firmware/controller-patch/anker757-controller-patched.bin) (SHA-256 `58e4f8ad274bab4ca42b59d5bd88543913fb988cf6523ada148801404eea97f9`). The repo `.gitignore` has a negation rule (`!custom-anker-firmware/controller-patch/*.bin`) so this image is tracked despite the global `*.bin` ignore. The stock backup is not committed.

### SWD connection

The controller is flashed through the **J6 ("Download")** SWD header.

| ESP32-WROOM-32 probe | Anker 757 J6 |
|---|---|
| GPIO18 | SWCLK |
| GPIO19 | SWDIO |
| GND | GND |
| Do not connect | 3.3 V (the station powers its own controller) |
| GPIO21 (configured as nRESET, unused) | J6 has no hardware NRST pin |

The controller remains powered and responsive over SWD even when the station is in standby. Set up the probe as described in section 4.

### Reset-safe halt

The original flash procedure halted the core first and froze the watchdogs afterward. That caused repeated watchdog resets. The working sequence writes `DBGMCU_CR` (`0xE0042004`) **while the core is still running**, and only then halts the core:

```tcl
init
mww 0xE0042004 0x00000307
halt
```

`0x307` freezes the IWDG and WWDG (bits 8 and 9), along with debug behavior during sleep, stop, and standby modes (bits 0–2). With this sequence the core stays halted without a watchdog reset storm. Run this full sequence again whenever reconnecting or before a subsequent halt.

As a read-only connectivity check, from the directory containing the Station-mode configuration:

```bash
openocd -s <tcl> -f anker757-swd.cfg \
  -c "init" \
  -c "mww 0xE0042004 0x00000307" \
  -c "halt" \
  -c "dump_image controller-readback.bin 0x08000000 131072" \
  -c "resume" \
  -c "shutdown"
```

Replace `<tcl>` with the `tcl` directory of the OpenOCD source tree (or omit `-s <tcl>` if OpenOCD is installed and finds its scripts automatically). Compare the readback's SHA-256 with the stock image before applying the patch. A full backup must exist before any write.

### Flashing the patch

Use host-driven programming with OpenOCD's working area disabled (`work-area-size 0`). The normal OpenOCD flash procedure uploads and runs a flash algorithm in the controller's RAM. Over this Wi-Fi probe link, that procedure was too slow relative to the approximately 410 ms IWDG and failed mid-write.

With host-driven programming and the core halted, the host accesses the STM32 flash controller directly over SWD:

1. Unlock flash by writing `0x45670123` and then `0xCDEF89AB` to `FLASH_KEYR` (`0x40022004`).
2. Erase only the target 1 KB page: set the page-erase bit (`FLASH_CR.PER`), write the page address to `FLASH_AR`, set `FLASH_CR.STRT`, and wait until `FLASH_SR.BSY` clears.
3. Set `FLASH_CR.PG` and program the page as 16-bit halfwords, waiting for `BSY` to clear after each write.
4. Read the page back over SWD and compare it with the intended page image.

The general register sequence above is recorded in section 6 of [control-patch-design.md](custom-anker-firmware/controller-patch/control-patch-design.md). The exact host script used for the successful installation is not included in this repository.

Installation order:

1. Write and verify **page 78 only**. The stock bootloader ignores this page because it lies beyond the original application length, so resetting at this point still boots the original application.
2. After page 78 verifies and normal telemetry resumes, halt again using the reset-safe sequence. Write and verify **page 20**, then **page 65**, and finally **page 18**.
3. Read back and verify the entire 128 KB against the patched image before resetting.
4. Reset the controller. J6 has no NRST, so use a software system reset (`SYSRESETREQ`).
5. Confirm that telemetry resumes on the monitor, then send a ping:

   ```bash
   curl -X POST "http://<device-ip>/api/control?cmd=ping"
   ```

   Check for `RX_OK` in the monitor logs before testing LCD, LED, Eco, and finally AC with no load.

[openocd-flash-plan.md](custom-anker-firmware/swd-probe/openocd-flash-plan.md) records the original staged plan, page files, and recovery instructions. It is preserved as originally written: it describes the earlier SoftAP probe, halts before freezing the watchdogs, and uses the standard `flash write_image` command. Do not follow those commands unchanged; use the corrected halt and host-driven method described here.

### Recovery

To revert, restore the original pages 20, 65, and 18 from the full stock backup and erase page 78 back to `0xFF`, using the same reset-safe halt and host-driven programming, then verify the full image against the stock SHA-256. A copy of the stock backup is also kept on the maintainer's computer at `~/esp-decoder/anker757-controller.bin`.

## 4. ESP32-WROOM-32 SWD probe firmware

### What it is

The probe runs [bkuschak/cmsis_dap_tcp_esp32](https://github.com/bkuschak/cmsis_dap_tcp_esp32), a third-party ESP-IDF project (Apache License 2.0). It presents a CMSIS-DAP SWD adapter over TCP, allowing OpenOCD on the host computer to reach the station's controller across Wi-Fi. The maintainer's working copy is at `/workspace/cmsis-dap-probe/`, based on upstream commit `a5b0652`, with local board configuration for the classic ESP32-WROOM-32.

This is an ESP-IDF CMake/`idf.py` build, not an Arduino or PlatformIO project; it has a `CMakeLists.txt` and `CMakePresets.json` and no `platformio.ini`. It was built with ESP-IDF v6.0.2. The earlier read-only ARMDebug probe was a different firmware and cannot write the controller's flash.

### Build and configure

Install ESP-IDF using the [Espressif installation guide](https://docs.espressif.com/projects/esp-idf/en/v6.0.2/esp32/get-started/index.html) and install support for the `esp32` target. Then:

```bash
git clone https://github.com/bkuschak/cmsis_dap_tcp_esp32.git
cd cmsis_dap_tcp_esp32
git checkout a5b0652
. $HOME/esp/esp-idf/export.sh
```

Adjust the export path to your ESP-IDF installation. The ESP component manager downloads `espressif/esp_linenoise` and `espressif/led_strip` during configuration (the reference build used versions 1.0.4 and 3.1.1).

The upstream presets do not include the classic ESP32-WROOM-32. Create `sdkconfig.board_esp32_wroom_sta` in the probe project with the following settings, replacing the Wi-Fi placeholders with your own credentials. Do not commit the resulting file with a real password.

```ini
# Board configuration for classic ESP32-WROOM-32 (ESP32-D0WD-V3, 4MB flash)
# Configured as a Station-mode CMSIS-DAP-over-TCP SWD probe for Anker 757.

# Flash: 4MB, DIO mode (universally compatible with all ESP32-WROOM-32 modules)
CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y
CONFIG_ESPTOOLPY_FLASHSIZE="4MB"
CONFIG_ESPTOOLPY_FLASHMODE_DIO=y

# Classic ESP32 has no native USB-Serial/JTAG; use UART0 (USB-UART bridge) for console
CONFIG_ESP_CONSOLE_UART_DEFAULT=y
CONFIG_ESP_CONSOLE_SECONDARY_NONE=y

# Performance & dual-core Wi-Fi pinning
CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y
CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE_1=y

# Disable UART bridge #1 (classic ESP32 UART1 default pins are flash GPIO9/10)
CONFIG_ESP_UART_BRIDGE_1_ENABLED=n

# CMSIS-DAP Interface #1: SWD only, matching existing Anker 757 J6 wiring
CONFIG_ESP_DAP_1_TCP_PORT=4441
CONFIG_ESP_DAP_1_SWD_SUPPORTED=y
CONFIG_ESP_DAP_1_JTAG_SUPPORTED=n
CONFIG_ESP_DAP_1_NRESET_SUPPORTED=y
CONFIG_ESP_DAP_1_GPIO_SWCLK_TCK=18
CONFIG_ESP_DAP_1_GPIO_SWDIO_TMS=19
CONFIG_ESP_DAP_1_GPIO_NRESET=21
CONFIG_ESP_DAP_1_LED_NONE=y
CONFIG_ESP_DAP_PRODUCT_ID="CMSIS-DAP-TCP ESP32-WROOM-32"

# Can be changed or switched to Station mode at runtime via UART0 console (ap / wifi / wifi_mode).
CONFIG_ESP_DAP_MANAGE_WIFI=y
# --- Station mode: join the existing LAN ---
CONFIG_ESP_DAP_WIFI_MODE_STA=y
CONFIG_ESP_WIFI_SSID="YOUR_WIFI_SSID"
CONFIG_ESP_WIFI_AUTH_WPA2_PSK=y
CONFIG_ESP_WIFI_PASSWORD="YOUR_WIFI_PASSWORD"
```

The common `sdkconfig.defaults` enables the native USB serial console, which the classic ESP32 does not have; the board settings above switch the console to UART0 at 115200 baud and disable the first UART bridge, whose default pins overlap the flash pins.

Add the following object to the `configurePresets` array in `CMakePresets.json`:

```json
{
  "name": "board_esp32_wroom_sta",
  "displayName": "Classic ESP32-WROOM-32 (Station mode SWD probe)",
  "description": "Station mode, SWCLK=18, SWDIO=19, nRESET=21",
  "binaryDir": "build/build_esp32_wroom_sta",
  "cacheVariables": {
    "IDF_TARGET": "esp32",
    "SDKCONFIG": "build/build_esp32_wroom_sta/sdkconfig",
    "SDKCONFIG_DEFAULTS": "sdkconfig.defaults;sdkconfig.board_esp32_wroom_sta"
  }
}
```

Then build:

```bash
export IDF_PRESET=board_esp32_wroom_sta
idf.py build
```

Wi-Fi credentials are set in this probe configuration at build time through `CONFIG_ESP_WIFI_SSID` and `CONFIG_ESP_WIFI_PASSWORD`, or interactively under **CMSIS-DAP configuration → WiFi configuration** in `idf.py menuconfig`. Station mode makes the probe join the existing LAN, so the host computer stays connected to that LAN and to the Internet.

Wi-Fi can also be changed at runtime from the USB serial console (115200 baud). These commands store overrides in NVS:

```text
wifi "<ssid>" "<password>" wpa2
wifi_mode sta
reboot
```

Use the `status` console command to see the assigned IP address.

### Probe configuration used

| Setting | Value |
|---|---|
| Wi-Fi | Station mode, connected to the same LAN as the host computer |
| Probe IP | `10.30.5.218` |
| CMSIS-DAP SWD | TCP port `4441` |
| TCP console | TCP port `4440` |
| USB serial console | UART0, 115200 baud, 8N1 |
| SWCLK | GPIO18 → J6 SWCLK |
| SWDIO | GPIO19 → J6 SWDIO |
| NRESET | GPIO21, not connected |
| GND | → J6 GND |

### Flashing the probe

Connect the probe's USB-to-serial port. The reference port on macOS was `/dev/cu.usbserial-0001`. Check that this is the WROOM and not the ESP32-S3 monitor (`/dev/cu.usbmodem1201`). The reference probe was fully erased first to clear stale NVS settings left by the earlier SoftAP build; erasing is optional but removes any saved Wi-Fi overrides.

```bash
# Optional: clear stale NVS settings
python3 -m esptool --chip esp32 --port /dev/cu.usbserial-0001 erase-flash

export IDF_PRESET=board_esp32_wroom_sta
idf.py -p /dev/cu.usbserial-0001 flash
idf.py -p /dev/cu.usbserial-0001 monitor
```

Exit the serial monitor with Ctrl+]. Erasing here affects only the ESP32 probe.

The reference installation actually wrote the same build with esptool (`python3 -m esptool --chip esp32 --port /dev/cu.usbserial-0001 erase-flash`, followed by a write at 460800 baud, DIO mode, 40 MHz, 4 MB). The flash offsets were `0x1000` for the bootloader, `0x8000` for the partition table, and `0x10000` for the application.

### Connecting OpenOCD

OpenOCD support for `cmsis-dap backend tcp` was merged after the 0.12.0 release. The reference host used **OpenOCD 0.12.0+dev built from source**, including jimtcl. A released 0.12.0 package rejects that backend unless it has been updated.

```bash
git clone git://git.code.sf.net/p/openocd/code openocd
cd openocd
./bootstrap
./configure
make
cd ..
```

Check backend support with:

```bash
openocd/src/openocd -s openocd/tcl -c "adapter driver cmsis-dap" -c "cmsis-dap backend tcp" -c "shutdown"
```

The saved [anker757-swd.cfg](custom-anker-firmware/swd-probe/anker757-swd.cfg) still contains the earlier SoftAP address. Before connecting, create a working copy and change the host to the probe's LAN address. From the repository root:

```bash
mkdir -p /tmp/anker757-swd
cp custom-anker-firmware/swd-probe/anker757-swd.cfg /tmp/anker757-swd/
```

Edit the `cmsis-dap tcp host` line in the working copy so that the active settings are:

```tcl
adapter driver cmsis-dap
cmsis-dap backend tcp
cmsis-dap tcp host 10.30.5.218
cmsis-dap tcp port 4441
cmsis-dap tcp min_timeout 150

transport select swd
adapter speed 400

set CPUTAPID 0x1ba01477
source [find target/stm32f1x.cfg]

reset_config none
cortex_m reset_config sysresetreq
```

The probe accepts only one active CMSIS-DAP client at a time. Start OpenOCD from that directory:

```bash
cd /tmp/anker757-swd
openocd -s <tcl> -f anker757-swd.cfg
```

For an uninstalled source build, use the full path to `openocd/src/openocd` and set `<tcl>` to the full path of `openocd/tcl`. Then follow section 3. See [openocd-flash-plan.md](custom-anker-firmware/swd-probe/openocd-flash-plan.md) and [anker757-swd.cfg](custom-anker-firmware/swd-probe/anker757-swd.cfg) for the original configuration and plan, noting the differences described in section 3.

## 5. Dependency summary

| Component | Dependencies |
|---|---|
| Monitor (ESP32-S3-Zero) | PlatformIO Core; platform `espressif32`; Arduino framework; Arduino libraries `tzapu/WiFiManager@^2.0.17` and `knolleary/PubSubClient@^2.8`. Optional: curl for HTTP and `mosquitto_pub` for MQTT tests. |
| SWD probe (ESP32-WROOM-32) | ESP-IDF v6.0.2 with the `esp32` toolchain and `idf.py`; ESP components `espressif/esp_linenoise` and `espressif/led_strip`; esptool (included with ESP-IDF) for direct USB flashing. |
| Reading and flashing the controller | OpenOCD **0.12.0+dev**, built from source with jimtcl, providing `cmsis-dap backend tcp`. |
| Building the controller patch | Python 3; GNU Arm Embedded binutils (`arm-none-eabi-as`, `arm-none-eabi-objcopy`, `arm-none-eabi-objdump`). |

An MQTT broker and Home Assistant with the MQTT integration are needed only for Home Assistant integration; the local web dashboard works without them.

## 6. Safety notes

- **Do not reflash the controller without a reason.** The installed patch is verified and working. An interrupted or incorrect write can leave the station unable to boot. Keep the full stock backup, and never write the bootloader pages.
- **Avoid the 12 V car output.** It has a hardware fault and reports `ERROR:9`. The monitor does not expose command `0x01`; do not send it through the raw transmit interface either.
- **AC frequency is fixed by region** on this unit (50 Hz). The 50/60 Hz gesture does nothing, and SysSta b12 is not a frequency indicator.
- Opening the power station exposes a large battery pack and mains-voltage circuitry. Unplug AC input and disconnect loads before working inside it.
- AC commands switch a mains output. Test with no load connected, and confirm the resulting state in the telemetry.
- The monitor's web dashboard, control endpoints, and OTA update, as well as the probe's CMSIS-DAP TCP port, have no authentication. Use both devices only on a trusted local network.
- `ERROR:24` (I2C device 5, BMS communication) recurs intermittently on the reference unit while battery telemetry continues to work. It has been observed to be non-fatal; whether it also occurs on stock firmware has not been compared.
