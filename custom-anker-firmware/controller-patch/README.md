# STM32 controller patch

This patch adds a receiver and command dispatcher to USART3 of the Anker 757 controller (stock build Jul 13 2022). The monitor ESP32 can then send four-byte frames to ping the controller and control its AC output, LCD, LED bar, and Eco mode. The patch changes only four 1 KB flash pages (78, 20, 65, and finally 18, which holds the application length and CRC) and leaves the bootloader untouched. It has been flashed and verified on the reference unit.

The **deployed patched controller image** is included in this directory:

- `anker757-controller-patched.bin` — the full 128 KB patched image currently running on the reference unit. SHA-256 `58e4f8ad274bab4ca42b59d5bd88543913fb988cf6523ada148801404eea97f9`.

Because the repository `.gitignore` excludes `*.bin`, a negation rule (`!custom-anker-firmware/controller-patch/*.bin`) keeps this image tracked.

Not committed here (kept on the maintainer's working machine): the full 128 KB stock backup `anker757-controller.bin` (SHA-256 `5944c10ef9af880a843555a6224fd4d649e2bac7782c8815ef46a10bcaeb752d`), the four modified 1 KB page images (`pages/`), and the patch source/build script (`patch.s`, `build_patch.py`). Ask if you want the stock backup added for self-contained recovery.

The design notes in [control-patch-design.md](control-patch-design.md) were written before installation, so their status line and some original flashing steps are out of date. See [CUSTOM-FIRMWARE.md](../../CUSTOM-FIRMWARE.md) for the procedure that was used and for the commands exposed by the monitor.
