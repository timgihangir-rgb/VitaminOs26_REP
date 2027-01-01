//! Системные вызовы через инструкцию `syscall` (x86-64): переход ring 3 -> ring 0.
//!
//! ABI: номер вызова в `rax`, аргументы в `rdi`, `rsi`, `rdx`, `r10`, `r8`,
//! `r9`, результат в `rax`. `rcx` и `r11` — как в обычном x86-64 `syscall`
//! (ядро сохраняет туда RIP/RFLAGS пользователя). Никаких фиксированных
//! адресов трамплинов и общей таблицы указателей в низкой памяти нет.
//! Старый `int 0x80` и таблица трамплинов удалены.
//!
//! Номера вызовов:
//!   0 ticks() -> u64
//!   1 hlt()            (блокирует задачу до следующего тика)
//!   2 vfs_write(path, data, len) -> i32
//!   3 vfs_read(path, buf, maxlen) -> i32
//!   4 exit()  (не возвращается)
//!   5 sleep(target_tick) — блокирует задачу до тика target_tick (не вернётся
//!     раньше: спящие задачи не получают кванты round-robin)
//!   6 kbhit() -> int (есть ли сканкод в буфере клавиатуры)
//!   7 kbread() -> int (вынуть сканкод из буфера клавиатуры; 0 — буфер пуст)
//!   8 ioctl(cmd, arg) -> i32
//!       cmd 1 CURSOR_GET      -> (row<<16)|col
//!       cmd 2 CURSOR_SET arg  = (row<<16)|col
//!       cmd 3 CLEAR           - очистить экран
//!       cmd 4 SCREEN_SIZE     -> (height<<16)|width
//!       cmd 5 ECHO_GET        -> 0/1
//!       cmd 6 ECHO_SET arg    = 0 выкл / 1 вкл
//!   9 net_connect(ip_str, port) -> i32  (0 = установлено, -2 = в процессе)
//!  10 net_send(buf, len) -> i32         (байт отправлено / -3 ошибка)
//!  11 net_recv(buf, max) -> i32         (>0 байт / -2 нет данных / -1 EOF / -3)
//!  12 net_close() -> i32
//!  14 auth(password) -> 0/-1   (пароль самого вызывателя; успех = root)
//!  15 getuid() -> i32
//!  16 whoami(buf, max) -> i32
//!  17 useradd(name, password) -> i32   (только root)
//!  18 userdel(name) -> i32            (только root)
//!  19 exec(path, argc, argv) -> pid   (от uid вызывающего)
//!  20 wait(pid) -> 0                   (блокируется до конца задачи)
//!  33 ioperm(port, count, enable) -> 0/-1 (только root)
//!  34 net_state(sid) -> состояние TCP
//!  35 disk_list(buf, max) -> диск. Список целевых дисков для установщика.
//!  36 bin_list(buf, max) -> байт. Имена /bin через '\n'.
//!  37 install(index, drop, name, password) -> 0/ошибка (только root).
//!  38 reboot()                        (только root, не возвращается)
//!  39 login(name, password) -> uid/-код (только root; для /bin/login)
//!  40 vfs_append(path, data, len) -> 0/-1 (дозапись; файл создаёт, если нет)
//!  41 proc_list(buf, max) -> задач. Заполняет buf записями UserProc (64 б).
//!  42 kill(pid) -> 0/-1 (root или владелец задачи; себя и pid 0 нельзя)
//!  43 sysinfo(buf, max) -> 0/-1. Счётчики для /bin/top (UserSysInfo, 64 б).
//!  67 open(path, flags, mode) -> fd / -1 / -2 (permission denied)
//!  68 close(fd) -> 0/-1
//!  69 seek(fd, offset, whence) -> offset / -1
//!  70 stat(path, buf32) -> 0/-1
//!  71 mmap(pages) -> адрес / -1 (анонимные обнулённые страницы)
//!  72 munmap(addr, pages) -> 0/-1
//!  73..79 audio_info/write/stream_open/stream_write/stream_read/stream_close/tone
//!
//!   net_* — НЕ-блокирующие: ядро продвигает TCP-состояние и возвращает
//!   NET_EAGAIN (-2), когда ждёт сети; программа сама повторяет вызов со
//!   `sleep`-отпуском CPU (см. src/net.rs и programs/web).
//!
//! ABI: номер вызова в rax, аргументы в rdi, rsi, rdx, r10, r8, r9,
//! результат в rax. В кадре `syscall_entry` после 15 push'ей вершина стека —
//! r15, поэтому индексы (rsp[0]..rsp[14]) идут от r15 к rax:
//!   [0]=r15 [1]=r14 [2]=r13 [3]=r12 [4]=r11 [5]=r10 [6]=r9 [7]=r8
//!   [8]=rbx [9]=rbp [10]=rdi [11]=rsi [12]=rdx [13]=rcx [14]=rax
//! Четвёртый аргумент — r10 (слот [5]), пятый — r8 ([7]), шестой — r9 ([6]).
//! Указатели user-space проверяются до любых обращений/побочных эффектов.

use alloc::string::ToString;
use core::arch::global_asm;
use core::cmp;

pub const SYS_TICKS: usize = 0;
pub const SYS_HLT: usize = 1;
pub const SYS_EXIT: usize = 4;
pub const SYS_SLEEP: usize = 5;
pub const SYS_KBHIT: usize = 6;
pub const SYS_KBREAD: usize = 7;
pub const SYS_IOCTL: usize = 8;
pub const SYS_NET_CONNECT: usize = 9;
pub const SYS_NET_SEND: usize = 10;
pub const SYS_NET_RECV: usize = 11;
pub const SYS_NET_CLOSE: usize = 12;
pub const SYS_NET_RESOLVE: usize = 13;
/// auth(password) -> 0 / -1. Проверяет пароль САМОГО вызывающего (uid берётся
/// из его задачи) и, если он верный, делает задачу root. Отдельного "setuid"
/// нет намеренно: иначе любая программа могла бы повысить себя до root.
pub const SYS_AUTH: usize = 14;
/// getuid() -> uid текущей задачи.
pub const SYS_GETUID: usize = 15;
/// whoami(buf, max) -> длина имени / -1.
pub const SYS_WHOAMI: usize = 16;
/// useradd(name, password) -> 0 / -1. Только от root.
pub const SYS_USERADD: usize = 17;
/// userdel(name) -> 0 / -1. Только от root.
pub const SYS_USERDEL: usize = 18;
/// exec(path, argc, argv) -> pid / -1. Запуск программы от текущего uid.
pub const SYS_EXEC: usize = 19;
/// wait(pid) -> 0. Блокируется до завершения задачи pid.
pub const SYS_WAIT: usize = 20;
/// ioperm(port, count, enable) → 0/-1.
///
/// Разрешает (или запрещает) доступ к I/O-портам из ring 3. Только root.
/// Вызывается через обычный syscall ABI (номер 33).
pub const SYS_IOPERM: usize = 33;
pub const SYS_NET_STATE: usize = 34;
/// disk_list(buf, max) -> число дисков. Заполняет буфер структурами
/// UserDisk (64 байта, раскладка — programs/installer/main.c).
pub const SYS_DISK_LIST: usize = 35;
/// bin_list(buf, max) -> байт записано. Имена файлов /bin через '\n'.
pub const SYS_BIN_LIST: usize = 36;
/// install(index, drop, name, password) -> 0 / код ошибки. Только root.
/// index — номер в списке disk_list (без live-диска), drop — имена программ
/// через '\n', которые на цель не ставить.
pub const SYS_INSTALL: usize = 37;
/// reboot() — перезагрузка. Только root, не возвращается.
pub const SYS_REBOOT: usize = 38;
/// login(name, password) -> uid / -1. Проверяет пару имя/пароль для
/// программы входа и запоминает выбранную учётную запись; сеанс переключает
/// ядро после выхода /bin/login. Только root.
pub const SYS_LOGIN: usize = 39;
/// vfs_append(path, data, len) -> 0/-1. Дозаписывает в конец файла, создавая
/// его при отсутствии. Парная к vfs_write: тот перезаписывает файл целиком и
/// ограничен 64 КиБ за вызов, а дозапись позволяет сохранять большие файлы
/// кусками (wget/web пишут первый кусок через vfs_write, остальные — сюда).
/// proc_list(buf, max) -> число задач. Каждая запись — 64 байта, раскладка
/// совпадает с `struct vu_proc` в programs/common/vitauser.h.
pub const SYS_PROC_LIST: usize = 41;
/// kill(pid) -> 0/-1. Root может убить любую задачу, обычный пользователь —
/// только свою; pid 0 и собственную задачу убить нельзя.
pub const SYS_KILL: usize = 42;
/// sysinfo(buf, max) -> 0/-1. Системные счётчики (тики, память, куча, число
/// задач) для шапки /bin/top. Раскладка — `struct vu_sysinfo`.
pub const SYS_SYSINFO: usize = 43;

// ─── Графическая оболочка (desktop) ─────────────────────────────────────────
// Примитивы рисования работают с линейным кадровым буфером, который ядро
// отображает при загрузке (multiboot2-тег 8). Текстовый композитор на время
// графического сеанса снимается с кадра — см. src/gfx.rs и src/fb.rs.
/// gfx_info(buf16) -> ширина или -1. buf: [w, h, bpp, active].
pub const SYS_GFX_INFO: usize = 44;
/// gfx_enable() -> 0 / -1 (нет линейного кадрового буфера).
pub const SYS_GFX_ENABLE: usize = 45;
/// gfx_disable() -> 0.
pub const SYS_GFX_DISABLE: usize = 46;
/// gfx_clear(color) -> 0. Цвет в формате ARGB (0xAARRGGBB).
pub const SYS_GFX_CLEAR: usize = 47;
/// gfx_rect(x, y, w, h, color) -> 0.
pub const SYS_GFX_RECT: usize = 48;
/// gfx_text(x, y, ch, fg, bg) -> 0. Глиф 8x16, coords в пикселях.
pub const SYS_GFX_TEXT: usize = 49;
/// gfx_pixel(x, y, color) -> 0.
pub const SYS_GFX_PIXEL: usize = 50;
/// gfx_str(x, y, ptr, len, fg, bg) -> 0. Пачка глифов за один вызов.
pub const SYS_GFX_STR: usize = 51;
/// Идентификатор текущей задачи: графические клиенты находят по нему свой
/// слот в таблице окон.
pub const SYS_GETPID: usize = 52;
/// Забрать «съеденную» клавиатурой горячую клавишу (Ctrl+C и т.п.).
pub const SYS_HOTKEY: usize = 53;
/// Перевод сканкода в Unicode текущей раскладкой (графический терминал).
pub const SYS_KBTRANSLATE: usize = 54;
/// Команды ядерного шелла для графического терминала:
///   op=0 — выполнить строку (cmd — C-строка), вывод идёт в VGA-тень;
///   op=1 — получить приглашение (buf — буфер, max — размер);
///   op=2 — получить приглашение с цветами: пары (символ, атрибут VGA).
pub const SYS_SHELL: usize = 55;
/// reap(pid) -> 0 / -1. Освобождает слот завершившейся задачи.
pub const SYS_REAP: usize = 56;
pub const SYS_READ: usize = 57;
pub const SYS_WRITE: usize = 58;
pub const SYS_TTY_OPEN: usize = 59;
pub const SYS_TTY_CLOSE: usize = 60;
pub const SYS_TTY_POLL: usize = 61;
pub const SYS_TTY_READ: usize = 62;
pub const SYS_TTY_WRITE: usize = 63;
pub const SYS_TTY_IOCTL: usize = 64;
/// Файловые операции для графического файлового менеджера (/bin/files):
///   fs(op, a, b, c) -> результат / -1 (ошибка) / -2 (permission denied).
pub const SYS_FS: usize = 65;
/// Выключение/перезагрузка из GUI: 0 — shutdown, 1 — reboot.
pub const SYS_POWER: usize = 66;
/// Файловые дескрипторы: open(path, flags, mode) -> fd / -1 / -2.
pub const SYS_OPEN: usize = 67;
/// close(fd) -> 0 / -1.
pub const SYS_CLOSE: usize = 68;
/// seek(fd, offset, whence) -> новый offset / -1.
pub const SYS_SEEK: usize = 69;
/// stat(path, buf32) -> 0 / -1.
pub const SYS_STAT: usize = 70;
/// mmap(pages) -> адрес / -1 (анонимные обнулённые страницы).
pub const SYS_MMAP: usize = 71;
/// munmap(addr, pages) -> 0 / -1.
pub const SYS_MUNMAP: usize = 72;
/// audio_info(buf32) -> 0/-1: backend, rate, channels, format, ring_bytes.
pub const SYS_AUDIO_INFO: usize = 73;
/// audio_write(buf, len) -> принято байт / -1 (PCM 48k stereo s16le для сервера).
pub const SYS_AUDIO_WRITE: usize = 74;
/// audio_stream_open() -> id потока / -1.
pub const SYS_AUDIO_STREAM_OPEN: usize = 75;
/// audio_stream_write(buf, len) -> записано байт / -1.
pub const SYS_AUDIO_STREAM_WRITE: usize = 76;
/// audio_stream_read(id, buf, len) -> прочитано байт / -1 нет потока.
pub const SYS_AUDIO_STREAM_READ: usize = 77;
/// audio_stream_close() -> 0/-1.
pub const SYS_AUDIO_STREAM_CLOSE: usize = 78;
/// audio_tone(freq) -> 0/-1 (PC speaker; 0 выключает).
pub const SYS_AUDIO_TONE: usize = 79;
/// Строка ввода терминала с историей и редактированием (ядро держит только
/// line discipline, команды исполняет ring3-шелл /bin/sh).
pub const SYS_READLINE: usize = 80;
/// Показать накопленный вывод в VGA/кадре (снимает quiet-режим композитора).
pub const SYS_CONSOLE_FLUSH: usize = 81;
/// Текущий рабочий каталог: 0 getcwd, 1 chdir, 2 chroot.
pub const SYS_CWD: usize = 82;
/// Синхронизировать ФС после команды (если включён fs.sync_on_command).
pub const SYS_SYNC: usize = 83;
/// Запуск фоновой программы: builtin из tasks или /bin/<name> с vga_offset=0.
pub const SYS_BG: usize = 84;
/// Команды init-системы: строка запроса + буфер вывода.
pub const SYS_INIT: usize = 85;
/// Команды центрального конфига: строка запроса + буфер вывода.
pub const SYS_CONFIG: usize = 86;
/// Номер рабочего стола текущей задачи.
pub const SYS_DESK: usize = 87;
/// ICMP ping (вывод в пользовательский буфер).
pub const SYS_PING: usize = 88;
/// Полный снимок SysInfo (CPU/память/устройства) в пользовательский буфер.
pub const SYS_PLATFORM: usize = 89;

const FS_OP_LS: u64 = 1;
const FS_OP_MKDIR: u64 = 2;
const FS_OP_RMDIR: u64 = 3;
const FS_OP_TOUCH: u64 = 4;
const FS_OP_RM: u64 = 5;
const FS_OP_COPY: u64 = 6;
const FS_OP_MOVE: u64 = 7;
const FS_OP_FIND: u64 = 8;
const FS_OP_SYMLINK: u64 = 9;
const FS_OP_CHMOD: u64 = 10;
const FS_OP_CHOWN: u64 = 11;
const FS_OP_STATFS: u64 = 12;
const FS_OP_GROUPSTAT: u64 = 13;

/// Размер записи каталога в буфере user-программы (совпадает с
/// `struct fs_entry` в programs/files/main.c).
const USER_FS_ENTRY: usize = 80;

global_asm!(
    ".global syscall_entry",
    ".align 16",
    "syscall_entry:",
    // Per-CPU поля через GS base: gs:[32] = user RSP, gs:[8] = kernel stack.
    "mov qword ptr gs:[32], rsp",
    "mov rsp, qword ptr gs:[8]",
    "and rsp, -16",
    "push 0x23",
    "push qword ptr gs:[32]",
    "push r11",
    "push 0x1b",
    "push rcx",
    "push rax",
    "push rcx",
    "push rdx",
    "push rsi",
    "push rdi",
    "push rbp",
    "push rbx",
    "push r8",
    "push r9",
    "push r10",
    "push r11",
    "push r12",
    "push r13",
    "push r14",
    "push r15",
    "mov rdi, rsp",
    "call syscall_dispatch",
    "test rax, rax",
    "jnz 2f",
    "pop r15",
    "pop r14",
    "pop r13",
    "pop r12",
    "pop r11",
    "pop r10",
    "pop r9",
    "pop r8",
    "pop rbx",
    "pop rbp",
    "pop rdi",
    "pop rsi",
    "pop rdx",
    "pop rcx",
    "pop rax",
    "iretq",
    "2:",
    "mov rax, qword ptr gs:[0]",
    "mov [rax], rsp",
    "xor edi, edi",
    "call schedule",
    "mov rsp, rax",
    "mov rbx, rsp",
    "and rsp, -16",
    "call sched_unlock",
    "mov rsp, rbx",
    "pop r15",
    "pop r14",
    "pop r13",
    "pop r12",
    "pop r11",
    "pop r10",
    "pop r9",
    "pop r8",
    "pop rbx",
    "pop rbp",
    "pop rdi",
    "pop rsi",
    "pop rdx",
    "pop rcx",
    "pop rax",
    "iretq",
);

extern "C" {
    fn syscall_entry();
}

pub fn syscall_entry_addr() -> u64 {
    let f: unsafe extern "C" fn() = syscall_entry;
    f as usize as u64
}

fn set_result(regs: *mut u64, v: u64) {
    unsafe {
        *regs.add(14) = v; // слот rax
    }
}

fn user_ptr_ok(p: u64) -> bool {
    crate::paging::user_range_ok(p, 1, false)
}

/// Проверяет, что пользовательский диапазон доступен на чтение из ядра.
fn user_range_ok(p: u64, len: usize) -> bool {
    crate::paging::user_range_ok(p, len, false)
}

/// То же, но для буфера, в который ядро будет писать.
fn user_range_w(p: u64, len: usize) -> bool {
    crate::paging::user_range_ok(p, len, true)
}

/// Копирование из user-памяти с проверкой всего диапазона ДО доступа.
fn copy_from_user(dst: &mut [u8], src: u64) -> bool {
    if !user_range_ok(src, dst.len()) {
        return false;
    }
    if !dst.is_empty() {
        unsafe { core::ptr::copy_nonoverlapping(src as *const u8, dst.as_mut_ptr(), dst.len()) };
    }
    true
}

/// Копирование в user-память с проверкой всего диапазона ДО записи.
fn copy_to_user(dst: u64, src: &[u8]) -> bool {
    if !user_range_w(dst, src.len()) {
        return false;
    }
    if !src.is_empty() {
        unsafe { core::ptr::copy_nonoverlapping(src.as_ptr(), dst as *mut u8, src.len()) };
    }
    true
}

/// Раскладка одной записи disk_list. Совпадает с vin_disk в
/// programs/installer/main.c: индекс цели, МиБ, флаг live, имя, модель.
/// Для live-диска index = NO_TARGET: установить систему на него нельзя.
const USER_DISK_SIZE: usize = 68;
const NO_TARGET: u32 = u32::MAX;

/// Все диски, пригодные как цель установки: всё, кроме live-диска.
/// Порядок обязан совпадать с нумерацией index в disk_list.
fn install_disks() -> alloc::vec::Vec<crate::blockdev::DeviceInfo> {
    let active = crate::blockdev::active();
    crate::blockdev::scan()
        .into_iter()
        .filter(|d| d.id != active)
        .collect()
}

unsafe fn fill_user_disk(
    dst: *mut u8,
    index: u32,
    sectors: u64,
    live: bool,
    name: &str,
    model: &str,
) {
    for i in 0..USER_DISK_SIZE {
        dst.add(i).write_volatile(0);
    }
    (dst as *mut u32).write_volatile(index);
    (dst.add(4) as *mut u32).write_volatile((sectors / 2048) as u32);
    (dst.add(8) as *mut u32).write_volatile(live as u32);
    let name = name.as_bytes();
    let n = name.len().min(15);
    core::ptr::copy_nonoverlapping(name.as_ptr(), dst.add(12), n);
    let model = model.as_bytes();
    let m = model.len().min(39);
    core::ptr::copy_nonoverlapping(model.as_ptr(), dst.add(28), m);
}

/// disk_list: отдаёт установщику ВСЕ диски, включая live (он помечен
/// флагом live и не выбирается). Раньше live-диск просто выпадал из списка,
/// и на машине с одним диском установщик показывал пустоту без объяснений.
extern "C" fn sys_disk_list(regs: *mut u64) {
    let buf = unsafe { *regs.add(10) };
    let max = (unsafe { *regs.add(11) }).min(32) as usize;
    if max == 0 || !user_range_w(buf, max * USER_DISK_SIZE) {
        set_result(regs, -1i64 as u64);
        return;
    }
    let active = crate::blockdev::active();
    let disks = crate::blockdev::scan();
    let n = disks.len().min(max);
    let mut target_index = 0u32;
    for (i, d) in disks.iter().take(n).enumerate() {
        let live = d.id == active;
        let index = if live {
            NO_TARGET
        } else {
            let idx = target_index;
            target_index += 1;
            idx
        };
        unsafe {
            fill_user_disk(
                (buf as *mut u8).add(i * USER_DISK_SIZE),
                index,
                d.sectors,
                live,
                &d.name(),
                &d.describe(),
            );
        }
    }
    set_result(regs, n as u64);
}

/// bin_list: имена файлов /bin через '\n' — основа меню «что ставить».
extern "C" fn sys_bin_list(regs: *mut u64) {
    let buf = unsafe { *regs.add(10) };
    let max = (unsafe { *regs.add(11) }).min(4096) as usize;
    if max == 0 || !user_range_w(buf, max) {
        set_result(regs, -1i64 as u64);
        return;
    }
    let list = crate::scheduler::with_vfs(|vfs| {
        let mut names: alloc::vec::Vec<alloc::string::String> = alloc::vec::Vec::new();
        if let Some(entries) = vfs.ls("/bin") {
            for (name, kind, _) in entries {
                if kind == crate::vfs::EntryType::File {
                    names.push(name);
                }
            }
        }
        names.sort();
        let mut out = alloc::string::String::new();
        for n in &names {
            out.push_str(n);
            out.push('\n');
        }
        out
    });
    let bytes = list.as_bytes();
    let n = bytes.len().min(max);
    unsafe {
        core::ptr::copy_nonoverlapping(bytes.as_ptr(), buf as *mut u8, n);
    }
    set_result(regs, n as u64);
}

/// install: привилегированная часть установщика. Всё, что требует доступа к
/// сырым секторам и vitafs, остаётся в ядре; интерфейс — в /bin/installer.
extern "C" fn sys_install(regs: *mut u64) {
    if crate::user::current_uid() != crate::user::ROOT_UID {
        set_result(regs, -1i64 as u64);
        return;
    }
    let index = unsafe { *regs.add(10) } as usize;
    // Четвёртый аргумент syscall ABI приходит в r10 (слот 5).
    let (Some(drop_list), Some(name), Some(password)) = (
        read_user_str(unsafe { *regs.add(11) }, 4096),
        read_user_str(unsafe { *regs.add(12) }, 64),
        read_user_str(unsafe { *regs.add(5) }, 128),
    ) else {
        set_result(regs, -2i64 as u64);
        return;
    };
    if !crate::linein::valid_user_name(&name) || !crate::user::password_acceptable(&password) {
        set_result(regs, -3i64 as u64);
        return;
    }
    let disks = install_disks();
    let Some(target) = disks.get(index) else {
        set_result(regs, -4i64 as u64);
        return;
    };
    let drop: alloc::vec::Vec<alloc::string::String> = drop_list
        .split('\n')
        .map(|s| s.trim_end_matches('\r'))
        .filter(|s| !s.is_empty())
        .map(|s| s.to_string())
        .collect();
    crate::vga::serial_write_atomic("[I] sys_install: target=");
    for &c in target.name().as_bytes() {
        crate::vga::serial_putchar(c);
    }
    crate::vga::serial_write_atomic("\n");

    let result = crate::scheduler::with_vfs(|vfs| {
        crate::install::install_to(target.id, &drop, &name, &password, vfs)
    });
    match result {
        Ok(()) => set_result(regs, 0),
        Err(e) => {
            crate::vga::serial_write_atomic("[I] sys_install failed: ");
            crate::vga::serial_write_atomic(e);
            crate::vga::serial_write_atomic("\n");
            set_result(regs, -5i64 as u64);
        }
    }
}

/// C-строка из адресного пространства вызывающей программы. `max` ограничивает
/// чтение, чтобы кривой указатель не увёл нас далеко.
fn read_user_str(ptr: u64, max: usize) -> Option<alloc::string::String> {
    if max == 0 || !user_ptr_ok(ptr) {
        return None;
    }
    let mut out: alloc::vec::Vec<u8> = alloc::vec::Vec::new();
    let mut off = 0usize;
    while off < max {
        let va = ptr.checked_add(off as u64)?;
        if !crate::paging::user_page_ok(va, false) {
            return None;
        }
        let page_off = (va & 0xFFF) as usize;
        let chunk = core::cmp::min(4096 - page_off, max - off);
        let bytes = unsafe { core::slice::from_raw_parts(va as *const u8, chunk) };
        if let Some(n) = bytes.iter().position(|&b| b == 0) {
            out.extend_from_slice(&bytes[..n]);
            return core::str::from_utf8(&out).ok().map(|s| s.to_string());
        }
        out.extend_from_slice(bytes);
        off += chunk;
    }
    None
}

/// auth: пароль самого вызывающего. Успех переводит задачу в root.
extern "C" fn sys_auth(regs: *mut u64) {
    let uid = crate::user::current_uid();
    if uid == crate::user::ROOT_UID {
        set_result(regs, 0); // уже root
        return;
    }
    let pass = match read_user_str(unsafe { *regs.add(10) }, 128) {
        Some(s) => s,
        None => {
            set_result(regs, -2i64 as u64);
            return;
        }
    };
    let account = match crate::user::lookup_uid(uid) {
        Some(a) => a,
        None => {
            set_result(regs, -1i64 as u64);
            return;
        }
    };
    if crate::user::verify(&account.name, &pass) {
        crate::user::set_current_uid(crate::user::ROOT_UID);
        set_result(regs, 0);
    } else {
        set_result(regs, -1i64 as u64);
    }
}

/// login: проверка пары имя/пароль для /bin/login. Возвращает uid при успехе
/// и запоминает учётную запись для перехода сеанса в `login::login`.
extern "C" fn sys_login(regs: *mut u64) {
    if crate::user::current_uid() != crate::user::ROOT_UID {
        set_result(regs, -1i64 as u64);
        return;
    }
    let (Some(name), Some(pass)) = (
        read_user_str(unsafe { *regs.add(10) }, 64),
        read_user_str(unsafe { *regs.add(11) }, 128),
    ) else {
        set_result(regs, -2i64 as u64);
        return;
    };
    set_result(regs, crate::login::attempt(&name, &pass) as u64);
}

/// useradd/userdel: правка учётных записей, доступна только root.
extern "C" fn sys_useradd(regs: *mut u64) {
    if crate::user::current_uid() != crate::user::ROOT_UID {
        set_result(regs, -1i64 as u64);
        return;
    }
    let (Some(name), Some(pass)) = (
        read_user_str(unsafe { *regs.add(10) }, 64),
        read_user_str(unsafe { *regs.add(11) }, 128),
    ) else {
        set_result(regs, -2i64 as u64);
        return;
    };
    if !crate::linein::valid_user_name(&name) {
        set_result(regs, -3i64 as u64);
        return;
    }
    let r = match crate::user::add_with_home(&name, &pass) {
        Ok(_) => 0i64,
        Err(e) => {
            crate::vga::serial_write_atomic("[auth] useradd: ");
            crate::vga::serial_write_atomic(e);
            crate::vga::serial_write_atomic("\n");
            -1i64
        }
    };
    set_result(regs, r as u64);
}

extern "C" fn sys_userdel(regs: *mut u64) {
    if crate::user::current_uid() != crate::user::ROOT_UID {
        set_result(regs, -1i64 as u64);
        return;
    }
    let Some(name) = read_user_str(unsafe { *regs.add(10) }, 64) else {
        set_result(regs, -2i64 as u64);
        return;
    };
    let r = match crate::user::remove(&name) {
        Ok(()) => 0i64,
        Err(_) => -1i64,
    };
    set_result(regs, r as u64);
}

/// exec(path, argc, argv): запускает программу от текущего uid вызывающего.
/// Нужен `sudouser`: подняв права себе, он запускает команду уже с uid 0.
extern "C" fn sys_exec(regs: *mut u64) {
    let path_ptr = unsafe { *regs.add(10) };
    let argc = (unsafe { *regs.add(11) }) as usize;
    let argv_ptr = unsafe { *regs.add(12) };
    if argc == 0 || argc > 32 {
        set_result(regs, -2i64 as u64);
        return;
    }
    if !user_range_ok(argv_ptr, argc.checked_mul(8).unwrap_or(0)) {
        set_result(regs, -2i64 as u64);
        return;
    }
    let Some(path) = read_user_str(path_ptr, 256) else {
        set_result(regs, -2i64 as u64);
        return;
    };
    // argv[0] заменяем на полный путь - так же, как это делает шелл.
    let mut argv: alloc::vec::Vec<alloc::string::String> =
        alloc::vec::Vec::with_capacity(argc);
    for i in 0..argc {
        let slot = unsafe { (argv_ptr as *const u64).add(i).read_volatile() };
        let arg = if i == 0 {
            path.clone()
        } else {
            match read_user_str(slot, 256) {
                Some(s) => s,
                None => {
                    set_result(regs, -2i64 as u64);
                    return;
                }
            }
        };
        argv.push(arg);
    }
    let name = path.rsplit('/').next().unwrap_or(&path).to_string();
    let binpath = if path.starts_with('/') {
        path.clone()
    } else {
        alloc::format!("/bin/{}", path)
    };
    let data = crate::scheduler::with_vfs(|v| v.cat(&binpath).map(|d| d.to_vec()));
    let Some(data) = data else {
        set_result(regs, -1i64 as u64); // нет такой программы
        return;
    };

    crate::progabi::install();
    let refs: alloc::vec::Vec<&str> = argv.iter().map(|s| s.as_str()).collect();
    let uid = crate::user::current_uid();
    let tty = crate::scheduler::current_tty();
    let mut vga_offset = 0u64;
    if tty != crate::tty::TTY_NONE {
        let off = crate::tty::cursor_offset(tty);
        vga_offset = if off == 0 { 2 } else { off as u64 };
    } else if !crate::gfx::active() {
        // Текстовый шелл: программа печатает в VGA с текущей позиции курсора.
        // В графическом сеансе (wm/gfxsrv запускают clock и т.п.) vga_offset
        // обязан остаться нулём: программы вроде clock по нему выбирают
        // фоновый режим вместо одноразового вывода в текстовый экран.
        let (r, c) = crate::vga::hw_cursor_pos();
        vga_offset = ((r * crate::vga::screen_cols() + c) * 2) as u64;
        crate::fb::set_quiet(false);
    }
    match crate::exec::launch_user(&name, &data, &refs, vga_offset, uid) {
        Some(pid) => {
            // Ребёнок становится передним планом стола: Ctrl+C должен
            // доставать команду, а не ждущий sudouser.
            if tty == crate::tty::TTY_NONE {
                crate::desk::set_fg(pid);
            } else {
                crate::tty::set_fg(tty, pid);
            }
            set_result(regs, pid as u64);
        }
        None => set_result(regs, -1i64 as u64),
    }
}

/// Одна запись proc_list. Раскладка — `struct vu_proc` в
/// programs/common/vitauser.h: pid, state, flags, uid, ticks, name[40].
const USER_PROC_SIZE: usize = 64;
/// Системные счётчики для /bin/top — `struct vu_sysinfo`.
/// Первые 64 байта — старый ABI; при max >= 208 отдаём и per-CPU статистику.
const USER_SYSINFO_SIZE: usize = 64;
const USER_SYSINFO_FULL: usize = 208;
const USER_SYSINFO_CPUS: usize = 8;

fn proc_state_id(state: &str) -> u32 {
    match state {
        "running" => 1,
        "blocked" => 2,
        "finished" => 3,
        _ => 0, // ready
    }
}

unsafe fn fill_user_proc(
    dst: *mut u8,
    pid: usize,
    name: &[u8; 32],
    state: &str,
    suspended: bool,
    uid: u16,
    ticks: u64,
    current: bool,
) {
    for i in 0..USER_PROC_SIZE {
        dst.add(i).write_volatile(0);
    }
    (dst as *mut u32).write_volatile(pid as u32);
    (dst.add(4) as *mut u32).write_volatile(proc_state_id(state));
    let mut flags = 0u32;
    if current {
        flags |= 1;
    }
    if suspended {
        flags |= 2;
    }
    (dst.add(8) as *mut u32).write_volatile(flags);
    (dst.add(12) as *mut u32).write_volatile(uid as u32);
    (dst.add(16) as *mut u64).write_volatile(ticks);
    let n = name.iter().position(|&b| b == 0).unwrap_or(32).min(39);
    core::ptr::copy_nonoverlapping(name.as_ptr(), dst.add(24), n);
}

extern "C" fn sys_proc_list(regs: *mut u64) {
    let buf = unsafe { *regs.add(10) };
    let max = (unsafe { *regs.add(11) }).min(64) as usize;
    if max == 0 || !user_range_w(buf, max * USER_PROC_SIZE) {
        set_result(regs, -1i64 as u64);
        return;
    }
    let mut procs = alloc::vec::Vec::new();
    crate::scheduler::list(&mut procs);
    let n = procs.len().min(max);
    let cur = crate::scheduler::current_pid();
    for (i, p) in procs.iter().take(n).enumerate() {
        unsafe {
            fill_user_proc(
                (buf as *mut u8).add(i * USER_PROC_SIZE),
                p.pid,
                &p.name,
                p.state,
                p.suspended,
                p.uid,
                p.ticks,
                p.pid == cur,
            );
        }
    }
    set_result(regs, n as u64);
}

extern "C" fn sys_kill(regs: *mut u64) {
    let pid = unsafe { *regs.add(10) } as usize;
    let caller = crate::user::current_uid();
    let cur = crate::scheduler::current_pid();
    let r = if pid == 0 || pid == cur {
        -1i64
    } else {
        match crate::scheduler::task_uid(pid) {
            None => -1i64,
            Some(owner) if caller == crate::user::ROOT_UID || owner == caller => {
                if crate::scheduler::kill(pid) {
                    0
                } else {
                    -1
                }
            }
            Some(_) => -3i64,
        }
    };
    set_result(regs, r as u64);
}

extern "C" fn sys_sysinfo(regs: *mut u64) {
    let buf = unsafe { *regs.add(10) };
    let max = (unsafe { *regs.add(11) }) as usize;
    let full = max >= USER_SYSINFO_FULL;
    let size = if full { USER_SYSINFO_FULL } else { USER_SYSINFO_SIZE };
    if max < USER_SYSINFO_SIZE || !user_range_w(buf, size) {
        set_result(regs, -1i64 as u64);
        return;
    }
    let dst = buf as *mut u8;
    unsafe {
        for i in 0..size {
            dst.add(i).write_volatile(0);
        }
        (dst as *mut u64).write_volatile(crate::scheduler::ticks());
        (dst.add(8) as *mut u64).write_volatile(crate::ralloc::allocated_bytes() as u64);
        (dst.add(16) as *mut u64).write_volatile(crate::ralloc::heap_bytes() as u64);
        (dst.add(24) as *mut u64).write_volatile(crate::ralloc::peak_bytes() as u64);
        (dst.add(32) as *mut u32).write_volatile(crate::scheduler::task_count() as u32);
        (dst.add(36) as *mut u32).write_volatile(crate::scheduler::ready_count() as u32);
        (dst.add(40) as *mut u32).write_volatile(crate::sysinfo::total_kb());
        let used = crate::memory::ALLOCATED_FRAMES
            .load(core::sync::atomic::Ordering::SeqCst)
            .saturating_mul(4);
        (dst.add(44) as *mut u32).write_volatile(used as u32);
        (dst.add(48) as *mut u32).write_volatile(crate::scheduler::current_pid() as u32);
        if full {
            (dst.add(64) as *mut u32)
                .write_volatile(crate::smp::configured_cpus() as u32);
            (dst.add(68) as *mut u32)
                .write_volatile(crate::smp::online_cpus() as u32);
            (dst.add(72) as *mut u32)
                .write_volatile(crate::smp::MAX_CPUS as u32);
            for i in 0..USER_SYSINFO_CPUS {
                let (total, busy) = crate::smp::cpu_stats(i);
                (dst.add(80 + i * 8) as *mut u64).write_volatile(total);
                (dst.add(144 + i * 8) as *mut u64).write_volatile(busy);
            }
        }
    }
    set_result(regs, 0);
}

/// Приглашение шелла для term/ring3-шелла. Команды больше не исполняются
/// здесь: их разбирает и запускает `/bin/sh` в ring 3.
extern "C" fn sys_shell(regs: *mut u64) {
    let op = unsafe { *regs.add(10) } as u32;
    let _a = unsafe { *regs.add(11) };
    let buf = unsafe { *regs.add(12) };
    let max = (unsafe { *regs.add(5) }).min(4096) as usize;
    match op {
        1 => {
            if max == 0 || !user_range_w(buf, max) {
                set_result(regs, -1i64 as u64);
                return;
            }
            let prompt = crate::shell::prompt_text();
            let bytes = prompt.as_bytes();
            let n = bytes.len().min(max.saturating_sub(1));
            unsafe {
                core::ptr::copy_nonoverlapping(bytes.as_ptr(), buf as *mut u8, n);
                (buf as *mut u8).add(n).write_volatile(0);
            }
            set_result(regs, n as u64);
        }
        2 => {
            if max == 0 || !user_range_w(buf, max) {
                set_result(regs, -1i64 as u64);
                return;
            }
            let mut pairs = [0u8; 512];
            let n = crate::shell::prompt_into(&mut pairs).min(max);
            unsafe {
                core::ptr::copy_nonoverlapping(pairs.as_ptr(), buf as *mut u8, n);
            }
            set_result(regs, n as u64);
        }
        _ => set_result(regs, -1i64 as u64),
    }
}

extern "C" fn sys_readline(regs: *mut u64) {
    let buf = unsafe { *regs.add(10) };
    let max = (unsafe { *regs.add(11) }).min(4096) as usize;
    if max == 0 || !user_range_w(buf, max) {
        set_result(regs, -1i64 as u64);
        return;
    }
    let pid = crate::scheduler::current_pid();
    let line = if let Some(tty) = crate::scheduler::current_tty_opt() {
        let mut writer = crate::vga::Writer::tty(tty);
        crate::keyboard::with_task_history(pid, |hist| {
            crate::keyboard::read_line(&mut writer, hist)
        })
    } else {
        let mut writer = crate::vga::Writer::at_hw_cursor();
        writer.set_color(crate::vga::COLOR_WHITE);
        crate::keyboard::with_task_history(pid, |hist| {
            crate::keyboard::read_line(&mut writer, hist)
        })
    };
    let bytes = line.as_bytes();
    let n = bytes.len().min(max.saturating_sub(1));
    unsafe {
        core::ptr::copy_nonoverlapping(bytes.as_ptr(), buf as *mut u8, n);
        (buf as *mut u8).add(n).write_volatile(0);
    }
    set_result(regs, n as u64);
}

extern "C" fn sys_cwd(regs: *mut u64) {
    let op = unsafe { *regs.add(10) } as u32;
    let a = unsafe { *regs.add(11) };
    let b = unsafe { *regs.add(12) };
    match op {
        0 => {
            let max = (b as usize).min(4096);
            if max == 0 || !user_range_w(a, max) {
                set_result(regs, -1i64 as u64);
                return;
            }
            let pwd = crate::scheduler::vfs_pwd().unwrap_or_else(|| alloc::string::String::from("/"));
            let bytes = pwd.as_bytes();
            let n = bytes.len().min(max.saturating_sub(1));
            unsafe {
                core::ptr::copy_nonoverlapping(bytes.as_ptr(), a as *mut u8, n);
                (a as *mut u8).add(n).write_volatile(0);
            }
            set_result(regs, n as u64);
        }
        1 => {
            let Some(path) = read_user_str(a, 512) else {
                set_result(regs, -2i64 as u64);
                return;
            };
            let ok = crate::scheduler::with_vfs(|v| v.cd(&path));
            set_result(regs, if ok { 0 } else { -1i64 } as u64);
        }
        2 => {
            if crate::user::current_uid() != crate::user::ROOT_UID {
                set_result(regs, -1i64 as u64);
                return;
            }
            let Some(path) = read_user_str(a, 512) else {
                set_result(regs, -2i64 as u64);
                return;
            };
            let ok = crate::scheduler::with_vfs(|v| v.chroot(&path));
            set_result(regs, if ok { 0 } else { -1i64 } as u64);
        }
        _ => set_result(regs, -1i64 as u64),
    }
}

extern "C" fn sys_bg(regs: *mut u64) {
    let path_ptr = unsafe { *regs.add(10) };
    let argc = (unsafe { *regs.add(11) }) as usize;
    let argv_ptr = unsafe { *regs.add(12) };
    if argc > 32 {
        set_result(regs, -2i64 as u64);
        return;
    }
    if argc > 0 && !user_range_ok(argv_ptr, argc.checked_mul(8).unwrap_or(0)) {
        set_result(regs, -2i64 as u64);
        return;
    }
    let Some(path) = read_user_str(path_ptr, 256) else {
        set_result(regs, -2i64 as u64);
        return;
    };
    let mut argv: alloc::vec::Vec<alloc::string::String> =
        alloc::vec::Vec::with_capacity(argc);
    for i in 0..argc {
        let slot = unsafe { (argv_ptr as *const u64).add(i).read_volatile() };
        match read_user_str(slot, 256) {
            Some(s) => argv.push(s),
            None => {
                set_result(regs, -2i64 as u64);
                return;
            }
        }
    }
    let name = path.rsplit('/').next().unwrap_or(&path).to_string();
    let refs: alloc::vec::Vec<&str> = argv.iter().map(|s| s.as_str()).collect();
    if let Some(pid) = crate::tasks::spawn(&name, &refs) {
        set_result(regs, pid as u64);
        return;
    }
    let binpath = if path.starts_with('/') {
        path
    } else {
        alloc::format!("/bin/{}", path)
    };
    let data = crate::scheduler::with_vfs(|v| v.cat(&binpath).map(|d| d.to_vec()));
    let Some(data) = data else {
        set_result(regs, -1i64 as u64);
        return;
    };
    let mut refs2: alloc::vec::Vec<&str> = alloc::vec::Vec::with_capacity(argc + 1);
    refs2.push(binpath.as_str());
    for a in refs.iter() {
        refs2.push(a);
    }
    crate::progabi::install();
    let uid = crate::user::current_uid();
    match crate::exec::launch_user(&name, &data, &refs2, 0, uid) {
        Some(pid) => set_result(regs, pid as u64),
        None => set_result(regs, -1i64 as u64),
    }
}

fn sys_system_buffer(
    regs: *mut u64,
    run: impl FnOnce(&mut crate::vga::Writer, &[&str], &mut crate::vfs::Vfs),
) {
    let out = unsafe { *regs.add(11) };
    let max = (unsafe { *regs.add(12) }).min(65536) as usize;
    if max == 0 || !user_range_w(out, max) {
        set_result(regs, -1i64 as u64);
        return;
    }
    let Some(req) = read_user_str(unsafe { *regs.add(10) }, 512) else {
        set_result(regs, -2i64 as u64);
        return;
    };
    let args: alloc::vec::Vec<&str> = req.split_whitespace().collect();
    let n = crate::scheduler::with_vfs(|vfs| {
        let mut writer = crate::vga::Writer::buffer(out as *mut u8, max);
        run(&mut writer, &args, vfs);
        writer.buffer_len()
    });
    set_result(regs, n as u64);
}

extern "C" fn sys_init(regs: *mut u64) {
    sys_system_buffer(regs, |writer, args, vfs| {
        crate::init::cmd(writer, vfs, args);
    });
}

extern "C" fn sys_config(regs: *mut u64) {
    sys_system_buffer(regs, |writer, args, vfs| {
        crate::config::cmd(writer, vfs, args);
    });
}

extern "C" fn sys_ping(regs: *mut u64) {
    let out = unsafe { *regs.add(11) };
    let max = (unsafe { *regs.add(12) }).min(65536) as usize;
    if max == 0 || !user_range_w(out, max) {
        set_result(regs, -1i64 as u64);
        return;
    }
    let Some(addr) = read_user_str(unsafe { *regs.add(10) }, 64) else {
        set_result(regs, -2i64 as u64);
        return;
    };
    let mut writer = crate::vga::Writer::buffer(out as *mut u8, max);
    crate::net::ping(&mut writer, &addr);
    set_result(regs, writer.buffer_len() as u64);
}

fn tty_id_for_ioctl(id: u16) -> Option<u16> {
    if id == 0 {
        crate::scheduler::current_tty_opt()
    } else if crate::tty::owner_of(id) == Some(crate::scheduler::current_pid()) {
        Some(id)
    } else {
        None
    }
}

extern "C" fn sys_tty_ioctl(regs: *mut u64) {
    let id = unsafe { *regs.add(10) } as u16;
    let cmd = unsafe { *regs.add(11) } as u32;
    let arg = unsafe { *regs.add(12) };
    let r = match cmd {
        1 => {
            if crate::tty::owner_of(id) == Some(crate::scheduler::current_pid())
                && crate::tty::set_winsize(id, (arg & 0xFFFF) as u16, ((arg >> 16) & 0xFFFF) as u16)
            {
                0i64
            } else {
                -1
            }
        }
        2 => match tty_id_for_ioctl(id) {
            Some(t) => match crate::tty::get_winsize(t) {
                Some((c, r)) => {
                    if !user_range_w(arg, 4) {
                        -1
                    } else {
                        unsafe { (arg as *mut u32).write_volatile((c as u32) | ((r as u32) << 16)) };
                        0
                    }
                }
                None => -1,
            },
            None => -1,
        },
        3 => tty_id_for_ioctl(id)
            .and_then(crate::tty::get_flags)
            .map_or(-1, |f| f as i64),
        4 => match tty_id_for_ioctl(id) {
            Some(t) if crate::tty::set_flags(t, arg as u32) => 0,
            _ => -1,
        },
        _ => -1,
    };
    set_result(regs, r as u64);
}

fn read_fs_path(ptr: u64) -> Option<alloc::string::String> {
    read_user_str(ptr, 512)
}

fn fs_result(regs: *mut u64, r: i64) {
    set_result(regs, r as u64);
}

fn fs_error(denied: bool) -> i64 {
    if denied { -2 } else { -1 }
}

extern "C" fn sys_fs(regs: *mut u64) {
    let op = unsafe { *regs.add(10) };
    let a = unsafe { *regs.add(11) };
    let b = unsafe { *regs.add(12) };
    let c = unsafe { *regs.add(5) };

    match op {
        FS_OP_LS => {
            let max_bytes = (c as usize).min(128 * USER_FS_ENTRY);
            if b == 0 || max_bytes < USER_FS_ENTRY || !user_range_w(b, max_bytes) {
                fs_result(regs, -1);
                return;
            }
            let Some(path) = read_fs_path(a) else {
                fs_result(regs, -1);
                return;
            };
            let (res, denied) = crate::scheduler::with_vfs(|vfs| {
                let r = vfs.ls(&path);
                (r, crate::vfs::permission_denied())
            });
            let Some(entries) = res else {
                fs_result(regs, fs_error(denied));
                return;
            };
            let max_entries = max_bytes / USER_FS_ENTRY;
            let mut count = 0usize;
            for (name, typ, size) in entries.into_iter().take(max_entries) {
                let tcode: u32 = match typ {
                    crate::vfs::EntryType::File => 1,
                    crate::vfs::EntryType::Directory => 2,
                    crate::vfs::EntryType::CharDev => 3,
                    crate::vfs::EntryType::Symlink => 4,
                };
                let bytes = name.as_bytes();
                let n = cmp::min(bytes.len(), 59);
                let dst = unsafe { (b as *mut u8).add(count * USER_FS_ENTRY) };
                unsafe {
                    (dst as *mut u32).write_volatile(tcode);
                    (dst.add(4) as *mut u32)
                        .write_volatile(cmp::min(size, u32::MAX as usize) as u32);
                    (dst.add(8) as *mut u32).write_volatile(n as u32);
                    (dst.add(12) as *mut u32).write_volatile(0);
                    core::ptr::copy_nonoverlapping(bytes.as_ptr(), dst.add(16), n);
                    for i in 16 + n..USER_FS_ENTRY {
                        *dst.add(i) = 0;
                    }
                }
                count += 1;
            }
            fs_result(regs, count as i64);
        }
        FS_OP_MKDIR | FS_OP_RMDIR | FS_OP_TOUCH | FS_OP_RM => {
            let Some(path) = read_fs_path(a) else {
                fs_result(regs, -1);
                return;
            };
            let (ok, denied) = crate::scheduler::with_vfs(|vfs| {
                let r = match op {
                    FS_OP_MKDIR => vfs.mkdir(&path),
                    FS_OP_RMDIR => vfs.rmdir(&path),
                    FS_OP_TOUCH => vfs.touch(&path),
                    _ => vfs.rm(&path),
                };
                (r.is_ok(), crate::vfs::permission_denied())
            });
            fs_result(regs, if ok { 0 } else { fs_error(denied) });
        }
        FS_OP_COPY | FS_OP_MOVE | FS_OP_SYMLINK => {
            let (Some(p1), Some(p2)) = (read_fs_path(a), read_fs_path(b)) else {
                fs_result(regs, -1);
                return;
            };
            let (ok, denied) = crate::scheduler::with_vfs(|vfs| {
                let r = match op {
                    FS_OP_COPY => vfs.copy(&p1, &p2),
                    FS_OP_MOVE => vfs.mv(&p1, &p2),
                    _ => vfs.symlink(&p1, &p2),
                };
                (r.is_ok(), crate::vfs::permission_denied())
            });
            fs_result(regs, if ok { 0 } else { fs_error(denied) });
        }
        FS_OP_CHMOD | FS_OP_CHOWN => {
            let Some(path) = read_fs_path(a) else {
                fs_result(regs, -1);
                return;
            };
            let (ok, denied) = crate::scheduler::with_vfs(|vfs| {
                let r = match op {
                    FS_OP_CHMOD => vfs.chmod(&path, b as u16),
                    _ => vfs.chown(&path, b as u16),
                };
                (r.is_ok(), crate::vfs::permission_denied())
            });
            fs_result(regs, if ok { 0 } else { fs_error(denied) });
        }
        FS_OP_STATFS => {
            if a == 0 || !user_range_w(a, 64) {
                fs_result(regs, -1);
                return;
            }
            let sb = crate::scheduler::with_vfs(|_| crate::vitafs::mounted_sb().copied());
            let Some(sb) = sb else {
                fs_result(regs, -1);
                return;
            };
            let mut raw = [0u8; 64];
            let mut put = |o: usize, v: u32| raw[o..o + 4].copy_from_slice(&v.to_le_bytes());
            put(0, sb.total_blocks);
            put(4, sb.free_blocks);
            put(8, sb.total_inodes);
            put(12, sb.free_inodes);
            put(16, sb.block_size);
            put(20, sb.group_count);
            put(24, sb.inode_size);
            put(28, sb.blocks_per_group);
            put(32, sb.inodes_per_group);
            put(36, sb.journal_start);
            put(40, sb.journal_blocks);
            put(44, sb.gdt_start);
            put(48, sb.gdt_blocks);
            put(52, sb.root_inode);
            put(56, sb.flags);
            put(60, sb.mkfs_time);
            fs_result(regs, if copy_to_user(a, &raw) { 0 } else { -1 });
        }
        FS_OP_GROUPSTAT => {
            if b == 0 || !user_range_w(b, 32) {
                fs_result(regs, -1);
                return;
            }
            let idx = a as u32;
            let desc = crate::scheduler::with_vfs(|_| {
                let sb = crate::vitafs::mounted_sb().copied()?;
                if idx >= sb.group_count {
                    return None;
                }
                crate::vitafs::read_group_desc(&sb, idx)
            });
            let Some(d) = desc else {
                fs_result(regs, -1);
                return;
            };
            let mut raw = [0u8; 32];
            let mut put = |o: usize, v: u32| raw[o..o + 4].copy_from_slice(&v.to_le_bytes());
            put(0, d.block_bitmap);
            put(4, d.inode_bitmap);
            put(8, d.inode_table);
            put(12, d.free_blocks);
            put(16, d.free_inodes);
            put(20, d.used_dirs);
            put(24, d.flags);
            fs_result(regs, if copy_to_user(b, &raw) { 0 } else { -1 });
        }
        FS_OP_FIND => {
            let max_bytes = (c as usize).min(65536);
            if b == 0 || max_bytes == 0 || !user_range_w(b, max_bytes) {
                fs_result(regs, -1);
                return;
            }
            let Some(name) = read_fs_path(a) else {
                fs_result(regs, -1);
                return;
            };
            let (found, denied) = crate::scheduler::with_vfs(|vfs| {
                let r = vfs.find(&name);
                (r, crate::vfs::permission_denied())
            });
            let _ = denied;
            let mut out: alloc::vec::Vec<u8> = alloc::vec::Vec::new();
            for p in found {
                let need = p.len() + 1;
                if out.len() + need > max_bytes {
                    break;
                }
                out.extend_from_slice(p.as_bytes());
                out.push(b'\n');
            }
            unsafe {
                core::ptr::copy_nonoverlapping(out.as_ptr(), b as *mut u8, out.len());
            }
            fs_result(regs, out.len() as i64);
        }
        _ => fs_result(regs, -1),
    }
}

/// Диспетчер системных вызовов. Вызывается из asm `syscall_entry` с rdi =
/// указателем на сохранённые регистры. Результат пишется в слот rax.
///
/// Возвращает 0 — продолжить выполнение user-задачи (pop + iretq), любое
/// ненулевое значение — задача завершилась, переключиться на следующую.
#[no_mangle]
pub extern "C" fn syscall_dispatch(regs: *mut u64) -> usize {
    // На входе IF=0 (interrupt gate). Разрешаем вытеснение на время работы с
    // VFS: ожидание VFS_LOCK/DISK_LOCK использует hlt, а долгие дисковые
    // операции должны пропускать таймер и UI-задачи.
    x86_64::instructions::interrupts::enable();
    let n = unsafe { *regs.add(14) } as usize;
    let result = match n {
        SYS_TICKS => {
            let t = crate::scheduler::ticks();
            set_result(regs, t);
            0
        }
        SYS_HLT => {
            // Блокируем задачу до следующего тика и уходим с ротации (return 1).
            // hlt() (IF=1) подстраховывает случай, когда других Ready-задач нет
            // и планировщик вернул бы нас сразу же (задачи не должны жечь CPU).
            // Если Ready-задачи есть — ждём прерывания не нужен: переключение
            // происходит сразу, иначе каждый сон стоил бы доли тика простоя.
            crate::scheduler::block_until_tick(crate::scheduler::ticks() + 1);
            if !crate::scheduler::others_ready() {
                crate::halt::hlt();
            }
            set_result(regs, 0);
            1
        }
        SYS_SLEEP => {
            let target = unsafe { *regs.add(10) };
            crate::scheduler::block_until_tick(target);
            // Как и в SYS_HLT: hlt только когда больше некому работать,
            // иначе спящая задача держала бы CPU до тика таймера.
            if !crate::scheduler::others_ready() {
                crate::halt::hlt();
            }
            set_result(regs, 0);
            1
        }
        SYS_PROC_LIST => {
            sys_proc_list(regs);
            0
        }
        SYS_KILL => {
            sys_kill(regs);
            0
        }
        SYS_SYSINFO => {
            sys_sysinfo(regs);
            0
        }
        SYS_KBHIT => {
            let hit = match crate::scheduler::current_tty_opt() {
                Some(t) if crate::vgabridge::is_attached(crate::scheduler::current_pid()) => {
                    crate::tty::kb_hit(t)
                }
                _ => crate::keyboard::kb_hit(),
            };
            set_result(regs, if hit { 1 } else { 0 });
            0
        }
        SYS_KBREAD => {
            let sc = match crate::scheduler::current_tty_opt() {
                Some(t) if crate::vgabridge::is_attached(crate::scheduler::current_pid()) => {
                    crate::tty::kb_read(t) as u64
                }
                _ => crate::keyboard::kb_read() as u64,
            };
            set_result(regs, sc);
            0
        }
        SYS_IOCTL => {
            let cmd = unsafe { *regs.add(10) };
            let arg = unsafe { *regs.add(11) };
            let tty = crate::scheduler::current_tty_opt();
            let r = match cmd {
                1 => {
                    if let Some(t) = tty {
                        match crate::tty::get_cursor(t) {
                            Some((row, col)) => ((row << 16) | col) as i64,
                            None => -1,
                        }
                    } else {
                        let (row, col) = crate::vga::hw_cursor_pos();
                        ((row << 16) | col) as i64
                    }
                }
                2 => {
                    if let Some(t) = tty {
                        crate::tty::set_cursor(
                            t,
                            (arg >> 16) as usize,
                            (arg & 0xFFFF) as usize,
                        );
                        0
                    } else {
                        crate::vga::set_hw_cursor(
                            (arg >> 16) as usize,
                            (arg & 0xFFFF) as usize,
                        );
                        0
                    }
                }
                3 => {
                    if let Some(t) = tty {
                        match crate::tty::slave_write(t, b"\x1b[2J\x1b[H") {
                            Ok(_) => 0,
                            Err(_) => -1,
                        }
                    } else {
                        let mut w = crate::vga::Writer::new();
                        w.clear_screen();
                        0
                    }
                }
                4 => {
                    if let Some(t) = tty {
                        match crate::tty::get_winsize(t) {
                            Some((cols, rows)) => ((rows as i64) << 16) | cols as i64,
                            None => -1,
                        }
                    } else {
                        use crate::vga::{screen_cols, screen_rows};
                        ((screen_rows() << 16) | screen_cols()) as i64
                    }
                }
                5 => {
                    if crate::keyboard::echo_get() {
                        1
                    } else {
                        0
                    }
                }
                6 => {
                    crate::keyboard::echo_set(arg != 0);
                    0
                }
                _ => -1i64,
            };
            set_result(regs, r as u64);
            0
        }
        SYS_NET_CONNECT => {
            let ip_ptr = unsafe { *regs.add(10) };
            let port = unsafe { *regs.add(11) } as u16;
            let ip_str = match read_user_str(ip_ptr, 64) {
                Some(s) => s,
                None => {
                    set_result(regs, -1i64 as u64);
                    return 0;
                }
            };
            let r = match crate::net::parse_ip(&ip_str) {
                Some(ip) => crate::net::tcp_connect(&ip, port),
                None => -1i32,
            };
            set_result(regs, r as u64);
            0
        }
        SYS_NET_STATE => {
            let sid = unsafe { *regs.add(10) } as usize;
            match crate::net::tcp_state(sid) {
                Ok(state) => set_result(regs, state as i64 as u64),
                Err(()) => set_result(regs, -1i64 as u64),
            }
            0
        }
        SYS_NET_SEND => {
            let sid = unsafe { *regs.add(10) } as usize;
            let buf = unsafe { *regs.add(11) };
            let len = (unsafe { *regs.add(12) }).min(1400) as usize;
            if !user_range_ok(buf, len) {
                set_result(regs, -1i64 as u64);
            } else {
                let data = unsafe { core::slice::from_raw_parts(buf as *const u8, len) };
                let r = crate::net::tcp_send(sid, data);
                set_result(regs, r as u64);
            }
            0
        }
        SYS_NET_RECV => {
            let sid = unsafe { *regs.add(10) } as usize;
            let buf = unsafe { *regs.add(11) };
            let max = (unsafe { *regs.add(12) }).min(16384) as usize;
            if !user_range_w(buf, max) {
                set_result(regs, -1i64 as u64);
            } else {
                let out = unsafe { core::slice::from_raw_parts_mut(buf as *mut u8, max) };
                let r = crate::net::tcp_recv(sid, out);
                set_result(regs, r as u64);
            }
            0
        }
        SYS_NET_CLOSE => {
            let sid = unsafe { *regs.add(10) } as usize;
            let r = crate::net::tcp_close(sid);
            set_result(regs, r as u64);
            0
        }
        SYS_NET_RESOLVE => {
            let name_ptr = unsafe { *regs.add(10) };
            let out_ptr = unsafe { *regs.add(11) };
            let max_ips = (unsafe { *regs.add(12) }).min(8) as usize;
            if max_ips == 0 || !user_range_w(out_ptr, max_ips * 4) {
                set_result(regs, -1i64 as u64);
                return 0;
            }
            // Имя хоста: C-строка, максимум 255 байт.
            let name_str = match read_user_str(name_ptr, 255) {
                Some(s) => s,
                None => {
                    set_result(regs, -1i64 as u64);
                    return 0;
                }
            };
            // Числовой адрес — резолвить нечего, сразу отдаём как есть.
            if let Some(ip) = crate::net::parse_ip(&name_str) {
                unsafe { core::ptr::copy_nonoverlapping(ip.as_ptr(), out_ptr as *mut u8, 4) };
                set_result(regs, 1i64 as u64);
                return 0;
            }
            let mut ips = [[0u8; 4]; 8];
            let n = crate::net::dns_resolve(&name_str, &mut ips);
            if n > 0 {
                unsafe {
                    core::ptr::copy_nonoverlapping(
                        ips.as_ptr() as *const u8,
                        out_ptr as *mut u8,
                        n * 4,
                    );
                }
                set_result(regs, n as u64);
            } else {
                set_result(regs, -1i64 as u64);
            }
            0
        }
        SYS_DISK_LIST => {
            sys_disk_list(regs);
            0
        }
        SYS_BIN_LIST => {
            sys_bin_list(regs);
            0
        }
        SYS_INSTALL => {
            sys_install(regs);
            0
        }
        SYS_REBOOT => {
            if crate::user::current_uid() == crate::user::ROOT_UID {
                crate::power::reboot(&mut crate::vga::Writer::new());
            }
            set_result(regs, -1i64 as u64);
            0
        }
        SYS_LOGIN => {
            sys_login(regs);
            0
        }
        SYS_AUTH => {
            sys_auth(regs);
            0
        }
        SYS_GETUID => {
            set_result(regs, crate::user::current_uid() as u64);
            0
        }
        SYS_WHOAMI => {
            let buf = unsafe { *regs.add(10) };
            let max = (unsafe { *regs.add(11) }).min(64) as usize;
            if max == 0 || !user_range_w(buf, max) {
                set_result(regs, -1i64 as u64);
                return 0;
            }
            let name = crate::user::current_name();
            let b = name.as_bytes();
            let n = b.len().min(max - 1);
            if copy_to_user(buf, &b[..n]) {
                copy_to_user(buf + n as u64, &[0]);
            }
            set_result(regs, n as u64);
            0
        }
        SYS_USERADD => {
            sys_useradd(regs);
            0
        }
        SYS_USERDEL => {
            sys_userdel(regs);
            0
        }
        SYS_EXEC => {
            sys_exec(regs);
            0
        }
        SYS_WAIT => {
            let pid = unsafe { *regs.add(10) } as usize;
            let st_ptr = unsafe { *regs.add(11) };
            if st_ptr != 0 && !user_range_w(st_ptr, 16) {
                set_result(regs, -1i64 as u64);
                return 0;
            }
            let child_tty = crate::scheduler::task_tty(pid);
            let interrupted = if child_tty == crate::tty::TTY_NONE {
                crate::scheduler::wait_for_polled(pid, crate::exec::foreground_poll)
            } else {
                crate::scheduler::wait_for(pid);
                false
            };
            let (code, row, col) = if interrupted {
                (130, -1, 0)
            } else {
                crate::scheduler::exit_status_of(pid).unwrap_or((-1, -1, 0))
            };
            if st_ptr != 0 {
                unsafe {
                    let p = st_ptr as *mut u8;
                    (p as *mut i32).write_volatile(code);
                    (p.add(4) as *mut i32).write_volatile(row);
                    (p.add(8) as *mut i32).write_volatile(col);
                    (p.add(12) as *mut i32).write_volatile(0);
                }
            }
            if !interrupted && pid != crate::scheduler::current_pid() {
                crate::scheduler::reap(pid);
            }
            if child_tty != crate::tty::TTY_NONE {
                crate::tty::set_fg(child_tty, crate::scheduler::current_pid());
                crate::vgabridge::wait_drain(child_tty);
            } else {
                crate::desk::clear_fg();
            }
            set_result(regs, code as i64 as u64);
            // Ждали внутри вызова: задача уходит в Blocked, asm переключится.
            1
        }
        SYS_REAP => {
            let pid = unsafe { *regs.add(10) } as usize;
            let r = if pid == crate::scheduler::current_pid()
                || crate::scheduler::task_state(pid) != Some(crate::scheduler::TaskState::Finished)
            {
                -1i64
            } else if crate::scheduler::reap(pid) {
                0
            } else {
                -1
            };
            set_result(regs, r as u64);
            0
        }
        SYS_READ => {
            let fd = unsafe { *regs.add(10) };
            let buf = unsafe { *regs.add(11) };
            let raw_len = unsafe { *regs.add(12) } as usize;
            let len = if fd >= crate::fd::FD_BASE as u64 {
                raw_len.min(16 * 1024 * 1024)
            } else {
                raw_len.min(65536)
            };
            let mut r = -1i64;
            if len == 0 || !user_range_w(buf, len) {
                r = -1;
            } else if fd == 0 {
                if let Some(tty) = crate::scheduler::current_tty_opt() {
                    let out = unsafe { core::slice::from_raw_parts_mut(buf as *mut u8, len) };
                    r = match crate::tty::slave_read(tty, out, true) {
                        Ok(n) => n as i64,
                        Err(e) => e,
                    };
                }
            } else if fd >= crate::fd::FD_BASE as u64 {
                let pid = crate::scheduler::current_pid();
                if let Some(info) = crate::fd::get(pid, fd as usize) {
                    if (info.flags & 3) == 0 || (info.flags & 3) == 2 {
                        if let Some(path) = info.path_str() {
                            let out = unsafe {
                                core::slice::from_raw_parts_mut(buf as *mut u8, len)
                            };
                            let (res, denied) = crate::scheduler::with_vfs(|vfs| {
                                let rr = vfs.read_range(path, info.offset, out);
                                (rr, crate::vfs::permission_denied())
                            });
                            match res {
                                Ok(n) => {
                                    if n > 0 {
                                        crate::fd::set_pos(
                                            pid,
                                            fd as usize,
                                            Some(info.offset + n as u64),
                                            None,
                                        );
                                    }
                                    r = n as i64;
                                }
                                Err(_) => r = fs_error(denied),
                            }
                        }
                    }
                }
            }
            set_result(regs, r as u64);
            0
        }
        SYS_WRITE => {
            let fd = unsafe { *regs.add(10) };
            let buf = unsafe { *regs.add(11) };
            let raw_len = unsafe { *regs.add(12) } as usize;
            let len = if fd >= crate::fd::FD_BASE as u64 {
                raw_len.min(16 * 1024 * 1024)
            } else {
                raw_len.min(65536)
            };
            let mut r = -1i64;
            if fd == 1 || fd == 2 {
                if len == 0 {
                    // Сигнал «есть ли TTY» для vu_detect_tty в vitauser.h.
                    r = match crate::scheduler::current_tty_opt() {
                        Some(_) => 0,
                        None => -1,
                    };
                } else if user_range_ok(buf, len) {
                    if let Some(tty) = crate::scheduler::current_tty_opt() {
                        let data =
                            unsafe { core::slice::from_raw_parts(buf as *const u8, len) };
                        r = match crate::tty::slave_write(tty, data) {
                            Ok(n) => n as i64,
                            Err(e) => e,
                        };
                    }
                }
            } else if fd >= crate::fd::FD_BASE as u64 {
                if len > 0 && user_range_ok(buf, len) {
                    let pid = crate::scheduler::current_pid();
                    if let Some(info) = crate::fd::get(pid, fd as usize) {
                        let acc = info.flags & 3;
                        if acc == 1 || acc == 2 {
                            if let Some(path) = info.path_str() {
                                let data =
                                    unsafe { core::slice::from_raw_parts(buf as *const u8, len) };
                                let (res, denied) = crate::scheduler::with_vfs(|vfs| {
                                    let rr = vfs.write_range(path, info.offset, data);
                                    (rr, crate::vfs::permission_denied())
                                });
                                match res {
                                    Ok(n) => {
                                        let new_off = info.offset + n as u64;
                                        let new_size = core::cmp::max(info.size, new_off);
                                        crate::fd::set_pos(
                                            pid,
                                            fd as usize,
                                            Some(new_off),
                                            Some(new_size),
                                        );
                                        r = n as i64;
                                    }
                                    Err(_) => r = fs_error(denied),
                                }
                            }
                        }
                    }
                }
            }
            set_result(regs, r as u64);
            0
        }
        SYS_TTY_OPEN => {
            // Трамплины installing каждый раз, чтобы новые задачи видели их.
            crate::progabi::install();
            let r = match crate::tty::open(
                crate::scheduler::current_pid(),
                crate::user::current_uid(),
            ) {
                Some(id) => id as i64,
                None => -1,
            };
            set_result(regs, r as u64);
            0
        }
        SYS_TTY_CLOSE => {
            let id = unsafe { *regs.add(10) } as u16;
            let r = if crate::tty::owner_of(id) == Some(crate::scheduler::current_pid())
                && crate::tty::close(id)
            {
                0i64
            } else {
                -1
            };
            set_result(regs, r as u64);
            0
        }
        SYS_TTY_POLL => {
            let id = unsafe { *regs.add(10) } as u16;
            let r = if crate::tty::owner_of(id) == Some(crate::scheduler::current_pid()) {
                crate::tty::poll(id) as i64
            } else {
                -1
            };
            set_result(regs, r as u64);
            0
        }
        SYS_TTY_READ => {
            let id = unsafe { *regs.add(10) } as u16;
            let buf = unsafe { *regs.add(11) };
            let len = (unsafe { *regs.add(12) }).min(65536) as usize;
            let r = if crate::tty::owner_of(id) != Some(crate::scheduler::current_pid())
                || len == 0
                || !user_range_w(buf, len)
            {
                -1i64
            } else {
                let out = unsafe { core::slice::from_raw_parts_mut(buf as *mut u8, len) };
                crate::tty::master_read(id, out) as i64
            };
            set_result(regs, r as u64);
            0
        }
        SYS_TTY_WRITE => {
            let id = unsafe { *regs.add(10) } as u16;
            let buf = unsafe { *regs.add(11) };
            let len = (unsafe { *regs.add(12) }).min(65536) as usize;
            let r = if crate::tty::owner_of(id) != Some(crate::scheduler::current_pid())
                || len == 0
                || !user_range_ok(buf, len)
            {
                -1i64
            } else {
                let data = unsafe { core::slice::from_raw_parts(buf as *const u8, len) };
                crate::tty::master_write(id, data) as i64
            };
            set_result(regs, r as u64);
            0
        }
        SYS_TTY_IOCTL => {
            sys_tty_ioctl(regs);
            0
        }
        SYS_FS => {
            sys_fs(regs);
            0
        }
        SYS_POWER => {
            let op = unsafe { *regs.add(10) } as u32;
            if op == 0 || op == 1 {
                let mut w = crate::vga::Writer::new();
                let synced = crate::scheduler::with_vfs(|_| crate::vitafs::sync_all());
                if !synced {
                    w.write_string("filesystem sync failed - data may be lost\n");
                    crate::vga::serial_write_atomic("[fs] sync before power failed\n");
                }
                if op == 0 {
                    crate::power::shutdown(&mut w);
                } else {
                    crate::power::reboot(&mut w);
                }
            }
            set_result(regs, -1i64 as u64);
            0
        }
        SYS_OPEN => {
            let path_ptr = unsafe { *regs.add(10) };
            let flags = unsafe { *regs.add(11) } as u32;
            let r = if let Some(path) = read_user_str(path_ptr, 512) {
                let acc = flags & 3;
                let creat = (flags & 0x40) != 0;
                let trunc = (flags & 0x200) != 0;
                let append = (flags & 0x400) != 0;
                if acc == 3 || path.is_empty() {
                    -1i64
                } else {
                    let (res, denied) = crate::scheduler::with_vfs(|vfs| {
                        let rr = if acc == 0 {
                            vfs.open_read_size(&path)
                        } else {
                            vfs.open_write_size(&path, creat, trunc)
                        };
                        (rr, crate::vfs::permission_denied())
                    });
                    match res {
                        Ok(size) => {
                            let offset = if append { size } else { 0 };
                            let pid = crate::scheduler::current_pid();
                            match crate::fd::alloc(pid, &path, flags, offset, size) {
                                Some(fd) => fd as i64,
                                None => -1,
                            }
                        }
                        Err(_) => fs_error(denied),
                    }
                }
            } else {
                -1
            };
            set_result(regs, r as u64);
            0
        }
        SYS_CLOSE => {
            let fd = unsafe { *regs.add(10) } as usize;
            let pid = crate::scheduler::current_pid();
            let r = if fd >= crate::fd::FD_BASE && crate::fd::close(pid, fd) {
                0i64
            } else {
                -1
            };
            set_result(regs, r as u64);
            0
        }
        SYS_SEEK => {
            let fd = unsafe { *regs.add(10) } as usize;
            let off = unsafe { *regs.add(11) } as i64;
            let whence = unsafe { *regs.add(12) } as u32;
            let pid = crate::scheduler::current_pid();
            let r = match crate::fd::get(pid, fd) {
                Some(info) => {
                    let base: i64 = match whence {
                        0 => 0,
                        1 => info.offset as i64,
                        2 => info.size as i64,
                        _ => -1,
                    };
                    if base < 0 {
                        -1
                    } else {
                        match base.checked_add(off) {
                            Some(np) if np >= 0 => {
                                crate::fd::set_pos(pid, fd, Some(np as u64), None);
                                np
                            }
                            _ => -1,
                        }
                    }
                }
                None => -1,
            };
            set_result(regs, r as u64);
            0
        }
        SYS_STAT => {
            let path_ptr = unsafe { *regs.add(10) };
            let buf = unsafe { *regs.add(11) };
            let r = if !user_range_w(buf, 32) {
                -1i64
            } else if let Some(path) = read_user_str(path_ptr, 512) {
                    let st = crate::scheduler::with_vfs(|vfs| vfs.stat(&path));
                    match st {
                        Some(st) => {
                            let mut raw = [0u8; 32];
                            raw[0..4].copy_from_slice(&st.itype.to_le_bytes());
                            raw[4..8].copy_from_slice(&st.size.to_le_bytes());
                            raw[8..12].copy_from_slice(
                                &((st.perms as u32) | ((st.uid as u32) << 16)).to_le_bytes(),
                            );
                            raw[16..24].copy_from_slice(&(st.mtime as u64).to_le_bytes());
                            if copy_to_user(buf, &raw) { 0i64 } else { -1 }
                        }
                        None => -1,
                    }
            } else {
                -1
            };
            set_result(regs, r as u64);
            0
        }
        SYS_MMAP => {
            let pages = unsafe { *regs.add(10) } as usize;
            let r = if pages == 0 || pages > 32768 {
                -1i64
            } else {
                match crate::scheduler::current_space_mut(|space| {
                    crate::paging::alloc_user_pages(space, pages)
                }) {
                    Some(Some(addr)) => addr as i64,
                    _ => -1,
                }
            };
            set_result(regs, r as u64);
            0
        }
        SYS_MUNMAP => {
            let addr = unsafe { *regs.add(10) };
            let pages = unsafe { *regs.add(11) } as usize;
            let ok = crate::scheduler::current_space_mut(|space| {
                crate::paging::free_user_pages(space, addr, pages)
            })
            .unwrap_or(false);
            set_result(regs, if ok { 0i64 } else { -1 } as u64);
            0
        }
        SYS_AUDIO_INFO => {
            let ptr = unsafe { *regs.add(10) };
            if !user_range_w(ptr, 32) {
                set_result(regs, -1i64 as u64);
            } else {
                let (backend, rate, channels, format, ring) = crate::audio::info();
                unsafe {
                    let p = ptr as *mut u8;
                    (p as *mut u32).write_volatile(backend);
                    (p.add(4) as *mut u32).write_volatile(rate);
                    (p.add(8) as *mut u32).write_volatile(channels);
                    (p.add(12) as *mut u32).write_volatile(format);
                    (p.add(16) as *mut u32).write_volatile(ring);
                    (p.add(20) as *mut u32).write_volatile(0);
                    (p.add(24) as *mut u32).write_volatile(0);
                    (p.add(28) as *mut u32).write_volatile(0);
                }
                set_result(regs, 0);
            }
            0
        }
        SYS_AUDIO_WRITE => {
            let buf = unsafe { *regs.add(10) };
            let len = (unsafe { *regs.add(11) }).min(65536) as usize;
            let r = if len == 0 {
                if crate::audio::service() { 0i64 } else { -1 }
            } else if !user_range_ok(buf, len) {
                -1i64
            } else {
                let data = unsafe { core::slice::from_raw_parts(buf as *const u8, len) };
                crate::audio::write_pcm(data)
            };
            set_result(regs, r as u64);
            0
        }
        SYS_AUDIO_STREAM_OPEN => {
            let pid = crate::scheduler::current_pid();
            let r = match crate::audio::stream_open(pid) {
                Some(id) => id as i64,
                None => -1,
            };
            set_result(regs, r as u64);
            0
        }
        SYS_AUDIO_STREAM_WRITE => {
            let buf = unsafe { *regs.add(10) };
            let len = (unsafe { *regs.add(11) }).min(65536) as usize;
            let pid = crate::scheduler::current_pid();
            let r = if len == 0 || !user_range_ok(buf, len) {
                -1i64
            } else {
                let data = unsafe { core::slice::from_raw_parts(buf as *const u8, len) };
                crate::audio::stream_write(pid, data)
            };
            set_result(regs, r as u64);
            0
        }
        SYS_AUDIO_STREAM_READ => {
            let id = unsafe { *regs.add(10) } as u32;
            let buf = unsafe { *regs.add(11) };
            let len = (unsafe { *regs.add(12) }).min(16384) as usize;
            let r = if len == 0 || !user_range_w(buf, len) {
                -1i64
            } else {
                let out = unsafe { core::slice::from_raw_parts_mut(buf as *mut u8, len) };
                crate::audio::stream_read(id, out)
            };
            set_result(regs, r as u64);
            0
        }
        SYS_AUDIO_STREAM_CLOSE => {
            let pid = crate::scheduler::current_pid();
            let r = if crate::audio::stream_close(pid) { 0i64 } else { -1 };
            set_result(regs, r as u64);
            0
        }
        SYS_AUDIO_TONE => {
            let freq = unsafe { *regs.add(10) } as u32;
            let r = crate::audio::tone(freq);
            set_result(regs, r as u64);
            0
        }
        SYS_IOPERM => {
            let r = if crate::user::current_uid() != crate::user::ROOT_UID {
                -1i64 as u64
            } else {
                let port = unsafe { *regs.add(10) } as u16;
                let count = unsafe { *regs.add(11) } as u16;
                let enable = unsafe { *regs.add(12) } != 0;
                let end = (port as u32).saturating_add(count as u32);
                if end > 65536 {
                    -1i64 as u64
                } else {
                    unsafe {
                        crate::interrupts::io_bitmap_set(port as u32, end, enable);
                    }
                    0
                }
            };
            set_result(regs, r);
            0
        }
        SYS_GFX_INFO => {
            let ptr = unsafe { *regs.add(10) };
            if !user_range_w(ptr, 16) {
                set_result(regs, -1i64 as u64);
            } else {
                let (w, h, bpp, active) = crate::gfx::info();
                unsafe {
                    let p = ptr as *mut u32;
                    p.add(0).write_volatile(w);
                    p.add(1).write_volatile(h);
                    p.add(2).write_volatile(bpp);
                    p.add(3).write_volatile(active);
                }
                set_result(regs, w as u64);
            }
            0
        }
        SYS_GFX_ENABLE => {
            set_result(regs, crate::gfx::enable() as u64);
            0
        }
        SYS_GFX_DISABLE => {
            set_result(regs, crate::gfx::disable() as u64);
            0
        }
        SYS_GFX_CLEAR => {
            crate::gfx::clear(unsafe { *regs.add(10) } as u32);
            set_result(regs, 0);
            0
        }
        SYS_GFX_RECT => {
            crate::gfx::rect(
                unsafe { *regs.add(10) } as u32, // rdi: x
                unsafe { *regs.add(11) } as u32, // rsi: y
                unsafe { *regs.add(12) } as u32, // rdx: w
                unsafe { *regs.add(5) } as u32, // r10: h
                unsafe { *regs.add(7) } as u32,  // r8: color (5-й аргумент)
            );
            set_result(regs, 0);
            0
        }
        SYS_GFX_TEXT => {
            crate::gfx::text(
                unsafe { *regs.add(10) } as u32, // rdi: x
                unsafe { *regs.add(11) } as u32, // rsi: y
                unsafe { *regs.add(12) } as u8,  // rdx: символ
                unsafe { *regs.add(5) } as u32, // r10: fg
                unsafe { *regs.add(7) } as u32,  // r8: bg (5-й аргумент)
            );
            set_result(regs, 0);
            0
        }
        SYS_GFX_PIXEL => {
            crate::gfx::pixel(
                unsafe { *regs.add(10) } as u32,
                unsafe { *regs.add(11) } as u32,
                unsafe { *regs.add(12) } as u32,
            );
            set_result(regs, 0);
            0
        }
        SYS_GFX_STR => {
            let x = unsafe { *regs.add(10) } as u32;
            let y = unsafe { *regs.add(11) } as u32;
            let ptr = unsafe { *regs.add(12) };
            let len = (unsafe { *regs.add(5) }).min(4096) as usize;
            let fg = unsafe { *regs.add(7) } as u32; // r8
            let bg = unsafe { *regs.add(6) } as u32; // r9
            if !user_range_ok(ptr, len) {
                set_result(regs, -1i64 as u64);
            } else {
                let bytes = unsafe { core::slice::from_raw_parts(ptr as *const u8, len) };
                crate::gfx::str(x, y, bytes, fg, bg);
                set_result(regs, 0);
            }
            0
        }
        SYS_GETPID => {
            set_result(regs, crate::scheduler::current_pid() as u64);
            0
        }
        SYS_HOTKEY => {
            let kind = unsafe { *regs.add(10) } as u8;
            let hit = crate::keyboard::take_hotkey(kind);
            set_result(regs, hit as u64);
            0
        }
        SYS_KBTRANSLATE => {
            let sc = unsafe { *regs.add(10) } as u32;
            set_result(regs, crate::keyboard::translate_scancode(sc) as u64);
            0
        }
        SYS_SHELL => {
            sys_shell(regs);
            0
        }
        SYS_READLINE => {
            sys_readline(regs);
            0
        }
        SYS_CONSOLE_FLUSH => {
            crate::fb::set_quiet(false);
            crate::fb::flush();
            set_result(regs, 0);
            0
        }
        SYS_CWD => {
            sys_cwd(regs);
            0
        }
        SYS_SYNC => {
            let ok = if crate::config::fs_sync_on_command() {
                crate::scheduler::with_vfs(|_| crate::vitafs::sync_all())
            } else {
                true
            };
            set_result(regs, if ok { 0 } else { -1i64 } as u64);
            0
        }
        SYS_BG => {
            sys_bg(regs);
            0
        }
        SYS_INIT => {
            sys_init(regs);
            0
        }
        SYS_CONFIG => {
            sys_config(regs);
            0
        }
        SYS_DESK => {
            set_result(regs, crate::desk::current() as u64);
            0
        }
        SYS_PING => {
            sys_ping(regs);
            0
        }
        SYS_PLATFORM => {
            let buf = unsafe { *regs.add(10) };
            let max = (unsafe { *regs.add(11) }) as usize;
            let need = cmp::min(max, crate::sysinfo::info_size());
            if buf == 0 || need == 0 || !user_range_w(buf, need) {
                set_result(regs, -1i64 as u64);
                return 0;
            }
            let mut tmp = [0u8; 512];
            let Some(n) = crate::sysinfo::copy_snapshot(&mut tmp) else {
                set_result(regs, -1i64 as u64);
                return 0;
            };
            let n = cmp::min(n, need);
            if copy_to_user(buf, &tmp[..n]) {
                set_result(regs, n as u64);
            } else {
                set_result(regs, -1i64 as u64);
            }
            0
        }
        SYS_EXIT => {
            // exit(code, row, col): позиция курсора и код возврата приходят
            // аргументами, а не через фиксированные адреса в низкой памяти.
            let code = unsafe { *regs.add(10) } as i32;
            let row = unsafe { *regs.add(11) } as i32;
            let col = unsafe { *regs.add(12) } as i32;
            crate::scheduler::set_current_exit_status(code, row, col);
            crate::tty::on_task_exit(crate::scheduler::current_pid());
            crate::scheduler::exit_current();
            1
        }
        _ => {
            set_result(regs, -1i64 as u64);
            0
        }
    };
    // Перед возвратом в asm прерывания обязаны быть выключены: asm-часть
    // (pop/iretq или schedule) не должна прерываться.
    x86_64::instructions::interrupts::disable();
    result
}
