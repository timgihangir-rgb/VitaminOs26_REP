//! ABI для .bin-программ: ядро пишет в shared memory указатели на
//! user-трамплины — маленькие функции в низкой памяти, которые выполняют
//! `int 0x80` и тем самым переходят ring 3 -> ring 0 (см. `syscall`).
//!
//! Адреса фиксированы и лежат в низкой памяти (ниже 1 MiB, её не раздаёт
//! фрейм-аллокатор), чтобы они совпадали в адресных пространствах: в boot
//! identity-маппинге (ring-0 .bin) и в 2 MiB user identity-маппинге (ring 3).
//!
//! Трамплин = `mov rax, <nr>; int 0x80; ret` (exit вместо ret делает `hlt`).
//! Программы никогда не вызывают код ядра напрямую.

pub const TICKS_PTR: usize = 0x7800;pub const HLT_PTR: usize = 0x7808;
pub const VFS_WRITE_PTR: usize = 0x7810;
pub const VFS_READ_PTR: usize = 0x7818;
/// Дозапись в конец файла: большие загрузки пишутся кусками по 64 КиБ —
/// первый кусок через vfs_write, остальные через этот трамплин.
pub const VFS_APPEND_PTR: usize = 0x78D8;
pub const SLEEP_PTR: usize = 0x7820;
pub const KBHIT_PTR: usize = 0x7828;
pub const KBREAD_PTR: usize = 0x7830;
pub const IOCTL_PTR: usize = 0x7838;
pub const NET_CONNECT_PTR: usize = 0x7840;
pub const NET_SEND_PTR: usize = 0x7848;
pub const NET_RECV_PTR: usize = 0x7850;
pub const NET_CLOSE_PTR: usize = 0x7858;
pub const NET_RESOLVE_PTR: usize = 0x7860;
pub const AUTH_PTR: usize = 0x7868;
pub const GETUID_PTR: usize = 0x7870;
pub const WHOAMI_PTR: usize = 0x7878;
pub const USERADD_PTR: usize = 0x7880;
pub const USERDEL_PTR: usize = 0x7888;
pub const EXEC_PTR: usize = 0x7890;
pub const WAIT_PTR: usize = 0x7898;

/// Размер текстовой сетки в ячейках (u32 каждый), по соседству с блоком
/// указателей, но в отдельных слотах — здесь лежат значения, а не адреса
/// функций. Пока программа их не читает (значения по умолчанию 80x30), она
/// рисует по старой сетке; как только композитор посчитал сетку под
/// разрешение монитора, он опубликовал её здесь, и программы подхватили её
/// при старте (см. `publish_grid`).
///
/// Отдельные u32, а не одна упакованная пара, как в ioctl 4: программа
/// читает оба слова одним 64-битным чтением и разбирает их сама, а лишний
/// syscall на старте каждой программы не нужен.
pub const GRID_COLS: usize = 0x78A0;
pub const GRID_ROWS: usize = 0x78A4;
pub const NET_STATE_PTR: usize = 0x78A8;
pub const DISK_LIST_PTR: usize = 0x78B0;
pub const BIN_LIST_PTR: usize = 0x78B8;
pub const INSTALL_PTR: usize = 0x78C0;
pub const REBOOT_PTR: usize = 0x78C8;
pub const LOGIN_PTR: usize = 0x78D0;
/// Список задач для /bin/top (proc_list) и список системных счётчиков
/// (sysinfo). kill отдельным трамплином, чтобы top не собирал вызовы руками.
pub const PROC_LIST_PTR: usize = 0x78E0;
pub const KILL_PTR: usize = 0x78E8;
pub const SYSINFO_PTR: usize = 0x78F0;

// Графическая оболочка: указатели на трамплины SYS_GFX_* (44..50).
pub const GFX_INFO_PTR: usize = 0x7900;
pub const GFX_ENABLE_PTR: usize = 0x7908;
pub const GFX_DISABLE_PTR: usize = 0x7910;
pub const GFX_CLEAR_PTR: usize = 0x7918;
pub const GFX_RECT_PTR: usize = 0x7920;
pub const GFX_TEXT_PTR: usize = 0x7928;
pub const GFX_PIXEL_PTR: usize = 0x7930;
pub const GFX_STR_PTR: usize = 0x7938;
/// Идентификатор задачи и клавиатура для графического терминала.
pub const GETPID_PTR: usize = 0x7940;
pub const HOTKEY_PTR: usize = 0x7948;
pub const KBTRANSLATE_PTR: usize = 0x7950;
/// Команды настоящего шелла для графического терминала (/bin/term).
pub const SHELL_PTR: usize = 0x7958;
/// Освобождение слота завершившейся задачи.
pub const REAP_PTR: usize = 0x7960;
pub const READ_PTR: usize = 0x7968;
pub const WRITE_PTR: usize = 0x7970;
pub const TTY_OPEN_PTR: usize = 0x7978;
pub const TTY_CLOSE_PTR: usize = 0x7980;
pub const TTY_POLL_PTR: usize = 0x7988;
pub const TTY_READ_PTR: usize = 0x7990;
pub const TTY_WRITE_PTR: usize = 0x7998;
pub const TTY_IOCTL_PTR: usize = 0x79A0;

/// Публикует сетку для ring 3. Зовёт композитор (и `exec` — на случай
/// запуска программы до того, как сетка посчитана).
pub fn publish_grid(cols: u32, rows: u32) {
    unsafe {
        (GRID_COLS as *mut u32).write_volatile(cols);
        (GRID_ROWS as *mut u32).write_volatile(rows);
    }
}

/// Сетка, объявленная для ring 3. Ноль означает «ядро не считало» — тогда
/// программа ведёт себя как раньше, по 80x30.
pub fn grid() -> (u32, u32) {
    unsafe {
        let c = (GRID_COLS as *const u32).read_volatile();
        let r = (GRID_ROWS as *const u32).read_volatile();
        if c == 0 || r == 0 {
            (crate::vga::DEFAULT_COLS as u32, crate::vga::DEFAULT_ROWS as u32)
        } else {
            (c, r)
        }
    }
}

/// Слот кода возврата программы (int32). Программа записывает его перед
/// выходом; шелл читает после её завершения. Изначально ноль, так что
/// программа, ничего не записавшая, возвращает "успех".
pub const EXIT_CODE: usize = 0x7098;

pub const EXIT_STUB: usize = 0x7100;
pub const TICKS_STUB: usize = 0x7110;
pub const HLT_STUB: usize = 0x7120;
pub const VFS_WRITE_STUB: usize = 0x7130;
pub const VFS_READ_STUB: usize = 0x7140;
pub const SLEEP_STUB: usize = 0x7150;
pub const KBHIT_STUB: usize = 0x7160;
pub const KBREAD_STUB: usize = 0x7168;
pub const IOCTL_STUB: usize = 0x7170;
pub const NET_CONNECT_STUB: usize = 0x7180;
pub const NET_SEND_STUB: usize = 0x7188;
pub const NET_RECV_STUB: usize = 0x7190;
pub const NET_CLOSE_STUB: usize = 0x7198;
pub const NET_RESOLVE_STUB: usize = 0x71A0;
pub const AUTH_STUB: usize = 0x71B0;
pub const GETUID_STUB: usize = 0x71C0;
pub const WHOAMI_STUB: usize = 0x71D0;
pub const USERADD_STUB: usize = 0x71E0;
pub const USERDEL_STUB: usize = 0x71F0;
pub const EXEC_STUB: usize = 0x7200;
pub const WAIT_STUB: usize = 0x7210;
pub const NET_STATE_STUB: usize = 0x7220;
pub const DISK_LIST_STUB: usize = 0x7230;
pub const BIN_LIST_STUB: usize = 0x7240;
pub const INSTALL_STUB: usize = 0x7250;
pub const REBOOT_STUB: usize = 0x7260;
pub const LOGIN_STUB: usize = 0x7270;
pub const VFS_APPEND_STUB: usize = 0x7280;
pub const PROC_LIST_STUB: usize = 0x7290;
pub const KILL_STUB: usize = 0x72A0;
pub const SYSINFO_STUB: usize = 0x72B0;
pub const GFX_INFO_STUB: usize = 0x72C0;
pub const GFX_ENABLE_STUB: usize = 0x72C8;
pub const GFX_DISABLE_STUB: usize = 0x72D0;
pub const GFX_CLEAR_STUB: usize = 0x72D8;
pub const GFX_RECT_STUB: usize = 0x72E0;
pub const GFX_TEXT_STUB: usize = 0x72E8;
pub const GFX_PIXEL_STUB: usize = 0x72F0;
pub const GFX_STR_STUB: usize = 0x72F8;
pub const GETPID_STUB: usize = 0x7300;
pub const HOTKEY_STUB: usize = 0x7308;
pub const KBTRANSLATE_STUB: usize = 0x7310;
pub const SHELL_STUB: usize = 0x7318;
pub const REAP_STUB: usize = 0x7320;
pub const READ_STUB: usize = 0x7328;
pub const WRITE_STUB: usize = 0x7330;
pub const TTY_OPEN_STUB: usize = 0x7338;
pub const TTY_CLOSE_STUB: usize = 0x7340;
pub const TTY_POLL_STUB: usize = 0x7348;
pub const TTY_READ_STUB: usize = 0x7350;
pub const TTY_WRITE_STUB: usize = 0x7358;
pub const TTY_IOCTL_STUB: usize = 0x7360;

const SYS_TICKS: usize = 0;
const SYS_HLT: usize = 1;
const SYS_VFS_WRITE: usize = 2;
const SYS_VFS_READ: usize = 3;
const SYS_EXIT: usize = 4;
const SYS_SLEEP: usize = 5;
const SYS_KBHIT: usize = 6;
const SYS_KBREAD: usize = 7;
const SYS_IOCTL: usize = 8;
const SYS_NET_CONNECT: usize = 9;
const SYS_NET_SEND: usize = 10;
const SYS_NET_RECV: usize = 11;
const SYS_NET_CLOSE: usize = 12;
const SYS_NET_RESOLVE: usize = 13;
const SYS_AUTH: usize = 14;
const SYS_GETUID: usize = 15;
const SYS_WHOAMI: usize = 16;
const SYS_USERADD: usize = 17;
const SYS_USERDEL: usize = 18;
const SYS_EXEC: usize = 19;
const SYS_WAIT: usize = 20;
const SYS_NET_STATE: usize = 34;
const SYS_DISK_LIST: usize = 35;
const SYS_BIN_LIST: usize = 36;
const SYS_INSTALL: usize = 37;
const SYS_REBOOT: usize = 38;
const SYS_LOGIN: usize = 39;
const SYS_VFS_APPEND: usize = 40;
const SYS_PROC_LIST: usize = 41;
const SYS_KILL: usize = 42;
const SYS_SYSINFO: usize = 43;
const SYS_GFX_INFO: usize = 44;
const SYS_GFX_ENABLE: usize = 45;
const SYS_GFX_DISABLE: usize = 46;
const SYS_GFX_CLEAR: usize = 47;
const SYS_GFX_RECT: usize = 48;
const SYS_GFX_TEXT: usize = 49;
const SYS_GFX_PIXEL: usize = 50;
const SYS_GFX_STR: usize = 51;
const SYS_GETPID: usize = 52;
const SYS_HOTKEY: usize = 53;
const SYS_KBTRANSLATE: usize = 54;
const SYS_SHELL: usize = 55;
const SYS_REAP: usize = 56;
const SYS_READ: usize = 57;
const SYS_WRITE: usize = 58;
const SYS_TTY_OPEN: usize = 59;
const SYS_TTY_CLOSE: usize = 60;
const SYS_TTY_POLL: usize = 61;
const SYS_TTY_READ: usize = 62;
const SYS_TTY_WRITE: usize = 63;
const SYS_TTY_IOCTL: usize = 64;

fn store_pointer(at: usize, f: usize) {
    unsafe {
        (at as *mut u64).write_volatile(f as u64);
    }
}

fn write_stub(at: usize, syscall: usize, ret: bool) {
    // B8 <4 байта nr> CD 80 C3 | F4
    let bytes = [
        0xB8,
        (syscall & 0xff) as u8,
        ((syscall >> 8) & 0xff) as u8,
        ((syscall >> 16) & 0xff) as u8,
        ((syscall >> 24) & 0xff) as u8,
        0xCD,
        0x80,
        if ret { 0xC3 } else { 0xF4 },
    ];
    unsafe {
        for (i, b) in bytes.iter().enumerate() {
            (at as *mut u8).add(i).write_volatile(*b);
        }
    }
}

/// Ставит трамплины в низкую память и заполняет блок указателей. Вызывается
/// перед запуском .bin-программы (и в `run`, и в `bg`).
pub fn install() {
    // Сетку публикуем на каждой установке: она считается композитором, но
    // если программа запустится раньше (или после `clear`-а), значения в
    // слотах всё равно должны быть настоящими.
    publish_grid(crate::vga::screen_cols() as u32, crate::vga::screen_rows() as u32);
    write_stub(EXIT_STUB, SYS_EXIT, false);
    write_stub(TICKS_STUB, SYS_TICKS, true);
    write_stub(HLT_STUB, SYS_HLT, true);
    write_stub(VFS_WRITE_STUB, SYS_VFS_WRITE, true);
    write_stub(VFS_READ_STUB, SYS_VFS_READ, true);
    write_stub(SLEEP_STUB, SYS_SLEEP, true);
    write_stub(KBHIT_STUB, SYS_KBHIT, true);
    write_stub(KBREAD_STUB, SYS_KBREAD, true);
    write_stub(IOCTL_STUB, SYS_IOCTL, true);
    write_stub(NET_CONNECT_STUB, SYS_NET_CONNECT, true);
    write_stub(NET_SEND_STUB, SYS_NET_SEND, true);
    write_stub(NET_RECV_STUB, SYS_NET_RECV, true);
    write_stub(NET_CLOSE_STUB, SYS_NET_CLOSE, true);
    write_stub(NET_RESOLVE_STUB, SYS_NET_RESOLVE, true);
    write_stub(AUTH_STUB, SYS_AUTH, true);
    write_stub(GETUID_STUB, SYS_GETUID, true);
    write_stub(WHOAMI_STUB, SYS_WHOAMI, true);
    write_stub(USERADD_STUB, SYS_USERADD, true);
    write_stub(USERDEL_STUB, SYS_USERDEL, true);
    write_stub(EXEC_STUB, SYS_EXEC, true);
    write_stub(WAIT_STUB, SYS_WAIT, true);
    write_stub(NET_STATE_STUB, SYS_NET_STATE, true);
    write_stub(DISK_LIST_STUB, SYS_DISK_LIST, true);
    write_stub(BIN_LIST_STUB, SYS_BIN_LIST, true);
    write_stub(INSTALL_STUB, SYS_INSTALL, true);
    write_stub(REBOOT_STUB, SYS_REBOOT, true);
    write_stub(LOGIN_STUB, SYS_LOGIN, true);
    write_stub(VFS_APPEND_STUB, SYS_VFS_APPEND, true);
    write_stub(PROC_LIST_STUB, SYS_PROC_LIST, true);
    write_stub(KILL_STUB, SYS_KILL, true);
    write_stub(SYSINFO_STUB, SYS_SYSINFO, true);
    write_stub(GFX_INFO_STUB, SYS_GFX_INFO, true);
    write_stub(GFX_ENABLE_STUB, SYS_GFX_ENABLE, true);
    write_stub(GFX_DISABLE_STUB, SYS_GFX_DISABLE, true);
    write_stub(GFX_CLEAR_STUB, SYS_GFX_CLEAR, true);
    write_stub(GFX_RECT_STUB, SYS_GFX_RECT, true);
    write_stub(GFX_TEXT_STUB, SYS_GFX_TEXT, true);
    write_stub(GFX_PIXEL_STUB, SYS_GFX_PIXEL, true);
    write_stub(GFX_STR_STUB, SYS_GFX_STR, true);
    write_stub(GETPID_STUB, SYS_GETPID, true);
    write_stub(HOTKEY_STUB, SYS_HOTKEY, true);
    write_stub(KBTRANSLATE_STUB, SYS_KBTRANSLATE, true);
    write_stub(SHELL_STUB, SYS_SHELL, true);
    write_stub(REAP_STUB, SYS_REAP, true);
    write_stub(READ_STUB, SYS_READ, true);
    write_stub(WRITE_STUB, SYS_WRITE, true);
    write_stub(TTY_OPEN_STUB, SYS_TTY_OPEN, true);
    write_stub(TTY_CLOSE_STUB, SYS_TTY_CLOSE, true);
    write_stub(TTY_POLL_STUB, SYS_TTY_POLL, true);
    write_stub(TTY_READ_STUB, SYS_TTY_READ, true);
    write_stub(TTY_WRITE_STUB, SYS_TTY_WRITE, true);
    write_stub(TTY_IOCTL_STUB, SYS_TTY_IOCTL, true);

    store_pointer(TICKS_PTR, TICKS_STUB);
    store_pointer(HLT_PTR, HLT_STUB);
    store_pointer(VFS_WRITE_PTR, VFS_WRITE_STUB);
    store_pointer(VFS_READ_PTR, VFS_READ_STUB);
    store_pointer(SLEEP_PTR, SLEEP_STUB);
    store_pointer(KBHIT_PTR, KBHIT_STUB);
    store_pointer(KBREAD_PTR, KBREAD_STUB);
    store_pointer(IOCTL_PTR, IOCTL_STUB);
    store_pointer(NET_CONNECT_PTR, NET_CONNECT_STUB);
    store_pointer(NET_SEND_PTR, NET_SEND_STUB);
    store_pointer(NET_RECV_PTR, NET_RECV_STUB);
    store_pointer(NET_CLOSE_PTR, NET_CLOSE_STUB);
    store_pointer(NET_RESOLVE_PTR, NET_RESOLVE_STUB);
    store_pointer(AUTH_PTR, AUTH_STUB);
    store_pointer(GETUID_PTR, GETUID_STUB);
    store_pointer(WHOAMI_PTR, WHOAMI_STUB);
    store_pointer(USERADD_PTR, USERADD_STUB);
    store_pointer(USERDEL_PTR, USERDEL_STUB);
    store_pointer(EXEC_PTR, EXEC_STUB);
    store_pointer(WAIT_PTR, WAIT_STUB);
    store_pointer(NET_STATE_PTR, NET_STATE_STUB);
    store_pointer(DISK_LIST_PTR, DISK_LIST_STUB);
    store_pointer(BIN_LIST_PTR, BIN_LIST_STUB);
    store_pointer(INSTALL_PTR, INSTALL_STUB);
    store_pointer(REBOOT_PTR, REBOOT_STUB);
    store_pointer(LOGIN_PTR, LOGIN_STUB);
    store_pointer(VFS_APPEND_PTR, VFS_APPEND_STUB);
    store_pointer(PROC_LIST_PTR, PROC_LIST_STUB);
    store_pointer(KILL_PTR, KILL_STUB);
    store_pointer(SYSINFO_PTR, SYSINFO_STUB);
    store_pointer(GFX_INFO_PTR, GFX_INFO_STUB);
    store_pointer(GFX_ENABLE_PTR, GFX_ENABLE_STUB);
    store_pointer(GFX_DISABLE_PTR, GFX_DISABLE_STUB);
    store_pointer(GFX_CLEAR_PTR, GFX_CLEAR_STUB);
    store_pointer(GFX_RECT_PTR, GFX_RECT_STUB);
    store_pointer(GFX_TEXT_PTR, GFX_TEXT_STUB);
    store_pointer(GFX_PIXEL_PTR, GFX_PIXEL_STUB);
    store_pointer(GFX_STR_PTR, GFX_STR_STUB);
    store_pointer(GETPID_PTR, GETPID_STUB);
    store_pointer(HOTKEY_PTR, HOTKEY_STUB);
    store_pointer(KBTRANSLATE_PTR, KBTRANSLATE_STUB);
    store_pointer(SHELL_PTR, SHELL_STUB);
    store_pointer(REAP_PTR, REAP_STUB);
    store_pointer(READ_PTR, READ_STUB);
    store_pointer(WRITE_PTR, WRITE_STUB);
    store_pointer(TTY_OPEN_PTR, TTY_OPEN_STUB);
    store_pointer(TTY_CLOSE_PTR, TTY_CLOSE_STUB);
    store_pointer(TTY_POLL_PTR, TTY_POLL_STUB);
    store_pointer(TTY_READ_PTR, TTY_READ_STUB);
    store_pointer(TTY_WRITE_PTR, TTY_WRITE_STUB);
    store_pointer(TTY_IOCTL_PTR, TTY_IOCTL_STUB);
}
