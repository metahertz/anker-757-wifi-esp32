# Anker 757 Controller Firmware — USART3 RX Remote Control Patch Design

**Status:** Static design & candidate patched image built and statically verified (NOT flashed).
**Target MCU:** ARM Cortex-M3, DBGMCU DEV_ID `0x410` (STM32F103-class medium density, 128 KB flash, 1 KB page size, 20 KB SRAM).
**Base firmware:** `/workspace/anker757-fw/anker757-controller.bin` (131,072 B, build `Jul 13 2022 18:05:49`, SHA-256 `5944c10e…`).
**Candidate patched image:** `/workspace/anker757-fw/anker757-controller-patched.bin` (131,072 B, SHA-256 `58e4f8ad274bab4ca42b59d5bd88543913fb988cf6523ada148801404eea97f9`).
**Patch source & build script:** `/workspace/anker757-fw/patch.s` and `/workspace/anker757-fw/build_patch.py`.

---

## 1. Enabling USART3 RX & Safe Hook Points

### Current Stock USART3 State
- **Peripheral:** `USART3` at `0x40004800`, partial AFIO remap (`USART3_REMAP = 01`), `PC10` (TX, AF_PP) / `PC11` (RX, input pull-up), 115200 8N1.
- `USART3_Init` (`0x0800F004`–`0x0800F044`) already configures `huart3.Init.Mode = 0x0C` (`UART_MODE_TX_RX`, so `CR1.TE`, `CR1.RE`, and `CR1.UE` are already set) and enables NVIC IRQ39 (`0x27`).
- **What is missing:** `USART3_Init` never sets `USART3->CR1.RXNEIE` (bit 5, `0x20`).

### Why Pure Main-Loop Polling Is Unsafe (IRQ Race Condition)
Even though `RXNEIE` is clear in stock firmware, `USART3_IRQHandler` (`0x0800F278` → `0x0800B8A4`) still fires continuously on `TXEIE` (`0x80`) whenever `log_printf` transmits telemetry. Inside `0x0800B8A4`:
1. `0x0800B8C6`–`0x0800B8DC` unconditionally checks `USART3->SR & 0x20` (`RXNE`), reads `DR`, and appends to `uart_dev[2].rx_buf` (`0x20003409`) using `rx_len` (`0x2000354A`) **with no bounds check**. A pure main-loop poller would lose bytes to TXE interrupts and risk overflowing `rx_buf`.
2. `0x0800B8DE`–`0x0800B906` unconditionally checks `USART3->SR & 0x10` (`IDLE`), calls `memcpy(0x20003550, 0x20003409, rx_len)`, zeroes `rx_len`, and writes `1` to `0x20003408` (`rx_done`).

### Chosen Architecture: IRQ Ring-Buffer Wrapper + Main Super-Loop Hook
1. **USART3 IRQ Wrapper (`my_usart3_irq` @ `0x08013904`, vector `0x080050DC` = `0x08013905`):**
   - Repoints App Vector Table slot 55 (`0x080050DC`, originally `0x0800F279`) to `my_usart3_irq`.
   - Uses only caller-saved registers `r0`–`r3` (hardware-saved on Cortex-M3 exception entry; zero extra stack usage).
   - Reads `USART3->SR` (`0x40004800`). If any of `RXNE | IDLE | ORE | NE | FE | PE` (`0x3F`) is set, reads `USART3->DR` (`0x40004804`) — which clears `RXNE`, `IDLE`, and all error flags on STM32F1 so the UART can never wedge on overrun.
   - If `RXNE` (`0x20`) was set, writes the byte into a 32-byte ring buffer at `0x20003610`–`0x2000362F` and advances `head` (`0x20003600`) with `& 0x1F`.
   - Tail-branches (`bx r3`) to the original `USART3_IRQHandler` (`0x0800F279`) so stock `TXEIE` logging and `HAL_UART_IRQHandler` (`0x0800B448`) run unmodified. Because `DR` was already read, `0x0800B8A4` sees `RXNE == 0` and `IDLE == 0`.
2. **Main Super-Loop Hook (`main_loop_hook` @ `0x08013800`):**
   - `main()` lives at `0x080104F0` and its super-loop is:
     ```
     0x08010504: bl 0x08007290   ; poll 1
     0x08010508: bl 0x0800E884   ; cooperative task scheduler
     0x0801050C: bl 0x0800EB5C   ; software timers
     0x08010510: bl 0x0800D6B0   ; standby/sleep check   <-- PATCHED to: bl 0x08013800
     0x08010514: b  0x08010504
     ```
   - On the first loop iteration (`rx_init_done` at `0x20003604 == 0`), `main_loop_hook` zeroes `head/tail/state/cmd` and sets `USART3->CR1 |= 0x20` (`RXNEIE`) — avoiding any need to modify the `0x0800F000` flash page.
   - Drains at most **32 bytes per iteration** (strictly non-blocking, safe with the active **Window Watchdog WWDG** at `0x40002C00` initialized at `0x08007B80`), parses frames, dispatches valid commands, and then calls the original `0x0800D6B0`.
3. **Zero-Conflict RAM Allocation (`0x20003600`–`0x2000362F`):**
   - Placed inside `uart_dev[2].rx_frame` (`0x20003550`–`0x2000368F`), which is part of `.bss` (zeroed at startup) and verified to have **zero references** anywhere outside `USART3_IRQHandler`. Placed above `0x20003550` so even if `0x0800B8A4` ever saw `IDLE` with `rx_len == 0`, `0x20003600` is untouched.
   - Layout: `+0x00 head`, `+0x01 tail`, `+0x02 parse_state`, `+0x03 parse_cmd`, `+0x04 rx_init_done`, `+0x10..+0x2F rx_buf[32]`.

---

## 2. RX Command Protocol

A fixed 4-byte binary frame over USART3 RX (115200 8N1):

```
Byte 0: 0xAA          (Sync / Magic 1)
Byte 1: 0x55          (Sync / Magic 2)
Byte 2: CMD           (Command opcode, 0x00..0x08)
Byte 3: CMD ^ 0xFF    (1-byte complement checksum; equals 0xAA ^ 0x55 ^ CMD)
```

- **Why this framing:** Fixed length (no `\r\n` ambiguity), 2-byte non-ASCII magic header + inverted checksum makes accidental triggers from line noise or floating-pin glitches effectively impossible, and the 4-state parser fits in ~35 Thumb instructions.
- **No collision with outbound telemetry:** RX is a separate physical line (`PC11`) from TX (`PC10`).
- **Confirmation:**
  - `CMD 0x00` (Ping) calls `log_printf("RX_OK\r\n")` (`0x0800C596`) so the ESP32 immediately sees `RX_OK` in the normal TX log stream without toggling any hardware output.
  - All output commands (`0x01`–`0x05`, `0x08`) trigger the stock `SysEvent` handler (`0x08005C08`), which automatically logs `SysEvent=%0x car`, `SysEvent=%0x ac`, `SysEvent=%0x lcd`, `SysEvent=%0x savePower on/off`, etc., and updates `SysSta`.

| `CMD` | Exact 4-Byte Frame | Action | Firmware Target |
|---:|---|---|---|
| `0x00` | `AA 55 00 FF` | **Ping / No-op test** (prints `RX_OK`) | `log_printf("RX_OK\r\n")` (`0x0800C596`) |
| `0x01` | `AA 55 01 FE` | **Toggle 12V Car output** | `0x08012290(0x21)` (Car button CB2) |
| `0x02` | `AA 55 02 FD` | **Toggle AC output** | `0x08012398(0x21)` (AC button CB3) |
| `0x03` | `AA 55 03 FC` | **Toggle LCD / screen** | `0x0801240C(0x21)` (LCD button CB5) |
| `0x04` | `AA 55 04 FB` | **Power-Save / Eco ON** | `event_set(0x200020C0, 0x400)` + `task_notify([0x2000207D], 0)` |
| `0x05` | `AA 55 05 FA` | **Power-Save / Eco OFF** | `event_set(0x200020C0, 0x800)` + `task_notify([0x2000207D], 0)` |
| `0x06` | `AA 55 06 F9` | **Cycle Ambient LED bar** (Off→Low→Med→High→Off) | `0x0800CBF0(1)` (LED bar controller) |
| `0x07` | `AA 55 07 F8` | **Ambient LED bar SOS** | `0x0800CBF0(0)` (LED bar controller) |
| `0x08` | `AA 55 08 F7` | **Toggle AC 50/60 Hz** (AC long-press) | `0x08012398(0x02)` (AC button CB3 long-press) |

---

## 3. Verified Button Callbacks & Event Targets (Disassembly Evidence)

Button structs are registered at `0x0800CCB0` (`0x200022E8`, polled every 10 ms by `0x08011351`). Each callback has C signature `void btn_cb(uint32_t btn_flags)` — verified by each function's prologue `push {r0, ... lr}; mov r0, sp; bl 0x08006FCC` where `0x08006FCC(uint16_t *p, uint16_t mask)` tests `(*p & mask) != 0`.

Key helper functions verified in disassembly:
- `event_set(uint16_t *addr, uint16_t mask)` @ **`0x08006FD2`** (`ldrh r2,[r0]; orrs r1,r2; strh r1,[r0]; bx lr`)
- `task_notify(uint8_t task_id, uint32_t arg)` @ **`0x0800E8E4`** (marks cooperative task entry in `0x2000243C` ready; **critical** — poking `0x200020C0` without calling `task_notify([0x2000207D], 0)` will not wake the `SysEvent` consumer task `0x08005C08`!)
- `log_printf(const char *fmt, ...)` @ **`0x0800C596`**

Per-button target analysis:
1. **12V Car button — `0x08012290(0x21)`:** Tests `0x20` (release) and `0x01` (short press); calls `event_set(0x200020C0, 0x10)` + `task_notify([0x2000207D], 0)`. Safe to call directly from `main_loop_hook`.
2. **AC button — `0x08012398(0x21)` (toggle) / `0x08012398(0x02)` (50/60 Hz):**
   - `r0 = 0x21` calls `event_set(0x200020C0, 0x40)` + `task_notify([0x2000207D], 0)`.
   - `r0 = 0x02` calls `event_set(0x200020C0, 0x80)`, clears `0x40`, and calls `task_notify([0x2000207D], 0)`.
3. **LCD button — `0x0801240C(0x21)`:** Wakes LCD task `[0x200020C6]` via `0x0800E8E4`, sets `0x200020C0 |= 0x100`, and notifies `[0x2000207D]`. Matches a real short press identically.
4. **Power-Save / Eco — `event_set(0x200020C0, 0x400 | 0x800)` + `task_notify([0x2000207D], 0)`:**
   - The stock callback `0x080124F4` reads the physical slide-switch GPIO (`0x0801254C`, GPIOB pin 12) and only fires on edges against `[0x200020BE]`. Calling `0x080124F4` directly would therefore do nothing unless the physical switch moved.
   - Invoking `event_set` + `task_notify` with `0x400` (ON) or `0x800` (OFF) drives the exact `SysEvent` consumer paths at `0x08005FE4` / `0x0800615A` cleanly, and because `0x080124F4` is edge-triggered, it will NOT fight our software override until the user physically slides the switch.
5. **Ambient LED Light Bar — `0x0800CBF0(1)` (cycle) / `0x0800CBF0(0)` (SOS):**
   - Called by LED button callback `0x08011F5C`. Increments `[0x20002128]` (`0→1→2→3→0`), calls `0x0800CB28(level, 0xFFFF)` to update LED PWM hardware, and sets `SysSta` bit 9 (LCD on). If `SysSta` bit 0 (BMS fault) is set, forces level 0 (off) safely.

---

## 4. Flash Placement & Bootloader Integrity Check (CRITICAL)

### Flash Map & Free Space Verification
A full 1 KB page scan of the 128 KB dump confirmed:
- `0x08000000`–`0x0800308F` (Pages 0–12): Bootloader code (~12.1 KB).
- **`0x08004000` (Page 16):** `A5 A5` — **Bootloader valid-app magic flag** (`uint16_t = 0xA5A5`).
- **`0x08004800` (Page 18):** `52 E7 00 00 FC 22 00 00` — **Bootloader app metadata header**:
  - `*(uint32_t*)0x08004800` = `0x0000E752` (**59,218 bytes**, app length from `0x08005000` to `0x08013752`).
  - `*(uint16_t*)0x08004804` = `0x22FC` (**Modbus CRC-16** over `[0x08005000 .. 0x08005000 + len)`).
- `0x08005000`–`0x08013747` (Pages 20–77): Main application (~59.2 KB).
- **`0x08013800`–`0x0801FFFF` (Pages 78–127): 50 KB of 100% `0xFF`** (confirmed zero NVM/config pages in high flash).

### Bootloader Validation Algorithm (Verified at `0x080028A4`–`0x080028CE`)
On **every cold boot / reset**, bootloader `main()` at `0x080028A4` performs four checks before jumping to `0x08005000`:
1. `*(uint16_t*)0x08004000 == 0xA5A5` (`0x080028A8`–`0x080028B0`).
2. `*(uint32_t*)0x08004800 < 0x1B000` (110,592 B max app size = `0x08020000 - 0x08005000`; `0x080028B2`–`0x080028B8`).
3. Calls `0x08001084(0x08005000, len, 0xFFFF)` — standard **Modbus CRC-16** (reflected polynomial `0xA001`, init `0xFFFF`, LSB-first) — and checks `result == *(uint16_t*)0x08004804` (`0x080028BA`–`0x080028C8`).
4. Inside `jump_to_app` (`0x08002794`): checks `(*(uint32_t*)0x08005000 & 0x2FFE0000) == 0x20000000`, sets `SCB->VTOR = 0x08005000`, loads `MSP`, and branches to `*(uint32_t*)0x08005004`.

**Verification against stock dump:** Computing Modbus CRC-16 over `anker757-controller.bin[0x5000 : 0x5000 + 0xE752]` yields **`0x22FC`** — an exact 100% match with `0x08004804`.

**Consequence:** Any flash patch to the application **MUST** update Page 18 (`0x08004800`) with the new length and recomputed Modbus CRC-16. If omitted, the bootloader refuses to jump to the app and stays in its USB/USART2 upgrade loop.

### Exact 4 Modified Flash Pages (1 KB each)
| Page | Flash Address | Change |
|---:|---|---|
| **18** | `0x08004800` | Update `len` `0x0000E752 → 0x0000E968` (59,752 B) and CRC-16 `0x22FC → 0x68A0` |
| **20** | `0x08005000` | Vector slot 55 (`0x080050DC`): `0x0800F279 → 0x08013905` (`my_usart3_irq`) |
| **65** | `0x08010400` | `0x08010510`: `bl 0x0800D6B0` (`FD F7 CE F8`) → `bl 0x08013800` (`03 F0 76 F9`) |
| **78** | `0x08013800` | Write 360 bytes of patch code (`0x08013800`–`0x08013967`; rest of page remains `0xFF`) |

All other 124 pages (including bootloader code Pages 0–12 and valid-app flag Page 16) are **byte-for-byte identical** to stock.

---

## 5. Build Method & Static Verification

The patch is assembled cleanly on the box using the installed `arm-none-eabi` binutils — no external SDK or linker script required:
```bash
python3 /workspace/anker757-fw/build_patch.py
```
What `build_patch.py` does:
1. Assembles `/workspace/anker757-fw/patch.s` with `arm-none-eabi-as -mcpu=cortex-m3 -mthumb` and extracts raw bytes via `arm-none-eabi-objcopy -O binary` (360 bytes).
2. Reads the `my_usart3_irq` symbol offset (`+0x104` → `0x08013905` Thumb).
3. Encodes the Thumb-2 `BL` from `0x08010510` to `0x08013800` (`03 F0 76 F9`), splices the vector and 360-byte patch into a copy of `anker757-controller.bin`.
4. Recomputes the bootloader length (`0x0000E968`) and Modbus CRC-16 (`0x68A0`) and writes them at `0x08004800`.
5. Outputs `/workspace/anker757-fw/anker757-controller-patched.bin`.

**Static verification completed:** Disassembled the spliced `anker757-controller-patched.bin` with `arm-none-eabi-objdump -D -b binary -m arm -M force-thumb --adjust-vma=0x08000000` at `0x08010500..0x08010518` and `0x08013800..0x08013968`:
- `0x08010510` decodes to `bl 0x8013800`.
- All PC-relative literal pool loads (`0x08013934`–`0x08013964`), `adr r0, 0x801392c` (`"RX_OK\r\n"`), and Thumb-bit targets (`0x0800D6B1`, `0x0800C597`, `0x08012291`, `0x08012399`, `0x0801240D`, `0x08006FD3`, `0x0800E8E5`, `0x0800CBF1`, `0x0800F279`) verified exact.

---

## 6. Flash & Recovery Plan Over J6 SWD

### Backup (Already Verified)
- Verified full 128 KB stock dump exists in two locations:
  - Box: `/workspace/anker757-fw/anker757-controller.bin`
  - User's Mac: `~/esp-decoder/anker757-controller.bin` (SHA-256 `5944c10e…`, device checksum `01520AEE`).

### STM32F103 Flash Geometry & Writing Requirements
- **Page size:** 1 KB (`0x400` bytes) on medium-density STM32F103 (`DEV_ID 0x410`, 128 KB = 128 pages).
- **Important:** Our current ESP32-WROOM `ARMDebug` probe sketch is **read-only**. Writing STM32F103 flash over SWD requires:
  1. Halting the Cortex-M3 core (`DHCSR = 0xA05F0003`) and **stopping WWDG** during debug halt (`DBGMCU_CR |= DBG_WWDG_STOP`, bit 9 at `0xE0042004`) so the watchdog does not reset the MCU mid-flash!
  2. Unlocking the flash controller (`FLASH_KEYR` @ `0x40022004`: write `0x45670123`, then `0xCDEF89AB`).
  3. Erasing only the 4 modified 1 KB pages (`FLASH_CR.PER`, `FLASH_AR = page_addr`, `FLASH_CR.STRT`, poll `FLASH_SR.BSY`).
  4. Programming 16-bit halfwords (`FLASH_CR.PG`, write halfword, poll `BSY`), then verifying every written byte by SWD read-back.
  5. Resetting the MCU (`AIRCR = 0x05FA0004`).

### Recommended Writer: OpenOCD + CMSIS-DAP-over-Wi-Fi on the ESP32-WROOM (Safer Than Custom Flash Code)
- **Preferred:** Flash the spare ESP32-WROOM with `bkuschak/cmsis_dap_tcp_esp32` (CMSIS-DAP over Wi-Fi/TCP) and run **OpenOCD** (`target/stm32f1x.cfg`) from the Mac. OpenOCD's battle-tested `stm32f1x` flash driver handles halt, `DBGMCU_CR`, unlock, page-granular erase/program, and read-back verification automatically.
  - Because we only touch 4 pages, we can write just the 4 modified 1 KB pages (or `flash write_image erase anker757-controller-patched.bin 0x08000000`, though writing **only Pages 18, 20, 65, 78** keeps the bootloader Pages 0–12 completely untouched so even an interrupted flash can never damage the bootloader!).
  - **Write order for maximum safety:** Program **Page 78** (`0x08013800`) first → **Page 20** (`0x08005000`) → **Page 65** (`0x08010400`) → **Page 18** (`0x08004800`, new CRC) last, then verify all 4 pages before releasing reset.
- **Alternative:** Extend the existing ESP32-WROOM `ARMDebug` sketch with STM32F1 `FLASH_KEYR`/page-erase/halfword-program routines — viable, but higher risk of a scripting bug than OpenOCD's `stm32f1x` driver.

### Recovery Procedure
If the patched firmware misbehaves or fails to boot:
1. Even if the app crashes or fails CRC, the bootloader (Pages 0–12) is untouched and **SWD remains enabled** (the firmware never disables SWJ-DP / never enables RDP).
2. Re-attach the ESP32-WROOM probe to J6 (`SWCLK`, `SWDIO`, `GND`), halt the core via SWD, and re-flash the original 4 pages (Pages 18, 20, 65 from `anker757-controller.bin`, plus erase Page 78 to `0xFF`) — or restore the full 128 KB `anker757-controller.bin` — verify read-back, and reset.

---

## 7. Risk Assessment & Recommended Conservative First Step

### Risks & Mitigations
| Risk | Severity | Mitigation |
|---|---|---|
| **Bootloader CRC mismatch** → unit stays in bootloader | High (recoverable via SWD) | Exact Modbus CRC-16 algorithm verified against stock (`0x22FC`); recomputed automatically (`0x68A0`). |
| **WWDG reset during flash or RX bursts** | Medium | Halt core + set `DBG_WWDG_STOP` before flashing; `main_loop_hook` is strictly non-blocking (≤32 bytes/iter). |
| **Power-loss / mid-flash interrupt on bootloader pages** | High | **Never erase Pages 0–16**; only erase/program Pages 78, 20, 65, 18. |
| **Unexpected side-effect in button callbacks** (e.g., combo-press state in `0x0801240C`) | Low | Test `CMD 0x00` (Ping) first, then LCD (`0x03`) and LED (`0x06`), before AC (`0x02`) or 12V Car (`0x01`). |
| **Hardware 12V Car fault (`ERROR:9`)** | Low | Known pre-existing hardware fault on this unit; toggling Car via `CMD 0x01` will behave identically to the physical button. |

### Recommended Conservative First Step
1. **Verify flash write & read-back on Page 78 alone (zero-risk dry run):** Before touching Pages 18, 20, or 65, use OpenOCD + ESP32-WROOM over J6 SWD to write `patch.bin` to unused Page 78 (`0x08013800`), read it back to confirm byte-for-byte match, and reset. Because Page 18's length is still `0xE752` (stopping at `0x08013752`), the stock bootloader ignores Page 78 and the unit boots 100% stock — proving our SWD flash writer works cleanly with zero risk to bootability.
2. **Flash the remaining 3 pages (20, 65, 18) and run the Ping smoke test:** Reboot, verify normal BMS log streaming on USART3 TX, then send `AA 55 00 FF` from the ESP32 monitor over USART3 RX and confirm `RX_OK` appears in the TX log.
3. **Graduated functional test:** Test `0x03` (LCD toggle) → `0x06` (LED bar cycle) → `0x04`/`0x05` (Eco ON/OFF) → `0x02` (AC toggle, unloaded) → `0x01` (Car toggle).
