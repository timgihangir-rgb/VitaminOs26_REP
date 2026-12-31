//! Звуковая подсистема ядра VitaminOS26.
//!
//! Основной бэкенд — Intel AC'97 (QEMU `-device AC97`, старые/виртуальные ПК):
//! нативный микшер (NAM) на BAR0 и bus master (NABM) на BAR1. Звук идёт по
//! DMA из 32-страничного буфера описаний (BDL), которые ядро отдаёт
//! пользовательскому звуковому серверу (`/bin/sndsrv`). Формат фиксированный:
//! 48000 Гц, stereo, signed 16-bit little-endian.
//!
//! Если AC'97 не найден, включается fallback на PC speaker (PIT channel 2):
//! он умеет только монофонический тон (`SYS_AUDIO_TONE`), которого достаточно
//! для стартового джингла.
//!
//! Кроме вывода PCM, ядро хранит кольца звуковых потоков клиентов
//! (`SYS_AUDIO_STREAM_*`). Клиенты (Doom, `audio play`) пишут туда PCM, а
//! `sndsrv` читает, микширует и отдаёт в драйвер через `SYS_AUDIO_WRITE`.

use core::cmp;
use x86_64::instructions::port::Port;
use x86_64::structures::paging::FrameAllocator;

use crate::memory::{FRAME_ALLOC, PHYS_MEM_OFFSET};

pub const BACKEND_NONE: u32 = 0;
pub const BACKEND_AC97: u32 = 1;
pub const BACKEND_PCSPK: u32 = 2;

pub const SAMPLE_RATE: u32 = 48000;
pub const CHANNELS: u32 = 2;
pub const FORMAT_S16LE: u32 = 1;

const AC97_NAM_RESET: u16 = 0x00;
const AC97_NAM_MASTER_VOL: u16 = 0x02;
const AC97_NAM_PCM_OUT_VOL: u16 = 0x18;
const AC97_NAM_EXT_CTRL: u16 = 0x2a;
const AC97_NAM_FRONT_DAC_RATE: u16 = 0x2c;
const AC97_NAM_VENDOR_ID1: u16 = 0x7c;

// В Intel AC'97 bus master три блока по 0x10 байт: PI (record) с 0x00,
// PO (playback) с 0x10, MC (mic) с 0x20.
const NABM_PO_BDBAR: u16 = 0x10;
const NABM_PO_CIV: u16 = 0x14;
const NABM_PO_LVI: u16 = 0x15;
const NABM_PO_SR: u16 = 0x16;
const NABM_PO_CR: u16 = 0x1b;

const NDESC: usize = 32;
/// Сколько 4-КиБ описаний разрешено держать в полёте. 8 = ~170 мс буфера:
/// запас против underrun, пока дисковые/UI-задачи занимают CPU на старте.
const MAX_INFLIGHT: usize = 8;
/// Сколько кадров накопить перед первым запуском bus master, чтобы звук не
/// начинался с пустого буфера (85 мс).
const START_PREFILL: usize = 4;
const FRAME_BYTES: usize = 4096;
const FRAME_SAMPLES: u32 = (FRAME_BYTES / 2) as u32;

const STREAM_BUF: usize = 16384;

struct AudioHw {
    backend: u32,
    nam_base: u16,
    nabm_base: u16,
    frames: [u64; NDESC],
    bdl_phys: u64,
    running: bool,
    write_idx: usize,
    fill_bytes: usize,
    free_descs: usize,
    queued: usize,
    civ_last: u8,
}

impl AudioHw {
    const fn new() -> AudioHw {
        AudioHw {
            backend: BACKEND_NONE,
            nam_base: 0,
            nabm_base: 0,
            frames: [0; NDESC],
            bdl_phys: 0,
            running: false,
            write_idx: 0,
            fill_bytes: 0,
            free_descs: MAX_INFLIGHT,
            queued: 0,
            civ_last: 0,
        }
    }
}

static AUDIO: crate::sync::Cell<AudioHw, crate::sync::AudioLock> =
    crate::sync::Cell::new(AudioHw::new());

pub const MAX_STREAMS: usize = 8;

#[derive(Clone, Copy)]
struct Stream {
    used: bool,
    owner: usize,
    read: usize,
    write: usize,
    count: usize,
}

impl Stream {
    const EMPTY: Stream = Stream {
        used: false,
        owner: 0,
        read: 0,
        write: 0,
        count: 0,
    };
}

static STREAMS: crate::sync::Cell<[Stream; MAX_STREAMS], crate::sync::AudioLock> =
    crate::sync::Cell::new([Stream::EMPTY; MAX_STREAMS]);
static STREAM_BUFS: crate::sync::Cell<[[u8; STREAM_BUF]; MAX_STREAMS], crate::sync::AudioLock> =
    crate::sync::Cell::new([[0u8; STREAM_BUF]; MAX_STREAMS]);

unsafe fn inb(port: u16) -> u8 {
    Port::<u8>::new(port).read()
}
unsafe fn outb(port: u16, val: u8) {
    Port::<u8>::new(port).write(val);
}
unsafe fn inw(port: u16) -> u16 {
    Port::<u16>::new(port).read()
}
unsafe fn outw(port: u16, val: u16) {
    Port::<u16>::new(port).write(val);
}
unsafe fn outl(port: u16, val: u32) {
    Port::<u32>::new(port).write(val);
}

fn log(msg: &str) {
    crate::vga::serial_write_atomic("[AUDIO] ");
    crate::vga::serial_write_atomic(msg);
    crate::vga::serial_putchar(b'\n');
}

fn find_ac97() -> Option<(u8, u8, u32, u32)> {
    for slot in 0..32u8 {
        let vendor0 = crate::pci::read_u16(0, slot, 0, 0);
        if vendor0 == 0xFFFF {
            continue;
        }
        let multifunction = crate::pci::read_u8(0, slot, 0, 0x0E) & 0x80 != 0;
        let funcs = if multifunction { 8 } else { 1 };
        for func in 0..funcs {
            let vendor = crate::pci::read_u16(0, slot, func, 0);
            if vendor != 0x8086 {
                continue;
            }
            let class = crate::pci::read_u8(0, slot, func, 0x0B);
            let subclass = crate::pci::read_u8(0, slot, func, 0x0A);
            if class != 0x04 || subclass != 0x01 {
                continue;
            }
            let bar0 = crate::pci::read_u32(0, slot, func, 0x10);
            let bar1 = crate::pci::read_u32(0, slot, func, 0x14);
            if bar0 & 1 == 0 || bar1 & 1 == 0 {
                continue;
            }
            if (bar0 & !3) == 0 || (bar1 & !3) == 0 {
                continue;
            }
            return Some((slot, func, bar0, bar1));
        }
    }
    None
}

unsafe fn init_ac97(hw: &mut AudioHw, slot: u8, func: u8, bar0: u32, bar1: u32) -> bool {
    let nam = (bar0 & !3) as u16;
    let nabm = (bar1 & !3) as u16;
    hw.nam_base = nam;
    hw.nabm_base = nabm;

    let cmd = crate::pci::read_u16(0, slot, func, 0x04);
    crate::pci::write_u16(0, slot, func, 0x04, cmd | 0x0005);

    // Сброс кодека и ожидание готовности (QEMU отвечает сразу, реальный
    // AC'97 может несколько опросов отдавать 0xFFFF).
    outw(nam + AC97_NAM_RESET, 1);
    let mut ready = false;
    for _ in 0..200000 {
        let id = inw(nam + AC97_NAM_VENDOR_ID1);
        if id != 0xFFFF && id != 0 {
            ready = true;
            break;
        }
    }
    if !ready {
        log("ac97: codec did not respond");
        return false;
    }

    let mut frames = [0u64; NDESC];
    for i in 0..NDESC {
        let frame = match FRAME_ALLOC.allocate_frame() {
            Some(f) => f,
            None => {
                log("ac97: out of frames");
                return false;
            }
        };
        let phys = frame.start_address().as_u64();
        frames[i] = phys;
        let p = (PHYS_MEM_OFFSET + phys) as *mut u8;
        core::ptr::write_bytes(p, 0, FRAME_BYTES);
    }
    let bdl = match FRAME_ALLOC.allocate_frame() {
        Some(f) => f,
        None => {
            log("ac97: no frame for BDL");
            return false;
        }
    };
    let bdl_phys = bdl.start_address().as_u64();
    let bdl_ptr = (PHYS_MEM_OFFSET + bdl_phys) as *mut u8;
    core::ptr::write_bytes(bdl_ptr, 0, FRAME_BYTES);
    for i in 0..NDESC {
        let entry = bdl_ptr.add(i * 8) as *mut u32;
        entry.write_volatile((frames[i] & 0xFFFF_FFFF) as u32);
        entry.add(1).write_volatile(FRAME_SAMPLES);
    }
    hw.frames = frames;
    hw.bdl_phys = bdl_phys;

    // Максимальная громкость и снятие mute (в AC'97 0 = max, 0x8000 = mute).
    outw(nam + AC97_NAM_MASTER_VOL, 0x0000);
    outw(nam + AC97_NAM_PCM_OUT_VOL, 0x0000);
    // VRA + VRM: разрешаем программную частоту и сразу ставим 48 кГц.
    outw(nam + AC97_NAM_EXT_CTRL, 0x0009);
    outw(nam + AC97_NAM_FRONT_DAC_RATE, SAMPLE_RATE as u16);
    outb(nabm + NABM_PO_CR, 0x02);
    outw(nabm + NABM_PO_SR, 0x1f);
    hw.backend = BACKEND_AC97;
    hw.running = false;
    hw.write_idx = 0;
    hw.fill_bytes = 0;
    hw.free_descs = MAX_INFLIGHT;
    hw.queued = 0;
    hw.civ_last = 0;
    let _ = hw.nam_base;
    true
}

pub fn init() {
    if let Some((slot, func, bar0, bar1)) = find_ac97() {
        let ok = crate::sync::locked_with_kind::<crate::sync::AudioLock, _>(|g| unsafe {
            init_ac97(AUDIO.get(g), slot, func, bar0, bar1)
        });
        if ok {
            log("backend=ac97 rate=48000 stereo s16le");
            return;
        }
    }
    crate::sync::locked_with_kind::<crate::sync::AudioLock, _>(|g| AUDIO.get(g).backend = BACKEND_PCSPK);
    log("backend=pcspk (fallback: tone only)");
}

pub fn info() -> (u32, u32, u32, u32, u32) {
    crate::sync::locked_with_kind::<crate::sync::AudioLock, _>(|g| {
        let hw = AUDIO.get(g);
        (
            hw.backend,
            SAMPLE_RATE,
            CHANNELS,
            FORMAT_S16LE,
            (MAX_INFLIGHT * FRAME_BYTES) as u32,
        )
    })
}

unsafe fn start_hardware(hw: &mut AudioHw, lvi: usize) {
    let nabm = hw.nabm_base;
    outb(nabm + NABM_PO_CR, 0x02); // reset bus master
    outw(nabm + NABM_PO_SR, 0x1f); // clear status bits
    outl(nabm + NABM_PO_BDBAR, (hw.bdl_phys & 0xFFFF_FFFF) as u32);
    outb(nabm + NABM_PO_LVI, lvi as u8);
    outb(nabm + NABM_PO_CR, 0x01); // RPBM (run)
    hw.running = true;
    hw.civ_last = 0;
}

unsafe fn service_locked(hw: &mut AudioHw) {
    if hw.backend != BACKEND_AC97 || !hw.running {
        return;
    }
    let nabm = hw.nabm_base;
    let sr = inw(nabm + NABM_PO_SR);
    if sr & 1 != 0 {
        // DCH: проиграли последний валидный дескриптор. Останавливаем
        // bus master (иначе QEMU/карта бесконечно пишут тишину), сбрасываем
        // очередь; следующий audio_write начнёт с индекса 0 заново.
        outb(nabm + NABM_PO_CR, 0x00);
        outw(nabm + NABM_PO_SR, 0x1f);
        hw.running = false;
        hw.write_idx = 0;
        hw.fill_bytes = 0;
        hw.free_descs = MAX_INFLIGHT;
        hw.queued = 0;
        hw.civ_last = 0;
        return;
    }
    let civ = inb(nabm + NABM_PO_CIV) & 0x1f;
    if civ != hw.civ_last {
        let diff = ((civ as usize + NDESC - hw.civ_last as usize) % NDESC) as usize;
        if diff > 0 {
            hw.free_descs = cmp::min(MAX_INFLIGHT, hw.free_descs.saturating_add(diff));
        }
        hw.civ_last = civ;
    }
}

/// Принимает PCM 48000 stereo s16le в DMA-буфер AC'97. Неблокирующий:
/// возвращает число принятых байт (0 — буфер полон), -1 — нет PCM-бэкенда.
pub fn write_pcm(data: &[u8]) -> i64 {
    if data.is_empty() {
        return 0;
    }
    crate::sync::locked_with_kind::<crate::sync::AudioLock, _>(|g| {
        let hw = AUDIO.get(g);
        if hw.backend != BACKEND_AC97 {
            return -1;
        }
        unsafe {
            service_locked(hw);
            let mut off = 0usize;
            while off < data.len() {
                if hw.fill_bytes == 0 {
                    if hw.free_descs == 0 {
                        break;
                    }
                    hw.free_descs -= 1;
                }
                let base = (PHYS_MEM_OFFSET + hw.frames[hw.write_idx]) as *mut u8;
                let n = cmp::min(FRAME_BYTES - hw.fill_bytes, data.len() - off);
                core::ptr::copy_nonoverlapping(data.as_ptr().add(off), base.add(hw.fill_bytes), n);
                hw.fill_bytes += n;
                off += n;
                if hw.fill_bytes == FRAME_BYTES {
                    let idx = hw.write_idx;
                    if hw.running {
                        outb(hw.nabm_base + NABM_PO_LVI, idx as u8);
                    } else {
                        hw.queued += 1;
                        if hw.queued >= START_PREFILL {
                            start_hardware(hw, idx);
                            hw.queued = 0;
                        }
                    }
                    hw.write_idx = (hw.write_idx + 1) % NDESC;
                    hw.fill_bytes = 0;
                }
            }
            service_locked(hw);
            off as i64
        }
    })
}

unsafe fn pcspk_set(freq: u32) {
    let mut port61 = Port::<u8>::new(0x61);
    let mut port43 = Port::<u8>::new(0x43);
    let mut port42 = Port::<u8>::new(0x42);
    let v = port61.read();
    if freq == 0 {
        port61.write(v & !0x03);
        return;
    }
    let mut div = 1_193_182u32 / freq;
    if div == 0 {
        div = 1;
    }
    if div > 0xFFFF {
        div = 0xFFFF;
    }
    port43.write(0xB6); // channel 2, lobyte/hibyte, mode 3
    port42.write((div & 0xFF) as u8);
    port42.write(((div >> 8) & 0xFF) as u8);
    port61.write(v | 0x03);
}

/// Тон PC speaker (только fallback-бэкенд). freq=0 выключает динамик.
pub fn tone(freq: u32) -> i64 {
    crate::sync::locked_with_kind::<crate::sync::AudioLock, _>(|g| {
        if AUDIO.get(g).backend != BACKEND_PCSPK {
            return -1;
        }
        unsafe {
            pcspk_set(freq);
        }
        0
    })
}

/// Обслуживает AC'97 без записи PCM: замечает завершение очереди и
/// останавливает bus master, чтобы карта не гнала бесконечную тишину.
pub fn service() -> bool {
    crate::sync::locked_with_kind::<crate::sync::AudioLock, _>(|g| {
        let hw = AUDIO.get(g);
        if hw.backend != BACKEND_AC97 {
            return false;
        }
        unsafe {
            if !hw.running && hw.queued > 0 && hw.fill_bytes == 0 {
                let last = (hw.write_idx + NDESC - 1) % NDESC;
                start_hardware(hw, last);
                hw.queued = 0;
            }
            service_locked(hw);
        }
        true
    })
}

pub fn stream_open(pid: usize) -> Option<u32> {
    crate::sync::locked_with_kind::<crate::sync::AudioLock, _>(|g| {
        let streams = STREAMS.get(g);
        for i in 0..MAX_STREAMS {
            if streams[i].used && streams[i].owner == pid {
                return Some(i as u32);
            }
        }
        for i in 0..MAX_STREAMS {
            if !streams[i].used {
                streams[i] = Stream {
                    used: true,
                    owner: pid,
                    read: 0,
                    write: 0,
                    count: 0,
                };
                return Some(i as u32);
            }
        }
        None
    })
}

pub fn stream_close(pid: usize) -> bool {
    crate::sync::locked_with_kind::<crate::sync::AudioLock, _>(|g| {
        let streams = STREAMS.get(g);
        let mut closed = false;
        for i in 0..MAX_STREAMS {
            if streams[i].used && streams[i].owner == pid {
                streams[i] = Stream::EMPTY;
                closed = true;
            }
        }
        closed
    })
}

pub fn stream_clear(pid: usize) {
    crate::sync::locked_with_kind::<crate::sync::AudioLock, _>(|g| {
        let streams = STREAMS.get(g);
        for i in 0..MAX_STREAMS {
            if streams[i].used && streams[i].owner == pid {
                streams[i] = Stream::EMPTY;
            }
        }
    });
}

pub fn stream_write(pid: usize, data: &[u8]) -> i64 {
    crate::sync::locked_with_kind::<crate::sync::AudioLock, _>(|g| {
        let streams = STREAMS.get(g);
        let bufs = STREAM_BUFS.get(g);
        let mut id = None;
        for i in 0..MAX_STREAMS {
            if streams[i].used && streams[i].owner == pid {
                id = Some(i);
                break;
            }
        }
        let Some(id) = id else {
            return -1;
        };
        let max_len = data.len() & !3;
        if max_len == 0 {
            return 0;
        }
        let s = &mut streams[id];
        let space = STREAM_BUF - s.count;
        let n = cmp::min(max_len, space) & !3;
        if n == 0 {
            return 0;
        }
        let buf = &mut bufs[id];
        let first = cmp::min(n, STREAM_BUF - s.write);
        buf[s.write..s.write + first].copy_from_slice(&data[..first]);
        if n > first {
            buf[..n - first].copy_from_slice(&data[first..n]);
        }
        s.write = (s.write + n) % STREAM_BUF;
        s.count += n;
        n as i64
    })
}

pub fn stream_read(id: u32, out: &mut [u8]) -> i64 {
    crate::sync::locked_with_kind::<crate::sync::AudioLock, _>(|g| {
        let streams = STREAMS.get(g);
        let bufs = STREAM_BUFS.get(g);
        let i = id as usize;
        if i >= MAX_STREAMS || !streams[i].used {
            return -1;
        }
        let max_len = out.len() & !3;
        let s = &mut streams[i];
        let n = cmp::min(max_len, s.count) & !3;
        if n == 0 {
            return 0;
        }
        let buf = &bufs[i];
        let first = cmp::min(n, STREAM_BUF - s.read);
        out[..first].copy_from_slice(&buf[s.read..s.read + first]);
        if n > first {
            out[first..n].copy_from_slice(&buf[..n - first]);
        }
        s.read = (s.read + n) % STREAM_BUF;
        s.count -= n;
        n as i64
    })
}
