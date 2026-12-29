#!/usr/bin/env python3
"""Logger for the Anker 757 dual-line UART sniffer (ESP32-S3-Zero over native USB).

Examples:
  python tools/sniff.py                              # log until Ctrl-C
  python tools/sniff.py --cmd status --seconds 10     # send a command, capture 10 s
  python tools/sniff.py --cmd "baud A 115200" --cmd "fmt B 8E1" --seconds 30

Handles the USB port disappearing / re-enumerating after a reset, and tries not to
reset the board when opening the port (DTR/RTS left deasserted).
"""
import argparse
import datetime as dt
import glob
import os
import sys
import time

import serial

DEFAULT_PORT = "/dev/cu.usbmodem1201"
BASE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG_DIR = os.path.join(BASE, "logs")


def find_port(preferred):
    if os.path.exists(preferred):
        return preferred
    cands = sorted(glob.glob("/dev/cu.usbmodem*"))
    return cands[0] if cands else None


def open_port(preferred, baud, wait_s=15.0):
    deadline = time.time() + wait_s
    last_err = None
    while time.time() < deadline:
        p = find_port(preferred)
        if p:
            try:
                s = serial.Serial()
                s.port = p
                s.baudrate = baud
                s.timeout = 0.1
                s.dtr = False
                s.rts = False
                s.open()
                return s, p
            except (serial.SerialException, OSError) as e:
                last_err = e
        time.sleep(0.25)
    raise SystemExit(f"could not open {preferred}: {last_err}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default=DEFAULT_PORT)
    ap.add_argument("--baud", type=int, default=115200, help="USB CDC baud (ignored by native USB, default 115200)")
    ap.add_argument("--cmd", action="append", default=[], help="command to send after opening (repeatable)")
    ap.add_argument("--seconds", type=float, default=None, help="capture duration; default: run until Ctrl-C")
    ap.add_argument("--log", default=None, help="log file path (default logs/sniff-<timestamp>.log)")
    ap.add_argument("--reset", action="store_true", help="reset the board via USB-Serial/JTAG before capturing")
    args = ap.parse_args()

    os.makedirs(LOG_DIR, exist_ok=True)
    log_path = args.log or os.path.join(LOG_DIR, "sniff-" + dt.datetime.now().strftime("%Y%m%d-%H%M%S") + ".log")
    log = open(log_path, "a", buffering=1)

    def emit(text, prefix=True):
        stamp = dt.datetime.now().strftime("%H:%M:%S.%f")[:-3]
        line = f"{stamp} {text}" if prefix else text
        print(line, flush=True)
        log.write(line + "\n")

    emit(f"# logger start port={args.port} log={log_path}", prefix=False)

    if args.reset:
        import subprocess
        subprocess.run([sys.executable, "-m", "esptool", "--port", args.port, "--after", "hard_reset", "chip_id"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.5)

    ser, port = open_port(args.port, args.baud)
    emit(f"# opened {port}", prefix=False)

    pending = list(args.cmd)
    cmd_sent_at = None
    start = time.time()
    buf = b""
    reconnects = 0
    try:
        while True:
            if args.seconds is not None and time.time() - start >= args.seconds:
                break
            # send queued commands shortly after open so the board is ready
            if pending and time.time() - start > 0.3 and (cmd_sent_at is None or time.time() - cmd_sent_at > 0.3):
                c = pending.pop(0)
                try:
                    ser.write((c + "\n").encode())
                    ser.flush()
                    emit(f"# >> {c}", prefix=False)
                    cmd_sent_at = time.time()
                except (serial.SerialException, OSError):
                    pending.insert(0, c)
            try:
                data = ser.read(ser.in_waiting or 1)
            except (serial.SerialException, OSError) as e:
                emit(f"# port lost ({e}); waiting for re-enumeration", prefix=False)
                try:
                    ser.close()
                except Exception:
                    pass
                ser, port = open_port(args.port, args.baud, wait_s=60)
                reconnects += 1
                emit(f"# reopened {port}", prefix=False)
                buf = b""
                continue
            if not data:
                continue
            buf += data
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                emit(raw.decode("utf-8", "replace").rstrip("\r"))
    except KeyboardInterrupt:
        pass
    finally:
        if buf:
            emit(buf.decode("utf-8", "replace"))
        try:
            ser.close()
        except Exception:
            pass
        emit(f"# logger end reconnects={reconnects}", prefix=False)
        log.close()
        print(f"log written to {log_path}", file=sys.stderr)


if __name__ == "__main__":
    main()
