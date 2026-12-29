# Anker 757 STM32F103 — OpenOCD Flash & Recovery Plan

**Probe firmware:** `bkuschak/cmsis_dap_tcp_esp32` built for classic ESP32-WROOM-32 (`IDF_TARGET=esp32`)  
**Flash bundle:** `/workspace/cmsis-dap-probe-flash.tgz` (unpacked at `/workspace/cmsis-dap-probe-flash/`)  
**OpenOCD config:** `/workspace/anker757-fw/anker757-swd.cfg`  
**Patched firmware (full 128 KB):** `/workspace/anker757-fw/anker757-controller-patched.bin` (SHA-256 `58e4f8ad274bab4ca42b59d5bd88543913fb988cf6523ada148801404eea97f9`)  
**Stock backup (full 128 KB):** `/workspace/anker757-fw/anker757-controller.bin` (SHA-256 `5944c10ef9af880a843555a6224fd4d649e2bac7782c8815ef46a10bcaeb752d`)  
**Extracted 1 KB modified pages:** `/workspace/anker757-fw/pages/`

---

## 0. Prerequisites on the Mac

### A. OpenOCD with `cmsis-dap backend tcp` support
The `cmsis-dap-tcp` backend was merged into OpenOCD `master` **after** the 0.12.0 release. Standard `brew install open-ocd` (0.12.0) will reject `cmsis-dap backend tcp` unless Homebrew has shipped 0.13+.

Check whether your installed OpenOCD supports it:
```bash
openocd -c "adapter driver cmsis-dap" -c "cmsis-dap backend tcp" -c "shutdown"
```
If that errors with an unknown backend/command, install OpenOCD HEAD via Homebrew:
```bash
brew uninstall open-ocd 2>/dev/null || true
brew install --HEAD open-ocd
```

### B. Flash the ESP32-WROOM-32 probe (over USB)
Copy `cmsis-dap-probe-flash.tgz` to the Mac, unpack, and run `flash.sh` (auto-detects `/dev/cu.usbserial-0001`, skips `/dev/cu.usbmodem1201`):
```bash
tar -xzf cmsis-dap-probe-flash.tgz
./cmsis-dap-probe-flash/flash.sh
```

### C. Wiring (unchanged from read-only probe — no rewiring needed)
| ESP32-WROOM-32 | Anker 757 J6 ("Download") |
|---|---|
| **GPIO18** | **SWCLK** |
| **GPIO19** | **SWDIO** |
| **GND** | **GND** |
| *(leave unconnected)* | **3.3V** (757 powers its own MCU) |
| *(GPIO21 configured as nRESET, unused)* | *(J6 has no NRST pin)* |

### D. Join the probe's SoftAP
Once flashed and powered (via USB), the WROOM broadcasts its own WPA2 Wi-Fi network (no home Wi-Fi credentials are stored on the ESP32):
- **SSID:** `Anker757-SWD`
- **Password:** `anker757swd`
- **Probe IP:** `192.168.4.1` (DHCP assigns your Mac `192.168.4.2`)
- **CMSIS-DAP TCP port:** `4441` (console TCP port: `4440`, UART0 serial console: 115200 8N1)

*(Optional: if you prefer the probe on your LAN instead of SoftAP, open the WROOM USB serial console at 115200 baud and run `wifi "<ssid>" "<password>"`, `wifi_mode sta`, `reboot`, then update `cmsis-dap tcp host` in `anker757-swd.cfg`.)*

---

## Why Per-Page Writes Are Recommended Over Whole-Image Flashing

Only **4 of 128 pages** (1 KB each) differ between stock and patched firmware. Writing those 4 individual 1 KB page images with `flash write_image erase <page.bin> <addr> bin` is **strictly safer** than flashing the full 128 KB image or the entire 108 KB app region because:
1. **Bootloader pages 0–16 (`0x08000000`–`0x080043FF`) are never erased or touched.**
2. **All untouched app pages remain intact** even if Wi-Fi or power drops mid-flash.
3. **It supports a zero-risk dry run on Page 78 alone** before altering any executable hook or CRC metadata.

| Page | Address Range | Role | File |
|---|---|---|---|
| **Page 78** | `0x08013800`–`0x08013BFF` | New USART3 RX IRQ + command dispatcher (358 B; currently `0xFF`) | `pages/page78_0x08013800.bin` |
| **Page 20** | `0x08005000`–`0x080053FF` | App vector table (`0x080050DC` USART3 IRQ vector repointed) | `pages/page20_0x08005000.bin` |
| **Page 65** | `0x08010400`–`0x080107FF` | Main loop (`0x08010510` `bl` hook to `0x08013800`) | `pages/page65_0x08010400.bin` |
| **Page 18** | `0x08004800`–`0x08004BFF` | Bootloader metadata (updated app length + Modbus CRC-16) | `pages/page18_0x08004800.bin` |

---

## Step 1 — Connect, Verify IDCODE/Flash, and Test Halt (Read-Only)

Run from the directory containing `anker757-swd.cfg`, the `.bin` files, and `pages/`:
```bash
openocd -f anker757-swd.cfg \
  -c "init" \
  -c "halt" \
  -c "mww 0xE0042004 0x00000300" \
  -c "flash probe 0" \
  -c "verify_image anker757-controller.bin 0x08000000 bin" \
  -c "resume" \
  -c "shutdown"
```

**Expected output:**
- `SWD DPIDR 0x1ba01477`
- `device id = 0x20036410` (DEV_ID `0x410`)
- `flash size = 128 KiB`
- `verified 131072 bytes` (confirms the live chip matches our stock backup byte-for-byte)
- Note: `mww 0xE0042004 0x00000300` sets `DBGMCU_CR.DBG_IWDG_STOP | DBG_WWDG_STOP` so the window watchdog cannot reset the MCU while halted.

Do **not** proceed to Step 2 unless Step 1 passes cleanly.

---

## Step 2 — Zero-Risk Dry Run: Write & Verify Page 78 Alone

Page 78 (`0x08013800`) is past the stock bootloader's app length (`0xE752`, ending at `0x08013752`), so the bootloader ignores it. Writing it alone proves OpenOCD flash erase/program/verify works cleanly with **zero risk to bootability**.

```bash
openocd -f anker757-swd.cfg \
  -c "init" \
  -c "halt" \
  -c "mww 0xE0042004 0x00000300" \
  -c "flash probe 0" \
  -c "flash write_image erase pages/page78_0x08013800.bin 0x08013800 bin" \
  -c "verify_image pages/page78_0x08013800.bin 0x08013800 bin" \
  -c "reset run" \
  -c "shutdown"
```

**Confirm before Step 3:**
- OpenOCD prints `wrote 1024 bytes` and `verified 1024 bytes`.
- The Anker 757 boots normally and the ESP32-S3 monitor continues streaming normal BMS telemetry.

---

## Step 3 — Flash Remaining 3 Pages (20, 65, 18) & Full-Image Verify

Write Pages 20 and 65 first, and Page 18 (the bootloader length + CRC-16 metadata) **last**, then verify the entire 128 KB flash against `anker757-controller-patched.bin` before resetting:

```bash
openocd -f anker757-swd.cfg \
  -c "init" \
  -c "halt" \
  -c "mww 0xE0042004 0x00000300" \
  -c "flash probe 0" \
  -c "flash write_image erase pages/page20_0x08005000.bin 0x08005000 bin" \
  -c "verify_image pages/page20_0x08005000.bin 0x08005000 bin" \
  -c "flash write_image erase pages/page65_0x08010400.bin 0x08010400 bin" \
  -c "verify_image pages/page65_0x08010400.bin 0x08010400 bin" \
  -c "flash write_image erase pages/page18_0x08004800.bin 0x08004800 bin" \
  -c "verify_image pages/page18_0x08004800.bin 0x08004800 bin" \
  -c "verify_image anker757-controller-patched.bin 0x08000000 bin" \
  -c "reset run" \
  -c "shutdown"
```

**Expected output:**
- Each of the 3 pages reports `wrote 1024 bytes` and `verified 1024 bytes`.
- Final `verify_image` reports `verified 131072 bytes` against `anker757-controller-patched.bin`.
- The controller resets and boots cleanly.

---

## Step 4 — Smoke Test (Read-Only Ping Before Toggling Outputs)

1. Confirm normal BMS log streaming resumes on the ESP32-S3 monitor (`http://10.30.5.110/`).
2. Send the 4-byte Ping frame `AA 55 00 FF` over USART3 RX (115200 8N1) and confirm `RX_OK` appears in the station's TX log.
3. Only after `RX_OK` succeeds, test graduated commands:
   - `AA 55 03 FC` (LCD toggle) → `AA 55 06 F9` (LED bar) → `AA 55 04 FB` / `AA 55 05 FA` (Eco ON/OFF) → `AA 55 02 FD` (AC toggle, unloaded) → `AA 55 01 FE` (12V Car toggle).

---

## Recovery — Restore Full Stock 128 KB Backup

If the unit fails to boot (e.g., stays in bootloader) or you want to revert completely to stock firmware:

```bash
openocd -f anker757-swd.cfg \
  -c "init" \
  -c "halt" \
  -c "mww 0xE0042004 0x00000300" \
  -c "flash probe 0" \
  -c "flash write_image erase anker757-controller.bin 0x08000000 bin" \
  -c "verify_image anker757-controller.bin 0x08000000 bin" \
  -c "reset run" \
  -c "shutdown"
```

*(If the target is stuck in a rapid WWDG reset loop and `halt` fails, replace `-c "halt"` with `-c "reset halt"`.)*
