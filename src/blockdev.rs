// src/blockdev.rs
//
// Блочный слой: логический блок 4 КиБ = 8 секторов по 512. Здесь живут
// низкоуровневые порт-примитивы ATA PIO (переехали из disk.rs), диспетчер
// между бэкендами, публичный API read_block/write_block и счётчики статистики.
//
// Бэкенд выбирается один раз при загрузке (см. init): если на шине есть
// AHCI/SATA-контроллер с диском, работает он (DMA, LBA48), иначе - legacy
// ATA PIO через порты 0x1F0. Наружу всегда смотрит один и тот же API.
//
// Реентерабельность и отзывчивость: все обращения к железу сериализуются
// реентерабельным DISK_LOCK. Долгое ожидание BSY/DRQ/idle идёт с включёнными
// прерываниями — таймер, ввод и UI-задачи продолжают работать, а другая
// задача, которой нужен диск, ждёт лок через hlt. Прерывания гасятся только
// на короткие порции: программирование команды и пересылку одного сектора.
// AHCI-путь использует тот же внешний DISK_LOCK (его внутренний BUSY — лишь
// страховка от прямого вызова драйвера). Ожидание ограничено по итерациям.

use core::sync::atomic::{AtomicU64, Ordering};
use x86_64::instructions::interrupts;
use x86_64::instructions::port::Port;

use crate::scheduler::TaskLock;
pub const SECTOR_SIZE: usize = 512;
pub const BLOCK_SIZE: usize = 4096;
pub const SECTORS_PER_BLOCK: u32 = (BLOCK_SIZE / SECTOR_SIZE) as u32;

const ATA_BASE: u16 = 0x1F0;
const ATA_STATUS: u16 = ATA_BASE + 7;
const ATA_CMD: u16 = ATA_BASE + 7;
const ATA_DRIVE: u16 = ATA_BASE + 6;
const ATA_SECCOUNT: u16 = ATA_BASE + 2;
const ATA_LBA_LOW: u16 = ATA_BASE + 3;
const ATA_LBA_MID: u16 = ATA_BASE + 4;
const ATA_LBA_HIGH: u16 = ATA_BASE + 5;
const ATA_CONTROL: u16 = 0x3F6;

const ATA_CMD_READ_PIO: u8 = 0x20;
const ATA_CMD_WRITE_PIO: u8 = 0x30;
const ATA_CMD_CACHE_FLUSH: u8 = 0xE7;
const ATA_CMD_IDENTIFY: u8 = 0xEC;

/// Ёмкость активного диска, считанная через IDENTIFY (в 4-КиБ блоках);
/// None - ещё не снята. Сбрасывается при смене устройства.
static CAPACITY_BLOCKS: crate::sync::Cell<Option<u32>, crate::sync::BlockdevLock> =
    crate::sync::Cell::new(None);

/// Модель активного диска (IDENTIFY), кэш для sysinfo/fetch.
static ACTIVE_MODEL: crate::sync::Cell<Option<alloc::string::String>, crate::sync::BlockdevLock> =
    crate::sync::Cell::new(None);

/// Идентификатор блочного устройства. AHCI - номер порта контроллера,
/// ATA PIO - 0 (primary master) или 1 (primary slave).
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum DeviceId {
    Ahci(usize),
    AtaPio(u8),
    Usb(u8),
    Ram,
}

/// Описание устройства для установщика и команды `disks`.
pub struct DeviceInfo {
    pub id: DeviceId,
    pub sectors: u64,
    pub blocks: u32,
    /// Модель из IDENTIFY (слова 27-46). Пустая, если диск не ответил.
    pub model: alloc::string::String,
    /// Серийный номер из IDENTIFY (слова 10-19).
    pub serial: alloc::string::String,
}

impl DeviceInfo {
    /// Человекочитаемое имя вида "ahci0" / "ata0".
    pub fn name(&self) -> alloc::string::String {
        match self.id {
            DeviceId::Ahci(p) => alloc::format!("ahci{}", p),
            DeviceId::AtaPio(d) => alloc::format!("ata{}", d),
            DeviceId::Usb(i) => alloc::format!("usb{}", i),
            DeviceId::Ram => alloc::string::String::from("live"),
        }
    }

    /// Модель и серийный номер одной строкой; если диск не ответил на
    /// IDENTIFY — пустая строка.
    pub fn describe(&self) -> alloc::string::String {
        if self.model.is_empty() && self.serial.is_empty() {
            return alloc::string::String::new();
        }
        if self.serial.is_empty() {
            return self.model.clone();
        }
        alloc::format!("{} ({})", self.model, self.serial)
    }
}

/// Статистика блочного устройства. Счётчики монотонные, насыщаются.
pub struct BlockStats {
    pub reads: u64,
    pub writes: u64,
    pub errors: u64,
}

static STAT_READS: AtomicU64 = AtomicU64::new(0);
static STAT_WRITES: AtomicU64 = AtomicU64::new(0);
static STAT_ERRORS: AtomicU64 = AtomicU64::new(0);

pub fn stats() -> BlockStats {
    BlockStats {
        reads: STAT_READS.load(Ordering::Relaxed),
        writes: STAT_WRITES.load(Ordering::Relaxed),
        errors: STAT_ERRORS.load(Ordering::Relaxed),
    }
}

fn bump_errors() {
    STAT_ERRORS.fetch_add(1, Ordering::Relaxed);
}

unsafe fn outb(port: u16, value: u8) {
    let mut p = Port::new(port);
    p.write(value);
}

unsafe fn inb(port: u16) -> u8 {
    let mut p = Port::new(port);
    p.read()
}

unsafe fn inw(port: u16) -> u16 {
    let mut p: Port<u16> = Port::new(port);
    p.read()
}

unsafe fn outw(port: u16, value: u16) {
    let mut p: Port<u16> = Port::new(port);
    p.write(value);
}

/// Пересылка целого сектора (256 слов) строковой инструкцией `rep insw`.
/// Один вызов вместо 256 отдельных port-I/O: в QEMU TCG и на реальном PIO
/// это на порядок быстрее и заметно сокращает время удержания DISK_LOCK.
unsafe fn insw_sector(port: u16, dst: *mut u8) {
    core::arch::asm!(
        "cld",
        "rep insw",
        in("dx") port,
        inout("rdi") dst => _,
        inout("rcx") 256usize => _,
        options(nostack)
    );
}

/// Пересылка целого сектора строковой инструкцией `rep outsw`.
unsafe fn outsw_sector(port: u16, src: *const u8) {
    core::arch::asm!(
        "cld",
        "rep outsw",
        in("dx") port,
        in("rsi") src,
        in("rcx") 256usize,
        options(nostack)
    );
}

/// Аппаратный сброс интерфейса ATA (SRST в регистре устройства).
///
/// После ошибки (ERR/DF) или таймаута команда контроллер IDE может остаться
/// «залипшей»: следующая команда не даст DRQ и система встанет намертво, пока
/// не поможет сброс интерфейса. Вызывается из путей, где уже известно, что
/// что-то пошло не так.
unsafe fn reset_port() {
    for _ in 0..5 {
        let _ = inb(ATA_CONTROL);
    }
    outb(ATA_CONTROL, 0x04); // SRST = 1
    for _ in 0..5 {
        let _ = inb(ATA_CONTROL);
    }
    outb(ATA_CONTROL, 0x00); // SRST = 0
    for _ in 0..5 {
        let _ = inb(ATA_CONTROL);
    }
    // Не зовём wait_status: он при ошибке снова вызовет reset_port.
    let mut w = crate::halt::Wait::new(1000, 50_000);
    while !w.expired() {
        let st = inb(ATA_STATUS);
        if st == 0 || st & 0x80 == 0 || st & 0x21 != 0 {
            break;
        }
        w.step();
    }
}

/// Ждёт, пока в регистре статуса появится/исчезнет бит `mask`.
/// Возвращает false при ошибке диска (ERR/DF) или по таймауту.
unsafe fn wait_status(mask: u8, set: bool) -> bool {
    let mut w = crate::halt::Wait::new(5000, 50_000_000);
    while !w.expired() {
        let st = inb(ATA_STATUS);
        if st & 0x01 != 0 || st & 0x20 != 0 {
            reset_port();
            return false;
        }
        if st == 0 {
            // drives gone
            return false;
        }
        if (st & mask != 0) == set {
            return true;
        }
        w.step();
    }
    reset_port();
    false
}

unsafe fn wait_idle() -> bool {
    wait_status(0x80, false)
}

unsafe fn wait_drq() -> bool {
    wait_status(0x08, true)
}

/// Проба наличия диска: выбираем drive (0 - master, 1 - slave) и читаем
/// статус. 0xFF на шине означает "устройства нет".
fn probe_drive(drive: u8) -> bool {
    unsafe {
        outb(ATA_DRIVE, 0xA0 | ((drive & 1) << 4));
        // 400 нс на переключение мультиплексора: 4 чтения alternate status.
        for _ in 0..4 {
            let _ = inb(ATA_CONTROL);
        }
        let status = inb(ATA_STATUS);
        status != 0xFF
    }
}

/// Бэкенд блочного доступа. До загрузки (если init() не вызывали) считаем,
/// что работает legacy PIO, и тогда диск ищется лениво пробой порта.
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Backend {
    Ahci,
    AtaPio,
    Usb,
    Ram,
}

/// Виртуальный адрес и длина VITAFS-образа, переданного GRUB как live.img.
static RAMDISK_BASE: AtomicU64 = AtomicU64::new(0);
static RAMDISK_LEN: AtomicU64 = AtomicU64::new(0);

fn ramdisk_bounds(sector: u64, count: u8) -> Option<usize> {
    let len = RAMDISK_LEN.load(Ordering::Acquire);
    let off = sector.checked_mul(SECTOR_SIZE as u64)?;
    let bytes = count as u64 * SECTOR_SIZE as u64;
    let end = off.checked_add(bytes)?;
    if end > len {
        return None;
    }
    Some(off as usize)
}

fn ram_read(sector: u64, count: u8, buf: &mut [u8]) -> Result<(), ()> {
    let off = ramdisk_bounds(sector, count).ok_or(())?;
    if buf.len() < count as usize * SECTOR_SIZE {
        return Err(());
    }
    let base = RAMDISK_BASE.load(Ordering::Acquire) as *const u8;
    unsafe {
        core::ptr::copy_nonoverlapping(base.add(off), buf.as_mut_ptr(), count as usize * SECTOR_SIZE);
    }
    Ok(())
}

fn ram_write(sector: u64, count: u8, buf: &[u8]) -> Result<(), ()> {
    let off = ramdisk_bounds(sector, count).ok_or(())?;
    if buf.len() < count as usize * SECTOR_SIZE {
        return Err(());
    }
    let base = RAMDISK_BASE.load(Ordering::Acquire) as *mut u8;
    unsafe {
        core::ptr::copy_nonoverlapping(buf.as_ptr(), base.add(off), count as usize * SECTOR_SIZE);
    }
    Ok(())
}

/// Отображает live-модуль GRUB в окно ядра и включает его как блочный диск.
/// Вызывается до blockdev::init().
pub fn init_ramdisk() {
    let Some((start, end)) = crate::memory::live_module() else {
        return;
    };
    let len = end - start;
    let Some(va) = (unsafe { crate::paging::map_phys_cached(start, len) }) else {
        crate::vga::serial_write_atomic("[live] cannot map module\n");
        return;
    };
    RAMDISK_BASE.store(va, Ordering::Release);
    RAMDISK_LEN.store(len, Ordering::Release);
    crate::vga::serial_write_atomic("[live] module ");
    crate::vga::serial_u64(len);
    crate::vga::serial_write_atomic(" bytes at ");
    crate::vga::serial_u64(va);
    crate::vga::serial_putchar(b'\n');
}

struct DevState {
    /// Наличие диска на ATA primary: [master, slave]. None - ещё не проверяли.
    present: [Option<bool>; 2],
    backend: Backend,
    /// Выбранный ATA drive (0/1) для PIO-пути.
    pio_drive: u8,
    /// Активное устройство, к которому обращены read/write_block.
    active: DeviceId,
}

static DEV_STATE: crate::sync::Cell<DevState, crate::sync::BlockdevLock> =
    crate::sync::Cell::new(DevState {
    present: [None, None],
    backend: Backend::AtaPio,
    pio_drive: 0,
    active: DeviceId::AtaPio(0),
});

fn active_id() -> DeviceId {
    crate::sync::locked_with_kind::<crate::sync::BlockdevLock, _>(|g| DEV_STATE.get(g).active)
}

fn backend_id() -> Backend {
    crate::sync::locked_with_kind::<crate::sync::BlockdevLock, _>(|g| DEV_STATE.get(g).backend)
}

fn pio_drive() -> u8 {
    crate::sync::locked_with_kind::<crate::sync::BlockdevLock, _>(|g| DEV_STATE.get(g).pio_drive)
}

/// Сериализует команды к диску. Реентерабельный: вложенные вызовы из одной
/// задачи (present внутри read_block и т.п.) допустимы. Ждём с hlt, чтобы
/// держатель лока (вытесненный таймером) успел завершить команду.
/// shortcut: лок держится всю операцию (один запрос за раз, без очереди);
/// потолок — head-of-line blocking на медленном диске; следующий шаг —
/// очередь запросов + completion/waitqueue вместо синхронного фасада.
static DISK_LOCK: TaskLock =
    TaskLock::named(2, crate::scheduler::task_rank::DISK, "disk");

/// Смещение ФС в блоках от начала диска. Установленная система держит
/// VITAFS в разделе 1 (LBA 32768), а не с нулевого блока; весь слой
/// ФС (bcache, WAL, суперблок) адресует блоки относительно начала ФС,
/// поэтому смещение применяется здесь, в единственном месте. Секторные
/// read/write_sectors_pub остаются абсолютными - ими пользуется
/// таблица разделов.
static BLOCK_OFFSET: AtomicU64 = AtomicU64::new(0);

/// Задаёт смещение ФС в 4-КиБ блоках (0 - live-образ без MBR).
pub fn set_block_offset(blocks: u64) {
    BLOCK_OFFSET.store(blocks, Ordering::Release);
}

/// Текущее смещение ФС в блоках.
pub fn block_offset() -> u64 {
    BLOCK_OFFSET.load(Ordering::Acquire)
}

/// Ищет AHCI/SATA-контроллер и поднимает порт. Возвращает выбранный бэкенд.
/// Вызывается один раз при загрузке до первого обращения к ФС.
pub fn init() -> Backend {
    let _dl = DISK_LOCK.acquire();
    let has_ram = RAMDISK_LEN.load(Ordering::Acquire) > 0;
    let ahci_ok = crate::ahci::init();
    let usb_ok = crate::ehci::init();
    let master = probe_drive(0);
    let slave = probe_drive(1);
    let (backend, active, pio) = if has_ram {
        (Backend::Ram, DeviceId::Ram, 0)
    } else if ahci_ok {
        let port = crate::ahci::disks().into_iter().next().map(|(p, _)| p).unwrap_or(0);
        (Backend::Ahci, DeviceId::Ahci(port), 0)
    } else if usb_ok {
        (Backend::Usb, DeviceId::Usb(0), 0)
    } else {
        let d = if master { 0 } else { 1 };
        (Backend::AtaPio, DeviceId::AtaPio(d), d)
    };
    crate::sync::locked_with_kind::<crate::sync::BlockdevLock, _>(|g| {
        let st = DEV_STATE.get(g);
        st.present = [Some(master), Some(slave)];
        st.backend = backend;
        st.pio_drive = pio;
        st.active = active;
    });
    backend
}

/// Активное устройство.
pub fn active() -> DeviceId {
    active_id()
}

/// Имя устройства по идентификатору ("ahci0" / "ata0").
pub fn device_name(id: DeviceId) -> alloc::string::String {
    match id {
        DeviceId::Ahci(port) => alloc::format!("ahci{}", port),
        DeviceId::AtaPio(drive) => alloc::format!("ata{}", drive),
        DeviceId::Usb(i) => alloc::format!("usb{}", i),
        DeviceId::Ram => alloc::string::String::from("live"),
    }
}

/// Имя активного устройства.
pub fn active_name() -> alloc::string::String {
    device_name(active())
}

/// Модель активного диска из IDENTIFY, кэшируется после первого запроса.
/// Нужен sysinfo/fetch: без него ring 3 не знает, что за диск под системой.
/// Для ATA PIO первый вызов делает реальный IDENTIFY (PIO, единицы мс), дальше
/// отдаётся кэш — иначе каждая ring3-программа платила бы за запрос к диску.
pub fn active_model() -> alloc::string::String {
    let _dl = DISK_LOCK.acquire();
    // Клон/сброс String не делаем под IRQ-локом: внутри него аллокация
    // из кучи запрещена.
    let cached = crate::sync::locked_with_kind::<crate::sync::BlockdevLock, _>(|g| ACTIVE_MODEL.get(g).take());
    if let Some(m) = cached {
        let copy = m.clone();
        crate::sync::locked_with_kind::<crate::sync::BlockdevLock, _>(|g| *ACTIVE_MODEL.get(g) = Some(m));
        return copy;
    }
    let m = match active_id() {
        DeviceId::Ahci(_) => crate::ahci::model(),
        DeviceId::AtaPio(drive) => match ata_identify(drive) {
            Some((_sectors, model, _serial)) => model,
            None => alloc::string::String::new(),
        },
        DeviceId::Usb(_) => crate::ehci::model(),
        DeviceId::Ram => alloc::string::String::from("VitaminOS26 live CD"),
    };
    let copy = m.clone();
    crate::sync::locked_with_kind::<crate::sync::BlockdevLock, _>(|g| *ACTIVE_MODEL.get(g) = Some(m));
    copy
}

/// Переключает активное устройство. false - такого диска нет. Сбрасывает
/// кэш ёмкости и смещение ФС: вызывающий обязан сам сбросить bcache/inode-кэш.
pub fn select(id: DeviceId) -> bool {
    let _dl = DISK_LOCK.acquire();
    let mut pio = pio_drive();
    let mut backend = backend_id();
    match id {
        DeviceId::Ahci(port) => {
            if !crate::ahci::select(port) {
                return false;
            }
            backend = Backend::Ahci;
        }
        DeviceId::AtaPio(drive) => {
            if !probe_drive(drive) {
                return false;
            }
            pio = drive & 1;
            backend = Backend::AtaPio;
        }
        DeviceId::Usb(i) => {
            if i != 0 || !crate::ehci::present() {
                return false;
            }
            backend = Backend::Usb;
        }
        DeviceId::Ram => {
            if RAMDISK_LEN.load(Ordering::Acquire) == 0 {
                return false;
            }
            backend = Backend::Ram;
        }
    }
    let old_model = crate::sync::locked_with_kind::<crate::sync::BlockdevLock, _>(|g| {
        let st = DEV_STATE.get(g);
        st.backend = backend;
        st.pio_drive = pio;
        st.active = id;
        *CAPACITY_BLOCKS.get(g) = None;
        ACTIVE_MODEL.get(g).take()
    });
    drop(old_model);
    BLOCK_OFFSET.store(0, Ordering::Release);
    true
}

/// Перечисляет диски текущего бэкенда для установщика.
pub fn scan() -> alloc::vec::Vec<DeviceInfo> {
    let _dl = DISK_LOCK.acquire();
    let mut out = alloc::vec::Vec::new();
    let len = RAMDISK_LEN.load(Ordering::Acquire);
    if len > 0 {
        out.push(DeviceInfo {
            id: DeviceId::Ram,
            sectors: len / SECTOR_SIZE as u64,
            blocks: (len / BLOCK_SIZE as u64) as u32,
            model: alloc::string::String::from("VitaminOS26 live CD"),
            serial: alloc::string::String::new(),
        });
    }
    let ahci_disks = crate::ahci::disks();
    for (port, sectors) in ahci_disks.iter() {
        let _ = crate::ahci::select(*port);
        out.push(DeviceInfo {
            id: DeviceId::Ahci(*port),
            sectors: *sectors,
            blocks: (*sectors / SECTORS_PER_BLOCK as u64) as u32,
            model: crate::ahci::model(),
            serial: crate::ahci::serial(),
        });
    }
    if ahci_disks.is_empty() {
        for drive in 0..2u8 {
            let present = crate::sync::locked_with_kind::<crate::sync::BlockdevLock, _>(|g| DEV_STATE.get(g).present[drive as usize]);
            let present = match present {
                Some(p) => p,
                None => {
                    let p = probe_drive(drive);
                    crate::sync::locked_with_kind::<crate::sync::BlockdevLock, _>(|g| {
                        DEV_STATE.get(g).present[drive as usize] = Some(p)
                    });
                    p
                }
            };
            if !present {
                continue;
            }
            if let Some((sectors, model, serial)) = ata_identify(drive) {
                out.push(DeviceInfo {
                    id: DeviceId::AtaPio(drive),
                    sectors: sectors as u64,
                    blocks: sectors / SECTORS_PER_BLOCK,
                    model,
                    serial,
                });
            }
        }
    }
    if crate::ehci::present() {
        let sectors = crate::ehci::capacity_sectors();
        out.push(DeviceInfo {
            id: DeviceId::Usb(0),
            sectors,
            blocks: (sectors / SECTORS_PER_BLOCK as u64) as u32,
            model: crate::ehci::model(),
            serial: crate::ehci::serial(),
        });
    }
    if let DeviceId::Ahci(port) = active_id() {
        let _ = crate::ahci::select(port);
    }
    out
}

/// Активный бэкенд.
pub fn backend() -> Backend {
    backend_id()
}

/// Короткое имя бэкенда для диагностики.
pub fn backend_name() -> &'static str {
    match backend() {
        Backend::Ahci => "ahci",
        Backend::AtaPio => "ata-pio",
        Backend::Usb => "usb-msc",
        Backend::Ram => "live-ramdisk",
    }
}

pub fn present() -> bool {
    let _dl = DISK_LOCK.acquire();
    match active_id() {
        DeviceId::Ahci(_) => {
            if backend_id() == Backend::Ahci {
                crate::ahci::present()
            } else {
                false
            }
        }
        DeviceId::AtaPio(drive) => {
            let i = (drive & 1) as usize;
            let saved = crate::sync::locked_with_kind::<crate::sync::BlockdevLock, _>(|g| DEV_STATE.get(g).present[i]);
            match saved {
                Some(p) => p,
                None => {
                    let p = probe_drive(drive);
                    crate::sync::locked_with_kind::<crate::sync::BlockdevLock, _>(|g| DEV_STATE.get(g).present[i] = Some(p));
                    p
                }
            }
        }
        DeviceId::Usb(i) => i == 0 && crate::ehci::present(),
        DeviceId::Ram => RAMDISK_LEN.load(Ordering::Acquire) > 0,
    }
}

/// ATA IDENTIFY DEVICE: число секторов LBA28 (words 60-61), модель и
/// серийный номер. None при отсутствии ответа или ошибке шины.
fn ata_identify(drive: u8) -> Option<(u32, alloc::string::String, alloc::string::String)> {
    unsafe {
        outb(ATA_DRIVE, 0xA0 | ((drive & 1) << 4)); // CHS-режим, выбор drive
        outb(ATA_SECCOUNT, 0);
        outb(ATA_LBA_LOW, 0);
        outb(ATA_LBA_MID, 0);
        outb(ATA_LBA_HIGH, 0);
        outb(ATA_CMD, ATA_CMD_IDENTIFY);
        if !wait_drq() {
            return None;
        }
        let mut data = [0u16; 256];
        for w in data.iter_mut() {
            *w = inw(ATA_BASE);
        }
        let word = |i: usize| data[i];
        let sectors = (word(60) as u32) | ((word(61) as u32) << 16);
        Some((
            sectors,
            ata_str(&word, 27, 20),
            ata_str(&word, 10, 10),
        ))
    }
}

/// Строка из полуслов IDENTIFY: `words` слов с `first`. ATA переставляет в
/// этих полях байты, а хвост забит пробелами.
fn ata_str(word: &dyn Fn(usize) -> u16, first: usize, words: usize) -> alloc::string::String {
    let mut out = alloc::string::String::new();
    for i in 0..words * 2 {
        let w = word(first + i / 2);
        let b = if i % 2 == 0 { w >> 8 } else { w & 0xFF } as u8;
        // Непечатные байты выбрасываем: мусор в модели читать хуже, чем ничего.
        if b < 0x20 || b >= 0x7F {
            continue;
        }
        out.push(b as char);
    }
    alloc::string::ToString::to_string(out.trim())
}

/// Число секторов выбранного ATA-диска (только ёмкость, без строк).
fn ata_identify_sectors(drive: u8) -> Option<u32> {
    ata_identify(drive).map(|(s, _, _)| s)
}

/// Число 4-КиБ блоков на устройстве (ёмкость). Кэшируется после первого
/// вызова. Используется для вывода геометрии ФС из реального размера диска.
pub fn capacity_blocks() -> Option<u32> {
    let _dl = DISK_LOCK.acquire();
    if let Some(c) = crate::sync::locked_with_kind::<crate::sync::BlockdevLock, _>(|g| *CAPACITY_BLOCKS.get(g)) {
        return Some(c);
    }
    let blocks = match active_id() {
        DeviceId::Ahci(_) => crate::ahci::capacity_sectors()? / SECTORS_PER_BLOCK as u64,
        DeviceId::AtaPio(drive) => (ata_identify_sectors(drive)? / SECTORS_PER_BLOCK) as u64,
        DeviceId::Usb(_) => crate::ehci::capacity_sectors() / SECTORS_PER_BLOCK as u64,
        DeviceId::Ram => RAMDISK_LEN.load(Ordering::Acquire) / BLOCK_SIZE as u64,
    };
    // Наружу отдаём u32: столько 4-КиБ блоков всё равно не адресуемо
    // указателями в текущих потребителях.
    let blocks = core::cmp::min(blocks, u32::MAX as u64) as u32;
    crate::sync::locked_with_kind::<crate::sync::BlockdevLock, _>(|g| *CAPACITY_BLOCKS.get(g) = Some(blocks));
    Some(blocks)
}

/// Читает `count` секторов начиная с LBA в buf.
/// Вызывается держателем DISK_LOCK. Прерывания выключены только на время
/// выдачи команды и пересылки одного сектора; ожидание DRQ идёт с IF=1,
/// поэтому таймер и планировщик не простаивают на медленном диске.
unsafe fn read_sectors_raw(lba: u32, count: u8, buf: &mut [u8]) -> Result<(), ()> {
    if buf.len() < count as usize * SECTOR_SIZE {
        return Err(());
    }
    interrupts::without_interrupts(|| {
        select_drive(lba);
        outb(ATA_SECCOUNT, count);
        outb(ATA_LBA_LOW, lba as u8);
        outb(ATA_LBA_MID, (lba >> 8) as u8);
        outb(ATA_LBA_HIGH, (lba >> 16) as u8);
        outb(ATA_CMD, ATA_CMD_READ_PIO);
    });
    for s in 0..count as usize {
        if !wait_drq() {
            return Err(());
        }
        interrupts::without_interrupts(|| {
            insw_sector(ATA_BASE, buf.as_mut_ptr().add(s * SECTOR_SIZE));
        });
    }
    Ok(())
}

/// Пишет `count` секторов из buf, затем ждёт завершения и сбрасывает кэш диска.
/// Как и чтение, держит IF=0 только на короткие порции порт-I/O, а ожидание
/// DRQ/BSY/CACHE_FLUSH идёт с прерываниями и уступкой планировщику.
unsafe fn write_sectors_raw(lba: u32, count: u8, buf: &[u8]) -> Result<(), ()> {
    if buf.len() < count as usize * SECTOR_SIZE {
        return Err(());
    }
    interrupts::without_interrupts(|| {
        select_drive(lba);
        outb(ATA_SECCOUNT, count);
        outb(ATA_LBA_LOW, lba as u8);
        outb(ATA_LBA_MID, (lba >> 8) as u8);
        outb(ATA_LBA_HIGH, (lba >> 16) as u8);
        outb(ATA_CMD, ATA_CMD_WRITE_PIO);
    });
    for s in 0..count as usize {
        if !wait_drq() {
            return Err(());
        }
        interrupts::without_interrupts(|| {
            outsw_sector(ATA_BASE, buf.as_ptr().add(s * SECTOR_SIZE));
        });
    }
    if !wait_idle() {
        return Err(());
    }
    Ok(())
}

unsafe fn select_drive(lba: u32) {
    // LBA-режим: бит 4 выбирает master (0) / slave (1).
    outb(
        ATA_DRIVE,
        0xE0 | ((pio_drive() & 1) << 4) | ((lba >> 24) & 0x0F) as u8,
    );
}

/// Верхняя граница сектора для выбранного бэкенда. У AHCI адресация LBA48,
/// у PIO - только 28 бит.
fn last_sector() -> u64 {
    match active_id() {
        DeviceId::Ahci(_) => u64::MAX,
        DeviceId::AtaPio(_) => u32::MAX as u64,
        DeviceId::Usb(_) => crate::ehci::capacity_sectors(),
        DeviceId::Ram => RAMDISK_LEN.load(Ordering::Acquire) / SECTOR_SIZE as u64,
    }
}

/// Проверка адреса блока: не выходит ли он за адресуемое блочное устройство.
fn block_ok(block_no: u64) -> bool {
    let sector = match block_no.checked_mul(SECTORS_PER_BLOCK as u64) {
        Some(s) => s,
        None => return false,
    };
    sector <= last_sector()
}

/// Читает `count` секторов начиная с `sector` выбранным бэкендом.
fn dispatch_read(sector: u64, count: u8, buf: &mut [u8]) -> Result<(), ()> {
    if sector > last_sector() {
        return Err(());
    }
    match active_id() {
        DeviceId::Ahci(_) => crate::ahci::read_sectors(sector, count as u16, buf),
        DeviceId::AtaPio(_) => unsafe { read_sectors_raw(sector as u32, count, buf) },
        DeviceId::Usb(_) => crate::ehci::read_sectors(sector, count, buf),
        DeviceId::Ram => ram_read(sector, count, buf),
    }
}

/// Пишет `count` секторов из buf выбранным бэкендом.
fn dispatch_write(sector: u64, count: u8, buf: &[u8]) -> Result<(), ()> {
    if sector > last_sector() {
        return Err(());
    }
    match active_id() {
        DeviceId::Ahci(_) => crate::ahci::write_sectors(sector, count as u16, buf),
        DeviceId::AtaPio(_) => unsafe { write_sectors_raw(sector as u32, count, buf) },
        DeviceId::Usb(_) => crate::ehci::write_sectors(sector, count, buf),
        DeviceId::Ram => ram_write(sector, count, buf),
    }
}

/// Читает один 4-КиБ блок. lba - номер блока (не сектора).
pub fn read_block(block_no: u64, buf: &mut [u8; BLOCK_SIZE]) -> Result<(), ()> {
    let _dl = DISK_LOCK.acquire();
    let abs = match block_no.checked_add(block_offset()) {
        Some(a) => a,
        None => {
            bump_errors();
            return Err(());
        }
    };
    if !present() || !block_ok(abs) {
        bump_errors();
        return Err(());
    }
    let ok = dispatch_read(
        abs * SECTORS_PER_BLOCK as u64,
        SECTORS_PER_BLOCK as u8,
        buf,
    );
    STAT_READS.fetch_add(1, Ordering::Relaxed);
    if ok.is_err() {
        bump_errors();
    }
    ok
}

/// Чтение произвольного числа секторов - для легаси-путей (слепок VFS).
pub fn read_sectors_pub(lba: u32, count: u8, buf: &mut [u8]) -> Result<(), ()> {
    let _dl = DISK_LOCK.acquire();
    if !present() {
        bump_errors();
        return Err(());
    }
    let ok = dispatch_read(lba as u64, count, buf);
    STAT_READS.fetch_add(1, Ordering::Relaxed);
    if ok.is_err() {
        bump_errors();
    }
    ok
}

/// Запись произвольного числа секторов - для легаси-путей (слепок VFS).
pub fn write_sectors_pub(lba: u32, count: u8, buf: &[u8]) -> Result<(), ()> {
    let _dl = DISK_LOCK.acquire();
    if !present() {
        bump_errors();
        return Err(());
    }
    let ok = dispatch_write(lba as u64, count, buf);
    STAT_WRITES.fetch_add(1, Ordering::Relaxed);
    if ok.is_err() {
        bump_errors();
    }
    ok
}

/// Пишет один 4-КиБ блок.
pub fn write_block(block_no: u64, buf: &[u8; BLOCK_SIZE]) -> Result<(), ()> {
    let _dl = DISK_LOCK.acquire();
    let abs = match block_no.checked_add(block_offset()) {
        Some(a) => a,
        None => {
            bump_errors();
            return Err(());
        }
    };
    if !present() || !block_ok(abs) {
        bump_errors();
        return Err(());
    }
    let ok = dispatch_write(
        abs * SECTORS_PER_BLOCK as u64,
        SECTORS_PER_BLOCK as u8,
        buf,
    );
    STAT_WRITES.fetch_add(1, Ordering::Relaxed);
    if ok.is_err() {
        bump_errors();
    }
    ok
}

/// Программный сброс контроллера (используется при ошибках).
#[allow(dead_code)]
pub fn reset_controller() {
    let _dl = DISK_LOCK.acquire();
    interrupts::without_interrupts(|| unsafe {
        outb(ATA_CONTROL, 0x04); // SRST
        outb(ATA_CONTROL, 0x00);
    });
    unsafe { wait_idle(); }
}

/// Сбрасывает внутренний кэш диска. Вызывается в точках долговечности
/// (фиксация WAL, sync_all), а не после каждой записи блока: PIO-команда
/// CACHE_FLUSH на каждый 4КиБ-блок превращала одну небольшую запись ФС в
/// десятки синхронных сбросов и надолго держала VFS_LOCK.
pub fn flush_disk() -> bool {
    let _dl = DISK_LOCK.acquire();
    match active_id() {
        DeviceId::Ahci(_) => crate::ahci::flush_disk().is_ok(),
        DeviceId::Usb(_) => crate::ehci::flush(),
        DeviceId::AtaPio(_) => {
            if !present() {
                return false;
            }
            interrupts::without_interrupts(|| unsafe {
                outb(ATA_DRIVE, 0xE0 | ((pio_drive() & 1) << 4));
                outb(ATA_CMD, ATA_CMD_CACHE_FLUSH);
            });
            unsafe { wait_idle() }
        }
        DeviceId::Ram => true,
    }
}

/// Принудительно отпускает DISK_LOCK, если его держит убитая/приостановленная
/// задача, и приводит контроллер в рабочее состояние после оборванной команды.
/// Вызывается из scheduler под without_interrupts; другая задача не успеет
/// вклиниться между сбросом лока и восстановлением устройства.
pub fn force_release(pid: usize) {
    if DISK_LOCK.holder() != Some(pid) {
        return;
    }
    // Атомарно перехватываем лок у остановленной задачи: до drop guard'а
    // никто посторонний не войдёт в критическую секцию, поэтому recovery
    // идёт под тем же DISK_LOCK, который затем чист.
    let Some(_dl) = (unsafe { DISK_LOCK.take_over_quiesced(pid) }) else {
        return;
    };
    interrupts::without_interrupts(|| unsafe {
        match active_id() {
            DeviceId::AtaPio(_) => reset_port(),
            DeviceId::Ahci(_) => crate::ahci::recover_active(),
            DeviceId::Usb(_) | DeviceId::Ram => {}
        }
    });
    crate::vga::serial_write_atomic("[blk] in-flight command aborted after owner stop\n");
}

/// Самопроверка блочного слоя: roundtrip тестовый блок в конце образа.
/// Тестовый блок выводится из реальной ёмкости, но не выше блока 2047
/// (8-МиБ лимита) — на больших образах не трогаем хвост, на малых не
/// выходим за пределы. Слепок VFS живёт в первых секторах после
/// суперблока, так что низ диска не задеваем.
pub fn selftest() -> bool {
    let probe_block: u64 = capacity_blocks()
        .map(|c| core::cmp::max(1, core::cmp::min(c, 2048) - 1) as u64)
        .unwrap_or(2047);
    let mut w = [0u8; BLOCK_SIZE];
    let mut r = [0u8; BLOCK_SIZE];
    for (i, b) in w.iter_mut().enumerate() {
        *b = (i as u8) ^ (probe_block as u8);
    }
    if write_block(probe_block, &w).is_err() {
        return false;
    }
    if read_block(probe_block, &mut r).is_err() {
        return false;
    }
    if r != w {
        return false;
    }
    // Восстанавливаем нули, чтобы не пачкать образ мусором.
    let zeros = [0u8; BLOCK_SIZE];
    write_block(probe_block, &zeros).is_ok()
}
