#!/usr/bin/env python3
"""Создаёт образ диска VitaminOS26 с ФС VITAFS2 (см. docs/fs.md).

Формат: суперблок "VITAFS2\0" в блоке 0, WAL в блоках 1..64, таблица
групповых дескрипторов в блоках 65..72, далее группы по 8192 блока
(битмап блоков, битмап inode, таблица inode 256 Б, данные). Каталоги —
записи переменной длины с "."/".."; inode поддерживают прямые и
одинарные/двойные/тройные косвенные блоки.

Использование: mkfs.py <img> <programs.list>
где programs.list — строки "имя<TAB>путь-к-elf".
"""
import hashlib
import os
import struct
import sys

import vitafs2
from vitafs2 import (
    BLOCK, MAGIC, VERSION, JOURNAL_START, JOURNAL_BLOCKS, GDT_START,
    GDT_BLOCKS, GROUP0_START, BLOCKS_PER_GROUP, INODES_PER_GROUP,
    INODE_SIZE, INODE_TABLE_BLOCKS, GROUP_META_BLOCKS, ROOT_INODE,
    DIRECT_BLOCKS, PTRS_PER_BLOCK, TYPE_FILE, TYPE_DIR, TYPE_SYMLINK,
    TYPE_CHARDEV, TYPE_FREE, MAX_GROUPS,
)

SECTOR = 512
IMG_SIZE = 8 * 1024 * 1024
TOTAL_BLOCKS = IMG_SIZE // BLOCK
MAX_TOTAL_BLOCKS = GROUP0_START + MAX_GROUPS * BLOCKS_PER_GROUP
KERNEL_NAME = "vitamin_os26.elf"
FIRST_UID = 1000

TYPE_FILE = 1
TYPE_DIR = 2

# TEMP(3.2): clock/crashy исключены - латентная порча контекста при спавне
# задач под вытеснением (см. bigtodo, блокер zero-ctx). Вернуть после фикса.
#
# login ... session - программа входа, которую init запускает перед сеансом.
# Её внешний вид настраивается в /etc/login.conf (LOGIN_CONF ниже).
RC_CONF = ("# VitaminOS26 init services\n"
           "ticker builtin respawn\n"
           "login bin login session\n"
           "# Graphical desktop (starts after login, as the logged-in user)\n"
           "gfxsrv bin desktop\n"
           "# Per-user sound server (reads ~/audio.conf after login)\n"
           "sndsrv bin desktop\n")

# Конфиг fetch: какие строки сводки показывать и в каком порядке.
# Одна строка = один ключ; порядок строк = порядок вывода. Строки с '=' —
# параметры рисунка и цвета. Полный список ключей: `fetch --list`.
#
# Держим в одном списке с DEFAULT_KEYS в programs/fetch/main.rs: если там
# добавится новый пункт, дефолтный вывод без конфига не изменится, а с этим
# файлом — да, и это будет заметно в тестах.
FETCH_CONF = """\
# /etc/fetch.conf - what the `fetch` command displays.
#
# A line without '=' adds an item to the output (line order = output order).
# A line with '=' sets an option: art, color.
#
# art   = capsule | pill | vcircle | none
# color = on | off

os
host
kernel
uptime
tasks
shell
terminal
display
cpu
cores
arch
flags
memory
disk
fs
block
net
input
acpi
bootloader
clock

art = vcircle
color = on
"""

# Конфиг web: lynx-подобного браузера. Формат `ключ = значение`,
# `#` и `;` — комментарии. Полный список: `web --help`.
#
# Почти всё здесь необязательно: без файла web работает как раньше, с
# заводскими значениями. В частности, start_url пуст — тогда `web` без
# аргументов печатает справку, а не лезет в сеть сам.
WEB_CONF = """\
# /etc/web.conf - settings for the `web` mini-browser.
#
#   web                      open start_url (empty = show help)
#   web [-c PATH] host [port [path]] | url
#
# Command-line arguments override this file.

; Network ---------------------------------------------------------------
# What to open without arguments. Empty = show help.
start_url =
# Request headers. accept_encoding is empty on purpose: the browser has no
# gzip decompression, so announcing an encoding would yield garbled text.
user_agent = VitaminOS-web/1.0
accept = text/html
# Russian is requested first: sites that let you choose a language open the
# Russian version. Empty = no Accept-Language header is sent.
accept_language = ru-RU,ru;q=0.9,en;q=0.8
accept_encoding =
# Port to use when the URL has no scheme. Useful for a local server on 8080:
# just type `web 10.0.2.2` instead of `web 10.0.2.2 8080 /`.
default_port = 80
# Timeouts in PIT ticks (1000 Hz): connect / send / recv.
timeout_connect = 8000
timeout_send = 8000
timeout_recv = 40000
# Download limit in bytes; 0 = as much as fits in the buffer (1 MiB).
max_download = 0
max_redirects = 5

# Screen ----------------------------------------------------------------
# Text width, 40..74. Smaller is narrower, but 74 is the ceiling.
width = 74
# [N] link labels and the status bar at the bottom (Ln / Lnk / URL).
link_numbers = on
status_bar = on
show_url = on
# Print the status line and response headers before the page text.
show_headers = off
# off = monochrome (the whole interface in grey).
color = on

# Behaviour -------------------------------------------------------------
# Back-button depth, 0..12. history = 0 - no history.
history = 12

# Keys ------------------------------------------------------------------
key_quit = q
key_back = h
key_goto = g
# Save the current page/file body to disk (default name comes from the URL).
key_save = s
# Where to save it; empty = current directory.
save_dir =
"""

# Конфиг экрана входа: /etc/login.conf. Формат `ключ = значение`,
# `#` и `;` - комментарии. Программа входа читает его при каждом старте,
# значения по умолчанию совпадают с заводаскими в programs/login/main.c.
# Цвета: black, blue, green, cyan, red, magenta, brown, light_grey,
# dark_grey, light_blue, light_green, light_cyan, light_red, light_magenta,
# light_yellow, white (или число 0x00..0xFF).
LOGIN_CONF = """\
# /etc/login.conf - VitaminOS26 login screen.

; Texts -----------------------------------------------------------------
title = VitaminOS26 login
login_prompt = login:
password_prompt = password:
# %s is replaced with the name of the user who logged in.
welcome = Welcome, %s.
error = Login incorrect
too_many = Too many attempts
root_denied = root may not log in on the console; use sudouser

; Behaviour -------------------------------------------------------------
# How many consecutive failures are allowed, 1..10.
attempts = 3
# on = clear the screen before prompting.
clear_screen = on

; Layout ----------------------------------------------------------------
# Title row (0 = the very top) and prompt indentation.
title_row = 2
margin = 2

; Colors ----------------------------------------------------------------
color_title = light_green
color_prompt = white
color_error = light_red
color_success = light_green
"""

now = 0


class FsBuilder:
    """Обёртка над vitafs2.Image для удобного построения образа."""

    def __init__(self, total_blocks):
        self.total_blocks = total_blocks
        self.image = vitafs2.Image.new(total_blocks, now=now)
        self.img = self.image.raw
        self.next_inode = 3

    def _ensure_inode(self, ino, itype, perms=None, uid=0):
        node = self.image.read_inode(ino)
        if node is None or node["itype"] == TYPE_FREE:
            g = ino // INODES_PER_GROUP
            local = ino % INODES_PER_GROUP
            self.image._bit_set(self.image.ibms[g], local, True)
            if perms is None:
                perms = 0o755 if itype == TYPE_DIR else 0o644
            node = vitafs2.empty_inode(itype, perms=perms, uid=uid, now=now)
            self.image.write_inode(ino, node)
        self.next_inode = max(self.next_inode, ino + 1)

    def _next_free_inode(self):
        ino = self.next_inode
        while ino < self.image.sb["total_inodes"]:
            g = ino // INODES_PER_GROUP
            local = ino % INODES_PER_GROUP
            if not self.image._bit_get(self.image.ibms[g], local):
                break
            ino += 1
        if ino >= self.image.sb["total_inodes"]:
            raise SystemExit("иноды закончились")
        self.next_inode = ino + 1
        return ino

    def alloc_inode(self, itype, size=0, links=None, direct=None,
                    indirect1=0, ino=None, perms=None, uid=0):
        if ino is None:
            ino = self._next_free_inode()
        else:
            self.next_inode = max(self.next_inode, ino + 1)
        ino, node = self.image.alloc_inode(itype, perms=perms, uid=uid,
                                           ino=ino, now=now)
        if direct is not None:
            d = list(direct) + [0] * DIRECT_BLOCKS
            node["direct"] = d[:DIRECT_BLOCKS]
        node["indirect1"] = indirect1
        node["size"] = size
        if links is not None:
            node["links"] = links
        self.image.write_inode(ino, node)
        return ino

    def alloc_data(self, data):
        return self.image.alloc_block(data)

    def write_file(self, name, content, ino=None, uid=0, perms=None):
        if ino is None:
            ino = self._next_free_inode()
        else:
            self.next_inode = max(self.next_inode, ino + 1)
        self._ensure_inode(ino, TYPE_FILE, perms=perms or 0o644, uid=uid)
        ino = self.image.add_file(name, content, ino=ino, uid=uid,
                                  perms=perms, now=now)
        return ino

    def write_dir(self, entries, ino=None, perms=None, uid=0, parent=ROOT_INODE):
        if ino is None:
            ino = self._next_free_inode()
        else:
            self.next_inode = max(self.next_inode, ino + 1)
        self._ensure_inode(ino, TYPE_DIR, perms=perms or 0o755, uid=uid)
        ino = self.image.write_dir(entries, ino=ino, perms=perms, uid=uid,
                                   parent=parent, now=now)
        return ino


DESKTOP_SHORTCUTS = [
    ("Terminal.shortcut", "Terminal", "/bin/term", ""),
    ("Files.shortcut", "Files", "/bin/files", ""),
    ("Browser.shortcut", "Browser", "/bin/browser", ""),
    ("VITAWM.shortcut", "VITAWM", "/bin/vitawm", ""),
    ("Doom.shortcut", "DOOM", "/bin/doom", ""),
    ("Settings.shortcut", "Settings", "/bin/settings", ""),
    ("Viewer.shortcut", "Viewer", "/bin/viewer", ""),
    ("OpenTester.shortcut", "OpenTester", "/bin/opentester", ""),
]


def shortcut_bytes(title, target, args=""):
    return (f"title = {title}\ntarget = {target}\nargs = {args}\n").encode()


def make_desktop_dir(fsb, uid):
    entries = []
    for fname, title, target, args in DESKTOP_SHORTCUTS:
        ino = fsb.write_file(fname, shortcut_bytes(title, target, args), uid=uid)
        entries.append((fname, ino))
    return fsb.write_dir(entries, uid=uid)


def build_image(img_path, programs, size=IMG_SIZE, kernel=None, installer=False,
                users=None, extras=None):
    """users: [(name, password)] — учётные записи, зашитые прямо в образ.

    extras: [(имя, путь, uid)] — дополнительные файлы в /bin (кроме ELF-
    программ). По умолчанию пусто: игровые данные (например WAD) в образ не
    зашиваются, пользователь кладёт их сам.

    Нужны, чтобы собрать «предустановленный» образ: без них система при
    загрузке не спрашивает пароль (см. login.rs) и работает от root, и
    проверять вход и права не на чем."""
    global now
    import time
    now = int(time.time()) & 0xFFFFFFFF
    if extras is None:
        extras = []
    total_blocks = size // BLOCK
    if total_blocks * BLOCK != size:
        raise SystemExit("размер образа должен быть кратен 4096")
    if total_blocks > MAX_TOTAL_BLOCKS:
        raise SystemExit(f"образ слишком велик: максимум {MAX_TOTAL_BLOCKS * BLOCK} байт")
    fsb = FsBuilder(total_blocks)

    # Нумерация фиксирована: корень обязан быть инодом 2.
    n = len(programs) + len(extras)
    ino_bin, ino_elf_first = 3, 4
    ino_etc, ino_passwd, ino_shadow = 4 + n, 5 + n, 6 + n
    ino_hostname, ino_rcconf = 7 + n, 8 + n
    ino_home, ino_tmp, ino_var, ino_log = 9 + n, 10 + n, 11 + n, 12 + n
    nxt = 13 + n
    ino_boot = ino_kernel = ino_marker = None
    if kernel:
        ino_boot, ino_kernel = nxt, nxt + 1
        nxt += 2
    if installer:
        ino_marker = nxt
        nxt += 1
    ino_fetchconf = nxt
    nxt += 1
    ino_webconf = nxt
    nxt += 1
    ino_loginconf = nxt
    nxt += 1
    ino_vitaconf = nxt
    nxt += 1
    ino_gfxconf = nxt
    nxt += 1

    bin_entries = []
    for k, (name, path) in enumerate(programs):
        with open(path, "rb") as f:
            data = f.read()
        if not data.startswith(b"\x7fELF"):
            raise SystemExit(f"{path}: не ELF-файл")
        bin_entries.append((name, fsb.write_file(name, data,
                                                 ino=ino_elf_first + k)))
    for k, (name, path, uid) in enumerate(extras):
        with open(path, "rb") as f:
            data = f.read()
        bin_entries.append((name, fsb.write_file(
            name, data, ino=ino_elf_first + len(programs) + k, uid=uid)))

    # Учётные записи: /etc/passwd и /etc/shadow плюс домашний каталог с
    # владельцем. Формат совпадает с user.rs: pbkdf2-sha256(salt, пароль, N).
    passwd_lines, shadow_lines = [], []
    home_dirs = []
    fsb.next_inode = nxt
    for i, (uname, upass) in enumerate(users or []):
        uid = FIRST_UID + i
        salt = os.urandom(16).hex()
        iters = 100_000
        # pbkdf2_hmac возвращает bytes; .hexdigest() есть только у объекта
        # hashlib, а не у результата, - образ падал при зашивке учётных записей.
        digest = hashlib.pbkdf2_hmac(
            "sha256", upass.encode(), salt.encode(), iters
        ).hex()
        passwd_lines.append(f"{uname}:{uid}:/home/{uname}\n")
        shadow_lines.append(f"{uname}:pbkdf2-sha256:{iters}:{salt}:{digest}\n")
        home_dirs.append((uname, uid, fsb.alloc_inode(TYPE_DIR, 0, uid=uid)))

    fsb.write_file("passwd", "".join(passwd_lines).encode(), ino=ino_passwd)
    fsb.write_file("shadow", "".join(shadow_lines).encode(), ino=ino_shadow)
    fsb.write_file("hostname", b"VitaminOS26\n", ino=ino_hostname)
    fsb.write_file("rc.conf", RC_CONF.encode(), ino=ino_rcconf)
    history_ino = fsb.write_file("history.log", b"", perms=0o666)
    fsb.write_dir([("history.log", history_ino)], ino=ino_log)
    fsb.write_dir([("log", ino_log)], ino=ino_var)

    etc_entries = [("passwd", ino_passwd), ("shadow", ino_shadow),
                   ("hostname", ino_hostname), ("rc.conf", ino_rcconf)]
    fsb.write_file("fetch.conf", FETCH_CONF.encode(), ino=ino_fetchconf)
    etc_entries.append(("fetch.conf", ino_fetchconf))
    fsb.write_file("web.conf", WEB_CONF.encode(), ino=ino_webconf)
    etc_entries.append(("web.conf", ino_webconf))
    fsb.write_file("login.conf", LOGIN_CONF.encode(), ino=ino_loginconf)
    etc_entries.append(("login.conf", ino_loginconf))
    # Центральный конфиг системы. Заводская копия лежит в config/vita.conf и
    # включается в ядро через include_str! (src/config.rs), поэтому отдельной
    # строки в этом файле нет - образ получает ровно тот же текст.
    config_path = os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "config", "vita.conf"
    )
    with open(config_path, "rb") as f:
        vita_conf = f.read()
    fsb.write_file("vita.conf", vita_conf, ino=ino_vitaconf)
    etc_entries.append(("vita.conf", ino_vitaconf))
    # Графическое окружение: /etc/gfx.conf - общий резервный конфиг, а каждой
    # учётной записи кладём личную копию в /home/<user>/gfx.conf.
    gfx_config_path = os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "config", "gfx.conf"
    )
    with open(gfx_config_path, "rb") as f:
        gfx_conf = f.read()
    fsb.write_file("gfx.conf", gfx_conf, ino=ino_gfxconf)
    etc_entries.append(("gfx.conf", ino_gfxconf))
    # Звук: /etc/audio.conf - общий резервный конфиг, а каждому пользователю
    # кладём личную копию /home/<user>/audio.conf (владелец - сам пользователь).
    audio_config_path = os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "config", "audio.conf"
    )
    with open(audio_config_path, "rb") as f:
        audio_conf = f.read()
    audio_ino = fsb.write_file("audio.conf", audio_conf, uid=0)
    etc_entries.append(("audio.conf", audio_ino))
    # Терминал хранит свой конфиг только в домашней папке пользователя
    # (/root/term.conf и /home/<user>/term.conf); в /etc он не кладётся.
    term_config_path = os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "config", "term.conf"
    )
    with open(term_config_path, "rb") as f:
        term_conf = f.read()
    # Стандартный стартовый звук системы: /etc/startup.wav. Пользователь может
    # переопределить его личным ~/startup.wav; sndsrv сначала ищет домашний,
    # затем этот системный файл.
    startup_wav_path = os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "newstartup.wav"
    )
    if os.path.exists(startup_wav_path):
        with open(startup_wav_path, "rb") as f:
            startup_wav = f.read()
        startup_ino = fsb.write_file("startup.wav", startup_wav, uid=0)
        etc_entries.append(("startup.wav", startup_ino))
    home_entries = []
    for uname, uid, home_ino in home_dirs:
        cfg_ino = fsb.write_file("gfx.conf", gfx_conf, uid=uid)
        audio_home_ino = fsb.write_file("audio.conf", audio_conf, uid=uid)
        term_home_ino = fsb.write_file("term.conf", term_conf, uid=uid)
        desktop_ino = make_desktop_dir(fsb, uid)
        fsb.write_dir([("gfx.conf", cfg_ino),
                       ("audio.conf", audio_home_ino),
                       ("term.conf", term_home_ino),
                       ("Desktop", desktop_ino)], ino=home_ino, uid=uid)
        home_entries.append((uname, home_ino))
    # Домашняя папка root: /root/term.conf и /root/Desktop с ярлыками.
    root_term_ino = fsb.write_file("term.conf", term_conf, uid=0)
    root_home_ino = fsb.write_dir(
        [("term.conf", root_term_ino),
         ("Desktop", make_desktop_dir(fsb, 0))], uid=0)
    if installer:
        fsb.write_file("installer", b"1\n", ino=ino_marker)
        etc_entries.append(("installer", ino_marker))
    root_entries = [("bin", ino_bin), ("etc", ino_etc), ("home", ino_home),
                    ("tmp", ino_tmp), ("var", ino_var),
                    ("root", root_home_ino)]
    if kernel:
        with open(kernel, "rb") as f:
            kdata = f.read()
        if not kdata.startswith(b"\x7fELF"):
            raise SystemExit(f"{kernel}: не ELF-файл")
        fsb.write_file(KERNEL_NAME, kdata, ino=ino_kernel)
        fsb.write_dir([(KERNEL_NAME, ino_kernel)], ino=ino_boot)
        root_entries.append(("boot", ino_boot))

    fsb.write_dir(bin_entries, ino=ino_bin)
    fsb.write_dir(etc_entries, ino=ino_etc)
    fsb.write_dir(home_entries, ino=ino_home)
    # /tmp доступен всем на запись (как /tmp в настоящих системах): иначе
    # пользователю негде складывать временные файлы.
    fsb.write_dir([], ino=ino_tmp, perms=0o1777)
    fsb.write_dir(root_entries, ino=ROOT_INODE)
    fsb.image.fix_tree()
    fsb.image.finalize()
    with open(img_path, "wb") as f:
        f.write(fsb.image.raw)
    used_blocks = sum(1 for b in range(total_blocks)
                      if (b >= GROUP0_START and fsb.image.data_block_ok(b)))
    used_blocks = 0
    for g in range(fsb.image.sb["group_count"]):
        actual = vitafs2.group_blocks(total_blocks, g)
        used_blocks += sum(1 for bit in range(actual)
                           if fsb.image._bit_get(fsb.image.bbms[g], bit))
    print(f"Disk image: {img_path} ({total_blocks} blocks, "
          f"{used_blocks} used; {fsb.next_inode - 1} inodes; "
          f"{len(programs)} program(s))")

def main():
    import argparse
    p = argparse.ArgumentParser(description="Собрать образ VITAFS")
    p.add_argument("img")
    p.add_argument("programs_list")
    p.add_argument("--size", type=lambda s: int(s, 0), default=IMG_SIZE,
                   help="размер образа в байтах (по умолчанию 8 МиБ)")
    p.add_argument("--kernel", default=None,
                   help="ELF ядра -> /boot/" + KERNEL_NAME)
    p.add_argument("--installer", action="store_true",
                   help="добавить маркер /etc/installer")
    p.add_argument("--user", action="append", default=[], metavar="NAME:PASS",
                   help="зашить учётную запись (uid %d+); можно указать "
                        "несколько раз" % FIRST_UID)
    args = p.parse_args()

    users = []
    for spec in args.user:
        name, _, password = spec.partition(":")
        if not name or not password:
            raise SystemExit("--user ожидает NAME:PASSWORD")
        users.append((name, password))

    programs = []
    with open(args.programs_list) as f:
        for line in f:
            line = line.rstrip("\n")
            if not line:
                continue
            name, path = line.split("\t")
            programs.append((name, path))

    build_image(args.img, programs, size=args.size, kernel=args.kernel,
                installer=args.installer, users=users)


if __name__ == "__main__":
    main()
