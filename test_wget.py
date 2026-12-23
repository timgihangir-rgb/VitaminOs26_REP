#!/usr/bin/env python3
"""E2E-тест wget: загрузка файла по HTTP, -O, имя по умолчанию, chunked,
редирект, ошибка 404 и справка.

Требует собранные target/os.iso и target/os.img. Локальный HTTP-сервер
поднимается внутри теста на порту 8099 (гость видит хост как 10.0.2.2).
"""
import http.server
import json
import os
import re
import shutil
import socket
import ssl
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
QMP_PORT = 4453
HTTP_PORT = 8099
HTTPS_PORT = 8443
CERT_DIR = "/tmp/opencode/wget_test_cert"
VGA_DUMP = "/tmp/wget_vga.bin"
SERIAL_LOG = "/tmp/wget_serial.log"

PROMPT_RE = re.compile(r"\[\d+\]\s+[\w.-]+@[\w./-]*\$")
failures = []


def check(cond, msg):
    print(f"  [{'OK  ' if cond else 'FAIL'}] {msg}")
    if not cond:
        failures.append(msg)


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def log_message(self, *args):
        pass

    def do_GET(self):
        if self.path == "/hello.txt":
            data = b"HELLO FROM WGET\n"
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        elif self.path == "/chunked.txt":
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            for part in (b"CHUNK-ONE\n", b"CHUNK-TWO\n"):
                self.wfile.write(f"{len(part):X}\r\n".encode() + part + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
        elif self.path == "/redir.txt":
            self.send_response(302)
            self.send_header("Location", "/hello.txt")
            self.end_headers()
        elif self.path == "/tohttps":
            self.send_response(302)
            self.send_header("Location", f"https://10.0.2.2:{HTTPS_PORT}/secure.txt")
            self.end_headers()
        elif self.path == "/secure.txt":
            data = b"HTTPS SECRET BODY\n"
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        elif self.path == "/missing.txt":
            self.send_response(404)
            self.send_header("Content-Type", "text/plain")
            self.end_headers()
            self.wfile.write(b"NOT FOUND\n")
        elif self.path in ("/big.bin", "/securebig.bin"):
            # 200 КиБ — больше лимита одного вызова vfs_write (64 КиБ).
            data = b"BIGDATA-" * 25600
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        else:
            self.send_response(404)
            self.end_headers()


def start_server():
    srv = http.server.ThreadingHTTPServer(("0.0.0.0", HTTP_PORT), Handler)
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    return srv


def start_https_server():
    """TLS 1.3-сервер с самоподписанным сертификатом (wget не проверяет его)."""
    os.makedirs(CERT_DIR, exist_ok=True)
    cert, key = os.path.join(CERT_DIR, "cert.pem"), os.path.join(CERT_DIR, "key.pem")
    subprocess.run([
        "openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
        "-keyout", key, "-out", cert, "-days", "1", "-subj", "/CN=10.0.2.2",
    ], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    srv = http.server.ThreadingHTTPServer(("0.0.0.0", HTTPS_PORT), Handler)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_3
    ctx.load_cert_chain(cert, key)
    srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    return srv


def qmp_connect(qemu, attempts=40):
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


def qmp_hmp(s, cmd):
    s.send((json.dumps({"execute": "human-monitor-command",
                        "arguments": {"command-line": cmd}}) + "\n").encode())
    time.sleep(0.25)
    try:
        s.recv(65536)
    except Exception:
        pass


def sendkey(s, key, pause=0.06):
    qmp_hmp(s, f"sendkey {key}")
    time.sleep(pause)


KEY_MAP = {" ": "spc", "-": "minus", ".": "dot", "/": "slash",
           ":": "shift-semicolon", "_": "shift-minus", "=": "equal"}


def type_line(s, text, settle=1.0):
    for ch in text:
        sendkey(s, KEY_MAP.get(ch, ch), 0.05)
    sendkey(s, "ret")
    time.sleep(settle)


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


def dump_vga(s):
    qmp_hmp(s, f'pmemsave {vga_addr()} 65536 "{VGA_DUMP}"')
    time.sleep(0.4)


def screen():
    try:
        data = open(VGA_DUMP, "rb").read()
    except FileNotFoundError:
        return ""
    cols, rows_ = grid()
    out = []
    for row in range(rows_):
        chars = []
        for col in range(cols):
            ch = data[row * cols * 2 + col * 2]
            chars.append(chr(ch) if 32 <= ch < 127 else " ")
        out.append("".join(chars))
    return "\n".join(out)


def main():
    for p in (VGA_DUMP, SERIAL_LOG):
        try:
            os.remove(p)
        except OSError:
            pass
    # Свежий образ: target/os.img может быть перезаписан запущенным QEMU
    # (ядро создаёт /dev и логи прямо на смонтированном диске).
    clean = "/tmp/wget_clean.img"
    img = "/tmp/wget_os.img"
    subprocess.run([sys.executable, os.path.join(HERE, "tools", "mkfs.py"),
                    clean, os.path.join(HERE, "target", "programs.list")],
                   check=True, stdout=subprocess.DEVNULL)
    shutil.copyfile(clean, img)

    srv = start_server()
    https = start_https_server()
    cmd = [
        "qemu-system-x86_64", "-cdrom", os.path.join(HERE, "target", "os.iso"),
        "-boot", "order=d", "-drive", f"file={img},format=raw,if=ide",
        "-display", "none", "-no-reboot",
        "-netdev", "user,id=n0", "-device", "rtl8139,netdev=n0",
        "-qmp", f"tcp:127.0.0.1:{QMP_PORT},server,nowait",
        "-serial", f"file:{SERIAL_LOG}",
    ]
    subprocess.run(["pkill", "-f", f"tcp:127.0.0.1:{QMP_PORT}"],
                   stderr=subprocess.DEVNULL)
    time.sleep(0.5)
    print("Starting QEMU")
    qemu = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    try:
        s = qmp_connect(qemu)
        booted = False
        for i in range(40):
            time.sleep(1)
            dump_vga(s)
            t = screen()
            if "press Enter" in t:
                sendkey(s, "ret")
                continue
            if PROMPT_RE.search(t):
                booted = True
                print(f"  shell ready at t={i+1}s")
                break
        check(booted, "shell prompt appeared")
        if not booted:
            print(screen())
            return

        print("\n== download with -o ==")
        type_line(s, "wget -o /tmp/got.txt http://10.0.2.2:8099/hello.txt",
                  settle=5.0)
        dump_vga(s)
        check("bytes saved" in screen(), "wget reported bytes saved")
        type_line(s, "clear")
        type_line(s, "cat /tmp/got.txt", settle=1.5)
        dump_vga(s)
        check("HELLO FROM WGET" in screen(), "downloaded file content matches")

        print("\n== default output name ==")
        type_line(s, "wget http://10.0.2.2:8099/hello.txt", settle=5.0)
        dump_vga(s)
        check("saving to 'hello.txt'" in screen(),
              "default name taken from URL path")
        type_line(s, "clear")
        type_line(s, "cat hello.txt", settle=1.5)
        dump_vga(s)
        check("HELLO FROM WGET" in screen(), "default-named file has content")

        print("\n== chunked ==")
        type_line(s, "wget -o /tmp/ch.txt http://10.0.2.2:8099/chunked.txt",
                  settle=5.0)
        type_line(s, "clear")
        type_line(s, "cat /tmp/ch.txt", settle=1.5)
        dump_vga(s)
        t = screen()
        check("CHUNK-ONE" in t and "CHUNK-TWO" in t,
              "chunked response decompressed")

        print("\n== large file (200 KiB, http) ==")
        type_line(s, "wget -o /tmp/big.bin http://10.0.2.2:8099/big.bin",
                  settle=12.0)
        dump_vga(s)
        t = screen()
        check("204800" in t and "bytes saved" in t,
              "wget reported 204800 bytes saved")
        type_line(s, "clear")
        type_line(s, "ls /tmp", settle=1.5)
        dump_vga(s)
        check("big.bin" in screen() and "204800" in screen(),
              "large file created with full size")

        print("\n== large file (200 KiB, https) ==")
        type_line(s, "wget -o /tmp/sbig.bin https://10.0.2.2:8443/securebig.bin",
                  settle=15.0)
        dump_vga(s)
        t = screen()
        check("204800" in t and "bytes saved" in t,
              "wget over TLS reported 204800 bytes saved")
        type_line(s, "clear")
        type_line(s, "ls /tmp", settle=1.5)
        dump_vga(s)
        check("sbig.bin" in screen(), "large TLS download created")

        print("\n== redirect ==")
        type_line(s, "wget -o /tmp/rd.txt http://10.0.2.2:8099/redir.txt",
                  settle=6.0)
        type_line(s, "clear")
        type_line(s, "cat /tmp/rd.txt", settle=1.5)
        dump_vga(s)
        check("HELLO FROM WGET" in screen(), "302 redirect followed")

        print("\n== 404 ==")
        type_line(s, "clear")
        type_line(s, "wget http://10.0.2.2:8099/missing.txt", settle=5.0)
        dump_vga(s)
        check("server returned" in screen(), "404 reported as HTTP error")

        print("\n== https ==")
        type_line(s, "wget -o /tmp/https.txt https://10.0.2.2:8443/secure.txt",
                  settle=10.0)
        dump_vga(s)
        check("bytes saved" in screen(), "HTTPS download reported bytes saved")
        type_line(s, "clear")
        type_line(s, "cat /tmp/https.txt", settle=1.5)
        dump_vga(s)
        check("HTTPS SECRET BODY" in screen(), "HTTPS downloaded content matches")

        print("\n== http -> https redirect ==")
        type_line(s, "wget -o /tmp/xr.txt http://10.0.2.2:8099/tohttps",
                  settle=10.0)
        type_line(s, "clear")
        type_line(s, "cat /tmp/xr.txt", settle=1.5)
        dump_vga(s)
        check("HTTPS SECRET BODY" in screen(), "redirect from http to https followed")

        print("\n== help ==")
        type_line(s, "wget --help", settle=1.5)
        dump_vga(s)
        check("usage: wget" in screen(), "--help prints usage")

        print("\n== shell alive ==")
        type_line(s, "echo wget-tests-done", settle=1.0)
        dump_vga(s)
        check("wget-tests-done" in screen(), "shell alive after all tests")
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
        https.shutdown()

    print()
    if failures:
        print(f"WGET FAIL — {len(failures)} check(s) failed:")
        for f in failures:
            print("  -", f)
        sys.exit(1)
    print("WGET OK — all checks passed")


if __name__ == "__main__":
    main()
