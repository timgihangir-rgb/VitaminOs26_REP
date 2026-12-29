//! Совместимые точки входа старого ABI.
//!
//! Раньше здесь была таблица фиксированных адресов в низкой памяти с
//! машинными трамплинами `mov rax, nr; int 0x80; ret`. Теперь агент
//! user-space вызывает `syscall` напрямую (programs/common/syscall.h), а
//! размер текстовой сетки спрашивает через SYS_IOCTL(4). Файл оставлен ради
//! вызовов `install()`/`publish_grid()` из существующего кода ядра.

pub fn install() {}

pub fn publish_grid(_cols: u32, _rows: u32) {}

pub fn grid() -> (u32, u32) {
    (crate::vga::screen_cols() as u32, crate::vga::screen_rows() as u32)
}
