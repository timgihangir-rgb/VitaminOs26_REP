// programs/common/vitasys.rs — syscall-обёртки для Rust-программ (include!).
// ABI: номер в rax, аргументы rdi/rsi/rdx/r10/r8/r9, вход `syscall`.

pub const VITA_SYS_TICKS: u64 = 0;
pub const VITA_SYS_IOCTL: u64 = 8;
pub const VITA_SYS_WHOAMI: u64 = 16;
pub const VITA_SYS_READ: u64 = 57;
pub const VITA_SYS_WRITE: u64 = 58;
pub const VITA_SYS_OPEN: u64 = 67;
pub const VITA_SYS_CLOSE: u64 = 68;
pub const VITA_SYS_SLEEP: u64 = 5;
pub const VITA_SYS_PLATFORM: u64 = 89;

#[inline(always)]
pub unsafe fn vita_syscall6(
    n: u64,
    a0: u64,
    a1: u64,
    a2: u64,
    a3: u64,
    a4: u64,
    a5: u64,
) -> i64 {
    let mut ret: i64 = n as i64;
    core::arch::asm!(
        "syscall",
        inout("rax") ret,
        in("rdi") a0,
        in("rsi") a1,
        in("rdx") a2,
        in("r10") a3,
        in("r8") a4,
        in("r9") a5,
        lateout("rcx") _,
        lateout("r11") _,
        options(nostack)
    );
    ret
}

#[inline(always)]
pub fn vita_syscall0(n: u64) -> i64 {
    unsafe { vita_syscall6(n, 0, 0, 0, 0, 0, 0) }
}
#[inline(always)]
pub fn vita_syscall1(n: u64, a0: u64) -> i64 {
    unsafe { vita_syscall6(n, a0, 0, 0, 0, 0, 0) }
}
#[inline(always)]
pub fn vita_syscall2(n: u64, a0: u64, a1: u64) -> i64 {
    unsafe { vita_syscall6(n, a0, a1, 0, 0, 0, 0) }
}
#[inline(always)]
pub fn vita_syscall3(n: u64, a0: u64, a1: u64, a2: u64) -> i64 {
    unsafe { vita_syscall6(n, a0, a1, a2, 0, 0, 0) }
}

pub fn vita_ticks() -> u64 {
    vita_syscall0(VITA_SYS_TICKS) as u64
}

/// Размер текстовой сетки: ioctl(4) -> (rows<<16)|cols.
pub fn vita_screen_size() -> (usize, usize) {
    let sz = vita_syscall2(VITA_SYS_IOCTL, 4, 0);
    if sz <= 0 {
        return (80, 30);
    }
    let cols = (sz as u64 & 0xFFFF) as usize;
    let rows = ((sz as u64 >> 16) & 0xFFFF) as usize;
    if (16..=1024).contains(&cols) && (4..=512).contains(&rows) {
        (cols, rows)
    } else {
        (80, 30)
    }
}

pub fn vita_platform(buf: *mut u8, max: u32) -> i32 {
    vita_syscall2(VITA_SYS_PLATFORM, buf as u64, max as u64) as i32
}

pub fn vita_whoami(buf: *mut u8, max: u32) -> i32 {
    vita_syscall2(VITA_SYS_WHOAMI, buf as u64, max as u64) as i32
}

/// Чтение файла через дескриптор: open(O_RDONLY) -> read -> close.
pub unsafe fn vita_vfs_read(path: *const u8, buf: *mut u8, max: usize) -> i64 {
    let fd = vita_syscall2(VITA_SYS_OPEN, path as u64, 0);
    if fd < 0 {
        return fd;
    }
    let n = if max > 0 {
        vita_syscall3(VITA_SYS_READ, fd as u64, buf as u64, max as u64)
    } else {
        0
    };
    let _ = vita_syscall1(VITA_SYS_CLOSE, fd as u64);
    n
}

extern "C" {
    static mut vita_exit_row: i32;
    static mut vita_exit_col: i32;
    static mut vita_exit_code: i32;
}

pub fn vita_set_exit_pos(row: i32, col: i32) {
    unsafe {
        core::ptr::write_volatile(core::ptr::addr_of_mut!(vita_exit_row), row);
        core::ptr::write_volatile(core::ptr::addr_of_mut!(vita_exit_col), col);
    }
}

pub fn vita_set_exit_code(code: i32) {
    unsafe {
        core::ptr::write_volatile(core::ptr::addr_of_mut!(vita_exit_code), code);
    }
}
