# ESP32-WROOM-32 SWD probe

The probe runs third-party firmware, [bkuschak/cmsis_dap_tcp_esp32](https://github.com/bkuschak/cmsis_dap_tcp_esp32) (Apache License 2.0), an ESP-IDF project that exposes a CMSIS-DAP SWD adapter over TCP. The maintainer's working copy is at `/workspace/cmsis-dap-probe/`. The upstream source is not vendored here.

- `anker757-swd.cfg`: OpenOCD configuration, saved with the earlier SoftAP address (`192.168.4.1`). For the Station-mode probe actually used to flash the controller, change `cmsis-dap tcp host` to `10.30.5.218`.
- `openocd-flash-plan.md`: the original flashing plan, retained for reference. Its halt and write commands were superseded by the method in the main writeup.

See [CUSTOM-FIRMWARE.md](../../CUSTOM-FIRMWARE.md) for the probe's board configuration, dependencies, build and flashing steps, and the corrected controller flashing procedure.
