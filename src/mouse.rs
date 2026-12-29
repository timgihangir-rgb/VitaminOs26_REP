//! Драйвер PS/2-мыши (8042, IRQ12).
//!
//! Состояние публикуется в общую область ниже 1 МиБ (см. `gfx::SHARED`):
//!ring3-программы читают x/y/кнопки напрямую, без отдельного syscall. Пакеты
//!приходят по три байта: кнопки+знаки, дельта X, дельта Y. Драйвер ведёт
//!курсор в пикселях кадра и добавляет счётчик пакетов, чтобы клиент мог
//!отличить новое движение от старого.

use core::sync::atomic::{AtomicU8, Ordering};
use x86_64::instructions::port::Port;

const DATA: u16 = 0x60;
const STATUS: u16 = 0x64;
const CMD: u16 = 0x64;

/// Пакет из трёх байт, пока идёт приём.
static PHASE: AtomicU8 = AtomicU8::new(0);
static PACKET_LEN: AtomicU8 = AtomicU8::new(3);
static mut BUTTONS: u8 = 0;
static mut WHEEL_DELTA: i32 = 0;
static mut DX: i32 = 0;
static mut DY: i32 = 0;

fn wait_out() {
    for _ in 0..100_000 {
        if unsafe { Port::<u8>::new(STATUS).read() } & 0x01 == 0 {
            return;
        }
        core::hint::spin_loop();
    }
}

fn wait_in() {
    for _ in 0..100_000 {
        if unsafe { Port::<u8>::new(STATUS).read() } & 0x02 == 0 {
            return;
        }
        core::hint::spin_loop();
    }
}

/// Ждёт байт в выходном буфере 8042 (status bit 0).
fn wait_read() -> bool {
    for _ in 0..100_000 {
        if unsafe { Port::<u8>::new(STATUS).read() } & 0x01 != 0 {
            return true;
        }
        core::hint::spin_loop();
    }
    false
}

/// Отправляет байт мыши (0xD4 + данные) и ждёт ACK 0xFA.
fn mouse_cmd(byte: u8) -> bool {
    wait_in();
    unsafe {
        Port::<u8>::new(CMD).write(0xD4);
        Port::<u8>::new(DATA).write(byte);
    }
    for _ in 0..100_000 {
        if wait_read() {
            if unsafe { Port::<u8>::new(DATA).read() } == 0xFA {
                return true;
            }
        }
    }
    false
}

/// Отправляет команду с ответом (например, 0xF2 get device id) и возвращает
/// байт после ACK.
fn mouse_cmd_id(byte: u8) -> Option<u8> {
    wait_in();
    unsafe {
        Port::<u8>::new(CMD).write(0xD4);
        Port::<u8>::new(DATA).write(byte);
    }
    for _ in 0..100_000 {
        if wait_read() {
            if unsafe { Port::<u8>::new(DATA).read() } == 0xFA {
                for _ in 0..100_000 {
                    if wait_read() {
                        return Some(unsafe { Port::<u8>::new(DATA).read() });
                    }
                }
                return None;
            }
        }
    }
    None
}

/// Инициализация контроллера: включаем мышь, переводим в потоковый режим.
/// Вызывается из `interrupts::init()` до включения прерываний.
pub fn init() {
    unsafe {
        Port::<u8>::new(CMD).write(0xAD); // отключить клавиатуру
        Port::<u8>::new(CMD).write(0xA7); // отключить мышь
    }
    wait_out();
    while unsafe { Port::<u8>::new(STATUS).read() } & 0x01 != 0 {
        unsafe { Port::<u8>::new(DATA).read() };
    }

    // Конфиг контроллера: бит 1 = IRQ12, бит 5 (multiplexing) выключаем.
    wait_in();
    unsafe { Port::<u8>::new(CMD).write(0x20) };
    wait_out();
    let mut cfg = unsafe { Port::<u8>::new(DATA).read() };
    cfg |= 0b0000_0010;
    cfg &= !0b0010_0000;
    wait_in();
    unsafe {
        Port::<u8>::new(CMD).write(0x60);
        Port::<u8>::new(DATA).write(cfg);
    }

    unsafe { Port::<u8>::new(CMD).write(0xA8) }; // включить мышь
    let _ = mouse_cmd(0xF6); // set defaults
    // Магическая последовательность IntelliMouse (200, 100, 80 Гц):
    // если мышь её поддерживает, она переходит в 4-байтный режим с колесом.
    // Обычная PS/2-мышь просто примет эти значения как частоту опроса.
    let _ = mouse_cmd(0xF3); // set sample rate
    let _ = mouse_cmd(0xC8); // 200 samples/sec
    let _ = mouse_cmd(0xF3);
    let _ = mouse_cmd(0x64); // 100 samples/sec
    let _ = mouse_cmd(0xF3);
    let _ = mouse_cmd(0x50); // 80 samples/sec
    let id = mouse_cmd_id(0xF2).unwrap_or(0); // get device id
    let packet_len = match id {
        3 => 4,
        4 => 5,
        _ => 3,
    };
    PACKET_LEN.store(packet_len, Ordering::Relaxed);
    // Возвращаем высокую частоту опроса (режим колеса при этом сохраняется).
    let _ = mouse_cmd(0xF3); // set sample rate
    let _ = mouse_cmd(0xC8); // 200 samples/sec
    let _ = mouse_cmd(0xF4); // enable data reporting
    unsafe {
        Port::<u8>::new(CMD).write(0xAE); // снова клавиатура
        PHASE.store(0, Ordering::Relaxed);
        BUTTONS = 0;
        WHEEL_DELTA = 0;
        DX = 0;
        DY = 0;
    }

    // Публикуем магию: клиенты видят, что мышь жива.
    unsafe {
        (crate::gfx::SH_MAGIC as *mut u32).write_volatile(crate::gfx::MOUSE_MAGIC);
        (crate::gfx::SH_MOUSE_X as *mut i32).write_volatile(0);
        (crate::gfx::SH_MOUSE_Y as *mut i32).write_volatile(0);
        (crate::gfx::SH_MOUSE_BTN as *mut u32).write_volatile(0);
        (crate::gfx::SH_MOUSE_SEQ as *mut u32).write_volatile(0);
        (crate::gfx::SH_MOUSE_WHEEL as *mut i32).write_volatile(0);
    }

    // IRQ12 (вектор 0x2C) живёт на ведомом PIC (каскад через IRQ2/master).
    // Снимаем маску бита 4 на slave и бита 2 (каскад) на master.
    unsafe {
        let mut slave = Port::<u8>::new(0xA1).read();
        slave &= !0x10;
        Port::<u8>::new(0xA1).write(slave);
        let mut master = Port::<u8>::new(0x21).read();
        master &= !0x04;
        Port::<u8>::new(0x21).write(master);
    }
}

/// Общий дренаж выходного буфера 8042. Бит 5 статуса говорит, что байт
/// принадлежит мыши; остальные байты — клавиатура. Вызывается из обоих
/// обработчиков (IRQ1 и IRQ12), поэтому whoever первым вычитает байт,
/// всё равно направит его по назначению.
pub fn drain() {
    loop {
        let status = unsafe { Port::<u8>::new(STATUS).read() };
        if status & 0x01 == 0 {
            return;
        }
        let byte = unsafe { Port::<u8>::new(DATA).read() };
        if status & 0x20 != 0 {
            consume(byte);
        } else {
            crate::keyboard::feed_scancode(byte);
        }
    }
}

extern "x86-interrupt" fn mouse_irq(_frame: x86_64::structures::idt::InterruptStackFrame) {
    crate::sync::locked(drain);
    unsafe {
        Port::<u8>::new(0xA0).write(0x20); // EOI slave
        Port::<u8>::new(0x20).write(0x20); // EOI master (каскад)
    }
}

fn consume(byte: u8) {
    // После сброса/переподключения контроллер может прислать 0xAA/0x00 —
    // это не пакет, а подтверждение. Игнорируем до первого байта с битом 3.
    let phase = PHASE.load(Ordering::Relaxed);
    if phase == 0 && byte & 0x08 == 0 {
        return;
    }
    let plen = PACKET_LEN.load(Ordering::Relaxed);
    match phase {
        0 => {
            unsafe {
                BUTTONS = byte & 0x07;
                // Байты движения — знаковые (дополнение до двух). В
                // протоколе PS/2 положительная Y-дельта означает движение
                // вверх, поэтому при пересчёте в экранные координаты её
                // нужно вычитать, а не прибавлять.
                DX = 1;
                DY = 1;
            }
            PHASE.store(1, Ordering::Relaxed);
        }
        1 => {
            unsafe { DX *= (byte as i8) as i32 };
            PHASE.store(2, Ordering::Relaxed);
        }
        2 => {
            unsafe { DY *= (byte as i8) as i32 };
            if plen <= 3 {
                finish_packet(0);
                PHASE.store(0, Ordering::Relaxed);
            } else {
                PHASE.store(3, Ordering::Relaxed);
            }
        }
        3 => {
            let v = (byte & 0x0F) as i8;
            let raw = if v >= 8 { v as i32 - 16 } else { v as i32 };
            // В протоколе IntelliMouse положительный сдвиг означает колесо
            // вниз; в общей памяти gfx_mouse.wheel положительное значение
            // означает прокрутку вверх, поэтому инвертируем знак.
            let delta = -raw;
            if plen == 4 {
                finish_packet(delta);
                PHASE.store(0, Ordering::Relaxed);
            } else {
                unsafe { WHEEL_DELTA = delta };
                PHASE.store(4, Ordering::Relaxed);
            }
        }
        _ => {
            let delta = unsafe { WHEEL_DELTA };
            finish_packet(delta);
            PHASE.store(0, Ordering::Relaxed);
        }
    }
}

fn finish_packet(wheel_delta: i32) {
    unsafe {
        let (w, h, _, _) = crate::gfx::info();
        let mut x = (crate::gfx::SH_MOUSE_X as *const i32).read_volatile();
        let mut y = (crate::gfx::SH_MOUSE_Y as *const i32).read_volatile();
        // Ограничиваем только физическим диапазоном байта пакета:
        // раньше жёсткий clamp ±64 обрезал быстрые движения и
        // делал курсор «вязким».
        let dx = DX.clamp(-127, 127);
        let dy = DY.clamp(-127, 127);
        if w != 0 && h != 0 {
            x = (x + dx).clamp(0, w as i32 - 1);
            // PS/2 Y растёт вверх, экранная ось — вниз.
            y = (y - dy).clamp(0, h as i32 - 1);
        }
        (crate::gfx::SH_MOUSE_X as *mut i32).write_volatile(x);
        (crate::gfx::SH_MOUSE_Y as *mut i32).write_volatile(y);
        (crate::gfx::SH_MOUSE_BTN as *mut u32).write_volatile(BUTTONS as u32);
        if wheel_delta != 0 {
            let old = (crate::gfx::SH_MOUSE_WHEEL as *const i32).read_volatile();
            (crate::gfx::SH_MOUSE_WHEEL as *mut i32)
                .write_volatile(old.wrapping_add(wheel_delta));
        }
        let seq = (crate::gfx::SH_MOUSE_SEQ as *const u32).read_volatile();
        (crate::gfx::SH_MOUSE_SEQ as *mut u32).write_volatile(seq.wrapping_add(1));
    }
}

pub fn handler_addr() -> u64 {
    mouse_irq as extern "x86-interrupt" fn(x86_64::structures::idt::InterruptStackFrame) as u64
}
