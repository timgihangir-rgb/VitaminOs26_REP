#!/usr/bin/env python3
"""E2E-тест сохранения файла из браузера web (клавиша key_save).

Проверяет: предзаполненное имя из URL, сохранение в текущий каталог,
переопределение имени и save_dir через конфиг, целостность записанных байт.
"""
import os
import shutil
import subprocess
import sys
import time

import test_wget as w

w.QMP_PORT = 4455
w.VGA_DUMP = "/tmp/web_save_vga.bin"
w.SERIAL_LOG = "/tmp/web_save_serial.log"
# '>' требует Shift+'.' — без этого редирект в конфиг не набирается.
w.KEY_MAP[">"] = "shift-dot"

failures = []


def check(cond, msg):
    print(f"  [{'OK  ' if cond else 'FAIL'}] {msg}")
    if not cond:
        failures.append(msg)


def main():
    for p in (w.VGA_DUMP, w.SERIAL_LOG):
        try:
            os.remove(p)
        except OSError:
            pass
    clean = "/tmp/web_save_clean.img"
    img = "/tmp/web_save.img"
    subprocess.run([sys.executable, os.path.join(w.HERE, "tools", "mkfs.py"),
                    clean, os.path.join(w.HERE, "target", "programs.list")],
                   check=True, stdout=subprocess.DEVNULL)
    shutil.copyfile(clean, img)

    srv = w.start_server()  # /hello.txt -> "HELLO FROM WGET\n"
    cmd = [
        "qemu-system-x86_64", "-cdrom", os.path.join(w.HERE, "target", "os.iso"),
        "-boot", "order=d", "-drive", f"file={img},format=raw,if=ide",
        "-display", "none", "-no-reboot",
        "-netdev", "user,id=n0", "-device", "rtl8139,netdev=n0",
        "-qmp", f"tcp:127.0.0.1:{w.QMP_PORT},server,nowait",
        "-serial", f"file:{w.SERIAL_LOG}",
    ]
    subprocess.run(["pkill", "-f", f"tcp:127.0.0.1:{w.QMP_PORT}"],
                   stderr=subprocess.DEVNULL)
    time.sleep(0.5)
    print("Starting QEMU")
    qemu = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    try:
        s = w.qmp_connect(qemu)
        booted = False
        for i in range(40):
            time.sleep(1)
            w.dump_vga(s)
            t = w.screen()
            if "press Enter" in t:
                w.sendkey(s, "ret")
                continue
            if w.PROMPT_RE.search(t):
                booted = True
                print(f"  shell ready at t={i+1}s")
                break
        check(booted, "shell prompt appeared")
        if not booted:
            print(w.screen())
            return

        print("\n== save with default name ==")
        w.type_line(s, "web http://10.0.2.2:8099/hello.txt", settle=5.0)
        w.dump_vga(s)
        check("HELLO FROM WGET" in w.screen(), "page rendered in web")
        w.sendkey(s, "s")
        time.sleep(0.5)
        w.dump_vga(s)
        t = w.screen()
        check("Save as:" in t and "hello.txt" in t,
              "save prompt shows name derived from URL")
        w.sendkey(s, "ret")
        time.sleep(0.8)
        w.dump_vga(s)
        check("saved" in w.screen(), "save reported success in status bar")
        w.sendkey(s, "q")
        time.sleep(1.5)
        w.type_line(s, "clear")
        w.type_line(s, "cat hello.txt", settle=1.5)
        w.dump_vga(s)
        check("HELLO FROM WGET" in w.screen(),
              "saved file content matches response body")

        print("\n== custom name + save_dir from config ==")
        w.type_line(s, "echo save_dir = /tmp > /tmp/w.conf", settle=1.0)
        w.type_line(s, "echo key_save = s >> /tmp/w.conf", settle=1.0)
        w.type_line(s, "web -c /tmp/w.conf http://10.0.2.2:8099/hello.txt",
                    settle=5.0)
        w.dump_vga(s)
        check("HELLO FROM WGET" in w.screen(), "page loaded with custom config")
        w.sendkey(s, "s")
        time.sleep(0.5)
        #Стираем предзаполненное имя «hello.txt» (9 символов).
        for _ in range(9):
            w.sendkey(s, "backspace", 0.05)
        w.type_line(s, "custom.bin", settle=0.8)
        w.dump_vga(s)
        check("saved" in w.screen(), "custom name saved")
        w.sendkey(s, "q")
        time.sleep(1.5)
        w.type_line(s, "clear")
        w.type_line(s, "cat /tmp/custom.bin", settle=1.5)
        w.dump_vga(s)
        check("HELLO FROM WGET" in w.screen(),
              "file written to save_dir with custom name")

        print("\n== save large file (200 KiB) ==")
        w.type_line(s, "web http://10.0.2.2:8099/big.bin", settle=8.0)
        w.dump_vga(s)
        check("BIGDATA" in w.screen(), "large binary page loaded in web")
        w.sendkey(s, "s")
        time.sleep(0.6)
        w.sendkey(s, "ret")
        time.sleep(1.5)
        w.dump_vga(s)
        check("204800" in w.screen() and "saved" in w.screen(),
              "web saved 204800 bytes")
        w.sendkey(s, "q")
        time.sleep(1.5)
        w.type_line(s, "clear")
        w.type_line(s, "ls", settle=1.5)
        w.dump_vga(s)
        check("big.bin" in w.screen() and "204800" in w.screen(),
              "large file created with full size")

        print("\n== shell alive ==")
        w.type_line(s, "echo web-save-done", settle=1.0)
        w.dump_vga(s)
        check("web-save-done" in w.screen(), "shell alive after web save")
        s.close()
    except Exception as e:
        import traceback
        traceback.print_exc()
        failures.append(f"harness error: {e}")
    finally:
        qemu.terminate()
        time.sleep(1)
        if qemu.poll() is None:
            qemu.kill()
        qemu.wait()
        srv.shutdown()

    print()
    if failures:
        print(f"WEB SAVE FAIL — {len(failures)} check(s) failed:")
        for f in failures:
            print("  -", f)
        sys.exit(1)
    print("WEB SAVE OK — all checks passed")


if __name__ == "__main__":
    main()
