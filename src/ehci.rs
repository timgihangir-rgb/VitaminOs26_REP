//! Минимальный EHCI + USB Mass Storage (Bulk-Only Transport, SCSI).
//!
//! Нужен для флешек/внешних USB-дисков на машинах примерно 2010 года:
//! USB 2.0 high-speed устройства висят на EHCI, а не на UHCI (UHCI в usb.rs
//! обслуживает только HID-клавиатуру на full/low speed).
//!
//! Реализовано ровно столько, чтобы блочный слой видел USB-накопитель:
//! * async-расписание EHCI: три QH (control, bulk-IN, bulk-OUT) в кольце;
//! * сброс/перечисление корневых портов, SET_ADDRESS, дескрипторы;
//! * BOT: CBW -> data -> CSW, SCSI INQUIRY / READ CAPACITY / READ(10) /
//!   WRITE(10) / SYNCHRONIZE CACHE;
//! * один накопитель, 512-байтные сектора, без хабов и hotplug.
//!
//! Транзакции синхронные, опросом памяти (как AHCI и UHCI в проекте):
//! прерывания не используются, поэтому работает и до interrupts::init().

use crate::memory::PHYS_MEM_OFFSET;
use crate::sync::{Once, SleepCell};
use core::sync::atomic::{AtomicBool, AtomicU64, Ordering};

// ─── EHCI: регистры ──────────────────────────────────────────────────────
const USBCMD: u32 = 0x00;
const USBSTS: u32 = 0x04;
const USBINTR: u32 = 0x08;
const FRINDEX: u32 = 0x0C;
const CTRLDSSEGMENT: u32 = 0x10;
const PERIODICLISTBASE: u32 = 0x14;
const ASYNCLISTADDR: u32 = 0x18;
const CONFIGFLAG: u32 = 0x40;
const PORTSC: u32 = 0x44;

const CMD_RS: u32 = 1 << 0;
const CMD_HCRESET: u32 = 1 << 1;
const CMD_ASE: u32 = 1 << 5;

const STS_HCHALTED: u32 = 1 << 12;

const PORT_CCS: u32 = 1 << 0;
const PORT_CSC: u32 = 1 << 1;
const PORT_PE: u32 = 1 << 2;
const PORT_PEC: u32 = 1 << 3;
const PORT_OCC: u32 = 1 << 5;
const PORT_PR: u32 = 1 << 8;
const PORT_PP: u32 = 1 << 12;
const PORT_PO: u32 = 1 << 13;

// ─── qTD / QH ────────────────────────────────────────────────────────────
const QTD_ACTIVE: u32 = 1 << 7;
const QTD_HALTED: u32 = 1 << 6;
const QTD_BABBLE: u32 = 1 << 5;
const QTD_XACTERR: u32 = 1 << 4;
const QTD_ERR_MASK: u32 = QTD_HALTED | QTD_BABBLE | QTD_XACTERR | (1 << 3) | (1 << 2);
const QTD_PID_OUT: u32 = 0 << 8;
const QTD_PID_IN: u32 = 1 << 8;
const QTD_PID_SETUP: u32 = 2 << 8;
const QTD_TERM: u32 = 1 << 0;

const QH_H: u32 = 1 << 15;
const QH_DTC: u32 = 1 << 14;
const QH_C: u32 = 1 << 27;

#[repr(C, align(32))]
#[derive(Clone, Copy)]
struct Qtd {
    next: u32,
    alt_next: u32,
    token: u32,
    buf: [u32; 5],
}

impl Qtd {
    const EMPTY: Qtd = Qtd {
        next: QTD_TERM,
        alt_next: QTD_TERM,
        token: 0,
        buf: [0; 5],
    };
}

#[repr(C, align(32))]
#[derive(Clone, Copy)]
struct Qh {
    horiz: u32,
    ep_char: u32,
    ep_caps: u32,
    current: u32,
    next: u32,
    alt_next: u32,
    token: u32,
    buf: [u32; 5],
}

impl Qh {
    const EMPTY: Qh = Qh {
        horiz: 0,
        ep_char: 0,
        ep_caps: 0,
        current: 0,
        next: QTD_TERM,
        alt_next: QTD_TERM,
        token: 0,
        buf: [0; 5],
    };
}

#[repr(C, align(4096))]
struct Scratch {
    setup: [u8; 8],
    desc: [u8; 512],
    inq: [u8; 64],
    cap: [u8; 8],
    cbw: [u8; 32],
    csw: [u8; 16],
}

#[repr(C, align(4096))]
struct Bounce([u8; 4096]);

#[repr(C)]
struct EhciState {
    ctrl_qh: Qh,
    bulk_in_qh: Qh,
    bulk_out_qh: Qh,
    qtd_setup: Qtd,
    qtd_data: Qtd,
    qtd_status: Qtd,
    qtd_bulk: Qtd,
    scratch: Scratch,
    bounce: Bounce,
    mmio: u64,
    op: u64,
    dev_addr: u8,
    iface: u8,
    ep_in: u8,
    ep_out: u8,
    max_in: u16,
    max_out: u16,
    model: [u8; 28],
    model_len: usize,
    tag: u32,
}

impl EhciState {
    const fn new() -> EhciState {
        EhciState {
            ctrl_qh: Qh::EMPTY,
            bulk_in_qh: Qh::EMPTY,
            bulk_out_qh: Qh::EMPTY,
            qtd_setup: Qtd::EMPTY,
            qtd_data: Qtd::EMPTY,
            qtd_status: Qtd::EMPTY,
            qtd_bulk: Qtd::EMPTY,
            scratch: Scratch {
                setup: [0; 8],
                desc: [0; 512],
                inq: [0; 64],
                cap: [0; 8],
                cbw: [0; 32],
                csw: [0; 16],
            },
            bounce: Bounce([0; 4096]),
            mmio: 0,
            op: 0,
            dev_addr: 0,
            iface: 0,
            ep_in: 0,
            ep_out: 0,
            max_in: 512,
            max_out: 512,
            model: [0; 28],
            model_len: 0,
            tag: 1,
        }
    }
}

/// Состояние контроллера защищено sleepable-локом: транзакции ждут железо
/// (включая sleep_until при сбросе порта), поэтому спинлок с выключенными
/// прерываниями здесь держать нельзя.
static EHCI_LOCK: crate::scheduler::TaskLock =
    crate::scheduler::TaskLock::named(3, crate::scheduler::task_rank::EHCI, "ehci");
static EHCI: SleepCell<EhciState> = SleepCell::new(EhciState::new());
static PRESENT: AtomicBool = AtomicBool::new(false);
static SECTORS: AtomicU64 = AtomicU64::new(0);

struct ModelInfo {
    bytes: [u8; 28],
    len: usize,
}
static MODEL: Once<ModelInfo> = Once::new();

fn diag(msg: &str) {
    crate::vga::serial_write_atomic("[E] ");
    crate::vga::serial_write_atomic(msg);
    crate::vga::serial_putchar(b'\n');
}

fn diag_u(label: &str, v: u64) {
    crate::vga::serial_write_atomic("[E] ");
    crate::vga::serial_write_atomic(label);
    crate::vga::serial_u64(v);
    crate::vga::serial_putchar(b'\n');
}

#[inline]
fn rd32(op: u64, off: u32) -> u32 {
    unsafe { core::ptr::read_volatile((op + off as u64) as *const u32) }
}

#[inline]
fn wr32(op: u64, off: u32, v: u32) {
    unsafe { core::ptr::write_volatile((op + off as u64) as *mut u32, v) }
}

#[inline]
fn cap32(mmio: u64, off: u32) -> u32 {
    unsafe { core::ptr::read_volatile((mmio + off as u64) as *const u32) }
}

fn delay(spins: u32) {
    let mut w = crate::halt::Wait::new(1000, spins);
    while !w.expired() {
        w.step();
    }
}

#[inline]
fn phys_u32<T>(p: *const T) -> u32 {
    (p as u64 - PHYS_MEM_OFFSET) as u32
}

#[inline]
fn fence() {
    core::sync::atomic::fence(core::sync::atomic::Ordering::SeqCst);
}

// ─── Поиск контроллера ───────────────────────────────────────────────────
/// Ищет EHCI (класс 0C, подкласс 03, progIF 20) на шине 0.
fn find_ehci() -> Option<(u8, u8, u64)> {
    for slot in 0..32u8 {
        let vendor0 = crate::pci::read_u16(0, slot, 0, 0);
        if vendor0 == 0xFFFF {
            continue;
        }
        let multifunction = crate::pci::read_u8(0, slot, 0, 0x0E) & 0x80 != 0;
        let funcs = if multifunction { 8 } else { 1 };
        for func in 0..funcs {
            let vendor = if func == 0 {
                vendor0
            } else {
                crate::pci::read_u16(0, slot, func, 0)
            };
            if vendor == 0xFFFF {
                continue;
            }
            if crate::pci::read_u8(0, slot, func, 0x0B) != 0x0C
                || crate::pci::read_u8(0, slot, func, 0x0A) != 0x03
                || crate::pci::read_u8(0, slot, func, 0x09) != 0x20
            {
                continue;
            }
            let bar0 = crate::pci::read_u32(0, slot, func, 0x10);
            if bar0 & 1 != 0 {
                continue; // EHCI BAR0 всегда memory
            }
            let mut base = (bar0 & !0x0F) as u64;
            if bar0 & 0x6 == 0x2 {
                base |= (crate::pci::read_u32(0, slot, func, 0x14) as u64) << 32;
            }
            if base == 0 {
                continue;
            }
            let cmd = crate::pci::read_u16(0, slot, func, 0x04);
            crate::pci::write_u16(0, slot, func, 0x04, cmd | 0x0002 | 0x0004);
            return Some((slot, func, base));
        }
    }
    None
}

/// Забирает контроллер у BIOS (EHCI extended capability USBLEGSUP).
fn bios_handoff(mmio: u64) {
    let hcc = cap32(mmio, 0x08);
    let eecp = ((hcc >> 8) & 0xFF) as u32;
    if eecp == 0 {
        return;
    }
    let mut off = eecp * 4;
    for _ in 0..16 {
        if off == 0 || off >= 0x100 {
            break;
        }
        let cap = cap32(mmio, off);
        let id = cap & 0xFF;
        let next = (cap >> 8) & 0xFF;
        if id == 1 {
            unsafe {
                core::ptr::write_volatile((mmio + off as u64) as *mut u32, cap | (1 << 24));
            }
            let mut w = crate::halt::Wait::new(5000, 200_000);
            while !w.expired() {
                let cur = cap32(mmio, off);
                if cur & (1 << 16) == 0 {
                    break;
                }
                w.step();
            }
            return;
        }
        if next == 0 {
            break;
        }
        off += next * 4;
    }
}

// ─── QH / qTD ────────────────────────────────────────────────────────────
unsafe fn qh_setup(
    qh: *mut Qh,
    dev: u8,
    ep: u8,
    maxpkt: u16,
    is_control: bool,
    head: bool,
) {
    let mut ep_char = (dev as u32 & 0x7F)
        | (((ep as u32) & 0x0F) << 8)
        | (2 << 12) // high-speed
        | QH_DTC
        | (((maxpkt as u32) & 0x7FF) << 16);
    if is_control {
        ep_char |= QH_C;
    }
    if head {
        ep_char |= QH_H;
    }
    core::ptr::write_volatile(core::ptr::addr_of_mut!((*qh).ep_char), ep_char);
    core::ptr::write_volatile(core::ptr::addr_of_mut!((*qh).ep_caps), 0);
    core::ptr::write_volatile(core::ptr::addr_of_mut!((*qh).current), 0);
    core::ptr::write_volatile(core::ptr::addr_of_mut!((*qh).next), QTD_TERM);
    core::ptr::write_volatile(core::ptr::addr_of_mut!((*qh).alt_next), QTD_TERM);
    core::ptr::write_volatile(core::ptr::addr_of_mut!((*qh).token), 0);
    for i in 0..5 {
        core::ptr::write_volatile(core::ptr::addr_of_mut!((*qh).buf[i]), 0);
    }
}

unsafe fn qtd_fill(qtd: *mut Qtd, pid: u32, toggle: bool, buf: *const u8, len: usize) {
    core::ptr::write_volatile(core::ptr::addr_of_mut!((*qtd).next), QTD_TERM);
    core::ptr::write_volatile(core::ptr::addr_of_mut!((*qtd).alt_next), QTD_TERM);
    let mut token = pid | (3 << 10) | QTD_ACTIVE | ((len as u32 & 0x7FFF) << 16);
    if toggle {
        token |= 1 << 31;
    }
    core::ptr::write_volatile(core::ptr::addr_of_mut!((*qtd).token), token);
    for i in 0..5 {
        let b = if i == 0 && len > 0 {
            phys_u32(buf)
        } else {
            0
        };
        core::ptr::write_volatile(core::ptr::addr_of_mut!((*qtd).buf[i]), b);
    }
}

/// Кладёт qTD в QH и ждёт завершения. Возвращает (ok, остаток байт).
unsafe fn run_qtd(op: u64, qh: *mut Qh, qtd: *mut Qtd) -> (bool, u32) {
    fence();
    core::ptr::write_volatile(core::ptr::addr_of_mut!((*qh).current), 0);
    core::ptr::write_volatile(core::ptr::addr_of_mut!((*qh).next), phys_u32(qtd));
    core::ptr::write_volatile(core::ptr::addr_of_mut!((*qh).alt_next), QTD_TERM);
    core::ptr::write_volatile(core::ptr::addr_of_mut!((*qh).token), 0);
    fence();

    let mut w = crate::halt::Wait::new(5000, 20_000_000);
    loop {
        let tok = core::ptr::read_volatile(core::ptr::addr_of!((*qtd).token));
        if tok & QTD_ACTIVE == 0 {
            let ok = tok & QTD_ERR_MASK == 0;
            if !ok {
                diag_u("qtd err tok=", tok as u64);
            }
            // Закрываем QH, чтобы контроллер не перечитал этот qTD.
            core::ptr::write_volatile(core::ptr::addr_of_mut!((*qh).next), QTD_TERM);
            fence();
            return (ok, (tok >> 16) & 0x7FFF);
        }
        if w.expired() {
            diag("qtd timeout");
            diag_u("  qh next=", core::ptr::read_volatile(core::ptr::addr_of!((*qh).next)) as u64);
            diag_u("  qtd tok=", tok as u64);
            diag_u("  sts=", rd32(op, USBSTS) as u64);
            core::ptr::write_volatile(core::ptr::addr_of_mut!((*qh).next), QTD_TERM);
            fence();
            return (false, 0);
        }
        w.step();
    }
}

// ─── Управляющие и bulk-передачи ─────────────────────────────────────────
unsafe fn control_transfer(
    st: *mut EhciState,
    dev: u8,
    setup: [u8; 8],
    data: &mut [u8],
    data_in: bool,
) -> bool {
    let qh = core::ptr::addr_of_mut!((*st).ctrl_qh);
    qh_setup(qh, dev, 0, 64, true, true);

    let sc = core::ptr::addr_of_mut!((*st).scratch);
    let setup_buf = core::ptr::addr_of_mut!((*sc).setup) as *mut u8;
    for i in 0..8 {
        core::ptr::write_volatile(setup_buf.add(i), setup[i]);
    }
    let data_buf = core::ptr::addr_of_mut!((*sc).desc) as *mut u8;
    let has_data = !data.is_empty();
    if has_data && data_in {
        for i in 0..data.len().min(512) {
            core::ptr::write_volatile(data_buf.add(i), 0);
        }
    } else if has_data {
        for i in 0..data.len().min(512) {
            core::ptr::write_volatile(data_buf.add(i), data[i]);
        }
    }

    let q_setup = core::ptr::addr_of_mut!((*st).qtd_setup);
    let q_data = core::ptr::addr_of_mut!((*st).qtd_data);
    let q_status = core::ptr::addr_of_mut!((*st).qtd_status);

    qtd_fill(q_setup, QTD_PID_SETUP, false, setup_buf, 8);
    if has_data {
        let dlen = data.len().min(512);
        let pid = if data_in { QTD_PID_IN } else { QTD_PID_OUT };
        qtd_fill(q_data, pid, true, data_buf, dlen);
        core::ptr::write_volatile(core::ptr::addr_of_mut!((*q_setup).next), phys_u32(q_data));
    }
    let status_pid = if has_data && data_in { QTD_PID_OUT } else { QTD_PID_IN };
    qtd_fill(q_status, status_pid, true, core::ptr::null(), 0);
    let tail = if has_data { q_data } else { q_setup };
    core::ptr::write_volatile(core::ptr::addr_of_mut!((*tail).next), phys_u32(q_status));

    let op = (*st).op;
    let (ok, _) = run_qtd(op, qh, q_setup);
    if !ok {
        diag("control transfer failed");
        return false;
    }
    if has_data && data_in {
        for i in 0..data.len().min(512) {
            data[i] = core::ptr::read_volatile(data_buf.add(i));
        }
    }
    true
}

unsafe fn bulk_transfer(
    op: u64,
    qh: *mut Qh,
    qtd: *mut Qtd,
    dev: u8,
    ep: u8,
    maxpkt: u16,
    pid: u32,
    toggle: bool,
    buf: *mut u8,
    len: usize,
) -> bool {
    qh_setup(qh, dev, ep, maxpkt, false, false);
    qtd_fill(qtd, pid, toggle, buf, len);
    let (ok, _) = run_qtd(op, qh, qtd);
    if !ok {
        diag("bulk transfer failed");
    }
    ok
}

// ─── Перечисление ────────────────────────────────────────────────────────
const PID_SETUP_REQ: [u8; 8] = [0; 8];

unsafe fn get_descriptor(st: *mut EhciState, dev: u8, kind: u8, len: usize, out: &mut [u8]) -> bool {
    let mut setup = PID_SETUP_REQ;
    setup[0] = 0x80;
    setup[1] = 0x06;
    setup[2] = 0;
    setup[3] = kind;
    setup[4] = 0;
    setup[5] = 0;
    setup[6] = (len & 0xFF) as u8;
    setup[7] = ((len >> 8) & 0xFF) as u8;
    let mut tmp = [0u8; 512];
    let n = len.min(tmp.len());
    if !control_transfer(st, dev, setup, &mut tmp[..n], true) {
        return false;
    }
    let m = n.min(out.len());
    out[..m].copy_from_slice(&tmp[..m]);
    true
}

unsafe fn set_address(st: *mut EhciState, dev: u8, addr: u8) -> bool {
    let mut setup = PID_SETUP_REQ;
    setup[0] = 0x00;
    setup[1] = 0x05;
    setup[2] = addr;
    control_transfer(st, dev, setup, &mut [], false)
}

unsafe fn set_configuration(st: *mut EhciState, dev: u8, value: u8) -> bool {
    let mut setup = PID_SETUP_REQ;
    setup[0] = 0x00;
    setup[1] = 0x09;
    setup[2] = value;
    control_transfer(st, dev, setup, &mut [], false)
}

fn reset_port(op: u64, port: u32) -> bool {
    let reg = PORTSC + port * 4;
    let v = rd32(op, reg);
    if v & PORT_CCS == 0 {
        return false;
    }
    if v & PORT_PO != 0 {
        return false; // порт у companion-контроллера (не high-speed)
    }
    // Снимаем change-биты, включаем питание порта.
    wr32(op, reg, (v & !(PORT_CSC | PORT_PEC | PORT_OCC)) | PORT_PP);
    delay(20_000);
    let v = rd32(op, reg);
    if v & PORT_CCS == 0 {
        return false;
    }
    // Сброс: по EHCI PR ставит софт, ждём ~10 мс и снимает софт.
    wr32(op, reg, (v & !(PORT_CSC | PORT_PEC | PORT_OCC)) | PORT_PP | PORT_PR);
    delay(2_000_000);
    let v = rd32(op, reg);
    if v & PORT_PR != 0 {
        wr32(op, reg, v & !PORT_PR);
    }
    // Ждём включения порта. Если устройство не high-speed, EHCI отдаст
    // порт companion-контроллеру (PORT_PO=1) — такие нам не нужны.
    let mut w = crate::halt::Wait::new(5000, 2_000_000);
    while !w.expired() {
        let v = rd32(op, reg);
        if v & PORT_PO != 0 {
            return false;
        }
        if v & PORT_CCS == 0 {
            return false;
        }
        if v & PORT_PE != 0 {
            // Чистим change-биты после reset и выходим.
            wr32(op, reg, (v & !(PORT_CSC | PORT_PEC | PORT_OCC)) | PORT_PP);
            return true;
        }
        w.step();
    }
    false
}

struct MscInfo {
    iface: u8,
    cfg_value: u8,
    ep_in: u8,
    max_in: u16,
    ep_out: u8,
    max_out: u16,
}

fn find_msc(cfg: &[u8]) -> Option<MscInfo> {
    let mut off = 0usize;
    let mut active = false;
    let mut iface = 0u8;
    let mut cfg_value = 0u8;
    let mut ep_in = None;
    let mut max_in = 0u16;
    let mut ep_out = None;
    let mut max_out = 0u16;
    while off + 2 <= cfg.len() {
        let len = cfg[off] as usize;
        let kind = cfg[off + 1];
        if len < 2 || off + len > cfg.len() {
            break;
        }
        match kind {
            0x04 if len >= 9 => {
                let is_msc = cfg[off + 5] == 0x08
                    && cfg[off + 6] == 0x06
                    && cfg[off + 7] == 0x50
                    && cfg[off + 3] == 0;
                if is_msc {
                    active = true;
                    iface = cfg[off + 2];
                    cfg_value = cfg[off + 4];
                    ep_in = None;
                    ep_out = None;
                    max_in = 0;
                    max_out = 0;
                } else {
                    active = false;
                }
            }
            0x05 if active && len >= 7 => {
                if cfg[off + 3] & 0x03 == 0x02 {
                    let addr = cfg[off + 2];
                    let mps = u16::from_le_bytes([cfg[off + 4], cfg[off + 5]]) & 0x7FF;
                    if addr & 0x80 != 0 {
                        ep_in = Some(addr & 0x0F);
                        max_in = mps;
                    } else {
                        ep_out = Some(addr & 0x0F);
                        max_out = mps;
                    }
                }
            }
            _ => {}
        }
        off += len;
    }
    if !active {
        return None;
    }
    Some(MscInfo {
        iface,
        cfg_value,
        ep_in: ep_in?,
        max_in: if max_in == 0 { 64 } else { max_in },
        ep_out: ep_out?,
        max_out: if max_out == 0 { 64 } else { max_out },
    })
}

// ─── BOT / SCSI ──────────────────────────────────────────────────────────
const CBW_SIG: u32 = 0x43425355;
const CSW_SIG: u32 = 0x53425355;

unsafe fn scsi_cmd(st: *mut EhciState, cdb: &[u8; 10], dir_in: bool, data_len: u32, data: *mut u8) -> bool {
    let sc = core::ptr::addr_of_mut!((*st).scratch);
    let cbw = core::ptr::addr_of_mut!((*sc).cbw) as *mut u8;
    for i in 0..31 {
        core::ptr::write_volatile(cbw.add(i), 0);
    }
    let tag = (*st).tag;
    (*st).tag = tag.wrapping_add(1);
    core::ptr::write_volatile(cbw.add(0) as *mut u32, CBW_SIG.to_le());
    core::ptr::write_volatile(cbw.add(4) as *mut u32, tag.to_le());
    core::ptr::write_volatile(cbw.add(8) as *mut u32, data_len.to_le());
    core::ptr::write_volatile(cbw.add(12), if dir_in { 0x80 } else { 0x00 });
    core::ptr::write_volatile(cbw.add(13), 0); // LUN 0
    core::ptr::write_volatile(cbw.add(14), 10); // CBWCB length
    for i in 0..10 {
        core::ptr::write_volatile(cbw.add(15 + i), cdb[i]);
    }
    fence();

    let op = (*st).op;
    let dev_addr = (*st).dev_addr;
    let bout = core::ptr::addr_of_mut!((*st).bulk_out_qh);
    let bin = core::ptr::addr_of_mut!((*st).bulk_in_qh);
    let qbulk = core::ptr::addr_of_mut!((*st).qtd_bulk);
    if !bulk_transfer(
        op,
        bout,
        qbulk,
        dev_addr,
        (*st).ep_out,
        (*st).max_out,
        QTD_PID_OUT,
        false,
        cbw,
        31,
    ) {
        return false;
    }

    if data_len > 0 {
        let (qh, ep, maxpkt, pid) = if dir_in {
            (bin, (*st).ep_in, (*st).max_in, QTD_PID_IN)
        } else {
            (bout, (*st).ep_out, (*st).max_out, QTD_PID_OUT)
        };
        if !bulk_transfer(
            op,
            qh,
            qbulk,
            dev_addr,
            ep,
            maxpkt,
            pid,
            true,
            data,
            data_len as usize,
        ) {
            return false;
        }
    }

    let csw = core::ptr::addr_of_mut!((*sc).csw) as *mut u8;
    for i in 0..13 {
        core::ptr::write_volatile(csw.add(i), 0);
    }
    fence();
    if !bulk_transfer(
        op,
        bin,
        qbulk,
        dev_addr,
        (*st).ep_in,
        (*st).max_in,
        QTD_PID_IN,
        true,
        csw,
        13,
    ) {
        return false;
    }
    fence();
    let sig = core::ptr::read_volatile(csw as *const u32);
    let rtag = core::ptr::read_volatile(csw.add(4) as *const u32);
    let status = core::ptr::read_volatile(csw.add(12));
    if sig != CSW_SIG || rtag != tag {
        return false;
    }
    status == 0
}

unsafe fn scsi_inquiry(st: *mut EhciState) -> bool {
    let sc = core::ptr::addr_of_mut!((*st).scratch);
    let buf = core::ptr::addr_of_mut!((*sc).inq) as *mut u8;
    for i in 0..36 {
        core::ptr::write_volatile(buf.add(i), 0);
    }
    let mut cdb = [0u8; 10];
    cdb[0] = 0x12;
    cdb[4] = 36;
    if !scsi_cmd(st, &cdb, true, 36, buf) {
        return false;
    }
    fence();
    let mut vendor = [0u8; 8];
    let mut product = [0u8; 16];
    for i in 0..8 {
        vendor[i] = core::ptr::read_volatile(buf.add(8 + i));
    }
    for i in 0..16 {
        product[i] = core::ptr::read_volatile(buf.add(16 + i));
    }
    let mut n = 0usize;
    for &b in vendor.iter() {
        if b >= 0x20 && b < 0x7F && n < (*st).model.len() {
            (*st).model[n] = b;
            n += 1;
        }
    }
    if n > 0 && n < (*st).model.len() {
        (*st).model[n] = b' ';
        n += 1;
    }
    for &b in product.iter() {
        if b >= 0x20 && b < 0x7F && n < (*st).model.len() {
            (*st).model[n] = b;
            n += 1;
        }
    }
    while n > 0 && (*st).model[n - 1] == b' ' {
        n -= 1;
    }
    (*st).model_len = n;
    true
}

unsafe fn scsi_read_capacity(st: *mut EhciState) -> Option<u64> {
    let sc = core::ptr::addr_of_mut!((*st).scratch);
    let buf = core::ptr::addr_of_mut!((*sc).cap) as *mut u8;
    for i in 0..8 {
        core::ptr::write_volatile(buf.add(i), 0);
    }
    let mut cdb = [0u8; 10];
    cdb[0] = 0x25;
    if !scsi_cmd(st, &cdb, true, 8, buf) {
        return None;
    }
    fence();
    let mut b = [0u8; 8];
    for i in 0..8 {
        b[i] = core::ptr::read_volatile(buf.add(i));
    }
    let last = u32::from_be_bytes([b[0], b[1], b[2], b[3]]);
    let block = u32::from_be_bytes([b[4], b[5], b[6], b[7]]);
    if block != 512 {
        return None;
    }
    Some(last as u64 + 1)
}

unsafe fn scsi_test_unit_ready(st: *mut EhciState) -> bool {
    let cdb = [0u8; 10];
    scsi_cmd(st, &cdb, false, 0, core::ptr::null_mut())
}

unsafe fn scsi_read10(st: *mut EhciState, lba: u32, count: u16, buf: *mut u8) -> bool {
    let mut cdb = [0u8; 10];
    cdb[0] = 0x28;
    cdb[2] = (lba >> 24) as u8;
    cdb[3] = (lba >> 16) as u8;
    cdb[4] = (lba >> 8) as u8;
    cdb[5] = lba as u8;
    cdb[7] = (count >> 8) as u8;
    cdb[8] = count as u8;
    scsi_cmd(st, &cdb, true, count as u32 * 512, buf)
}

unsafe fn scsi_write10(st: *mut EhciState, lba: u32, count: u16, buf: *mut u8) -> bool {
    let mut cdb = [0u8; 10];
    cdb[0] = 0x2a;
    cdb[2] = (lba >> 24) as u8;
    cdb[3] = (lba >> 16) as u8;
    cdb[4] = (lba >> 8) as u8;
    cdb[5] = lba as u8;
    cdb[7] = (count >> 8) as u8;
    cdb[8] = count as u8;
    scsi_cmd(st, &cdb, false, count as u32 * 512, buf)
}

unsafe fn scsi_sync_cache(st: *mut EhciState) -> bool {
    let mut cdb = [0u8; 10];
    cdb[0] = 0x35;
    scsi_cmd(st, &cdb, false, 0, core::ptr::null_mut())
}

// ─── Инициализация ───────────────────────────────────────────────────────
unsafe fn enumerate_port(st: *mut EhciState, addr: u8) -> bool {
    let mut desc = [0u8; 18];
    if !get_descriptor(st, 0, 1, 8, &mut desc[..8]) {
        diag("enum: get dev desc 8 failed");
        return false;
    }
    let total = desc[0] as usize;
    if total < 8 || total > 18 {
        diag("enum: bad dev desc len");
        return false;
    }
    if total > 8 && !get_descriptor(st, 0, 1, total, &mut desc[..total]) {
        diag("enum: get dev desc full failed");
        return false;
    }
    if !set_address(st, 0, addr) {
        diag("enum: set address failed");
        return false;
    }
    delay(20_000);
    let mut desc = [0u8; 18];
    if !get_descriptor(st, addr, 1, 18, &mut desc) {
        diag("enum: get dev desc at addr failed");
        return false;
    }
    let mut hdr = [0u8; 9];
    if !get_descriptor(st, addr, 2, 9, &mut hdr) {
        diag("enum: get cfg hdr failed");
        return false;
    }
    let total = u16::from_le_bytes([hdr[2], hdr[3]]) as usize;
    if total < 9 || total > 512 {
        diag("enum: bad cfg len");
        return false;
    }
    let mut cfg = [0u8; 512];
    if !get_descriptor(st, addr, 2, total, &mut cfg[..total]) {
        diag("enum: get cfg failed");
        return false;
    }
    let Some(info) = find_msc(&cfg[..total]) else {
        diag("enum: no msc");
        return false;
    };
    (*st).dev_addr = addr;
    (*st).iface = info.iface;
    (*st).ep_in = info.ep_in;
    (*st).ep_out = info.ep_out;
    (*st).max_in = info.max_in;
    (*st).max_out = info.max_out;
    if !set_configuration(st, addr, info.cfg_value) {
        return false;
    }
    let mut ready = false;
    for _ in 0..10 {
        if scsi_test_unit_ready(st) {
            ready = true;
            break;
        }
        delay(200_000);
    }
    if !ready {
        diag("msc: not ready");
        return false;
    }
    let _ = scsi_inquiry(st);
    let Some(sectors) = scsi_read_capacity(st) else {
        diag("msc: read capacity failed");
        return false;
    };
    if sectors == 0 {
        return false;
    }
    let model_info = ModelInfo {
        bytes: (*st).model,
        len: (*st).model_len,
    };
    let _ = MODEL.init(model_info);
    SECTORS.store(sectors, Ordering::Release);
    PRESENT.store(true, Ordering::Release);
    diag("msc: device ready");
    diag_u("  sectors=", sectors);
    true
}

pub fn init() -> bool {
    if PRESENT.load(Ordering::Acquire) {
        return true;
    }
    let Some((_slot, _func, base_phys)) = find_ehci() else {
        diag("no ehci");
        return false;
    };
    let Some(va) = (unsafe { crate::paging::map_phys_in_kernel(base_phys, 0x1000) }) else {
        diag("ehci mmio map failed");
        return false;
    };
    let g = EHCI_LOCK.acquire();
    let st: *mut EhciState = EHCI.get(&g);
    unsafe {
        (*st).mmio = va;
        let caplen = core::ptr::read_volatile(va as *const u8) as u32;
        (*st).op = va + caplen as u64;
        let op = (*st).op;
        let hcsparams = cap32(va, 0x04);
        let nports = (hcsparams & 0x0F) as u32;
        let hccparams = cap32(va, 0x08);
        diag_u("ehci caplen=", caplen as u64);
        diag_u("  hcc=", hccparams as u64);
        diag_u("  ports=", nports as u64);

        bios_handoff(va);

        wr32(op, USBCMD, 0);
        let mut w = crate::halt::Wait::new(5000, 200_000);
        while !w.expired() {
            if rd32(op, USBSTS) & STS_HCHALTED != 0 {
                break;
            }
            w.step();
        }
        wr32(op, USBCMD, CMD_HCRESET);
        let mut w = crate::halt::Wait::new(5000, 500_000);
        while !w.expired() {
            let s = rd32(op, USBSTS);
            if s & STS_HCHALTED != 0 && rd32(op, USBCMD) & CMD_HCRESET == 0 {
                break;
            }
            w.step();
        }
        wr32(op, USBINTR, 0);
        wr32(op, USBSTS, 0x3f);
        wr32(op, CTRLDSSEGMENT, 0);
        wr32(op, PERIODICLISTBASE, 0);
        wr32(op, FRINDEX, 0);

        let ctrl = core::ptr::addr_of_mut!((*st).ctrl_qh);
        let bin = core::ptr::addr_of_mut!((*st).bulk_in_qh);
        let bout = core::ptr::addr_of_mut!((*st).bulk_out_qh);
        core::ptr::write(ctrl, Qh::EMPTY);
        core::ptr::write(bin, Qh::EMPTY);
        core::ptr::write(bout, Qh::EMPTY);
        (*ctrl).horiz = phys_u32(bin) | (1 << 1);
        (*bin).horiz = phys_u32(bout) | (1 << 1);
        (*bout).horiz = phys_u32(ctrl) | (1 << 1);
        (*ctrl).ep_char = QH_H;
        wr32(op, ASYNCLISTADDR, phys_u32(ctrl));
        wr32(op, CONFIGFLAG, 1);
        wr32(op, USBCMD, CMD_RS | CMD_ASE | (1 << 16));
        delay(100_000);

        for port in 0..nports {
            if reset_port(op, port) {
                diag_u("port reset ok ", port as u64);
                let addr = (port as u8) + 1;
                if enumerate_port(st, addr) {
                    return true;
                }
                diag("enumerated non-msc or failed");
            }
        }
    }
    false
}

pub fn present() -> bool {
    PRESENT.load(Ordering::Acquire)
}

pub fn capacity_sectors() -> u64 {
    SECTORS.load(Ordering::Acquire)
}

pub fn model() -> alloc::string::String {
    let mut s = alloc::string::String::new();
    if let Some(m) = MODEL.get_ref() {
        for &b in m.bytes[..m.len].iter() {
            s.push(b as char);
        }
    }
    s
}

pub fn serial() -> alloc::string::String {
    alloc::string::String::new()
}

pub fn read_sectors(lba: u64, count: u8, buf: &mut [u8]) -> Result<(), ()> {
    if !present() || buf.len() < count as usize * 512 {
        return Err(());
    }
    let g = EHCI_LOCK.acquire();
    let st: *mut EhciState = EHCI.get(&g);
    unsafe {
        let mut cur = lba;
        let mut left = count as usize;
        let mut off = 0usize;
        let b = core::ptr::addr_of_mut!((*st).bounce.0) as *mut u8;
        while left > 0 {
            let n = left.min(8);
            if cur > u32::MAX as u64 || !scsi_read10(st, cur as u32, n as u16, b) {
                return Err(());
            }
            fence();
            let bytes = n * 512;
            core::ptr::copy_nonoverlapping(b, buf.as_mut_ptr().add(off), bytes);
            cur += n as u64;
            left -= n;
            off += bytes;
        }
    }
    Ok(())
}

pub fn write_sectors(lba: u64, count: u8, buf: &[u8]) -> Result<(), ()> {
    if !present() || buf.len() < count as usize * 512 {
        return Err(());
    }
    let g = EHCI_LOCK.acquire();
    let st: *mut EhciState = EHCI.get(&g);
    unsafe {
        let mut cur = lba;
        let mut left = count as usize;
        let mut off = 0usize;
        let b = core::ptr::addr_of_mut!((*st).bounce.0) as *mut u8;
        while left > 0 {
            let n = left.min(8);
            let bytes = n * 512;
            core::ptr::copy_nonoverlapping(buf.as_ptr().add(off), b, bytes);
            fence();
            if cur > u32::MAX as u64 || !scsi_write10(st, cur as u32, n as u16, b) {
                return Err(());
            }
            cur += n as u64;
            left -= n;
            off += bytes;
        }
    }
    Ok(())
}

pub fn flush() -> bool {
    if !present() {
        return false;
    }
    let g = EHCI_LOCK.acquire();
    let st: *mut EhciState = EHCI.get(&g);
    unsafe { scsi_sync_cache(st) }
}

/// Забирает EHCI_LOCK у остановленной задачи. SAFETY: вызывающий уже
/// подтвердил, что задача не выполняется и не владеет PHP-транзакцией.
pub unsafe fn reclaim_lock(pid: usize) -> bool {
    EHCI_LOCK.reclaim_quiesced(pid)
}
