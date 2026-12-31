//! Прерывания: GDT с TSS на каждый CPU, IDT, PIC (IRQ1/IRQ12), LAPIC timer.
//!
//! После `init()` прерывания включены (sti). LAPIC timer (1000 Гц, вектор
//! 0x20) на каждом CPU ведёт на asm-обработчик планировщика; PIC оставлен
//! для PS/2 клавиатуры и мыши, а при отсутствии APIC есть fallback на PIT.
//! Исключения печатают сообщение и останавливают систему.

use alloc::boxed::Box;
use core::arch::asm;
use core::sync::atomic::{AtomicUsize, Ordering};
use x86_64::instructions::port::Port;
use x86_64::instructions::segmentation::{CS, DS, ES, FS, GS, SS, Segment};
use x86_64::PrivilegeLevel;
use x86_64::VirtAddr;
use x86_64::structures::gdt::{Descriptor, GlobalDescriptorTable, SegmentSelector};
use x86_64::structures::idt::{InterruptDescriptorTable, InterruptStackFrame};
use x86_64::structures::tss::TaskStateSegment;
use x86_64::structures::DescriptorTablePointer;
use x86_64::set_general_handler;

use crate::smp::MAX_CPUS;

pub const KERNEL_CS: u16 = 0x08; // index 1
pub const KERNEL_DS: u16 = 0x10; // index 2
// User segments: index 3/4 в GDT, DPL=3; селекторы с RPL=3 (обязательно для
// iretq: целевое кольцо берётся из RPL селектора CS/SS).
pub const USER_CS: u16 = 0x1B; // index 3 | RPL 3
pub const USER_DS: u16 = 0x23; // index 4 | RPL 3

const TIMER_IRQ_VECTOR: u8 = 0x20;
const KEYBOARD_IRQ_VECTOR: u8 = 0x21;
const MOUSE_IRQ_VECTOR: u8 = 0x2C;

/// I/O permission bitmap: 65536 портов / 8 = 8192 байта.
const IO_BITMAP_BYTES: usize = crate::smp::IO_BITMAP_BYTES;

/// Сборная GDT: 5 базовых дескрипторов (null, kcode, kdata, ucode, udata)
/// и по паре (16 байт) на TSS каждого CPU. Храним как сырой массив, потому
/// что x86_64::GlobalDescriptorTable ограничивает таблицу 8 u64.
const GDT_BASE_ENTRIES: usize = 5;
const GDT_ENTRIES: usize = GDT_BASE_ENTRIES + 2 * MAX_CPUS;

#[repr(C, align(16))]
struct GdtStorage([u64; GDT_ENTRIES]);

static KERNEL_GDT: crate::sync::Cell<GdtStorage> =
    crate::sync::Cell::new(GdtStorage([0; GDT_ENTRIES]));
static KERNEL_IDT: crate::sync::Cell<Option<&'static InterruptDescriptorTable>> =
    crate::sync::Cell::new(None);
static IDT_LOADED: AtomicUsize = AtomicUsize::new(0);

/// Инкодирует 16-байтовый дескриптор TSS (Intel SDM Vol.3 §7.2.3):
/// base, байтовый лимит (G=0), тип 0x9 (Available 64-bit TSS), P=1.
unsafe fn write_tss_descriptor(base: u64, limit: u32) -> (u64, u64) {
    let mut lo: u64 = 0;
    let mut hi: u64 = 0;
    lo |= (limit as u64) & 0xFFFF; // limit 15:0
    lo |= (base & 0xFFFFFF) << 16; // base 23:0
    lo |= 0x89u64 << 40; // access: type=0x9, S=0, DPL=0, P=1
    lo |= (((limit >> 16) & 0x0F) as u64) << 48; // limit 19:16
    lo |= 0u64 << 52; // granularity: G=0 (байтовый лимит! bitmap должен
                      // укладываться ровно в лимит TSS_BLOCK)
    lo |= ((base >> 24) & 0xFF) << 56; // base 31:24
    hi |= (base >> 32) & 0xFFFFFFFF; // base 63:32
    (lo, hi)
}

fn load_gdt_for_cpu(cpu: usize) {
    unsafe {
        let base = crate::sync::locked_with(|g| {
            KERNEL_GDT.get(g) as *const GdtStorage as u64
        });
        let ptr = DescriptorTablePointer {
            limit: (GDT_ENTRIES * 8 - 1) as u16,
            base: VirtAddr::new(base),
        };
        asm!("lgdt [{}]", in(reg) &ptr, options(nostack));
        CS::set_reg(SegmentSelector::new(1, PrivilegeLevel::Ring0));
        let ds = SegmentSelector::new(2, PrivilegeLevel::Ring0);
        DS::set_reg(ds);
        ES::set_reg(ds);
        FS::set_reg(ds);
        GS::set_reg(ds);
        SS::set_reg(ds);
        // MOV в GS в 64-битном режиме перезагружает скрытую базу из GDT
        // (0), поэтому активный GS base для PerCpu выставляем заново.
        crate::smp::set_gs_base_cpu(cpu);
        // TSS каждого CPU занимает пару дескрипторов (16 байт).
        asm!("ltr {0:x}", in(reg) SegmentSelector::new((5 + 2 * cpu) as u16, PrivilegeLevel::Ring0).0,
             options(nomem, nostack));
    }
}

fn load_idt() {
    unsafe {
        let idt = crate::sync::locked_with(|g| *KERNEL_IDT.get(g)).unwrap();
        idt.load();
    }
}

fn init_gdt() {
    unsafe {
        for cpu in 0..MAX_CPUS {
            let pc = crate::smp::percpu_ptr(cpu);
            (*pc).tss_block.io_bitmap = [0xFF; IO_BITMAP_BYTES];
            (*pc).tss_block.tss.iomap_base =
                core::mem::size_of::<TaskStateSegment>() as u16;
            let df_top = core::ptr::addr_of_mut!((*pc).double_fault_stack) as u64
                + core::mem::size_of_val(&(*pc).double_fault_stack) as u64;
            (*pc).tss_block.tss.interrupt_stack_table[0] = VirtAddr::new(df_top);
        }

        // Первые четыре сегмента берём у crate, а TSS вписываем вручную,
        // чтобы лимит покрывал ещё и I/O bitmap (дескриптор TSS из crate
        // кладёт лимит ровно в 104 байта и был бы бесполезен).
        let mut pre = GlobalDescriptorTable::new();
        let _ = pre.add_entry(Descriptor::kernel_code_segment());
        let _ = pre.add_entry(Descriptor::kernel_data_segment());
        let _ = pre.add_entry(Descriptor::user_code_segment());
        let _ = pre.add_entry(Descriptor::user_data_segment());
        let flat = pre.as_raw_slice();
        crate::sync::locked_with(|g| {
            let raw = &mut KERNEL_GDT.get(g).0;
            raw[0..flat.len()].copy_from_slice(flat);
            let limit =
                (core::mem::size_of::<TaskStateSegment>() + IO_BITMAP_BYTES - 1) as u32;
            for cpu in 0..MAX_CPUS {
                let pc = crate::smp::percpu_ptr(cpu);
                let base = &(*pc).tss_block.tss as *const _ as u64;
                let (lo, hi) = write_tss_descriptor(base, limit);
                let idx = flat.len() + 2 * cpu;
                raw[idx] = lo;
                raw[idx + 1] = hi;
            }
        });
        load_gdt_for_cpu(0);

        // I/O bitmap по умолчанию запрещает всё. Текущая линейка
        // программ на пользовательском I/O ровно на эти порты и висит:
        //   snake — PIT (0x40, 0x43) для тиков,
        //   clock — CMOS (0x70, 0x71) для RTC,
        //   vita  — CRTC/VGA (0x3D4, 0x3D5) для позиции курсора.
        // Без этого они упадут в #GP. Остальные порты — мимо системы.
        io_bitmap_set(0x40, 0x44, true); // PIT data + command
        io_bitmap_set(0x70, 0x72, true); // CMOS index + data
        io_bitmap_set(0x3D4, 0x3D6, true); // VGA CRTC index + data
    }
}

/// Устанавливает стек ring 0 (RSP0 в TSS текущего CPU), который CPU загружает
/// при переходе ring 3 -> ring 0. Планировщик переключает его перед iretq.
pub fn set_tss_rsp0(addr: u64) {
    unsafe {
        let pc = crate::smp::percpu_ptr(crate::smp::current_cpu());
        (*pc).tss_block.tss.privilege_stack_table[0] = VirtAddr::new(addr);
    }
}

/// Устанавливает/снимает биты в I/O bitmap всех CPU (бит = 1 запрещает).
/// `end` — невключительно.
pub unsafe fn io_bitmap_set(from_port: u32, to_port: u32, allow: bool) {
    crate::sync::locked(|| {
        for cpu in 0..MAX_CPUS {
            let pc = crate::smp::percpu_ptr(cpu);
            for p in from_port..to_port {
                let byte = (p / 8) as usize;
                let bit = (p % 8) as u8;
                if allow {
                    (*pc).tss_block.io_bitmap[byte] &= !(1 << bit);
                } else {
                    (*pc).tss_block.io_bitmap[byte] |= 1 << bit;
                }
            }
        }
    });
}

fn exception_handler(frame: InterruptStackFrame, index: u8, _err: Option<u64>) {
    // Полный дамп в serial ДО VGA-печати (VGA не видно в headless-прогонax).
    crate::vga::serial_write_atomic("\n[exc] v=0x");
    serial_hex_u64(index as u64);
    crate::vga::serial_write_atomic(" cs=");
    serial_hex_u64(frame.code_segment);
    crate::vga::serial_write_atomic(" rip=");
    serial_hex_u64(frame.instruction_pointer.as_u64());
    crate::vga::serial_write_atomic(" rsp=");
    serial_hex_u64(frame.stack_pointer.as_u64());
    crate::vga::serial_write_atomic(" flg=");
    serial_hex_u64(frame.cpu_flags);
    if let Some(err) = _err {
        crate::vga::serial_write_atomic(" err=");
        serial_hex_u64(err);
    }
    let cr2 = x86_64::registers::control::Cr2::read().as_u64();
    crate::vga::serial_write_atomic(" cr2=");
    serial_hex_u64(cr2);
    crate::vga::serial_write_atomic(" task=");
    let tname = crate::scheduler::current_name();
    let mut tn = 0usize;
    for &c in tname.iter() {
        if c == 0 { break; }
        tn += 1;
    }
    crate::vga::serial_write_atomic(core::str::from_utf8(&tname[..tn]).unwrap_or("?"));
    crate::vga::serial_write_atomic("\n");
    let mut w = crate::vga::Writer::new();
    w.write_string("EXCEPTION vector 0x");
    write_hex(&mut w, index as u64);
    w.write_string(" in task ");
    let name = crate::scheduler::current_name();
    write_bytes(&mut w, &name);

    // Исключение в коде user-задачи: убиваем задачу и возвращаемся к шеллу.
    // В кольце 0 (ядро) исключение фатально.
    if frame.code_segment == USER_CS as u64 {
        w.write_string(" (user mode) RIP=");
        write_hex(&mut w, frame.instruction_pointer.as_u64());
        if let Some(err) = _err {
            w.write_string(" ERR=");
            write_hex(&mut w, err);
        }
        w.write_string(" RSP=");
        write_hex(&mut w, frame.stack_pointer.as_u64());
        if index == 14 {
            let cr2 = x86_64::registers::control::Cr2::read().as_u64();
            w.write_string(" CR2=");
            write_hex(&mut w, cr2);
        }
        w.write_string("\n");
        crate::scheduler::user_fault_exit();
    }
    w.write_string("\n");
    // Фатальное исключение ядра: последний шанс сохранить историю и ФС.
    crate::shell::panic_flush();
    halt_loop();
}

extern "x86-interrupt" fn double_fault_handler(frame: InterruptStackFrame, _err: u64) -> ! {
    let mut w = crate::vga::Writer::new();
    w.write_string("DOUBLE FAULT\n");
    crate::vga::serial_write_atomic("[df] RIP=");
    serial_hex_u64(frame.instruction_pointer.as_u64());
    crate::vga::serial_write_atomic(" RSP=");
    serial_hex_u64(frame.stack_pointer.as_u64());
    crate::vga::serial_write_atomic("\n");
    halt_loop()
}

extern "x86-interrupt" fn spurious_handler(_frame: InterruptStackFrame) {}

fn init_idt() {
    let idt = Box::leak(Box::new(InterruptDescriptorTable::new()));
    set_general_handler!(idt, exception_handler);
    unsafe {
        idt[TIMER_IRQ_VECTOR as usize].set_handler_addr(VirtAddr::new(crate::scheduler::timer_entry_addr()));
    }
    unsafe {
        idt[KEYBOARD_IRQ_VECTOR as usize]
            .set_handler_addr(VirtAddr::new(crate::keyboard::keyboard_irq_handler_addr()));
    }
    // Мышь нужна графической оболочке. Прерывание пока замаскировано в PIC —
    // mouse::init() снимет маску после настройки контроллера.
    unsafe {
        idt[MOUSE_IRQ_VECTOR as usize]
            .set_handler_addr(VirtAddr::new(crate::mouse::handler_addr()));
    }
    // Spurious interrupt от LAPIC (вектор 0xFF): без обработчика ушёл бы
    // в общий exception_handler и остановил CPU.
    idt[0xFF].set_handler_fn(spurious_handler);
    idt.double_fault.set_handler_fn(double_fault_handler);
    crate::sync::locked_with(|g| *KERNEL_IDT.get(g) = Some(&*idt));
    IDT_LOADED.store(1, Ordering::Release);
    idt.load();
}

/// Ремап PIC на 0x20-0x2F и маскирование всех IRQ, кроме IRQ0 (таймер)
/// и IRQ1 (клавиатура).
fn init_pic() {
    unsafe {
        let mut cmd_m = Port::new(0x20);
        let mut data_m = Port::new(0x21);
        let mut cmd_s = Port::new(0xA0);
        let mut data_s = Port::new(0xA1);
        cmd_m.write(0x11u8); // ICW1: init, expect ICW4
        cmd_s.write(0x11u8);
        data_m.write(0x20u8); // ICW2: master base 0x20
        data_s.write(0x28u8); // ICW2: slave base 0x28
        data_m.write(0x04u8); // ICW3: slave on IRQ2
        data_s.write(0x02u8); // ICW3: slave cascade id 2
        data_m.write(0x01u8); // ICW4: 8086 mode
        data_s.write(0x01u8);
        // IRQ0 (PIT) замаскирован: после включения LAPIC таймер приходит
        // от LAPIC timer. IRQ1 (клавиатура) оставлен; каскад/мышь откроет
        // mouse::init(). Если APIC недоступен, init() вернёт IRQ0.
        data_m.write(0xFDu8);
        data_s.write(0xFFu8); // slave fully masked
    }
}

/// PIT, канал 0, 1000 Гц (делитель 1193): тик = 1 мс.
///
/// Частота выбрана ради отклика графики и ввода: цепочка «клавиша/мышь →
/// клиент → композитор» просыпается по тику, и при 100 Гц одно движение
/// стоило 10–20 мс ожидания независимо от скорости рендера. Все длительности
/// в системе считаются от `scheduler::TICKS_PER_SEC`, поэтому смена частоты
/// здесь и там меняется одной парой констант.
unsafe fn rdmsr(msr: u32) -> u64 {
    let (mut lo, mut hi): (u32, u32);
    core::arch::asm!("rdmsr", in("ecx") msr, out("eax") lo, out("edx") hi, options(nomem, nostack));
    ((hi as u64) << 32) | lo as u64
}

unsafe fn wrmsr(msr: u32, value: u64) {
    core::arch::asm!("wrmsr", in("ecx") msr, in("eax") value as u32, in("edx") (value >> 32) as u32, options(nomem, nostack));
}

/// Включает x86-64 `syscall` на текущем CPU: EFER.SCE, STAR (kernel CS/SS
/// 0x08/0x10), LSTAR -> syscall_entry, SFMASK маскирует IF и DF на входе.
fn init_syscall() {
    unsafe {
        const MSR_EFER: u32 = 0xC000_0080;
        const MSR_STAR: u32 = 0xC000_0081;
        const MSR_LSTAR: u32 = 0xC000_0082;
        const MSR_SFMASK: u32 = 0xC000_0084;
        wrmsr(MSR_EFER, rdmsr(MSR_EFER) | 1);
        wrmsr(MSR_STAR, (KERNEL_CS as u64) << 32);
        wrmsr(MSR_LSTAR, crate::syscall::syscall_entry_addr());
        wrmsr(MSR_SFMASK, 0x600); // IF (bit 9) + DF (bit 10)
    }
}

/// Инициализация AP: своя запись TSS в общей GDT, IDT и syscall MSR.
pub fn init_cpu_ap(cpu: usize) {
    load_gdt_for_cpu(cpu);
    if IDT_LOADED.load(Ordering::Acquire) != 0 {
        load_idt();
    }
    init_syscall();
}

fn init_pit() {
    unsafe {
        let mut cmd = Port::new(0x43);
        let mut data = Port::new(0x40);
        cmd.write(0x36u8); // ch0, lobyte/hibyte, mode 3, binary
        let divisor: u16 = 1193; // 1_193_180 / 1193 ≈ 1000 Гц
        data.write((divisor & 0xFF) as u8);
        data.write((divisor >> 8) as u8);
    }
}

pub fn init() {
    init_gdt();
    init_idt();
    init_pic();
    init_pit();
    // 8042 приводим в каноническое состояние ДО включения IRQ1: после GRUB
    // контроллер может стоять в командном режиме и молча глотать нажатия.
    crate::keyboard::controller_init();
    crate::mouse::init();
    init_syscall();
    if !crate::smp::init_apic_bsp() {
        // APIC нет — возвращаемся к старому пути: PIT IRQ0 через PIC.
        unsafe {
            let mut master = Port::<u8>::new(0x21).read();
            master &= !0x01;
            Port::<u8>::new(0x21).write(master);
        }
    }
    x86_64::instructions::interrupts::enable();
}

pub fn halt_loop() -> ! {
    loop {
        crate::halt::hlt();
    }
}

fn write_hex(w: &mut crate::vga::Writer, v: u64) {
    const DIGITS: &[u8; 16] = b"0123456789abcdef";
    let mut buf = [b'0'; 16];
    let mut n = v;
    let mut i = 16;
    loop {
        i -= 1;
        buf[i] = DIGITS[(n & 0xF) as usize];
        n >>= 4;
        if n == 0 {
            break;
        }
    }
    write_bytes(w, &buf[i..]);
}

fn write_bytes(w: &mut crate::vga::Writer, b: &[u8]) {
    for &c in b {
        if c == 0 {
            break;
        }
        w.write_byte(c);
    }
}

/// Временная диагностика 3.2: hex u64 в serial.
fn serial_hex_u64(v: u64) {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut buf = [0u8; 18];
    buf[0] = b'0';
    buf[1] = b'x';
    for i in 0..16 {
        buf[2 + i] = HEX[((v >> (60 - i * 4)) & 0xf) as usize];
    }
    core::str::from_utf8(&buf).map(|s| crate::vga::serial_write_atomic(s));
}

/// Диагностика: байты (имя задачи) в serial, останавливаясь на NUL.
fn serial_write_bytes(b: &[u8]) {
    for &c in b {
        if c == 0 {
            break;
        }
        crate::vga::serial_putchar(c);
    }
}
