//! Системные вызовы через `int 0x80` (DPL 3): переход ring 3 -> ring 0.
//!
//! Пользовательские программы вызывают не функции ядра напрямую, а маленькие
//! user-трамплины (см. `progabi::install`), которые выполняют `int 0x80` с
//! номером вызова в `rax`. Ядро обрабатывает вызов, кладёт результат в `rax`
//! слота сохранённых регистров и `iretq` обратно в ring 3.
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
//!
//!   net_* — НЕ-блокирующие: ядро продвигает TCP-состояние и возвращает
//!   NET_EAGAIN (-2), когда ждёт сети; программа сама повторяет вызов со
//!   `sleep`-отпуском CPU (см. src/net.rs и programs/web).
//!
//! Аргументы (по SysV) приходят в rdi/rsi/rdx и лежат в сохранённых регистрах
//! с той же раскладкой, что в `timer_entry` планировщика. Вершина стека после
//! 15 push'ей — это r15, поэтому индексы (rsp[0]..rsp[14]) идут от r15 к rax:
//!   [0]=r15 [1]=r14 [2]=r13 [3]=r12 [4]=r11 [5]=r10 [6]=r9 [7]=r8
//!   [8]=rbx [9]=rbp [10]=rdi [11]=rsi [12]=rdx [13]=rcx [14]=rax
//!
//! Пятый аргумент SysV (r8) лежит в слоте **[7]**, а не в [14]: [14] — это
//! номер системного вызова в rax. Это важно для SYS_GFX_RECT/TEXT.

use alloc::string::ToString;
use core::arch::global_asm;
use core::cmp;

pub const SYS_TICKS: usize = 0;
pub const SYS_HLT: usize = 1;
pub const SYS_VFS_WRITE: usize = 2;
pub const SYS_VFS_READ: usize = 3;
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
/// Траплен в программе выходит через SYS_IOPERM (программа вызывает его
/// номер 33 напрямую, либо через ABI-трамплин в progabi - пока не добавлен,
/// al вынужден сочинять вызов `int 80h` + rax=33).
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
pub const SYS_VFS_APPEND: usize = 40;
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
///   rdi = 0 — выполнить строку (rsi = C-строка), вывод идёт в VGA-тень;
///   rdi = 1 — получить приглашение (rdx = буфер, rcx = размер);
///   rdi = 2 — получить приглашение с цветами: пары (символ, атрибут VGA).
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

global_asm!(
    ".global int80_entry",
    ".align 16",
    "int80_entry:",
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
    "jnz 1f",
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
    "1:",
    "mov rax, [rip + CURRENT_SAVE_SLOT]",
    "mov [rax], rsp",
    "call schedule",
    "mov rsp, rax",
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
    fn int80_entry();
}

pub fn int80_entry_addr() -> u64 {
    let f: unsafe extern "C" fn() = int80_entry;
    f as usize as u64
}

fn set_result(regs: *mut u64, v: u64) {
    unsafe {
        *regs.add(14) = v; // слот rax
    }
}

fn user_ptr_ok(p: u64) -> bool {
    // Указатели user-программы лежат в её адресном пространстве (низкие
    // адреса). Запрещаем доступ к high-half ядра и к самым низким страницам.
    p >= 0x5000 && p < crate::memory::PHYS_MEM_OFFSET
}

/// Проверяет не только начало, но и конец user-буфера: списки дисков и
/// программ ядро пишет в память программы целиком.
fn user_range_ok(p: u64, len: usize) -> bool {
    p >= 0x5000
        && (p as usize)
            .checked_add(len)
            .map_or(false, |end| end as u64 <= crate::memory::PHYS_MEM_OFFSET)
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
    if max == 0 || !user_range_ok(buf, max * USER_DISK_SIZE) {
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
    if max == 0 || !user_range_ok(buf, max) {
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
    // rcx — четвёртый аргумент SysV; int80_entry сохраняет его в слоте 13.
    let (Some(drop_list), Some(name), Some(password)) = (
        read_user_str(unsafe { *regs.add(11) }, 4096),
        read_user_str(unsafe { *regs.add(12) }, 64),
        read_user_str(unsafe { *regs.add(13) }, 128),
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

extern "C" fn sys_vfs_write(regs: *mut u64) {
    let path = unsafe { *regs.add(10) };
    let data = unsafe { *regs.add(11) };
    if !user_ptr_ok(path) || !user_ptr_ok(data) {
        set_result(regs, -1i64 as u64);
        return;
    }
    let len = (unsafe { *regs.add(12) }).min(65536) as usize;
    let path = unsafe { core::slice::from_raw_parts(path as *const u8, 4096) };
    let path = match path.iter().position(|&b| b == 0) {
        Some(n) => match core::str::from_utf8(&path[..n]) {
            Ok(s) => s,
            Err(_) => {
                set_result(regs, -2i64 as u64);
                return;
            }
        },
        None => {
            set_result(regs, -2i64 as u64);
            return;
        }
    };
    let data = unsafe { core::slice::from_raw_parts(data as *const u8, len) };
    let ok = crate::scheduler::with_vfs(|vfs| vfs.write_file(path, data).is_ok());
    set_result(regs, if ok { 0 } else { -1i64 } as u64);
}

extern "C" fn sys_vfs_append(regs: *mut u64) {
    let path = unsafe { *regs.add(10) };
    let data = unsafe { *regs.add(11) };
    if !user_ptr_ok(path) || !user_ptr_ok(data) {
        set_result(regs, -1i64 as u64);
        return;
    }
    let len = (unsafe { *regs.add(12) }).min(65536) as usize;
    let path = unsafe { core::slice::from_raw_parts(path as *const u8, 4096) };
    let path = match path.iter().position(|&b| b == 0) {
        Some(n) => match core::str::from_utf8(&path[..n]) {
            Ok(s) => s,
            Err(_) => {
                set_result(regs, -2i64 as u64);
                return;
            }
        },
        None => {
            set_result(regs, -2i64 as u64);
            return;
        }
    };
    let data = unsafe { core::slice::from_raw_parts(data as *const u8, len) };
    let ok = crate::scheduler::with_vfs(|vfs| vfs.append(path, data).is_ok());
    set_result(regs, if ok { 0 } else { -1i64 } as u64);
}

extern "C" fn sys_vfs_read(regs: *mut u64) {
    let path = unsafe { *regs.add(10) };
    let buf = unsafe { *regs.add(11) };
    let maxlen = unsafe { *regs.add(12) }.min(65536) as usize;
    if !user_ptr_ok(path) || !user_ptr_ok(buf) {
        set_result(regs, -1i64 as u64);
        return;
    }
    let path = unsafe { core::slice::from_raw_parts(path as *const u8, 4096) };
    let path = match path.iter().position(|&b| b == 0) {
        Some(n) => match core::str::from_utf8(&path[..n]) {
            Ok(s) => s,
            Err(_) => {
                set_result(regs, -2i64 as u64);
                return;
            }
        },
        None => {
            set_result(regs, -2i64 as u64);
            return;
        }
    };
    crate::scheduler::with_vfs(|vfs| match vfs.cat(path) {
        Some(data) => {
            let n = data.len().min(maxlen);
            unsafe { core::ptr::copy_nonoverlapping(data.as_ptr(), buf as *mut u8, n) };
            set_result(regs, n as u64);
        }
        None => set_result(regs, -1i64 as u64),
    });
}

/// C-строка из адресного пространства вызывающей программы. `max` ограничивает
/// чтение, чтобы кривой указатель не увёл нас далеко.
fn read_user_str(ptr: u64, max: usize) -> Option<alloc::string::String> {
    if !user_ptr_ok(ptr) {
        return None;
    }
    let bytes = unsafe { core::slice::from_raw_parts(ptr as *const u8, max) };
    let n = bytes.iter().position(|&b| b == 0)?;
    core::str::from_utf8(&bytes[..n])
        .ok()
        .map(|s| s.to_string())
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
    let Some(path) = read_user_str(path_ptr, 256) else {
        set_result(regs, -2i64 as u64);
        return;
    };
    if !user_ptr_ok(argv_ptr) {
        set_result(regs, -2i64 as u64);
        return;
    }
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

    // Те же два протокола общей памяти, что и в exec::run_program: без них
    // `vita` из графического терминала не открыл бы файл, а `help` показала
    // бы пустой список программ.
    if name == "vita" {
        let filename = argv.get(1).map(|s| s.as_str()).unwrap_or("untitled");
        let file_data = crate::scheduler::with_vfs(|vfs| {
            vfs.cat(filename).map(|d| d.to_vec()).unwrap_or_default()
        });
        let len = cmp::min(file_data.len(), 4096);
        unsafe {
            core::ptr::write_volatile(0x6000 as *mut u32, 0);
            core::ptr::write_volatile(0x6004 as *mut u32, len as u32);
            core::ptr::write_volatile(0x6008 as *mut u32, 4096);
            let fn_bytes = filename.as_bytes();
            for i in 0..cmp::min(fn_bytes.len(), 128) {
                core::ptr::write_volatile((0x600C + i) as *mut u8, fn_bytes[i]);
            }
            if fn_bytes.len() < 128 {
                core::ptr::write_volatile((0x600C + fn_bytes.len()) as *mut u8, 0);
            }
            core::ptr::copy_nonoverlapping(file_data.as_ptr(), 0x608C as *mut u8, len);
        }
    }
    if name == "help" {
        let mut names: alloc::vec::Vec<alloc::string::String> = crate::scheduler::with_vfs(|vfs| {
            let mut v: alloc::vec::Vec<alloc::string::String> = alloc::vec::Vec::new();
            if let Some(entries) = vfs.ls("/bin") {
                for (prog_name, entry_type, _) in entries {
                    if entry_type == crate::vfs::EntryType::File {
                        v.push(prog_name);
                    }
                }
            }
            v
        });
        names.sort();
        let mut list: alloc::vec::Vec<u8> = alloc::vec::Vec::new();
        for n in &names {
            list.extend_from_slice(n.as_bytes());
            list.push(b'\n');
        }
        list.push(0);
        let len = cmp::min(list.len(), 4095);
        unsafe {
            core::ptr::copy_nonoverlapping(list.as_ptr(), 0x608C as *mut u8, len);
            core::ptr::write_volatile((0x608C + len) as *mut u8, 0);
        }
    }

    crate::progabi::install();
    let refs: alloc::vec::Vec<&str> = argv.iter().map(|s| s.as_str()).collect();
    let uid = crate::user::current_uid();
    match crate::exec::launch_user(&name, &data, &refs, 0, uid) {
        Some(pid) => {
            // Ребёнок становится передним планом стола: Ctrl+C должен
            // доставать команду, а не ждущий sudouser.
            let tty = crate::scheduler::current_tty();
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
const USER_SYSINFO_SIZE: usize = 64;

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
    if max == 0 || !user_range_ok(buf, max * USER_PROC_SIZE) {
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
    let max = (unsafe { *regs.add(11) }).min(USER_SYSINFO_SIZE as u64) as usize;
    if max < USER_SYSINFO_SIZE || !user_range_ok(buf, USER_SYSINFO_SIZE) {
        set_result(regs, -1i64 as u64);
        return;
    }
    let dst = buf as *mut u8;
    unsafe {
        for i in 0..USER_SYSINFO_SIZE {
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
    }
    set_result(regs, 0);
}

/// Обслуживает графический терминал: выполняет команды настоящего шелла и
/// отдаёт готовое приглашение. Вывод команд идёт в VGA-тень, откуда term
/// забирает его и рисует в своём окне — так графический терминал работает
/// ровно с тем же набором команд, что и обычный текстовый.
extern "C" fn sys_shell(regs: *mut u64) {
    let op = unsafe { *regs.add(10) } as u32;
    let a = unsafe { *regs.add(11) };
    let buf = unsafe { *regs.add(12) };
    let max = (unsafe { *regs.add(13) }).min(4096) as usize;
    match op {
        0 => {
            let Some(cmd) = read_user_str(a, 512) else {
                set_result(regs, -2i64 as u64);
                return;
            };
            let mut writer = crate::vga::Writer::new();
            writer.clear_screen();
            crate::shell::exec_line(&cmd, &mut writer);
            set_result(regs, 0);
        }
        1 => {
            if max == 0 || !user_range_ok(buf, max) {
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
            if max == 0 || !user_range_ok(buf, max) {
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
                    if !user_range_ok(arg, 4) {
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

/// Диспетчер системных вызовов. Вызывается из asm `int80_entry` с rdi =
/// указателем на сохранённые регистры. Результат пишется в слот rax.
///
/// Возвращает 0 — продолжить выполнение user-задачи (pop + iretq), любое
/// ненулевое значение — задача завершилась, переключиться на следующую.
#[no_mangle]
pub extern "C" fn syscall_dispatch(regs: *mut u64) -> usize {
    // На входе IF=0 (interrupt gate). Разрешаем вытеснение на время работы с
    // VFS (иначе спин-лок VFS_LOCK может заблокироваться навсегда).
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
        SYS_VFS_WRITE => {
            sys_vfs_write(regs);
            0
        }
        SYS_VFS_APPEND => {
            sys_vfs_append(regs);
            0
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
        SYS_VFS_READ => {
            sys_vfs_read(regs);
            0
        }
        SYS_KBHIT => {
            set_result(regs, if crate::keyboard::kb_hit() { 1 } else { 0 });
            0
        }
        SYS_KBREAD => {
            set_result(regs, crate::keyboard::kb_read() as u64);
            0
        }
        SYS_IOCTL => {
            let cmd = unsafe { *regs.add(10) };
            let arg = unsafe { *regs.add(11) };
            use crate::vga::{screen_cols, screen_rows};
            let r = match cmd {
                1 => {
                    let (row, col) = crate::vga::hw_cursor_pos();
                    ((row << 16) | col) as i64
                }
                2 => {
                    crate::vga::set_hw_cursor((arg >> 16) as usize, (arg & 0xFFFF) as usize);
                    0
                }
                3 => {
                    let mut w = crate::vga::Writer::new();
                    w.clear_screen();
                    0
                }
                4 => ((screen_rows() << 16) | screen_cols()) as i64,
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
            if !user_ptr_ok(ip_ptr) {
                set_result(regs, -1i64 as u64);
                0
            } else {
                let ip_slice =
                    unsafe { core::slice::from_raw_parts(ip_ptr as *const u8, 64) };
                let ip_str = match ip_slice.iter().position(|&b| b == 0) {
                    Some(n) => match core::str::from_utf8(&ip_slice[..n]) {
                        Ok(s) => s,
                        Err(_) => {
                            set_result(regs, -1i64 as u64);
                            return 0;
                        }
                    },
                    None => {
                        set_result(regs, -1i64 as u64);
                        return 0;
                    }
                };
                let r = match crate::net::parse_ip(ip_str) {
                    Some(ip) => crate::net::tcp_connect(&ip, port),
                    None => -1i32,
                };
                set_result(regs, r as u64);
                0
            }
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
            if !user_ptr_ok(buf) {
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
            if !user_ptr_ok(buf) {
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
            if !user_ptr_ok(name_ptr) || !user_ptr_ok(out_ptr) || max_ips == 0 {
                set_result(regs, -1i64 as u64);
                return 0;
            }
            // Имя хоста: C-строка, максимум 255 байт.
            let name_bytes = unsafe { core::slice::from_raw_parts(name_ptr as *const u8, 255) };
            let name_len = name_bytes
                .iter()
                .position(|&b| b == 0)
                .unwrap_or(255);
            let name_str = match core::str::from_utf8(&name_bytes[..name_len]) {
                Ok(s) => s,
                Err(_) => {
                    set_result(regs, -1i64 as u64);
                    return 0;
                }
            };
            // Числовой адрес — резолвить нечего, сразу отдаём как есть.
            if let Some(ip) = crate::net::parse_ip(name_str) {
                unsafe { core::ptr::copy_nonoverlapping(ip.as_ptr(), out_ptr as *mut u8, 4) };
                set_result(regs, 1i64 as u64);
                return 0;
            }
            let mut ips = [[0u8; 4]; 8];
            let n = crate::net::dns_resolve(name_str, &mut ips);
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
            let name = crate::user::current_name();
            let b = name.as_bytes();
            if !user_ptr_ok(buf) || max == 0 {
                set_result(regs, -1i64 as u64);
            } else {
                let n = b.len().min(max - 1);
                unsafe {
                    core::ptr::copy_nonoverlapping(b.as_ptr(), buf as *mut u8, n);
                    (buf as *mut u8).add(n).write_volatile(0);
                }
                set_result(regs, n as u64);
            }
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
            crate::scheduler::wait_for(pid);
            let code = crate::scheduler::exit_code_of(pid).unwrap_or(-1);
            if pid != crate::scheduler::current_pid() {
                crate::scheduler::reap(pid);
            }
            crate::desk::clear_fg();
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
            let len = (unsafe { *regs.add(12) }).min(65536) as usize;
            let r = if fd != 0 || len == 0 || !user_range_ok(buf, len) {
                -1i64
            } else {
                match crate::scheduler::current_tty_opt() {
                    None => -1,
                    Some(tty) => {
                        let out = unsafe { core::slice::from_raw_parts_mut(buf as *mut u8, len) };
                        match crate::tty::slave_read(tty, out, true) {
                            Ok(n) => n as i64,
                            Err(e) => e,
                        }
                    }
                }
            };
            set_result(regs, r as u64);
            0
        }
        SYS_WRITE => {
            let fd = unsafe { *regs.add(10) };
            let buf = unsafe { *regs.add(11) };
            let len = (unsafe { *regs.add(12) }).min(65536) as usize;
            let r = if fd != 1 && fd != 2 {
                -1i64
            } else if len == 0 {
                // Сигнал «есть ли TTY» для vu_detect_tty в vitauser.h.
                match crate::scheduler::current_tty_opt() {
                    Some(_) => 0,
                    None => -1,
                }
            } else if !user_range_ok(buf, len) {
                -1i64
            } else {
                match crate::scheduler::current_tty_opt() {
                    None => -1,
                    Some(tty) => {
                        let data = unsafe { core::slice::from_raw_parts(buf as *const u8, len) };
                        match crate::tty::slave_write(tty, data) {
                            Ok(n) => n as i64,
                            Err(e) => e,
                        }
                    }
                }
            };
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
                || !user_range_ok(buf, len)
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
            if !user_range_ok(ptr, 16) {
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
                unsafe { *regs.add(13) } as u32, // rcx: h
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
                unsafe { *regs.add(13) } as u32, // rcx: fg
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
            let len = (unsafe { *regs.add(13) }).min(4096) as usize;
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
            let sc = unsafe { *regs.add(10) } as u8;
            set_result(regs, crate::keyboard::translate_scancode(sc) as u64);
            0
        }
        SYS_SHELL => {
            sys_shell(regs);
            0
        }
        SYS_EXIT => {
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
