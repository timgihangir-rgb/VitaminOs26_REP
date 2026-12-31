//! SMP: per-CPU состояние, Local APIC и запуск secondary CPU.
//!
//! Каждый CPU имеет свой TSS (с I/O bitmap), double-fault стек, idle-стек и
//! ap-стек. Указатель на PerCpu лежит в IA32_GS_BASE; asm планировщика и
//! syscall-входа читает оттуда current_save_slot / syscall_kstack / user RSP.
//!
//! Таймер — LAPIC timer (periodic, вектор 0x20, 1000 Гц) на каждом CPU.
//! PIC остаётся для PS/2 клавиатуры и мыши (IRQ0 замаскирован), а AP
//! поднимаются через INIT-SIPI-SIPI и трамплин в физической странице 0x6000.

use core::arch::asm;
use core::cell::UnsafeCell;
use core::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};

use x86_64::structures::tss::TaskStateSegment;

use crate::memory::PHYS_MEM_OFFSET;

pub const MAX_CPUS: usize = 8;
pub const IO_BITMAP_BYTES: usize = 8192;

pub const NO_TASK: usize = usize::MAX;

/// TSS + I/O bitmap в одном блоке (bitmap обязан лежать за TSS по iomap_base).
#[repr(C, align(16))]
pub struct TssBlock {
    pub tss: TaskStateSegment,
    pub io_bitmap: [u8; IO_BITMAP_BYTES],
}

/// Per-CPU блок. Поля с фиксированными смещениями читаются из asm:
///   gs:[0]  current_save_slot
///   gs:[8]  syscall_kstack
///   gs:[16] cpu_id
///   gs:[24] current (индекс задачи, NO_TASK — idle)
///   gs:[32] syscall_ursp
///   gs:[40] idle_rsp
///   gs:[48] slice_ticks
#[repr(C, align(16))]
pub struct PerCpu {
    pub current_save_slot: u64,
    pub syscall_kstack: u64,
    pub cpu_id: u64,
    pub current: usize,
    pub syscall_ursp: u64,
    pub idle_rsp: u64,
    pub slice_ticks: u32,
    pub online: u32,
    pub frozen: u32,
    pub pad: u32,
    pub tss_block: TssBlock,
    pub double_fault_stack: [u8; 8192],
    pub idle_stack: [u8; 16384],
    pub ap_stack: [u8; 16384],
    pub timer_ticks: u64,
    pub busy_ticks: u64,
}

const PERCPU_SIZE: usize = core::mem::size_of::<PerCpu>();

#[repr(C, align(16))]
struct PerCpuStorage([u8; PERCPU_SIZE * MAX_CPUS]);

/// Per-CPU блоки живут в фиксированном .bss и адресуются через GS base;
/// каждый CPU трогает только свой блок, поэтому защита локом не нужна.
struct PerCpuStorageCell(UnsafeCell<PerCpuStorage>);
unsafe impl Sync for PerCpuStorageCell {}

static PERCPU_STORAGE: PerCpuStorageCell =
    PerCpuStorageCell(UnsafeCell::new(PerCpuStorage([0; PERCPU_SIZE * MAX_CPUS])));

pub fn percpu_ptr(cpu: usize) -> *mut PerCpu {
    debug_assert!(cpu < MAX_CPUS);
    unsafe {
        (PERCPU_STORAGE.0.get() as *mut u8).add(cpu * PERCPU_SIZE) as *mut PerCpu
    }
}

#[inline]
pub fn current_cpu() -> usize {
    let id: u64;
    unsafe {
        asm!("mov {}, gs:[16]", out(reg) id, options(nomem, nostack));
    }
    id as usize
}

pub fn percpu_mut() -> &'static mut PerCpu {
    unsafe { &mut *percpu_ptr(current_cpu()) }
}

unsafe fn rdmsr(msr: u32) -> u64 {
    let (mut lo, mut hi): (u32, u32);
    asm!("rdmsr", in("ecx") msr, out("eax") lo, out("edx") hi, options(nomem, nostack));
    ((hi as u64) << 32) | lo as u64
}

unsafe fn wrmsr(msr: u32, value: u64) {
    asm!(
        "wrmsr",
        in("ecx") msr,
        in("eax") value as u32,
        in("edx") (value >> 32) as u32,
        options(nomem, nostack)
    );
}

const MSR_GS_BASE: u32 = 0xC000_0101;
const MSR_APIC_BASE: u32 = 0x0000_001B;

fn set_gs_base(addr: u64) {
    unsafe { wrmsr(MSR_GS_BASE, addr) };
}

/// Повторно ставит активный GS base для CPU (после перезагрузки GS-селектора
/// в новой GDT, которая сбрасывает скрытую базу на base дескриптора = 0).
pub fn set_gs_base_cpu(cpu: usize) {
    set_gs_base(percpu_ptr(cpu) as u64);
}

/// Самая ранняя инициализация BSP: до первого лока/аллокатора. GS base
/// нужен всем критическим секциям (owner CPU в SyncLock) и asm-входам.
pub fn init_bsp() {
    unsafe {
        let storage = PERCPU_STORAGE.0.get() as *mut u8;
        for cpu in 0..MAX_CPUS {
            let pc = storage.add(cpu * PERCPU_SIZE) as *mut PerCpu;
            (*pc).cpu_id = cpu as u64;
            (*pc).current = NO_TASK;
            (*pc).current_save_slot = 0;
            (*pc).syscall_kstack = 0;
            (*pc).syscall_ursp = 0;
            (*pc).idle_rsp = 0;
            (*pc).slice_ticks = 0;
            (*pc).online = 0;
            (*pc).frozen = 0;
            (*pc).timer_ticks = 0;
            (*pc).busy_ticks = 0;
            (*pc).tss_block.io_bitmap = [0xFF; IO_BITMAP_BYTES];
        }
        (*percpu_ptr(0)).online = 1;
    }
    set_gs_base(percpu_ptr(0) as u64);
}

// ─── Local APIC ─────────────────────────────────────────────────────────────

static LAPIC_VA: AtomicU64 = AtomicU64::new(0);
static LAPIC_TICKS_PER_MS: AtomicU64 = AtomicU64::new(0);
static APIC_OK: AtomicBool = AtomicBool::new(false);
/// Адрес EOI для asm обработчика таймера; 0 — fallback на PIC (порт 0x20).
#[no_mangle]
pub static TIMER_EOI_ADDR: AtomicU64 = AtomicU64::new(0);

const REG_ID: usize = 0x020;
const REG_EOI: usize = 0x0B0;
const REG_SVR: usize = 0x0F0;
const REG_ICR_LO: usize = 0x300;
const REG_ICR_HI: usize = 0x310;
const REG_LVT_TIMER: usize = 0x320;
const REG_LVT_LINT0: usize = 0x350;
const REG_LVT_LINT1: usize = 0x360;
const REG_LVT_ERROR: usize = 0x370;
const REG_TIMER_INIT: usize = 0x380;
const REG_TIMER_CURR: usize = 0x390;
const REG_TIMER_DIV: usize = 0x3E0;

fn lapic_r(off: usize) -> u32 {
    let va = LAPIC_VA.load(Ordering::Acquire);
    unsafe { core::ptr::read_volatile((va + off as u64) as *const u32) }
}

fn lapic_w(off: usize, value: u32) {
    let va = LAPIC_VA.load(Ordering::Acquire);
    unsafe { core::ptr::write_volatile((va + off as u64) as *mut u32, value) };
}

fn pit_count() -> u16 {
    unsafe {
        x86_64::instructions::port::Port::<u8>::new(0x43).write(0x00);
        let lo = x86_64::instructions::port::Port::<u8>::new(0x40).read();
        let hi = x86_64::instructions::port::Port::<u8>::new(0x40).read();
        ((hi as u16) << 8) | lo as u16
    }
}

/// Калибрует LAPIC timer по PIT channel 0 (1000 Гц, уже запущен init_pit).
fn calibrate_lapic_timer() -> u32 {
    lapic_w(REG_TIMER_DIV, 0x3); // divide by 16
    lapic_w(REG_LVT_TIMER, 0x0001_0000); // masked one-shot
    lapic_w(REG_TIMER_INIT, 0xFFFF_FFFF);
    let mut prev = pit_count();
    let mut wraps = 0u32;
    // PIT mode 3 (square wave) перезагружает счётчик дважды за период:
    // 1193/2 отсчётов на полупериод, 40 перезагрузок = 20 мс.
    while wraps < 40 {
        let c = pit_count();
        if c > prev {
            wraps += 1;
        }
        prev = c;
    }
    let cur = lapic_r(REG_TIMER_CURR);
    let elapsed = 0xFFFF_FFFFu32.wrapping_sub(cur);
    let per_ms = (elapsed / 20).max(1000);
    per_ms
}

pub fn configured_cpus() -> usize {
    CPU_COUNT.load(Ordering::Acquire)
}

pub fn online_cpus() -> usize {
    ONLINE_COUNT.load(Ordering::Acquire)
}

/// (всего тиков LAPIC-таймера, тиков с реально выполнявшейся задачей)
/// для CPU — используется /bin/top для многопоточной загрузки.
pub fn cpu_stats(cpu: usize) -> (u64, u64) {
    if cpu >= MAX_CPUS {
        return (0, 0);
    }
    unsafe {
        let pc = percpu_ptr(cpu);
        ((*pc).timer_ticks, (*pc).busy_ticks)
    }
}

static CPU_COUNT: AtomicUsize = AtomicUsize::new(1);
static ONLINE_COUNT: AtomicUsize = AtomicUsize::new(1);
static AP_ONLINE_BITS: AtomicU64 = AtomicU64::new(1);
static CPU_APIC_IDS: crate::sync::Cell<[u32; MAX_CPUS]> =
    crate::sync::Cell::new([0; MAX_CPUS]);

/// Включает Local APIC на BSP, калибрует и запускает LAPIC timer.
/// Возвращает false, если APIC недоступен — тогда вызывающий оставляет PIT/PIC.
pub fn init_apic_bsp() -> bool {
    let msr = unsafe { rdmsr(MSR_APIC_BASE) };
    let mut base = msr & 0xFFFF_FFFF_FFFF_F000;
    if !(0xFEE0_0000..=0xFEEF_F000).contains(&base) {
        base = 0xFEE0_0000;
    }
    unsafe { wrmsr(MSR_APIC_BASE, base | 0x800) };
    let Some(va) = (unsafe { crate::paging::map_phys_in_kernel(base, 0x1000) }) else {
        crate::vga::serial_write_atomic("[smp] lapic map failed, PIC fallback\n");
        return false;
    };
    LAPIC_VA.store(va, Ordering::Release);
    // Включаем APIC: bit 8 (enable) + spurious vector 0xFF.
    lapic_w(REG_SVR, 0x1FF);
    let bsp_apic_id = (lapic_r(REG_ID) >> 24) & 0xFF;

    // Все LVT по умолчанию маскируем; на BSP LINT0 = ExtINT (PIC IRQ1/12).
    lapic_w(REG_LVT_ERROR, 0x0001_0000);
    lapic_w(REG_LVT_LINT1, 0x0001_0000);
    lapic_w(REG_LVT_LINT0, 0x0000_0700);

    let per_ms = calibrate_lapic_timer();
    LAPIC_TICKS_PER_MS.store(per_ms as u64, Ordering::Release);

    // Собираем список APIC ID из MADT, BSP ставим первым.
    let mut acpi_ids = [0u32; MAX_CPUS];
    let n = crate::acpi::apic_ids(&mut acpi_ids);
    let mut count = 1usize;
    let mut ids = [0u32; MAX_CPUS];
    ids[0] = bsp_apic_id;
    for &id in acpi_ids.iter().take(n) {
        if id == bsp_apic_id {
            continue;
        }
        let mut dup = false;
        for j in 0..count {
            if ids[j] == id {
                dup = true;
                break;
            }
        }
        if !dup && count < MAX_CPUS {
            ids[count] = id;
            count += 1;
        }
    }
    crate::sync::locked_with(|g| *CPU_APIC_IDS.get(g) = ids);
    CPU_COUNT.store(count, Ordering::Release);
    ONLINE_COUNT.store(1, Ordering::Release);
    AP_ONLINE_BITS.store(1, Ordering::Release);

    // Таймер: periodic, вектор 0x20, 1000 Гц.
    lapic_w(REG_LVT_TIMER, 0x0002_0020);
    lapic_w(REG_TIMER_DIV, 0x3);
    lapic_w(REG_TIMER_INIT, per_ms);
    TIMER_EOI_ADDR.store(va + REG_EOI as u64, Ordering::Release);
    APIC_OK.store(true, Ordering::Release);
    true
}

pub fn apic_ready() -> bool {
    APIC_OK.load(Ordering::Acquire)
}

fn init_lapic_ap() {
    lapic_w(REG_SVR, 0x1FF);
    lapic_w(REG_LVT_ERROR, 0x0001_0000);
    lapic_w(REG_LVT_LINT0, 0x0001_0700);
    lapic_w(REG_LVT_LINT1, 0x0001_0000);
    let per_ms = LAPIC_TICKS_PER_MS.load(Ordering::Acquire) as u32;
    lapic_w(REG_LVT_TIMER, 0x0002_0020);
    lapic_w(REG_TIMER_DIV, 0x3);
    lapic_w(REG_TIMER_INIT, per_ms.max(1000));
}

fn send_ipi(apic_id: u32, low: u32) {
    for _ in 0..1_000_000 {
        if lapic_r(REG_ICR_LO) & 0x1000 == 0 {
            break;
        }
        core::hint::spin_loop();
    }
    lapic_w(REG_ICR_HI, apic_id << 24);
    lapic_w(REG_ICR_LO, low);
    for _ in 0..1_000_000 {
        if lapic_r(REG_ICR_LO) & 0x1000 == 0 {
            break;
        }
        core::hint::spin_loop();
    }
}

const TRAMP_PHYS: u64 = 0x6000;
const TRAMP_DATA_OFF: u64 = 0x800;
const TRAMP_DATA_PHYS: u64 = TRAMP_PHYS + TRAMP_DATA_OFF;
const TRAMP_CODE: &[u8] = include_bytes!(concat!(env!("OUT_DIR"), "/aptramp.bin"));

fn patch_trampoline(
    cr3: u64,
    stack_top: u64,
    entry: u64,
    gs_base: u64,
    cr0: u64,
    cr4: u64,
    cpu: usize,
) {
    let base = PHYS_MEM_OFFSET + TRAMP_DATA_PHYS;
    unsafe {
        let p = base as *mut u64;
        p.add(0).write_volatile(cr3);
        p.add(1).write_volatile(stack_top);
        p.add(2).write_volatile(entry);
        p.add(3).write_volatile(gs_base);
        p.add(4).write_volatile(cr0);
        p.add(5).write_volatile(cr4);
        p.add(6).write_volatile(cpu as u64);
        core::sync::atomic::fence(Ordering::SeqCst);
    }
}

fn wait_ticks(n: u64) {
    let start = crate::scheduler::ticks();
    while crate::scheduler::ticks() < start + n {
        crate::halt::hlt();
    }
}

fn cpu_online(cpu: usize) -> bool {
    AP_ONLINE_BITS.load(Ordering::Acquire) & (1u64 << cpu) != 0
}

/// Запускает все AP из MADT. BSP уже должен иметь включённые прерывания.
pub fn start_aps() {
    if !apic_ready() {
        return;
    }
    let count = configured_cpus();
    if count <= 1 {
        return;
    }
    // Копируем трамплин в физическую страницу 0x6000 (identity map low 4 MiB).
    unsafe {
        let dst = (PHYS_MEM_OFFSET + TRAMP_PHYS) as *mut u8;
        core::ptr::write_bytes(dst, 0, 4096);
        core::ptr::copy_nonoverlapping(TRAMP_CODE.as_ptr(), dst, TRAMP_CODE.len().min(4096));
    }
    let cr3 = x86_64::registers::control::Cr3::read()
        .0
        .start_address()
        .as_u64();
    let cr0: u64;
    let cr4: u64;
    unsafe {
        asm!("mov {}, cr0", out(reg) cr0, options(nomem, nostack));
        asm!("mov {}, cr4", out(reg) cr4, options(nomem, nostack));
    }
    let entry = ap_main as usize as u64;
    let vector = (TRAMP_PHYS >> 12) as u32;
    for cpu in 1..count {
        let apic_id = crate::sync::locked_with(|g| CPU_APIC_IDS.get(g)[cpu]);
        crate::scheduler::init_idle_context(cpu);
        let pc = percpu_ptr(cpu);
        let (stack_top, gs_base) = unsafe {
            let base = core::ptr::addr_of_mut!((*pc).ap_stack) as usize;
            (base as u64 + core::mem::size_of_val(&(*pc).ap_stack) as u64, pc as u64)
        };
        AP_ONLINE_BITS.fetch_and(!(1u64 << cpu), Ordering::SeqCst);
        patch_trampoline(cr3, stack_top, entry, gs_base, cr0, cr4, cpu);
        // INIT, ожидание, SIPI (до двух попыток).
        send_ipi(apic_id, 0x0000_4500);
        wait_ticks(10);
        send_ipi(apic_id, 0x0000_4600 | vector);
        wait_ticks(1);
        if !cpu_online(cpu) {
            send_ipi(apic_id, 0x0000_4600 | vector);
        }
        let deadline = crate::scheduler::ticks() + 200;
        while !cpu_online(cpu) && crate::scheduler::ticks() < deadline {
            crate::halt::hlt();
        }
        if cpu_online(cpu) {
            ONLINE_COUNT.fetch_add(1, Ordering::AcqRel);
        } else {
            crate::vga::serial_write_atomic("[smp] cpu did not start id=");
            crate::vga::serial_u64(cpu as u64);
            crate::vga::serial_write_atomic("\n");
        }
    }
    crate::vga::serial_write_atomic("[smp] online cpus=");
    crate::vga::serial_u64(online_cpus() as u64);
    crate::vga::serial_write_atomic("\n");
}

extern "C" fn ap_main(cpu: usize) -> ! {
    crate::interrupts::init_cpu_ap(cpu);
    init_lapic_ap();
    AP_ONLINE_BITS.fetch_or(1u64 << cpu, Ordering::SeqCst);
    // Таймер/IDT/GS готовы: включаем прерывания и уходим в idle-loop.
    x86_64::instructions::interrupts::enable();
    loop {
        crate::halt::hlt();
    }
}


