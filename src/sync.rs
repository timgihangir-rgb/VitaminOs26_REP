//! Примитивы синхронизации ядра.
//!
//! `SyncLock` — короткий IRQ-safe спин-лок: выключает прерывания на локальном
//! CPU на всё время удержания, владелец определяется по CPU и реентерабелен.
//! У каждого экземпляра есть имя и ранг из иерархии блокировок; в
//! debug-сборке захват в неверном порядке (меньший/равный ранг под уже
//! удержанным большим) диагностируется до того, как станет дедлоком.
//!
//! Раньше всё ядро делило один `KERNEL_LOCK`. Теперь подсистемы используют
//! свои экземпляры (`SCHED_LOCK`, `FRAMES_LOCK`, `FD_LOCK`, `INPUT_LOCK`,
//! `NET_LOCK`, `TTY_LOCK`, ...), а тип `Cell<T, L>` не даёт получить доступ
//! к состоянию под чужим токеном.

use core::cell::UnsafeCell;
use core::marker::PhantomData;
use core::mem::MaybeUninit;
use core::sync::atomic::{AtomicBool, AtomicU16, AtomicUsize, Ordering};

const OWNER_MASK: usize = 0xFFFF_FFFF;
const DEPTH_ONE: usize = 1usize << 32;
const MAX_CPU_SLOTS: usize = crate::smp::MAX_CPUS;

pub struct SyncLock {
    state: AtomicUsize,
    id: u16,
    rank: u8,
    name: &'static str,
}

/// Порядок захвата IRQ-локов: меньший ранг — внешний, больший — внутренний.
/// Вложенный захват лока с рангом `<=` ранга текущего вершины стека запрещён
/// (кроме реентерабельного захвата того же лока).
pub mod rank {
    pub const SERIAL: u8 = 200;
    pub const KERNEL: u8 = 100;
    pub const INPUT: u8 = 65;
    pub const NET: u8 = 40;
    pub const AUDIO: u8 = 45;
    pub const BRIDGE: u8 = 15;
    pub const USB: u8 = 30;
    pub const AHCI: u8 = 25;
    pub const BLOCKDEV: u8 = 20;
    pub const FD: u8 = 60;
    pub const TTY: u8 = 50;
    pub const DESK: u8 = 70;
    pub const SCHED: u8 = 90;
    pub const FRAMES: u8 = 120;
}

/// Верхушка стека удержанных IRQ-локов на каждом CPU: (rank << 8) | id.
static HELD_TOP: [AtomicU16; MAX_CPU_SLOTS] = [
    AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0),
    AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0),
];

pub(crate) fn lockdep_fail(new_name: &str, new_rank: u8, prev: u16) {
    let prev_rank = (prev >> 8) as u8;
    let prev_id = (prev & 0xFF) as u16;
    crate::vga::serial_write("\n[lockdep] lock order violation: acquire ");
    crate::vga::serial_write(new_name);
    crate::vga::serial_write(" rank=");
    crate::vga::serial_u64(new_rank as u64);
    crate::vga::serial_write(" while holding id=");
    crate::vga::serial_u64(prev_id as u64);
    crate::vga::serial_write(" rank=");
    crate::vga::serial_u64(prev_rank as u64);
    crate::vga::serial_write("\n");
    loop {
        core::hint::spin_loop();
    }
}

impl SyncLock {
    pub const fn new() -> SyncLock {
        SyncLock {
            state: AtomicUsize::new(0),
            id: 1,
            rank: rank::KERNEL,
            name: "kernel",
        }
    }

    pub const fn with_meta(id: u16, rank: u8, name: &'static str) -> SyncLock {
        SyncLock {
            state: AtomicUsize::new(0),
            id,
            rank,
            name,
        }
    }

    fn owner() -> usize {
        (crate::smp::current_cpu() + 1) & OWNER_MASK
    }

    fn acquire_typed<L: IrqLockKind>(&'static self) -> SyncGuard<'static, L> {
        let restore_if = x86_64::instructions::interrupts::are_enabled();
        if restore_if {
            x86_64::instructions::interrupts::disable();
        }
        let cpu = crate::smp::current_cpu();
        let me = Self::owner();
        loop {
            let cur = self.state.load(Ordering::Acquire);
            if cur == 0 {
                if self
                    .state
                    .compare_exchange(0, me | DEPTH_ONE, Ordering::AcqRel, Ordering::Acquire)
                    .is_ok()
                {
                    let prev_top = HELD_TOP[cpu.min(MAX_CPU_SLOTS - 1)]
                        .load(Ordering::Relaxed);
                    #[cfg(debug_assertions)]
                    {
                        let prev_rank = (prev_top >> 8) as u8;
                        let prev_id = prev_top & 0xFF;
                        if prev_top != 0 && prev_id != self.id && self.rank <= prev_rank {
                            lockdep_fail(self.name, self.rank, prev_top);
                        }
                    }
                    HELD_TOP[cpu.min(MAX_CPU_SLOTS - 1)]
                        .store(((self.rank as u16) << 8) | (self.id & 0xFF), Ordering::Relaxed);
                    return SyncGuard {
                        lock: self,
                        me,
                        restore_if,
                        prev_top,
                        first: true,
                        _kind: PhantomData,
                    };
                }
                continue;
            }
            if (cur & OWNER_MASK) == me {
                let next = cur.wrapping_add(DEPTH_ONE);
                if self
                    .state
                    .compare_exchange(cur, next, Ordering::AcqRel, Ordering::Acquire)
                    .is_ok()
                {
                    return SyncGuard {
                        lock: self,
                        me,
                        restore_if: false,
                        prev_top: 0,
                        first: false,
                        _kind: PhantomData,
                    };
                }
                continue;
            }
            core::hint::spin_loop();
        }
    }

    /// Освобождает один уровень рекурсии. Возвращает true, если лок полностью
    /// свободен (это был последний уровень).
    fn release(&self, me: usize) -> bool {
        loop {
            let cur = self.state.load(Ordering::Acquire);
            if cur == 0 || (cur & OWNER_MASK) != me {
                return false;
            }
            let depth = cur >> 32;
            let next = if depth <= 1 { 0 } else { cur - DEPTH_ONE };
            if self
                .state
                .compare_exchange(cur, next, Ordering::AcqRel, Ordering::Acquire)
                .is_ok()
            {
                return depth <= 1;
            }
        }
    }

    /// Принудительное освобождение из asm-переключателя контекста (guard
    /// забыт намеренно). Без восстановления вершины lockdep-стека.
    pub fn release_from_asm(&self, me: usize) {
        let _ = self.release(me);
        let cpu = crate::smp::current_cpu();
        HELD_TOP[cpu.min(MAX_CPU_SLOTS - 1)].store(0, Ordering::Relaxed);
    }
}

/// Тип-маркер конкретного IRQ-лока: статический экземпляр + id/rank/name.
pub trait IrqLockKind: 'static {
    const ID: u16;
    const RANK: u8;
    const NAME: &'static str;
    fn raw() -> &'static SyncLock;
    fn lock() -> SyncGuard<'static, Self>
    where
        Self: Sized,
    {
        Self::raw().acquire_typed::<Self>()
    }
}

macro_rules! declare_irq_lock {
    ($kind:ident, $static:ident, $id:expr, $rank:expr, $name:expr) => {
        pub struct $kind;
        pub static $static: SyncLock = SyncLock::with_meta($id, $rank, $name);
        impl IrqLockKind for $kind {
            const ID: u16 = $id;
            const RANK: u8 = $rank;
            const NAME: &'static str = $name;
            fn raw() -> &'static SyncLock {
                &$static
            }
        }
        impl $kind {
            pub fn lock() -> SyncGuard<'static, $kind> {
                $static.acquire_typed::<$kind>()
            }
        }
    };
}

declare_irq_lock!(KernelLock, KERNEL_LOCK, 1, rank::KERNEL, "kernel");
declare_irq_lock!(SchedLock, SCHED_LOCK, 2, rank::SCHED, "sched");
declare_irq_lock!(FramesLock, FRAMES_LOCK, 3, rank::FRAMES, "frames");
declare_irq_lock!(FdLock, FD_LOCK, 4, rank::FD, "fd");
declare_irq_lock!(InputLock, INPUT_LOCK, 5, rank::INPUT, "input");
declare_irq_lock!(NetLock, NET_LOCK, 6, rank::NET, "net");
declare_irq_lock!(AudioLock, AUDIO_LOCK, 7, rank::AUDIO, "audio");
declare_irq_lock!(UsbLock, USB_LOCK, 8, rank::USB, "usb");
declare_irq_lock!(AhciLock, AHCI_LOCK, 9, rank::AHCI, "ahci");
declare_irq_lock!(BlockdevLock, BLOCKDEV_LOCK, 10, rank::BLOCKDEV, "blockdev");
declare_irq_lock!(TtyLock, TTY_LOCK, 11, rank::TTY, "tty");
declare_irq_lock!(SerialLock, SERIAL_LOCK, 12, rank::SERIAL, "serial");
declare_irq_lock!(BridgeLock, BRIDGE_LOCK, 13, rank::BRIDGE, "bridge");
declare_irq_lock!(DeskLock, DESK_LOCK, 14, rank::DESK, "desk");

pub struct SyncGuard<'a, L: IrqLockKind = KernelLock> {
    lock: &'a SyncLock,
    me: usize,
    restore_if: bool,
    prev_top: u16,
    first: bool,
    _kind: PhantomData<L>,
}

impl<L: IrqLockKind> Drop for SyncGuard<'_, L> {
    fn drop(&mut self) {
        let freed = self.lock.release(self.me);
        if self.first && freed {
            let cpu = crate::smp::current_cpu();
            HELD_TOP[cpu.min(MAX_CPU_SLOTS - 1)].store(self.prev_top, Ordering::Relaxed);
        }
        if self.restore_if {
            x86_64::instructions::interrupts::enable();
        }
    }
}

/// Захват глобального ядрового лока (совместимость для раннего старта и
/// некритичных путей). Для нового кода предпочтительнее именованные локи.
pub fn kernel_lock() -> SyncGuard<'static> {
    KernelLock::lock()
}

/// Удобная замена `without_interrupts` для общих данных: снимает лок при
/// выходе из замыкания, в том числе по раннему `return`.
pub fn locked<R>(f: impl FnOnce() -> R) -> R {
    let _g = kernel_lock();
    f()
}

/// Как `locked`, но передаёт токен лока в замыкание.
pub fn locked_with<R>(f: impl FnOnce(&SyncGuard<'_>) -> R) -> R {
    let g = kernel_lock();
    f(&g)
}

/// Типизированный аналог `locked_with` для конкретной подсистемы.
pub fn locked_with_kind<L: IrqLockKind, R>(
    f: impl FnOnce(&SyncGuard<'_, L>) -> R,
) -> R {
    let g = L::lock();
    f(&g)
}

/// Как [`locked_with`], но выдаёт токен VFS_LOCK: не гасит прерывания и
/// сериализует доступ между задачами/CPU (подходит для дисковых путей).
pub fn vfs_locked<R>(f: impl FnOnce(&crate::scheduler::VfsLockGuard<'static>) -> R) -> R {
    let g = crate::scheduler::vfs_lock();
    f(&g)
}

/// Ячейка, доступ к которой разрешён только под токеном VFS_LOCK.
/// Нужна для состояния ФС/кэшей/WAL, где длинные операции с диском должны
/// идти с включёнными прерываниями.
pub struct TaskCell<T> {
    value: UnsafeCell<T>,
}

unsafe impl<T: Send> Sync for TaskCell<T> {}

impl<T> TaskCell<T> {
    pub const fn new(value: T) -> TaskCell<T> {
        TaskCell {
            value: UnsafeCell::new(value),
        }
    }

    pub fn get<'a>(
        &'a self,
        _guard: &'a crate::scheduler::VfsLockGuard<'_>,
    ) -> &'a mut T {
        unsafe { &mut *self.value.get() }
    }
}

/// Ячейка для sleepable-лока конкретной подсистемы (например EHCI).
pub struct SleepCell<T> {
    value: UnsafeCell<T>,
}

unsafe impl<T: Send> Sync for SleepCell<T> {}

impl<T> SleepCell<T> {
    pub const fn new(value: T) -> SleepCell<T> {
        SleepCell {
            value: UnsafeCell::new(value),
        }
    }

    pub fn get<'a>(
        &'a self,
        _guard: &'a crate::scheduler::TaskLockGuard<'_>,
    ) -> &'a mut T {
        unsafe { &mut *self.value.get() }
    }
}

/// Глобальная ячейка с доступом только под удержанием конкретного IRQ-лока.
///
/// Наличие `&mut T` вместе с токеном [`SyncGuard`] гарантирует отсутствие
/// конкурентного доступа с других CPU и из прерываний.
pub struct Cell<T, L: IrqLockKind = KernelLock> {
    value: UnsafeCell<T>,
    _lock: PhantomData<fn(&L)>,
}

unsafe impl<T: Send, L: IrqLockKind> Sync for Cell<T, L> {}

impl<T, L: IrqLockKind> Cell<T, L> {
    pub const fn new(value: T) -> Cell<T, L> {
        Cell {
            value: UnsafeCell::new(value),
            _lock: PhantomData,
        }
    }

    pub fn get<'a, 'g>(&'a self, _guard: &'a SyncGuard<'g, L>) -> &'a mut T {
        unsafe { &mut *self.value.get() }
    }
}

/// Однократно инициализируемый глобальный объект, доступ к которому выдаётся
/// только при удержании токена лока `G` (`SyncGuard<'static>` или
/// `VfsLockGuard<'static>`).
pub struct Once<T, G = SyncGuard<'static>> {
    value: UnsafeCell<MaybeUninit<T>>,
    ready: AtomicBool,
    _guard: PhantomData<fn(&G)>,
}

unsafe impl<T: Send, G> Sync for Once<T, G> {}

impl<T, G> Once<T, G> {
    pub const fn new() -> Once<T, G> {
        Once {
            value: UnsafeCell::new(MaybeUninit::uninit()),
            ready: AtomicBool::new(false),
            _guard: PhantomData,
        }
    }

    pub fn is_ready(&self) -> bool {
        self.ready.load(Ordering::Acquire)
    }

    /// Устанавливает значение один раз. Вызывается на этапе загрузки,
    /// до запуска пользовательских задач.
    pub fn init(&self, value: T) -> Result<(), T> {
        let _g = kernel_lock();
        if self.ready.swap(true, Ordering::AcqRel) {
            return Err(value);
        }
        unsafe {
            (*self.value.get()).write(value);
        }
        Ok(())
    }

    /// Доступ к инициализированному значению под соответствующим локом.
    pub fn get<'a>(&'a self, _guard: &'a G) -> Option<&'a mut T> {
        if !self.ready.load(Ordering::Acquire) {
            return None;
        }
        Some(unsafe { (*self.value.get()).assume_init_mut() })
    }

    /// Неизменяемый доступ к однократно установленному значению: после
    /// `init` оно больше не меняется, поэтому токен лока не требуется.
    pub fn get_ref(&self) -> Option<&T> {
        if !self.ready.load(Ordering::Acquire) {
            return None;
        }
        Some(unsafe { (*self.value.get()).assume_init_ref() })
    }
}

/// Снимает лок, захваченный планировщиком вручную перед переключением стека.
/// Вызывается из asm уже на стеке следующей задачи (см. scheduler/syscall).
#[no_mangle]
pub extern "C" fn sched_unlock() {
    SCHED_LOCK.release_from_asm((crate::smp::current_cpu() + 1) & OWNER_MASK);
}
