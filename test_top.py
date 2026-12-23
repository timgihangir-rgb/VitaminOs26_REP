#!/usr/bin/env python3
"""Проверка /bin/top как ring-3 программы в стиле htop."""
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.abspath(__file__))
QMP_PORT = 4452
VGA_DUMP = "/tmp/top_vga.bin"
SERIAL_LOG = "/tmp/top_serial.log"
IMG = "/tmp/top_os.img"
PROMPT_RE = re.compile(r"\[\d+\]\s+[\w.-]+@[\w./-]*\$")

failures = []


def check(cond, msg):
    print(f"  [{'OK  ' if cond else 'FAIL'}] {msg}")
    if not cond:
        failures.append(msg)


def qmp_connect(qemu, attempts=20):
    for _ in range(attempts):
        if qemu.poll() is not None:
            raise RuntimeError("QEMU exited before QMP was up")
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            s.settimeout(10)
            s.connect(("127.0.0.1", QMP_PORT))
            s.recv(4096)
            s.send((json.dumps({"execute": "qmp_capabilities"}) + "\n").encode())
            s.recv(4096)
            return s
        except (ConnectionRefusedError, OSError):
            s.close()
            time.sleep(0.5)
    raise RuntimeError("QMP socket never became available")


def hmp(s, cmd):
    s.send((json.dumps({
        "execute": "human-monitor-command",
        "arguments": {"command-line": cmd},
    }) + "\n").encode())
    time.sleep(0.2)
    try:
        return s.recv(65536)
    except Exception:
        return b""


KEY_MAP = {" ": "spc", "/": "slash", ".": "dot", ":": "shift-semicolon"}


def key(s, name, pause=0.05):
    hmp(s, f"sendkey {name}")
    time.sleep(pause)


def type_line(s, text):
    for ch in text:
        key(s, KEY_MAP.get(ch, ch), 0.02)
    time.sleep(0.1)
    key(s, "ret", 0.2)


def vga_addr():
    try:
        log = open(SERIAL_LOG, errors="replace").read()
    except OSError:
        return "0xb8000"
    m = re.search(r"vga shadow phys=(0x[0-9a-fA-F]+)", log)
    return m.group(1) if m else "0xb8000"


def grid():
    try:
        log = open(SERIAL_LOG, errors="replace").read()
    except OSError:
        return 80, 30
    m = re.search(r"grid=(\d+)x(\d+)", log)
    return (int(m.group(1)), int(m.group(2))) if m else (80, 30)


def dump(s):
    hmp(s, f'pmemsave {vga_addr()} 65536 "{VGA_DUMP}"')
    time.sleep(0.3)
    cols, rows_ = grid()
    try:
        data = open(VGA_DUMP, "rb").read()
    except FileNotFoundError:
        return []
    out = []
    for r in range(rows_):
        row = []
        for c in range(cols):
            ch = data[r * cols * 2 + c * 2]
            row.append(chr(ch) if 32 <= ch < 127 else " ")
        out.append("".join(row))
    return out


def text(lines):
    return "\n".join(lines)


def sel_row(lines):
    for r in range(5, len(lines) - 2):
        if lines[r][:1] == ">":
            return r
    return -1


shutil.copyfile(os.path.join(ROOT, "target", "os.img"), IMG)
for p in (SERIAL_LOG, VGA_DUMP):
    try:
        os.remove(p)
    except OSError:
        pass

qemu_cmd = [
    "qemu-system-x86_64", "-cdrom", os.path.join(ROOT, "target", "os.iso"),
    "-boot", "order=d", "-drive", f"file={IMG},format=raw,if=ide",
    "-display", "none", "-no-reboot",
    "-qmp", f"tcp:127.0.0.1:{QMP_PORT},server,nowait",
    "-serial", f"file:{SERIAL_LOG}",
]
subprocess.run(["pkill", "-f", f"qmp tcp:127.0.0.1:{QMP_PORT}"],
               stderr=subprocess.DEVNULL)
time.sleep(0.5)
qemu = subprocess.Popen(qemu_cmd, stdout=subprocess.DEVNULL,
                        stderr=subprocess.DEVNULL)

try:
    s = qmp_connect(qemu)
    ready = False
    for i in range(60):
        time.sleep(1)
        lines = dump(s)
        if "press Enter" in text(lines):
            key(s, "ret", 0.2)
        if PROMPT_RE.search(text(lines)):
            ready = True
            break
    check(ready, "shell prompt appeared")
    if not ready:
        sys.exit(1)

    print("\n== /bin/top ==")
    type_line(s, "top")
    time.sleep(1.5)
    lines = dump(s)
    t = text(lines)
    check("top - up" in t and "load average" in t, "title with uptime and load")
    check("CPU[" in t and "tasks:" in t and "running" in t, "CPU meter and task counters")
    check("Mem[" in t and "Heap[" in t, "memory and heap meters")
    check("PID" in lines[4] and "USER" in lines[4] and
          "TIME+" in lines[4] and "CPU%" in lines[4] and
          "COMMAND" in lines[4], "column headers")
    check("ticker" in t, "process table lists kernel services")
    check("F1 Help" in t and "F9 Kill" in t and "Quit" in t, "function key hints")

    before = sel_row(lines)
    key(s, "down", 0.3)
    after = sel_row(dump(s))
    check(before >= 0 and after > before, f"down moves selection ({before} -> {after})")

    key(s, "right", 0.3)
    t = text(dump(s))
    check("COMMAND" in t, "sort field switch keeps the UI alive")

    # Сортировка по PID: Home выбирает shell (0), два Down — ticker (2).
    key(s, "right", 0.2)
    key(s, "home", 0.2)
    key(s, "down", 0.2)
    key(s, "down", 0.2)
    key(s, "k", 0.2)
    key(s, "y", 0.3)
    check("killed pid 2" in text(dump(s)), "k kills the selected task")

    print("\n== quit and shell ==")
    key(s, "q", 0.5)
    time.sleep(0.5)
    lines = dump(s)
    check(PROMPT_RE.search(text(lines)) is not None, "q returns to shell prompt")
    type_line(s, "echo ok")
    check("ok" in text(dump(s)), "shell is responsive after top")
    s.close()
except Exception as e:
    print(f"Error: {e}")
    import traceback
    traceback.print_exc()
    failures.append(f"harness error: {e}")
finally:
    qemu.terminate()
    time.sleep(1)
    if qemu.poll() is None:
        qemu.kill()
    qemu.wait()

print(f"\nQEMU exit code: {qemu.returncode}")
if failures:
    print(f"\n{len(failures)} check(s) FAILED:")
    for f in failures:
        print(f"  - {f}")
    sys.exit(1)
print("\nALL CHECKS PASSED")
