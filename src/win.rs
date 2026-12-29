//! Разделяемые поверхности окон графической оболочки.
//!
//! Клиенты (терминал) рисуют в собственный буфер, композитор (`gfxsrv`)
//! копирует его в кадр. Буферы лежат в физической памяти и отображаются по
//! общему для всех адресных пространств виртуальному адресу в верхней
//! половине, поэтому один и тот же слот виден и клиенту, и композитору без
//! копирования через системные вызовы.
//!
//! Таблица слотов публикуется в низкой памяти (`gfx::SHARED + 0x40`), рядом
//! с мышью и геометрией кадра: это единственная структура, которую читают
//! все графические программы (см. programs/common/gfx.h).

use core::sync::atomic::{AtomicU32, Ordering};

use crate::memory::{FRAME_ALLOC, PHYS_MEM_OFFSET};
use x86_64::structures::paging::FrameAllocator;
use x86_64::VirtAddr;

/// Начало общей области (совпадает с gfx::SHARED).
pub const SHARED: usize = 0x8000;
/// Описание пула поверхностей: magic, slots, w, h, stride, pad, base, slot_bytes.
pub const SH_POOL: usize = SHARED + 0x40;
/// Таблица окон (8 * 128 байт) — обнуляется до публикации пула.
pub const SH_WINS: usize = SHARED + 0x100;
const WINS_BYTES: usize = 8 * 128;

/// 'VWIN' — пул инициализирован.
pub const POOL_MAGIC: u32 = 0x4E49_5756;

/// Сколько окон можно открыть одновременно. Совпадает с MAX_WIN (8) из
/// programs/common/gfx.h: таблица WINS в общей памяти рассчитана на 8 окон.
pub const SLOTS: usize = 8;
/// Максимальная ширина поверхности (не больше выбранного режима загрузчика).
pub const SLOT_W: usize = 1920;
/// Максимальная высота поверхности (не больше выбранного режима загрузчика).
pub const SLOT_H: usize = 1200;
/// Виртуальный шаг между слотами: 16 МиБ, чтобы слот 1920x1200 (около 9 МиБ)
/// начинался с границы большой страницы и не пересекался с соседним.
pub const SLOT_VA_STEP: u64 = 0x100_0000;
/// База пула в верхней половине адресного пространства (PML4[320]).
pub const POOL_VA: u64 = 0xFFFF_A000_0000_0000;

static READY: AtomicU32 = AtomicU32::new(0);

pub fn ready() -> bool {
    READY.load(Ordering::Relaxed) != 0
}

/// Выделяет и отображает поверхности окон. Должно вызываться после
/// инициализации кадрового буфера и до создания адресных пространств задач:
/// записи верхней половины копируются в каждое новое пространство.
pub fn init() -> bool {
    if ready() {
        return true;
    }
    // Тёплый старт мог оставить в общей памяти фантомные окна от прошлой
    // загрузки. Чистим таблицу ДО публикации пула и статуса готовности.
    unsafe {
        core::ptr::write_bytes(SH_WINS as *mut u8, 0, WINS_BYTES);
        (SH_POOL as *mut u32).write_volatile(0);
    }
    let (fb_w, fb_h, _, _) = crate::fb::fb_geometry();
    let slot_w = if fb_w > 0 {
        (fb_w as usize).min(SLOT_W)
    } else {
        SLOT_W
    };
    let slot_h = if fb_h > 0 {
        (fb_h as usize).min(SLOT_H)
    } else {
        SLOT_H
    };
    let slot_stride = slot_w * 4;
    let slot_bytes = slot_stride * slot_h;
    let pages = (slot_bytes + 4095) / 4096;

    for slot in 0..SLOTS {
        for page in 0..pages {
            let frame = unsafe { FRAME_ALLOC.allocate_frame() };
            let Some(frame) = frame else {
                crate::vga::serial_write_atomic("[WIN] out of frames\n");
                unsafe { (SH_POOL as *mut u32).write_volatile(0); }
                return false;
            };
            let phys = frame.start_address().as_u64();
            unsafe {
                // Чистим: клиент может не закрасить углы своей поверхности, и
                // тогда на экране окажется мусор предыдущей загрузки.
                let p = VirtAddr::new(PHYS_MEM_OFFSET + phys).as_mut_ptr::<u8>();
                core::ptr::write_bytes(p, 0, 4096);
                let va = POOL_VA + (slot as u64) * SLOT_VA_STEP + (page as u64) * 4096;
                if crate::paging::map_user_phys_at(phys, va, 4096).is_none() {
                    crate::vga::serial_write_atomic("[WIN] map failed\n");
                    unsafe { (SH_POOL as *mut u32).write_volatile(0); }
                    return false;
                }
            }
        }
    }

    unsafe {
        let p = SH_POOL as *mut u32;
        p.add(0).write_volatile(POOL_MAGIC);
        p.add(1).write_volatile(SLOTS as u32);
        p.add(2).write_volatile(slot_w as u32);
        p.add(3).write_volatile(slot_h as u32);
        p.add(4).write_volatile(slot_stride as u32);
        p.add(5).write_volatile(0);
        (SH_POOL as *mut u64).add(3).write_volatile(POOL_VA); // +24
        (SH_POOL as *mut u64).add(4).write_volatile(SLOT_VA_STEP); // +32
    }

    crate::vga::serial_write_atomic("[WIN] surfaces ");
    crate::vga::serial_u64(SLOTS as u64);
    crate::vga::serial_write_atomic("x");
    crate::vga::serial_u64(slot_w as u64);
    crate::vga::serial_write_atomic("x");
    crate::vga::serial_u64(slot_h as u64);
    crate::vga::serial_write_atomic(" at ");
    crate::vga::serial_u64(POOL_VA);
    crate::vga::serial_putchar(b'\n');

    READY.store(1, Ordering::Relaxed);
    true
}

/// Виртуальный адрес поверхности слота.
#[allow(dead_code)]
pub fn slot_va(slot: usize) -> u64 {
    if slot >= SLOTS {
        return 0;
    }
    POOL_VA + (slot as u64) * SLOT_VA_STEP
}
