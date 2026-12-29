//! Графический сервер: системные вызовы для рисования в кадровый буфер.
//!
//! Обычная система рисует текст из 0xB8000 через `fb`-композитор. Когда
//! стартует desktop, `enable()` снимает композитор с кадра (см. `fb::set_gfx_owned`)
//! и отдает экран программам. Рисование идёт прямо в линейный фреймбуфер
//! примитивами `fb::gfx_*`: прямоугольник, пиксель, глиф 8x16.
//!
//! Дополнительно ядро публикует в низкой памяти состояние мыши — то, что
//! программы читают как `struct gfx_mouse` (см. programs/common/gfx.h).
//! Адрес ниже 1 МиБ выбран по той же причине, что и ABI-трамплины: эта
//! память не раздаётся фрейм-аллокатором и видна и ring 0, и ring 3.

use core::sync::atomic::{AtomicBool, Ordering};

/// Адрес общей области графики/мыши.
pub const SHARED: usize = 0x8000;
/// Магическое число «мышь инициализирована»: 'V','M','O','S'.
pub const SH_MAGIC: usize = SHARED;
pub const SH_MOUSE_X: usize = SHARED + 4;
pub const SH_MOUSE_Y: usize = SHARED + 8;
pub const SH_MOUSE_BTN: usize = SHARED + 12;
pub const SH_MOUSE_SEQ: usize = SHARED + 16;
pub const SH_WIDTH: usize = SHARED + 20;
pub const SH_HEIGHT: usize = SHARED + 24;
pub const SH_MOUSE_WHEEL: usize = SHARED + 28;
/// Адрес кадрового буфера и его геометрия (заполняются при enable).
pub const SH_FB_VA: usize = SHARED + 32;
pub const SH_FB_PITCH: usize = SHARED + 40;
pub const SH_FB_WIDTH: usize = SHARED + 44;
pub const SH_FB_HEIGHT: usize = SHARED + 48;
pub const SH_FB_BPP: usize = SHARED + 52;
pub const SH_FONT: usize = SHARED + 56; // 0x8038: адрес шрифта 8x16 в низкой памяти
/// Копия шрифта в низкой памяти (user-accessible, 4 КиБ).
pub const FONT_COPY: usize = 0x9000;
pub const MOUSE_MAGIC: u32 = 0x564D_4F53;

static ENABLED: AtomicBool = AtomicBool::new(false);

pub fn active() -> bool {
    ENABLED.load(Ordering::Relaxed)
}

/// Включает графический режим. Возвращает 0 при успехе, -1 если линейного
/// кадрового буфера нет (BIOS без VBE) — тогда оболочка работает в тексте.
pub fn enable() -> i64 {
    if !crate::fb::active() {
        return -1;
    }
    // Графический режим без подготовленных поверхностей окон привёл бы к
    // пустому экрану: композитор не может блитить окна, а текстовый
    // композитор уже снят с кадра. Не включаем режим вообще.
    if !crate::win::ready()
        || unsafe { (crate::win::SH_POOL as *const u32).read_volatile() }
            != crate::win::POOL_MAGIC
    {
        return -1;
    }
    // Повторные вызовы от клиентов не должны очищать чужую картинку:
    // первый вызов включает режим, остальные только перепубликуют геометрию.
    if active() {
        return 0;
    }
    crate::fb::set_gfx_owned(true);
    crate::fb::gfx_clear(0xFF0B_1220);
    let (w, h, _, _) = info();
    let (fw, fh, pitch, bpp) = crate::fb::fb_geometry();
    unsafe {
        (SH_WIDTH as *mut u32).write_volatile(w);
        (SH_HEIGHT as *mut u32).write_volatile(h);
        (SH_FB_VA as *mut u64).write_volatile(crate::fb::fb_va());
        (SH_FB_PITCH as *mut u32).write_volatile(pitch);
        (SH_FB_WIDTH as *mut u32).write_volatile(fw);
        (SH_FB_HEIGHT as *mut u32).write_volatile(fh);
        (SH_FB_BPP as *mut u32).write_volatile(bpp);
        // Шрифт из .rodata ядра недоступен ring3 — кладём копию в низкую память,
        // страница 0x9000 identity-mapped и user-accessible.
        let src = crate::fb::font_ptr() as *const u8;
        for i in 0..4096usize {
            (FONT_COPY as *mut u8).add(i).write_volatile(src.add(i).read());
        }
        (SH_FONT as *mut u64).write_volatile(FONT_COPY as u64);
    }
    ENABLED.store(true, Ordering::Relaxed);
    0
}

/// Возвращает экран текстовому композитору.
pub fn disable() -> i64 {
    ENABLED.store(false, Ordering::Relaxed);
    crate::fb::set_gfx_owned(false);
    0
}

/// Параметры кадра: (ширина, высота, bpp, активен ли графический режим).
pub fn info() -> (u32, u32, u32, u32) {
    let (w, h, bpp, _, _) = crate::fb::info();
    (w, h, bpp as u32, active() as u32)
}

pub fn pixel(x: u32, y: u32, c: u32) {
    if active() {
        crate::fb::gfx_pixel(x, y, c);
    }
}

pub fn rect(x: u32, y: u32, w: u32, h: u32, c: u32) {
    if active() {
        crate::fb::gfx_rect(x, y, w, h, c);
    }
}

pub fn clear(c: u32) {
    if active() {
        crate::fb::gfx_clear(c);
    }
}

pub fn text(x: u32, y: u32, ch: u8, fg: u32, bg: u32) {
    if active() {
        crate::fb::gfx_text(x, y, ch, fg, bg);
    }
}

/// Строка глифов за один системный вызов: дешевле, чем по вызову на символ
/// (терминал перерисовывает экран целиком на каждую нажатую клавишу).
pub fn str(x: u32, y: u32, bytes: &[u8], fg: u32, bg: u32) {
    if !active() {
        return;
    }
    for (i, &ch) in bytes.iter().enumerate() {
        crate::fb::gfx_text(x + (i as u32) * 8, y, ch, fg, bg);
    }
}
