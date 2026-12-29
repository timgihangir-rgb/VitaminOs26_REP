// src/splash.rs — загрузочный экран: ASCII-баннер + статусы подсистем.
use crate::config;
use crate::vga::{screen_cols, Writer};

const BANNER: &[&str] = &[
    r" _   _ _ _                  _       _____       _____   ____ ",
    r"| | | (_) |                (_)     |  _  |     / __  \ / ___|",
    r"| | | |_| |_ __ _ _ __ ___  _ _ __ | | | | ___ `' / /'/ /___ ",
    r"| | | | | __/ _` | '_ ` _ \| | '_ \| | | |/ __|  / /  | ___ \",
    r"\ \_/ / | || (_| | | | | | | | | | \ \_/ /\__ \./ /___| \_/ |",
    r" \___/|_|\__\__,_|_| |_| |_|_|_| |_|\___/ |___/\_____/\_____|",
];

/// Рисует баннер по центру чистого экрана. Аллокации не использует,
/// поэтому безопасно вызывать даже до инициализации кучи.
pub fn draw(writer: &mut Writer) {
    if !config::boot_splash() {
        return;
    }
    writer.set_color(config::boot_color_text());
    writer.clear_screen();
    writer.set_color(config::boot_color_banner());
    for _ in 0..config::boot_pad() {
        writer.write_string("\n");
    }
    for line in BANNER {
        centered(writer, line.trim_end());
    }
    writer.write_string("\n");
    writer.set_color(config::boot_color_text());
    let subtitle = config::boot_subtitle();
    if !subtitle.is_empty() {
        centered(writer, subtitle.as_str());
    }
    writer.write_string("\n");
    // Баннер рисуется целиком: пока он проявлялся построчно, загрузка
    // выглядела как печать, а не как готовый экран.
    writer.sync();
}

/// Строка статуса подсистемы: зелёный `[ OK ]` + имя, затем короткая пауза.
pub fn step(writer: &mut Writer, name: &str) {
    if !config::boot_splash() {
        return;
    }
    writer.set_color(config::boot_color_ok());
    writer.write_string("  [ OK ] ");
    writer.set_color(config::boot_color_text());
    writer.write_string(name);
    writer.write_string("\n");
    // Загрузочный экран - единственное место, где построчное появление
    // уместно: это прогресс, и пауза между строками его смысл.
    writer.sync();
    if config::boot_pause() {
        pause();
    }
}

/// Строка неудачи (красный `[ FAIL ]`) без паузы.
pub fn fail(writer: &mut Writer, name: &str) {
    if !config::boot_splash() {
        return;
    }
    writer.set_color(config::boot_color_fail());
    writer.write_string("  [ FAIL ] ");
    writer.set_color(config::boot_color_text());
    writer.write_string(name);
    writer.write_string("\n");
    writer.sync();
}

/// Финал: очищаем экран — дальше начинается интерактивный шелл.
pub fn finish(writer: &mut Writer) {
    writer.set_color(config::boot_color_text());
    if config::boot_clear_after() {
        writer.clear_screen();
        writer.sync();
    }
}

/// Держит загрузочный экран на виду до нажатия Enter. Без этой паузы
/// статусы подсистем и логотип проскакивают за один кадр, и загрузка
/// выглядит как мгновенный переход в пустой шелл. Вызывается после старта
/// композитора, иначе экран не успевает отрисоваться.
pub fn wait_enter(writer: &mut Writer) {
    if !config::boot_splash() || !config::boot_wait_enter() {
        return;
    }
    crate::keyboard::flush();
    writer.write_string("\n");
    writer.set_color(config::boot_color_hint());
    let hint = config::boot_press_key();
    centered(writer, hint.as_str());
    writer.set_color(config::boot_color_text());
    const ENTER_MAKE: u8 = 0x1C;
    loop {
        if crate::keyboard::kb_hit() {
            let sc = crate::keyboard::kb_read();
            if sc == ENTER_MAKE {
                break;
            }
        }
        crate::halt::hlt();
    }
}

fn centered(writer: &mut Writer, s: &str) {
    let pad = screen_cols().saturating_sub(s.len()) / 2;
    for _ in 0..pad {
        writer.write_string(" ");
    }
    writer.write_string(s);
    writer.write_string("\n");
}

fn pit_count() -> u16 {
    unsafe {
        // Latch-команда канала 0: фиксирует текущий счётчик для чтения,
        // сам таймер продолжает считать.
        x86_64::instructions::port::Port::<u8>::new(0x43).write(0x00);
        let lo = x86_64::instructions::port::Port::<u8>::new(0x40).read();
        let hi = x86_64::instructions::port::Port::<u8>::new(0x40).read();
        ((hi as u16) << 8) | lo as u16
    }
}

/// Короткая пауза между строками статуса: ждём несколько переходов счётчика
/// таймера через ноль. Пауза работает и до, и после перепрограммирования PIT:
/// в первом случае счётчик идёт на частоте BIOS (~18 Гц, 4 обёртывания ≈ 0.2 с),
/// после `init_pit` (1000 Гц) — 4 обёртывания ≈ 4 мс, то есть загрузочные
/// строки после запуска таймера появляются почти мгновенно.
fn pause() {
    let mut prev = pit_count();
    let mut wraps = 0u8;
    while wraps < 4 {
        let c = pit_count();
        if c > prev {
            wraps += 1;
        }
        prev = c;
    }
}
