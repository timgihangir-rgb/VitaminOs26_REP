//! Вытесняющий SMP-планировщик задач (per-CPU current, общий tasks под
//! глобальным локом; задачи ring 0 и ring 3 могут работать на разных CPU).
//!
//! Задача 0 — оболочка (shell), она создаётся в `init` и живёт всегда.
//! Фоновые задачи запускаются командой `bg` и получают CPU от таймера
//! (PIT, IRQ0). Переключение контекста происходит в обработчике таймера:
//!
//! ```asm
//! timer_entry:
//!     push regs
//!     eoi
//!     mov [CURRENT_SAVE_SLOT], rsp     ; сохранить стек текущей задачи
//!     call schedule                     ; rax = saved_rsp следующей задачи
//!     mov rsp, rax
//!     pop regs
//!     iretq
//! ```
//!
//! `schedule()` — round-robin по массиву tasks, работает с прерываниями
//! выключенными (внутри обработчика IRQ0) и НИКОГДА не аллоцирует память
//! (иначе возможен дедлок с lock аллокатора, если задача была вытеснена
//! посреди аллокации).
//!
//! VFS общая для шелла, фоновых задач и ring3-программ. Доступ к ней
//! сериализуется реентерабельным `VFS_LOCK`: повторный захват той же задачей
//! (вложенный with_vfs) увеличивает счётчик глубины, а не блокирует навсегда.
//! Ожидание лока идёт с уступкой CPU (hlt), поэтому вытесненный владелец
//! успевает завершить операцию. kill()/reap()/pause() снимают лок
//! принудительно только для «сбежавшего» владельца (CRITICAL-3); если задача
//! вытеснена внутри with_vfs, операция сначала доводится до конца, чтобы не
//! порвать мутацию ФС/WAL.

use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;
use core::arch::global_asm;
use core::sync::atomic::{AtomicU16, AtomicUsize, Ordering};

use crate::interrupts::{KERNEL_CS, KERNEL_DS, USER_CS, USER_DS};
use crate::paging::AddressSpace;
use crate::vfs::Vfs;

/// Слотов задач. Четыре шелла рабочих столов + супервизор + его службы +
/// foreground-программы + фоновые задачи с запасом.
pub const MAX_TASKS: usize = 32;
pub const STACK_SIZE: usize = 64 * 1024;

/// Размер стартового контекста на стеке задачи: 15 регистров + фрейм iretq.
const CONTEXT_SIZE: usize = 20 * 8;

/// RFLAGS при входе в ring 3: IF=1 (прерывания разрешены), IOPL=0
/// (ring-3 НЕ имеет доступа к портам, кроме разрешённых в I/O bitmap TSS),
/// бит 1 всегда 1.
const USER_RFLAGS: u64 = 0x0202;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum TaskState {
    Ready,
    Running,
    Blocked,
    Finished,
}

fn state_str(s: TaskState) -> &'static str {
    match s {
        TaskState::Ready => "ready",
        TaskState::Running => "running",
        TaskState::Blocked => "blocked",
        TaskState::Finished => "finished",
    }
}

/// Обёртка над замыканием задачи. Передаётся как тонкий указатель через
/// стартовый контекст (fat-указатель `Box<dyn FnOnce()>` нельзя кастовать в
/// usize — потеряется vtable).
struct TaskClosure(Option<Box<dyn FnOnce()>>);

struct Task {
    name: String,
    state: TaskState,
    ticks: u64,
    last_tick: u64,
    saved_rsp: usize,
    /// Верхушка kernel-стека задачи: пишется в TSS.RSP0 при переключении на
    /// user-задачу, чтобы прерывание/`syscall` из ring 3 получило стек ядра.
    kernel_stack_top: usize,
    /// Корень адресного пространства user-задачи (0 = пространство загрузки).
    cr3: u64,
    /// Адресное пространство user-задачи; освобождается при kill/reap.
    space: Option<AddressSpace>,
    /// Тик, после которого Blocked-задача автоматически станет Ready.
    /// 0 — не просыпаться по таймеру: задача выйдет из Blocked только явно
    /// (`resume`). Устанавливается `block_until_tick`/`sleep_until`.
    wake_tick: u64,
    /// Задача приостановлена и не участвует в ротации (см. `pause`/`resume`).
    /// Нужна рабочим столам: неактивный терминал не должен получать кванты
    /// CPU — иначе его шелл читал бы клавиатуру и писал бы в экран активного.
    suspended: bool,
    /// uid, под которым задача работает с файлами. Ядро и фоновые службы
    /// стартуют с uid 0 (root), программы из /bin - с uid вызывающего.
    /// Меняется только успешным `sys_auth` (см. syscall.rs): поднять права
    /// можно, зная пароль, и никак иначе.
    uid: u16,
    /// Код возврата и позиция курсора, переданные syscall-ом exit.
    /// Читаются до reap (после reap слот уже пуст).
    exit_code: i32,
    exit_row: i32,
    exit_col: i32,
    /// Контролирующий TTY задачи (TTY_NONE для текстового шелла).
    tty: u16,
    /// PID родителя (для диагностики и дерева сессий).
    parent: usize,
    /// Последняя VFS-операция этой задачи отказала по правам (M-14: флаг
    /// должен быть своим у каждой задачи, а не общим на всю систему).
    denied: bool,
    /// Глубина вложенных вызовов `with_vfs` в этой задаче. Пока > 0,
    /// kill/pause ждут завершения операции: принудительно отпустить VFS_LOCK
    /// посреди мутации ФС/WAL нельзя.
    vfs_op: u32,
    /// CPU, на котором задача выполняется прямо сейчас (-1 — ни на одном).
    /// Меняется только под глобальным локом планировщика.
    on_cpu: i32,
    #[allow(dead_code)]
    stack: Box<[u8]>,
}

static TASKS_CELL: crate::sync::Cell<[Option<Task>; MAX_TASKS], crate::sync::SchedLock> =
    crate::sync::Cell::new([
        None, None, None, None, None, None, None, None, None, None, None, None,
        None, None, None, None, None, None, None, None, None, None, None, None,
        None, None, None, None, None, None, None, None,
    ]);

/// Доступ к таблице задач под собственным локом планировщика: он не делится
/// с аллокатором, ФС, сетью и драйверами.
fn sched_locked_with<R>(f: impl FnOnce(&crate::sync::SyncGuard<'_, crate::sync::SchedLock>) -> R) -> R {
    crate::sync::locked_with_kind::<crate::sync::SchedLock, R>(f)
}

/// Индекс текущей задачи этого CPU (NO_TASK — idle).
#[inline]
fn cur_task() -> usize {
    let pc = crate::smp::percpu_ptr(crate::smp::current_cpu());
    unsafe { (*pc).current }
}

const NO_TASK: usize = crate::smp::NO_TASK;

/// Тиков таймера в секунде. Единица всех длительностей в ядре и в программах
/// (`abi_ticks`): паузы, таймауты сети, интервалы init и расчёты uptime.
/// Меняется только здесь и в делителе PIT (interrupts::init_pit) — всё
/// остальное считает от этой константы.
pub const TICKS_PER_SEC: u64 = 1000;

/// Сколько тиков подряд CPU-bound задача держит процессор, прежде чем
/// планировщик отдаст его следующей. Раньше переключение было на каждом
/// тике (1 мс): при перетаскивании окна gfxsrv и wm постоянно дёргали друг
/// друга, а смена CR3/TLB на каждом миллисекунде съедала заметную часть
/// времени. 4 мс сохраняют отзывчивость ввода, но дают рендеру работать
/// крупными непрерывными квантами.
const QUANTUM_TICKS: u32 = 4;

/// Глобальный счётчик тиков таймера (TICKS_PER_SEC раз в секунду).
static TICKS: core::sync::atomic::AtomicU64 = core::sync::atomic::AtomicU64::new(0);

/// Корень адресного пространства загрузки (CR3 при старте). В него
/// возвращается планировщик при переключении на kernel-задачу.
static BOOT_ROOT: core::sync::atomic::AtomicU64 =
    core::sync::atomic::AtomicU64::new(0);

/// Единственный экземпляр Vfs: доступ только под VFS_LOCK.
static VFS: crate::sync::Once<Vfs, VfsLockGuard<'static>> = crate::sync::Once::new();

/// Сериализует доступ к VFS между шеллом, фоновыми задачами и ring3.
pub static VFS_LOCK: VfsLock = VfsLock::named(1, task_rank::VFS, "vfs");

/// Реентерабельный sleepable-лок, привязанный к задаче-владельцу.
///
/// Состояние и владелец живут в ОДНОМ атомике: младшие 32 бита — token
/// владельца (PID + 1; 0 — свободен), старшие 32 — глубина рекурсии. Повторный
/// захват той же задачей лишь увеличивает глубину.
///
/// Кроме взаимного исключения лок проверяет порядок захвата (lockdep) по
/// таблице верхушек стека для каждой задачи: вложенный sleepable-лок должен
/// иметь строго больший ранг, чем уже удержанный.
pub struct TaskLock {
    state: AtomicUsize,
    id: u16,
    rank: u8,
    name: &'static str,
}

const LOCK_OWNER_MASK: usize = 0xFFFF_FFFF;
const LOCK_DEPTH_ONE: usize = 1usize << 32;

/// Верхушка стека удержанных TaskLock'ов для каждого PID: (rank<<8)|id.
static TASK_LOCK_TOP: [AtomicU16; MAX_TASKS] = [
    AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0),
    AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0),
    AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0),
    AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0),
    AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0),
    AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0),
    AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0),
    AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0), AtomicU16::new(0),
];

/// Порядок захвата sleepable-локов: меньший ранг — внешний.
pub mod task_rank {
    pub const VFS: u8 = 10;
    pub const VFS_CWD: u8 = 15;
    pub const DISK: u8 = 20;
    pub const EHCI: u8 = 25;
    pub const USB_CTRL: u8 = 30;
    pub const NET_TX: u8 = 35;
}

impl TaskLock {
    pub const fn new() -> TaskLock {
        TaskLock {
            state: AtomicUsize::new(0),
            id: 0,
            rank: 0,
            name: "task",
        }
    }

    pub const fn named(id: u16, rank: u8, name: &'static str) -> TaskLock {
        TaskLock {
            state: AtomicUsize::new(0),
            id,
            rank,
            name,
        }
    }

    fn current_token() -> usize {
        current_pid() + 1
    }

    fn my_slot() -> usize {
        current_pid().min(MAX_TASKS - 1)
    }

    fn is_violation(&self, prev: u16) -> bool {
        if self.rank == 0 {
            return false;
        }
        if prev == 0 {
            return false;
        }
        let prev_rank = (prev >> 8) as u8;
        let prev_id = prev & 0xFF;
        prev_id != (self.id & 0xFF) && self.rank <= prev_rank
    }

    pub fn try_lock(&self) -> Option<TaskLockGuard<'_>> {
        let me = Self::current_token();
        let pid = Self::my_slot();
        loop {
            let cur = self.state.load(Ordering::Acquire);
            if cur == 0 {
                if self
                    .state
                    .compare_exchange(0, me | LOCK_DEPTH_ONE, Ordering::AcqRel, Ordering::Acquire)
                    .is_ok()
                {
                    let prev = TASK_LOCK_TOP[pid].load(Ordering::Relaxed);
                    #[cfg(debug_assertions)]
                    {
                        if self.is_violation(prev) {
                            crate::sync::lockdep_fail(self.name, self.rank, prev);
                        }
                    }
                    TASK_LOCK_TOP[pid].store(
                        ((self.rank as u16) << 8) | (self.id & 0xFF),
                        Ordering::Relaxed,
                    );
                    return Some(TaskLockGuard {
                        lock: self,
                        me,
                        prev_top: prev,
                        first: true,
                    });
                }
                continue;
            }
            if (cur & LOCK_OWNER_MASK) == me {
                let next = cur.wrapping_add(LOCK_DEPTH_ONE);
                if self
                    .state
                    .compare_exchange(cur, next, Ordering::AcqRel, Ordering::Acquire)
                    .is_ok()
                {
                    return Some(TaskLockGuard {
                        lock: self,
                        me,
                        prev_top: 0,
                        first: false,
                    });
                }
                continue;
            }
            return None;
        }
    }

    /// Освобождает один уровень; true — лок стал полностью свободен.
    fn release(&self, me: usize) -> bool {
        loop {
            let cur = self.state.load(Ordering::Acquire);
            if cur == 0 || (cur & LOCK_OWNER_MASK) != me {
                // Лок уже передан другому владельцу после остановки задачи.
                return false;
            }
            let depth = cur >> 32;
            let next = if depth <= 1 { 0 } else { cur - LOCK_DEPTH_ONE };
            if self
                .state
                .compare_exchange(cur, next, Ordering::AcqRel, Ordering::Acquire)
                .is_ok()
            {
                return depth <= 1;
            }
        }
    }

    /// PID текущего держателя (None — лок свободен).
    pub fn holder(&self) -> Option<usize> {
        let s = self.state.load(Ordering::SeqCst);
        let o = s & LOCK_OWNER_MASK;
        if o == 0 {
            None
        } else {
            Some(o - 1)
        }
    }

    /// Забирает лок у остановленной (quiesced) задачи, атомарно меняя
    /// владельца, поэтому между «отобрать» и «отпустить/восстановить» никто
    /// посторонний не может войти в критическую секцию.
    ///
    /// SAFETY: задача `pid` не выполняется ни на одном CPU, не находится
    /// внутри VFS-транзакции и не имеет DMA-команды в полёте; вызывающий
    /// отвечает за отмену/сброс её операции.
    pub unsafe fn take_over_quiesced(&'static self, pid: usize) -> Option<TaskLockGuard<'static>> {
        let old = pid + 1;
        let me = Self::current_token();
        if old == me || pid >= MAX_TASKS {
            return None;
        }
        loop {
            let cur = self.state.load(Ordering::Acquire);
            if cur == 0 || (cur & LOCK_OWNER_MASK) != old {
                return None;
            }
            if self
                .state
                .compare_exchange(cur, me | LOCK_DEPTH_ONE, Ordering::AcqRel, Ordering::Acquire)
                .is_ok()
            {
                TASK_LOCK_TOP[pid].store(0, Ordering::Relaxed);
                let my = Self::my_slot();
                let prev = TASK_LOCK_TOP[my].load(Ordering::Relaxed);
                TASK_LOCK_TOP[my].store(
                    ((self.rank as u16) << 8) | (self.id & 0xFF),
                    Ordering::Relaxed,
                );
                return Some(TaskLockGuard {
                    lock: self,
                    me,
                    prev_top: prev,
                    first: true,
                });
            }
        }
    }

    /// Освобождает лок остановленной задачи. SAFETY: см. `take_over_quiesced`.
    pub unsafe fn reclaim_quiesced(&'static self, pid: usize) -> bool {
        match self.take_over_quiesced(pid) {
            Some(g) => {
                drop(g);
                true
            }
            None => false,
        }
    }

    /// Захват с уступкой CPU: если лок занят другой задачей, ждём тик (hlt),
    /// а не сжигаем квант. Вызывать только при IF=1; при IF=0 (ранняя
    /// загрузка/паника) крутимся на spin_loop, чтобы не уснуть навсегда.
    pub fn acquire(&'static self) -> TaskLockGuard<'static> {
        loop {
            if let Some(g) = x86_64::instructions::interrupts::without_interrupts(|| self.try_lock()) {
                return g;
            }
            if x86_64::instructions::interrupts::are_enabled() {
                crate::halt::hlt();
            } else {
                core::hint::spin_loop();
            }
        }
    }
}

/// RAII-guard лока: снимает захват при drop, если лок всё ещё принадлежит
/// той же задаче. Живёт на стеке задачи, между задачами не передаётся.
pub struct TaskLockGuard<'a> {
    lock: &'a TaskLock,
    /// Token владельца, под которым лок был взят: по нему идёт CAS при drop.
    me: usize,
    prev_top: u16,
    first: bool,
}

impl Drop for TaskLockGuard<'_> {
    fn drop(&mut self) {
        let freed = self.lock.release(self.me);
        if self.first && freed {
            let slot = TaskLock::my_slot();
            TASK_LOCK_TOP[slot].store(self.prev_top, Ordering::Relaxed);
        }
    }
}

pub type VfsLock = TaskLock;
pub type VfsLockGuard<'a> = TaskLockGuard<'a>;

global_asm!(
    ".global timer_entry",
    ".align 16",
    "timer_entry:",
    "push rax",
    "push rcx",
    "push rdx",
    "push rsi",
    "push rdi",
    "push rbp",
    "push rbx",
    "push r8",
    "push r9",
    "push r10",
    "push r11",
    "push r12",
    "push r13",
    "push r14",
    "push r15",
    // EOI: LAPIC (адрес из TIMER_EOI_ADDR), либо PIC при fallback.
    "mov rax, qword ptr [rip + TIMER_EOI_ADDR]",
    "test rax, rax",
    "jz 1f",
    "mov dword ptr [rax], 0",
    "jmp 2f",
    "1:",
    "mov al, 0x20",
    "out 0x20, al",
    "2:",
    "mov rax, qword ptr gs:[0]",
    "mov [rax], rsp",
    // Выравниваем стек перед вызовом Rust-функции: по SysV на входе в
    // schedule должен быть rsp ≡ 8 (mod 16). CPU при прерывании в том же
    // кольце стек не выравнивает (в отличие от перехода ring3->ring0, где он
    // выравнивает сам), так что после 15 пушей выравнивание произвольное.
    // При opt-level >= 1 компилятор раскладывает локалы по movaps, и без
    // этого schedule падает на первом же кадре.
    //
    // Двигать rsp можно свободно: сохранён он выше, а ниже он всё равно
    // подставляется из rax по возврату schedule.
    "sub rsp, 8",
    "and rsp, -16",
    "mov edi, 1",
    "call schedule",
    "mov rsp, rax",
    "mov rbx, rsp",
    "and rsp, -16",
    "call sched_unlock",
    "mov rsp, rbx",
    "pop r15",
    "pop r14",
    "pop r13",
    "pop r12",
    "pop r11",
    "pop r10",
    "pop r9",
    "pop r8",
    "pop rbx",
    "pop rbp",
    "pop rdi",
    "pop rsi",
    "pop rdx",
    "pop rcx",
    "pop rax",
    "iretq",
);

extern "C" {
    fn timer_entry();
}

pub fn timer_entry_addr() -> u64 {
    let f: unsafe extern "C" fn() = timer_entry;
    f as usize as u64
}

/// Готовит idle-контекст CPU: отдельный стек и начальный iretq-кадр,
/// возвращающийся в `idle_start`. Нужен и BSP, и каждому AP.
pub fn init_idle_context(cpu: usize) {
    let pc = crate::smp::percpu_ptr(cpu);
    unsafe {
        (*pc).current = NO_TASK;
        (*pc).slice_ticks = 0;
        let base = core::ptr::addr_of_mut!((*pc).idle_stack) as *mut u8 as usize;
        let top = base + core::mem::size_of_val(&(*pc).idle_stack);
        let entry_rsp = ((top & !0xF) - 8) as usize;
        let saved_rsp = entry_rsp - CONTEXT_SIZE;
        let p = saved_rsp as *mut u64;
        for k in 0..15 {
            p.add(k).write(0);
        }
        p.add(15).write(idle_start as usize as u64);
        p.add(16).write(KERNEL_CS as u64);
        p.add(17).write(0x202u64);
        p.add(18).write(entry_rsp as u64);
        p.add(19).write(KERNEL_DS as u64);
        (*pc).idle_rsp = saved_rsp as u64;
        (*pc).current_save_slot = core::ptr::addr_of_mut!((*pc).idle_rsp) as u64;
    }
}

extern "C" fn idle_start() -> ! {
    loop {
        crate::halt::hlt();
    }
}

/// Инициализация: создаёт задачу 0 (shell) и привязывает VFS.
pub fn init() {
    for cpu in 0..crate::smp::MAX_CPUS {
        init_idle_context(cpu);
    }
    let name = String::from("shell");
    let stack = vec![0u8; STACK_SIZE].into_boxed_slice();
    let kernel_stack_top = stack.as_ptr() as usize + STACK_SIZE;
    sched_locked_with(|__g| unsafe {
        let tasks = TASKS_CELL.get(__g);
        BOOT_ROOT.store(
            x86_64::registers::control::Cr3::read().0.start_address().as_u64(),
            Ordering::SeqCst,
        );
        tasks[0] = Some(Task {
            name,
            state: TaskState::Running,
            ticks: 0,
            last_tick: 0,
            saved_rsp: 0,
            kernel_stack_top,
            cr3: 0,
            space: None,
            wake_tick: 0,
            suspended: false,
            uid: crate::user::ROOT_UID,
            exit_code: 0,
            exit_row: -1,
            exit_col: 0,
            tty: crate::tty::TTY_NONE,
            parent: 0,
            denied: false,
            vfs_op: 0,
            on_cpu: 0,
            stack,
        });
        let cpu = crate::smp::current_cpu();
        let pc = crate::smp::percpu_ptr(cpu);
        (*pc).current = 0;
        let t: &mut Task = tasks[0].as_mut().unwrap();
        (*pc).current_save_slot = core::ptr::addr_of_mut!(t.saved_rsp) as *mut usize as u64;
        (*pc).syscall_kstack = kernel_stack_top as u64;
        (*pc).slice_ticks = 0;
    });
}

/// Передаёт единственный экземпляр Vfs ядру (вызывается до включения таймера).
pub fn set_vfs(vfs: Vfs) {
    crate::vfs::init_cwd_view(vfs.pwd());
    let _ = VFS.init(vfs);
}

pub fn ticks() -> u64 {
    TICKS.load(Ordering::SeqCst)
}

/// Готова ли файловая система к работе (до монтирования Vfs ещё нет).
pub fn vfs_ready() -> bool {
    VFS.is_ready()
}

/// Сбрасывает/выставляет флаг отказа по правам текущей задачи.
pub fn set_denied(flag: bool) {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        if let Some(t) = tasks
            .get_mut(cur_task())
            .and_then(|t| t.as_mut())
        {
            t.denied = flag;
        }
    });
}

/// Отказала ли последняя VFS-операция текущей задачи по правам.
pub fn is_denied() -> bool {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        tasks
            .get(cur_task())
            .and_then(|t| t.as_ref())
            .map(|t| t.denied)
            .unwrap_or(false)
    })
}

/// PID текущей (выполняющейся) задачи. Для диагностики (print в задачах).
/// uid текущей задачи: она же работает с файлами от этого пользователя.
pub fn current_uid() -> u16 {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        tasks.get(cur_task())
            .and_then(|t| t.as_ref())
            .map(|t| t.uid)
            .unwrap_or(crate::user::ROOT_UID)
    })
}

/// Меняет uid текущей задачи. Вызывается только ядром: после успешной
/// проверки пароля (`sys_auth`) и при входе в систему. Из ring 3 напрямую
/// недостижимо - отдельного setuid в ABI нет намеренно.
pub fn set_current_uid(uid: u16) {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        if let Some(t) = tasks
            .get_mut(cur_task())
            .and_then(|t| t.as_mut())
        {
            t.uid = uid;
        }
    });
}

/// Меняет uid уже созданной задачи. Нужен рабочим столам: их шеллы
/// спавнятся после входа и должны работать от того же пользователя, что и
/// основной, а не от root.
pub fn set_uid(pid: usize, uid: u16) -> bool {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        match tasks.get_mut(pid).and_then(|t| t.as_mut()) {
            Some(t) => {
                t.uid = uid;
                true
            }
            None => false,
        }
    })
}

/// Ждёт завершения задачи pid без опроса горячих клавиш: вызывается из
/// системного вызова, где Ctrl+C должен доставать того, кто ждёт (сам sudouser),
/// а не запущенного им ребёнка.
pub fn wait_for(pid: usize) {
    loop {
        let done = sched_locked_with(|__g| {
            let tasks = TASKS_CELL.get(__g);
            match tasks.get(pid).and_then(|t| t.as_ref()) {
                None => true,
                Some(t) => t.state == TaskState::Finished,
            }
        });
        if done {
            return;
        }
        let target = TICKS.load(Ordering::SeqCst) + 1;
        block_until_tick(target);
        while TICKS.load(Ordering::SeqCst) < target {
            crate::halt::hlt();
        }
    }
}

pub fn current_pid() -> usize {
    let c = cur_task();
    if c == NO_TASK { 0 } else { c }
}

pub fn current_tty() -> u16 {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        let cur = cur_task();
        tasks.get(cur)
            .and_then(|t| t.as_ref())
            .map_or(crate::tty::TTY_NONE, |t| t.tty)
    })
}

pub fn current_tty_opt() -> Option<u16> {
    let t = current_tty();
    if t == crate::tty::TTY_NONE { None } else { Some(t) }
}

pub fn task_tty(pid: usize) -> u16 {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        tasks.get(pid)
            .and_then(|t| t.as_ref())
            .map_or(crate::tty::TTY_NONE, |t| t.tty)
    })
}

pub fn set_task_tty(pid: usize, tty: u16) -> bool {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        match tasks.get_mut(pid).and_then(|t| t.as_mut()) {
            Some(t) => {
                t.tty = tty;
                true
            }
            None => false,
        }
    })
}

/// Число активных задач (для sysinfo/meminfo).
pub fn task_count() -> usize {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g); tasks.iter().filter(|s| s.is_some()).count() })
}

/// Сколько задач готово к запуску (размер очереди готовых, как load average
/// в Linux). Считаем все, кроме текущей: она уже выполняется.
pub fn ready_count() -> usize {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        let cur = cur_task();
        tasks
            .iter()
            .enumerate()
            .filter(|(i, s)| *i != cur && s.as_ref().map_or(false, |t| t.state == TaskState::Ready))
            .count()
    })
}

/// Захват VFS_LOCK с уступкой CPU и поддержкой рекурсии.
fn vfs_lock_yield() -> VfsLockGuard<'static> {
    VFS_LOCK.acquire()
}

pub fn vfs_lock() -> VfsLockGuard<'static> {
    vfs_lock_yield()
}

/// Одна попытка захвата VFS_LOCK без ожидания. None — лок занят. Нужен там,
/// где ждать нельзя: append_history в шелле — если фоновая задача держит лок
/// (зависла/убита), шелл обязан остаться отзывчивым, чтобы её можно было
/// `kill`'нуть (CRITICAL-3).
pub fn try_vfs_lock() -> Option<VfsLockGuard<'static>> {
    x86_64::instructions::interrupts::without_interrupts(|| VFS_LOCK.try_lock())
}

/// Отмечает, что текущая задача находится внутри with_vfs. Пока счётчик
/// больше нуля, kill/pause ждут завершения операции, а не вырывают лок.
struct VfsOpGuard;

impl VfsOpGuard {
    fn new() -> Self {
        sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
            let cur = cur_task();
            if let Some(t) = tasks.get_mut(cur).and_then(|t| t.as_mut()) {
                t.vfs_op = t.vfs_op.saturating_add(1);
            }
        });
        VfsOpGuard
    }
}

impl Drop for VfsOpGuard {
    fn drop(&mut self) {
        sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
            let cur = cur_task();
            if let Some(t) = tasks.get_mut(cur).and_then(|t| t.as_mut()) {
                t.vfs_op = t.vfs_op.saturating_sub(1);
            }
        });
    }
}

/// Быстрый pwd без VFS_LOCK: читает отдельную копию cwd, которую не блокирует
/// долгая дисковая операция (нужен шеллу и UI даже при занятом VFS).
pub fn vfs_pwd() -> Option<alloc::string::String> {
    if vfs_ready() {
        crate::vfs::cwd_view()
    } else {
        None
    }
}

/// Смена cwd без VFS_LOCK. Операция VFS, уже идущая в этот момент, работает
/// со своим снимком cwd и не ломается; следующий with_vfs подхватит новый путь.
pub fn vfs_set_cwd(path: &str) {
    if vfs_ready() {
        crate::vfs::store_cwd_view(path);
    }
}

/// Выполняет `f` с доступом к VFS (внутри реентерабельного лока).
pub fn with_vfs<R>(f: impl FnOnce(&mut Vfs) -> R) -> R {
    let g = vfs_lock_yield();
    let first = g.first;
    let _op = VfsOpGuard::new();
    let vfs = VFS.get(&g).expect("VFS is not initialized");
    if first {
        vfs.refresh_cwd();
    }
    f(vfs)
}

/// Ждёт, пока задача закончит текущую VFS-операцию (если была вытеснена
/// внутри with_vfs). Вызывается до kill/pause без удержания FreezeGuard.
fn wait_vfs_op_done(pid: usize) {
    if pid == 0 || pid >= MAX_TASKS || pid == cur_task() {
        return;
    }
    if !x86_64::instructions::interrupts::are_enabled() {
        return;
    }
    loop {
        let busy = sched_locked_with(|__g| {
            let tasks = TASKS_CELL.get(__g);
            tasks
                .get(pid)
                .and_then(|t| t.as_ref())
                .map_or(false, |t| {
                    t.vfs_op > 0 && !t.suspended && t.state != TaskState::Finished
                })
        });
        if !busy {
            return;
        }
        crate::halt::hlt();
    }
}

/// Запускает фоновую задачу. Возвращает PID или None (нет свободных слотов).
///
/// Внимание: аллокации выполняются при включённых прерываниях (иначе дедлок
/// с аллокатором, если фоновая задача была вытеснена посреди аллокации).
pub fn spawn(name: &str, entry: Box<dyn FnOnce()>) -> Option<usize> {
    spawn_flagged(name, entry, false)
}

/// Как `spawn`, но задача сразу приостановлена: в ротацию не попадает, пока
/// не вызовут `resume`. Нужно рабочим столам — их шеллы стартуют незаметно,
/// иначе первый же из них напечатал бы пригла поверх активного экрана.
pub fn spawn_suspended(name: &str, entry: Box<dyn FnOnce()>) -> Option<usize> {
    spawn_flagged(name, entry, true)
}

/// Запускает kernel-задачу с явно привязанным TTY (шелл-сессия терминала).
pub fn spawn_kernel_with_tty(
    name: &str,
    uid: u16,
    tty: u16,
    entry: Box<dyn FnOnce()>,
) -> Option<usize> {
    // Создаём приостановленной и настраиваем uid/tty до того, как задача
    // станет видна планировщику на другом CPU.
    let pid = spawn_flagged(name, entry, true)?;
    set_uid(pid, uid);
    set_task_tty(pid, tty);
    resume(pid);
    Some(pid)
}

fn spawn_flagged(name: &str, entry: Box<dyn FnOnce()>, suspended: bool) -> Option<usize> {
    // Создание задачи атомарно против тиков: гонки спавна с вытеснением
    // приводили к порче контекстов (см. bigtodo, zero-writer).
    let _f = FreezeGuard::new();
    spawn_inner(name, entry, suspended)
}

fn spawn_inner(name: &str, entry: Box<dyn FnOnce()>, suspended: bool) -> Option<usize> {
    let (parent, tty) = sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        let cur = cur_task();
        tasks.get(cur)
            .and_then(|t| t.as_ref())
            .map_or((0, crate::tty::TTY_NONE), |t| (cur, t.tty))
    });
    let idx = sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        (1..MAX_TASKS).find(|&i| tasks[i].is_none())
    })?;

    let name_owned = String::from(name);
    let mut stack = vec![0u8; STACK_SIZE].into_boxed_slice();
    // Яд-маркер 0xBE: если к первому переключению в стеке появятся НУЛИ
    // там, где должен быть яд или контекст - память затёрта чужой записью.
    stack.fill(0xBE);
    let kernel_stack_top = stack.as_ptr() as usize + STACK_SIZE;
    let raw_entry = Box::into_raw(Box::new(TaskClosure(Some(entry)))) as usize;

    {
        let base = stack.as_mut_ptr() as usize;
        let top = base + STACK_SIZE;
        // Входной rsp задачи обязан быть ≡ 8 (mod 16): task_start - обычная
        // extern "C" функция, а значит получает стек ровно таким, каким его
        // оставил бы `call` (8 mod 16 после возврата адреса). Раньше здесь
        // писался просто `top`, а он кратен 16 - задача стартовала со стеком,
        // смещённым на 8 байт от того, о котором компилятор думает. При
        // opt-level = 0 это не проявлялось, при opt-level >= 1 компилятор
        // начинает класть локалы через movaps/movdqa, и они падают на
        // невыровненном стеке: задача (первой была композитор) уходит в
        // мусорный адрес, система виснет. Подробности - в docs/abi.md.
        let entry_rsp = ((top & !0xF) - 8) as usize;
        let saved_rsp = entry_rsp - CONTEXT_SIZE;
        let p = saved_rsp as *mut u64;
        // Регистры (порядок pop в asm): r15..rax, rdi на позиции 10.
        for k in 0..15 {
            unsafe { p.add(k).write(0); }
        }
        unsafe {
            p.add(10).write(raw_entry as u64);        // rdi = TaskClosure*
            p.add(15).write(task_start as usize as u64); // rip
            p.add(16).write(KERNEL_CS as u64);        // cs
            p.add(17).write(0x202u64);                // rflags: IF=1
            p.add(18).write(entry_rsp as u64);        // rsp
            p.add(19).write(KERNEL_DS as u64);        // ss
        }
        debug_assert!(saved_rsp >= base);
        let _ = base;
    }

    let task = Task {
        name: name_owned,
        state: TaskState::Ready,
        ticks: 0,
        last_tick: TICKS.load(Ordering::SeqCst),
        // Тот же кадр, что собран выше: entry_rsp - CONTEXT_SIZE.
        saved_rsp: ((stack.as_ptr() as usize + STACK_SIZE) & !0xF) - 8 - CONTEXT_SIZE,
        kernel_stack_top,
        cr3: 0,
        space: None,
        wake_tick: 0,
        suspended,
        uid: crate::user::ROOT_UID,
        exit_code: 0,
        exit_row: -1,
        exit_col: 0,
        tty,
        parent,
        denied: false,
        vfs_op: 0,
        on_cpu: -1,
        stack,
    };

    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        if tasks[idx].is_some() {
            return None;
        }
        tasks[idx] = Some(task);
        Some(idx)
    })
}

/// Запускает .bin/ELF-программу в ring 3 (user mode) в собственном адресном
/// пространстве `space`. Первый вызов — `entry_rip` (для ELF это e_entry,
/// для legacy .bin — paging::USER_START), стек — `user_rsp`. При входе
/// rdi/rsi/rdx получают `rdi_val`/`rsi_val`/`rdx_val`: ELF-путь передаёт
/// argc/&argv/vga_offset, legacy-путь — vga_offset/0/0.
#[allow(clippy::too_many_arguments)]
pub fn spawn_user(
    name: &str,
    space: AddressSpace,
    entry_rip: u64,
    user_rsp: u64,
    rdi_val: u64,
    rsi_val: u64,
    rdx_val: u64,
    uid: u16,
) -> Option<usize> {
    let pid = spawn_user_with_tty(
        name, space, entry_rip, user_rsp, rdi_val, rsi_val, rdx_val, uid, None,
    )?;
    resume(pid);
    Some(pid)
}

#[allow(clippy::too_many_arguments)]
pub fn spawn_user_with_tty(
    name: &str,
    space: AddressSpace,
    entry_rip: u64,
    user_rsp: u64,
    rdi_val: u64,
    rsi_val: u64,
    rdx_val: u64,
    uid: u16,
    tty_override: Option<u16>,
) -> Option<usize> {
    let _f = FreezeGuard::new();
    spawn_user_inner(
        name, space, entry_rip, user_rsp, rdi_val, rsi_val, rdx_val, uid, tty_override,
    )
}

fn spawn_user_inner(
    name: &str,
    space: AddressSpace,
    entry_rip: u64,
    user_rsp: u64,
    rdi_val: u64,
    rsi_val: u64,
    rdx_val: u64,
    uid: u16,
    tty_override: Option<u16>,
) -> Option<usize> {
    let (parent, inherited_tty) = sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        let cur = cur_task();
        tasks.get(cur)
            .and_then(|t| t.as_ref())
            .map_or((0, crate::tty::TTY_NONE), |t| (cur, t.tty))
    });
    let tty = tty_override.unwrap_or(inherited_tty);
    let idx = sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        (1..MAX_TASKS).find(|&i| tasks[i].is_none())
    })?;

    let name_owned = String::from(name);
    let root = space.root_frame().start_address().as_u64();
    let mut stack = vec![0u8; STACK_SIZE].into_boxed_slice();
    // Яд-маркер 0xBE (см. spawn_inner).
    stack.fill(0xBE);
    let kernel_stack_top = stack.as_ptr() as usize + STACK_SIZE;

    {
        let base = stack.as_mut_ptr() as usize;
        let top = base + STACK_SIZE;
        // Тот же кадр, что и в Task::saved_rsp ниже: смещение на 8 байт
        // обязано совпадать, иначе планировщик восстановит контекст не с
        // того адреса, куда его записали (rip читается как 0 -> ZERO-WRITER).
        let saved_rsp = ((top & !0xF) - 8) - CONTEXT_SIZE;
        let p = saved_rsp as *mut u64;
        for k in 0..15 {
            unsafe { p.add(k).write(0); }
        }
        unsafe {
            p.add(10).write(rdi_val);             // rdi = argc | vga_offset
            p.add(11).write(rsi_val);             // rsi = &argv[0] | 0
            p.add(12).write(rdx_val);             // rdx = vga_offset | 0
            p.add(15).write(entry_rip);           // rip = e_entry | USER_START
            p.add(16).write(USER_CS as u64);      // cs (ring 3)
            p.add(17).write(USER_RFLAGS);         // rflags: IF=1, IOPL=0
            p.add(18).write(user_rsp);            // rsp: setup_user_stack вернул
                                                  // rsp, указывающий на слот
                                                  // exit-стаба (ret из _start
                                                  // уходит туда)
            p.add(19).write(USER_DS as u64);      // ss (ring 3)
        }
        debug_assert!(saved_rsp >= base);
        crate::vga::serial_write_atomic("[spawn-frame] rsp=");
        crate::vga::serial_u64(saved_rsp as u64);
        crate::vga::serial_write_atomic(" name=");
        for &c in name.as_bytes().iter().take(8) { crate::vga::serial_putchar(c); }
        crate::vga::serial_write_atomic("\n");
        let _ = base;
    }

    let mut task = Task {
        name: name_owned,
        state: TaskState::Ready,
        ticks: 0,
        last_tick: TICKS.load(Ordering::SeqCst),
        // Кадр собран выше: ((top & !0xF) - 8) - CONTEXT_SIZE.
        saved_rsp: ((stack.as_ptr() as usize + STACK_SIZE) & !0xF) - 8 - CONTEXT_SIZE,
        kernel_stack_top,
        cr3: root,
        space: Some(space),
        wake_tick: 0,
        // Новая user-задача стартует приостановленной: вызывающий (exec)
        // успевает привязать vgabridge и решить, запускать ли её вообще,
        // и только потом вызывает resume(). Иначе другой CPU мог бы забрать
        // задачу до bind.
        suspended: true,
        uid,
        exit_code: 0,
        exit_row: -1,
        exit_col: 0,
        tty,
        parent,
        denied: false,
        vfs_op: 0,
        on_cpu: -1,
        stack,
    };

    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        if tasks[idx].is_some() {
            if let Some(mut s) = task.space.take() {
                crate::paging::destroy_address_space(&mut s);
            }
            return None;
        }
        tasks[idx] = Some(task);
        Some(idx)
    })
}

/// Свободен ли слот для новой задачи (до создания адресного пространства).
pub fn slot_free() -> bool {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        (1..MAX_TASKS).any(|i| tasks[i].is_none())
    })
}

/// Убивает задачу и освобождает её слот: задача исчезает из `ps`.
///
/// Задачу нельзя убить, пока она выполняется (текущий слот) — команда kill
/// приходит только из шелла (задача 0), поэтому убиваемая задача всегда либо
/// Ready, либо Finished и после удаления просто никогда не планируется.
/// Стек и адресное пространство освобождаются вне критической секции, чтобы
/// не дедлокнуть аллокатор, если другая задача была вытеснена посреди
/// аллокации.
/// Ждёт, пока задача не выполняется ни на одном CPU. Задача к этому моменту
/// уже помечена Blocked/suspended или Finished, поэтому планировщик её не
/// выберет. Пока on_cpu >= 0, стек/CR3 ещё могут быть в работе.
fn wait_off_cpu(pid: usize) {
    if pid == 0 || pid >= MAX_TASKS {
        return;
    }
    loop {
        let on = sched_locked_with(|__g| {
            let tasks = TASKS_CELL.get(__g);
            tasks
                .get(pid)
                .and_then(|t| t.as_ref())
                .map_or(false, |t| t.on_cpu >= 0)
        });
        if !on {
            return;
        }
        if cur_task() == pid {
            return;
        }
        crate::halt::hlt();
    }
}

/// Возвращает системе device TaskLock'и, которые могла удержать остановленная
/// задача, затем освобождает DISK_LOCK с восстановлением контроллера. Порядок
/// inner -> outer соответствует иерархии task_rank.
fn reclaim_device_locks(pid: usize) {
    unsafe {
        if crate::net::reclaim_lock(pid) {
            crate::vga::serial_write_atomic("[sched] reclaimed NET_TX from stopped task\n");
        }
        if crate::usb::reclaim_lock(pid) {
            crate::vga::serial_write_atomic("[sched] reclaimed USB_CTRL from stopped task\n");
        }
        if crate::ehci::reclaim_lock(pid) {
            crate::vga::serial_write_atomic("[sched] reclaimed EHCI from stopped task\n");
        }
    }
    crate::blockdev::force_release(pid);
}

pub fn kill(pid: usize) -> bool {
    if pid == 0 || pid >= MAX_TASKS || pid == cur_task() {
        crate::vga::serial_write_atomic("[kill] refusing self-kill pid=");
        crate::vga::serial_u64(pid as u64);
        crate::vga::serial_write_atomic("\n");
        return false;
    }
    // Если жертва вытеснена посреди with_vfs, даём ей закончить операцию:
    // рвать транзакцию WAL/мутацию inode-кэша нельзя.
    wait_vfs_op_done(pid);
    let _f = FreezeGuard::new();
    // Останавливаем выбор жертвы планировщиком, затем ждём, пока её CPU
    // переключится на другую задачу (стек/CR3/PCI-операции уже не в работе).
    let marked = sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        match tasks.get_mut(pid).and_then(|t| t.as_mut()) {
            Some(t) => {
                t.suspended = true;
                t.state = TaskState::Blocked;
                t.wake_tick = 0;
                true
            }
            None => false,
        }
    });
    if !marked {
        return false;
    }
    wait_off_cpu(pid);
    reclaim_device_locks(pid);
    if unsafe { VFS_LOCK.reclaim_quiesced(pid) } {
        crate::vga::serial_write_atomic("[kill] VFS_LOCK held by stopped target; reclaimed\n");
    }
    let removed = sched_locked_with(|__g| TASKS_CELL.get(__g)[pid].take());
    let existed = removed.is_some();
    if existed {
        TASK_LOCK_TOP[pid].store(0, Ordering::Relaxed);
    }
    if existed {
        crate::fd::clear(pid);
        crate::audio::stream_clear(pid);
    }
    if let Some(mut t) = removed {
        if let Some(mut space) = t.space.take() {
            crate::paging::destroy_address_space(&mut space);
        }
    }
    if existed {
        crate::tty::on_task_exit(pid);
    }
    existed
}

/// Забирает завершившуюся задачу у планировщика: освобождает kernel-стек и
/// адресное пространство. Вызывается шеллом после `wait_for`.
/// Возвращает true, если слот задача действительно занимала.
pub fn reap(pid: usize) -> bool {
    if pid == 0 || pid >= MAX_TASKS {
        return false;
    }
    let _f = FreezeGuard::new();
    wait_off_cpu(pid);
    crate::net::close_sockets_of(pid);
    reclaim_device_locks(pid);
    if unsafe { VFS_LOCK.reclaim_quiesced(pid) } {
        crate::vga::serial_write_atomic("[reap] VFS_LOCK held by stopped task; reclaimed\n");
    }
    let removed = sched_locked_with(|__g| TASKS_CELL.get(__g)[pid].take());
    let existed = removed.is_some();
    if existed {
        TASK_LOCK_TOP[pid].store(0, Ordering::Relaxed);
    }
    if existed {
        crate::fd::clear(pid);
        crate::audio::stream_clear(pid);
    }
    if let Some(mut t) = removed {
        if let Some(mut space) = t.space.take() {
            crate::paging::destroy_address_space(&mut space);
        }
    }
    if existed {
        crate::tty::on_task_exit(pid);
    }
    existed
}

/// Код возврата завершившейся задачи. None — слот уже освобождён (reap/kill).
pub fn exit_code_of(pid: usize) -> Option<i32> {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        tasks.get(pid)
            .and_then(|t| t.as_ref())
            .filter(|t| t.state == TaskState::Finished)
            .map(|t| t.exit_code)
    })
}

/// (код возврата, строка курсора, колонка) задачи — до её reap.
pub fn exit_status_of(pid: usize) -> Option<(i32, i32, i32)> {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        tasks.get(pid).and_then(|t| t.as_ref()).map(|t| {
            (t.exit_code, t.exit_row, t.exit_col)
        })
    })
}

/// Сохраняет код возврата/позицию курсора текущей задачи перед Finished.
pub fn set_current_exit_status(code: i32, row: i32, col: i32) {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        let cur = cur_task();
        if let Some(t) = tasks.get_mut(cur).and_then(|t| t.as_mut()) {
            t.exit_code = code;
            t.exit_row = row;
            t.exit_col = col;
        }
    });
}

/// Совместимость: только код возврата.
pub fn set_current_exit_code(code: i32) {
    let (row, col) = sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        let cur = cur_task();
        tasks.get(cur).and_then(|t| t.as_ref())
            .map_or((-1, 0), |t| (t.exit_row, t.exit_col))
    });
    set_current_exit_status(code, row, col);
}

/// Жива ли задача (не Finished и слот не освобождён).
pub fn task_alive(pid: usize) -> bool {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        tasks.get(pid)
            .and_then(|t| t.as_ref())
            .map_or(false, |t| t.state != TaskState::Finished)
    })
}

/// Блокирует шелл до завершения foreground-задачи `pid`, отдавая CPU программе.
///
/// Каждый проход зовёт `poll(pid)`: вернул true — задача убивается, ожидание
/// заканчивается. Возвращает true, если ожидание прервано, false — если
/// программа завершилась сама.
///
/// Ждать приходится не «до упора», а по тику: шелл, ушедший в Blocked до конца
/// программы, планировщиком больше не запускается, и `poll` (а с ним Ctrl+C) не
/// выполнился бы никогда. 100 пробуждений в секунду — ровно столько же, сколько
/// обычных preempt-переключений.
///
/// Прерываемость нужна шеллу: пока программа работает, шеллу некуда деться,
/// а нажать Ctrl+C может быть нужно именно сейчас — snake/web/vita сами
/// Ctrl+C не понимают.
pub fn wait_for_polled(pid: usize, poll: fn(usize) -> bool) -> bool {
    let mut interrupted = false;
    loop {
        let done = sched_locked_with(|__g| {
            let tasks = TASKS_CELL.get(__g);
            match tasks.get(pid).and_then(|t| t.as_ref()) {
                None => true,
                Some(t) => t.state == TaskState::Finished,
            }
        });
        if done {
            break;
        }
        if poll(pid) {
            kill(pid);
            interrupted = true;
            break;
        }
        // Ждём следующего тика, но остаёмся в ротации: задача, ушедшая в
        // Blocked до конца программы, планировщиком больше не запускается —
        // и poll (а с ним Ctrl+C) не выполнился бы никогда. Поэтому
        // засыпаем на 10 мс (прежние 100 пробуждений в секунду при PIT
        // 100 Гц) и просыпаемся: чаще шеллу незачем, а каждое пробуждение —
        // это syscall и запуск poll.
        let target = TICKS.load(Ordering::SeqCst) + TICKS_PER_SEC / 100;
        block_until_tick(target);
        while TICKS.load(Ordering::SeqCst) < target {
            crate::halt::hlt();
        }
    }
    interrupted
}

/// Приостанавливает задачу: она исключается из ротации до `resume`.
/// Состояние (Running/Ready/Blocked) не трогаем — задача просто перестаёт
/// получать кванты CPU, но остаётся на своём месте стека и в своём адресном
/// пространстве.
///
/// Если задача вытеснена внутри with_vfs, pause сначала ждёт завершения
/// операции. Если же она держит VFS_LOCK напрямую и не отпустит его сама,
/// лок (и дисковый) снимается принудительно, иначе другие шеллы зависли бы
/// в ожидании лока. При `resume` старый guard окажется no-op: CAS не сойдётся,
/// если лок к тому моменту уже заняли другие (см. `TaskLock::release`).
pub fn pause(pid: usize) -> bool {
    wait_vfs_op_done(pid);
    let ok = sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        match tasks.get_mut(pid).and_then(|t| t.as_mut()) {
            Some(t) => {
                t.suspended = true;
                true
            }
            None => false,
        }
    });
    if !ok {
        return false;
    }
    if pid != cur_task() {
        wait_off_cpu(pid);
        reclaim_device_locks(pid);
        if unsafe { VFS_LOCK.reclaim_quiesced(pid) } {
            crate::vga::serial_write_atomic("[pause] VFS_LOCK held by stopped target; reclaimed\n");
        }
    }
    true
}

/// Возобновляет приостановленную задачу. Задача, замороженная в Running
/// (её состояние не успело превратиться в Ready, потому что вытеснения не
/// было), возвращается в ротацию. Спящая с wake_tick == 0 — тоже: шелл
/// рабочего стола после `pause` лежит именно в таком состоянии.
pub fn resume(pid: usize) -> bool {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        match tasks.get_mut(pid).and_then(|t| t.as_mut()) {
            Some(t) => {
                t.suspended = false;
                if (t.state == TaskState::Running || t.state == TaskState::Blocked)
                    && t.wake_tick == 0
                {
                    t.state = TaskState::Ready;
                }
                true
            }
            None => false,
        }
    })
}

/// Есть ли кроме текущей задачи хоть одна, готовая к работе прямо сейчас.
///
/// Нужен syscall-пути сна: если такая задача есть, `hlt()` перед
/// переключением не нужен — CPU уходит другому сразу, а не ждёт ближайшего
/// прерывания таймера. Без этой проверки каждое `abi_sleep` держало
/// процессор впрок и откладывало все события — включая мышь и клавиатуру —
/// до следующего тика.
pub fn others_ready() -> bool {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        let cur = cur_task();
        for i in 0..MAX_TASKS {
            if i == cur {
                continue;
            }
            if let Some(t) = tasks[i].as_ref() {
                if t.state == TaskState::Ready && !t.suspended && t.on_cpu < 0 {
                    return true;
                }
            }
        }
        false
    })
}

/// Помечает текущую задачу Blocked до тика `target`; планировщик переведёт её
/// в Ready, когда `ticks >= target`. Сама задача при этом не спит (не делает
/// hlt) — она просто уходит с ротации до указанного момента, поэтому спящие
/// фоновые задачи не съедают кванты round-robin и не замедляют шелл.
///
/// Вызывается и из syscall-пути (SYS_HLT/SYS_SLEEP), где дальше идёт
/// переключение через `schedule`, и из `sleep_until` (kernel-задачи).
pub fn block_until_tick(target: u64) {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        let cur = cur_task();
        if let Some(t) = tasks.get_mut(cur).and_then(|t| t.as_mut()) {
            if t.state == TaskState::Running {
                t.state = TaskState::Blocked;
            }
            t.wake_tick = target;
        }
    });
}

/// Блокирующий сон до тика `target` для kernel-задач (демоны, супервизор,
/// воркеры). Пока задача ждёт, она не в ротации: если ничего больше нет Ready,
/// планировщик вернётся к ней (fallback) и она пере-заблокируется на hlt.
pub fn sleep_until(target: u64) {
    while crate::scheduler::ticks() < target {
        block_until_tick(target);
        crate::halt::hlt();
    }
}

/// Отмечает текущую задачу завершённой и будит шелл, если он ждёт именно её.
/// Вызывается из диспетчера `exit()` и из обработчика user-исключений.
/// Дальше asm (`syscall`/фолт-путь) переключается на следующую задачу.
pub fn exit_current() {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        let cur = cur_task();
        if let Some(t) = tasks.get_mut(cur).and_then(|t| t.as_mut()) {
            if t.state != TaskState::Finished {
                t.state = TaskState::Finished;
            }
        }
    });
}

/// Завершение user-задачи из-за исключения (ring 3). Не возвращается:
/// помечает задачу завершённой, будит шелл и через `schedule` iretq'ом
/// переключается на следующую задачу (аналогично пути switch_away в syscall).
pub fn user_fault_exit() -> ! {
    crate::tty::on_task_exit(current_pid());
    exit_current();
    unsafe {
        core::arch::asm!(
            "mov rax, qword ptr gs:[0]",
            "mov [rax], rsp",
            "sub rsp, 8",
            "and rsp, -16",
            "xor edi, edi",
            "call schedule",
            "mov rsp, rax",
            "mov rbx, rsp",
            "and rsp, -16",
            "call sched_unlock",
            "mov rsp, rbx",
            "pop r15",
            "pop r14",
            "pop r13",
            "pop r12",
            "pop r11",
            "pop r10",
            "pop r9",
            "pop r8",
            "pop rbx",
            "pop rbp",
            "pop rdi",
            "pop rsi",
            "pop rdx",
            "pop rcx",
            "pop rax",
            "iretq",
            options(noreturn)
        );
    }
}

pub struct ProcInfo {
    pub pid: usize,
    pub name: [u8; 32],
    pub state: &'static str,
    /// Приостановлена ли задача (`pause`) — у неактивных рабочих столов.
    pub suspended: bool,
    pub ticks: u64,
    /// uid, от имени которого задача работает с файлами.
    pub uid: u16,
}

/// Заполняет `out` информацией о задачах для команды `ps`.
/// Внутри критической секции не аллоцирует (out резервируется заранее).
pub fn list(out: &mut Vec<ProcInfo>) {
    out.reserve(MAX_TASKS);
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        out.clear();
        for i in 0..MAX_TASKS {
            if let Some(t) = tasks[i].as_ref() {
                let mut name = [0u8; 32];
                let b = t.name.as_bytes();
                let n = b.len().min(31);
                name[..n].copy_from_slice(&b[..n]);
                out.push(ProcInfo {
                    pid: i,
                    name,
                    state: state_str(t.state),
                    suspended: t.suspended,
                    ticks: t.ticks,
                    uid: t.uid,
                });
            }
        }
    });
}

/// Текущее состояние задачи по PID (для init-супервизора). Не аллоцирует.
/// None — задача отсутствует (убита или не существовала).
pub fn task_state(pid: usize) -> Option<TaskState> {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        tasks.get(pid).and_then(|t| t.as_ref()).map(|t| t.state)
    })
}

/// uid задачи по PID. Не аллоцирует. None — задача отсутствует.
pub fn task_uid(pid: usize) -> Option<u16> {
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        tasks.get(pid).and_then(|t| t.as_ref()).map(|t| t.uid)
    })
}

/// Мутирует адресное пространство текущей задачи (SYS_MMAP/SYS_MUNMAP).
/// Никакая другая задача это пространство не трогает, поэтому достаточно
/// взять ссылку на слот текущей задачи.
pub fn current_space_mut<R>(f: impl FnOnce(&mut AddressSpace) -> R) -> Option<R> {
    let cur = cur_task();
    let ptr = sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        let t = tasks.get_mut(cur)?.as_mut()?;
        t.space.as_mut().map(|s| s as *mut AddressSpace)
    })?;
    Some(f(unsafe { &mut *ptr }))
}

/// Имя текущей задачи (для сообщений об исключениях). Не аллоцирует.
pub fn current_name() -> [u8; 32] {
    let mut buf = [0u8; 32];
    let cur = cur_task();
    if cur == NO_TASK {
        buf[..4].copy_from_slice(b"idle");
        return buf;
    }
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        if let Some(t) = tasks.get(cur).and_then(|t| t.as_ref()) {
            let b = t.name.as_bytes();
            let n = b.len().min(31);
            buf[..n].copy_from_slice(&b[..n]);
        }
    });
    buf
}

/// Заморозка планирования текущего CPU (вложенно): критическим секциям ядра
/// (спавн, WAL) нужно не быть вытесненными на этом CPU, но остальные CPU
/// продолжают работать и обрабатывать прерывания.
pub fn freeze() {
    x86_64::instructions::interrupts::without_interrupts(|| {
        let pc = crate::smp::percpu_mut();
        pc.frozen = pc.frozen.saturating_add(1);
    });
}

pub fn unfreeze() {
    x86_64::instructions::interrupts::without_interrupts(|| {
        let pc = crate::smp::percpu_mut();
        pc.frozen = pc.frozen.saturating_sub(1);
    });
}

/// RAII-обёртка над freeze/unfreeze: снимает заморозку даже на раннем
/// выходе или панике.
pub struct FreezeGuard;

impl FreezeGuard {
    pub fn new() -> Self {
        freeze();
        FreezeGuard
    }
}

impl Drop for FreezeGuard {
    fn drop(&mut self) {
        unfreeze();
    }
}

/// Вызывается из asm таймера/syscall-выхода. Лок ядра захватывается здесь и
/// снимается из asm уже ПОСЛЕ переключения rsp (sched_unlock): пока мы ещё
/// на старом стеке, другой CPU не может увидеть on_cpu = -1 и освободить его.
#[no_mangle]
extern "C" fn schedule(is_timer: usize) -> usize {
    let guard = crate::sync::SchedLock::lock();
    let cpu = crate::smp::current_cpu();
    // Глобальные тики ведёт только LAPIC-таймер CPU0; syscall-выход из
    // schedule() (block/sleep/exit) и таймеры остальных CPU часы не двигают.
    if cpu == 0 && is_timer != 0 {
        TICKS.fetch_add(1, Ordering::SeqCst);
    }
    let ticks = TICKS.load(Ordering::SeqCst);
    let pc = crate::smp::percpu_ptr(cpu);

    let ret = (|| -> usize {
    let tasks = TASKS_CELL.get(&guard);
    unsafe {
        // Статистика загрузки per-CPU для /bin/top: считаем только тики
        // LAPIC-таймера, а не выходы из syscall. Занят = текущая задача
        // реально выполнялась (Running), а не спала в hlt/Blocked.
        if is_timer != 0 {
            (*pc).timer_ticks = (*pc).timer_ticks.wrapping_add(1);
            let cur0 = (*pc).current;
            if cur0 != NO_TASK
                && cur0 < MAX_TASKS
                && tasks
                    .get(cur0)
                    .and_then(|t| t.as_ref())
                    .map_or(false, |t| t.state == TaskState::Running)
            {
                (*pc).busy_ticks = (*pc).busy_ticks.wrapping_add(1);
            }
        }
        if (*pc).frozen != 0 {
            let cur = (*pc).current;
            if cur != NO_TASK && cur < MAX_TASKS {
                if let Some(t) = tasks.get_mut(cur).and_then(|t| t.as_mut()) {
                    t.ticks += 1;
                    return t.saved_rsp;
                }
            }
            return (*pc).idle_rsp as usize;
        }

        let cur = (*pc).current;
        let mut cur_was_running = false;
        if cur != NO_TASK && cur < MAX_TASKS {
            if let Some(t) = tasks.get_mut(cur).and_then(|t| t.as_mut()) {
                t.on_cpu = -1;
                if t.state == TaskState::Running {
                    cur_was_running = true;
                    t.state = TaskState::Ready;
                    t.ticks += ticks.saturating_sub(t.last_tick);
                    t.last_tick = ticks;
                }
            }
        }

        for i in 0..MAX_TASKS {
            if let Some(t) = tasks[i].as_mut() {
                if t.state == TaskState::Blocked
                    && t.wake_tick != 0
                    && t.wake_tick <= ticks
                    && t.on_cpu < 0
                {
                    t.state = TaskState::Ready;
                    t.wake_tick = 0;
                }
            }
        }

        let mut next = NO_TASK;
        let cur_can_keep = cur != NO_TASK
            && cur < MAX_TASKS
            && cur_was_running
            && tasks
                .get(cur)
                .and_then(|t| t.as_ref())
                .map_or(false, |t| t.state == TaskState::Ready && !t.suspended && t.on_cpu < 0);
        if cur_can_keep && (*pc).slice_ticks + 1 < QUANTUM_TICKS {
            (*pc).slice_ticks += 1;
            next = cur;
        } else {
            (*pc).slice_ticks = 0;
            let start = if cur == NO_TASK || cur >= MAX_TASKS {
                MAX_TASKS - 1
            } else {
                cur
            };
            for step in 1..=MAX_TASKS {
                let idx = (start + step) % MAX_TASKS;
                if let Some(t) = tasks[idx].as_ref() {
                    if t.state == TaskState::Ready && !t.suspended && t.on_cpu < 0 {
                        next = idx;
                        break;
                    }
                }
            }
        }

        if next != NO_TASK {
            (*pc).current = next;
            let t = tasks[next].as_mut().unwrap();
            {
                let base = t.stack.as_ptr() as usize;
                let len = t.stack.len();
                let rsp = t.saved_rsp;
                let in_range = rsp
                    .checked_sub(base)
                    .map(|off| off >= 8 && rsp.checked_add(160).map_or(false, |e| e <= base + len))
                    .unwrap_or(false);
                if in_range {
                    let rip = *((rsp + 120) as *const u64);
                    if rip == 0 {
                        crate::vga::serial_write_atomic("[ZERO-WRITER] pid=");
                        crate::vga::serial_u64(next as u64);
                        crate::vga::serial_write_atomic(" rsp=");
                        crate::vga::serial_u64(rsp as u64);
                        crate::vga::serial_write_atomic(" rip=0\n");
                        core::arch::asm!("int3", options(nomem));
                    }
                }
            }
            t.state = TaskState::Running;
            t.on_cpu = cpu as i32;
            t.last_tick = ticks;
            (*pc).current_save_slot = core::ptr::addr_of_mut!(t.saved_rsp) as *mut usize as u64;
            switch_to_task(t, pc);
            t.saved_rsp
        } else {
            (*pc).current = NO_TASK;
            (*pc).current_save_slot =
                core::ptr::addr_of_mut!((*pc).idle_rsp) as *mut u64 as u64;
            switch_to_idle(pc);
            (*pc).idle_rsp as usize
        }
    }
    })();
    core::mem::forget(guard);
    ret
}

unsafe fn switch_to_idle(pc: *mut crate::smp::PerCpu) {
    let root = BOOT_ROOT.load(Ordering::SeqCst);
    if root != x86_64::registers::control::Cr3::read().0.start_address().as_u64() {
        let frame = x86_64::structures::paging::PhysFrame::containing_address(
            x86_64::PhysAddr::new(root),
        );
        crate::paging::switch_to_root(frame);
    }
    crate::interrupts::set_tss_rsp0(0);
    (*pc).syscall_kstack = 0;
}

/// Переключает адресное пространство и стек ring 0 под задачу `t`.
fn switch_to_task(t: &Task, pc: *mut crate::smp::PerCpu) {
    unsafe {
        let root = if t.cr3 != 0 {
            t.cr3
        } else {
            BOOT_ROOT.load(Ordering::SeqCst)
        };
        if root != x86_64::registers::control::Cr3::read().0.start_address().as_u64() {
            let frame = x86_64::structures::paging::PhysFrame::containing_address(
                x86_64::PhysAddr::new(root),
            );
            crate::paging::switch_to_root(frame);
        }
        crate::interrupts::set_tss_rsp0(t.kernel_stack_top as u64);
        (*pc).syscall_kstack = t.kernel_stack_top as u64;
    }
}

/// Точка входа фоновой задачи: вызывается с rdi = указатель на TaskClosure.
/// После завершения отмечает задачу Finished и вечно спит на hlt.
#[no_mangle]
extern "C" fn task_start(ptr: usize) {
    let tc = unsafe { &mut *(ptr as *mut TaskClosure) };
    let f = tc.0.take().expect("task closure already taken");
    f();
    sched_locked_with(|__g| {
        let tasks = TASKS_CELL.get(__g);
        let cur = cur_task();
        if let Some(t) = tasks.get_mut(cur).and_then(|t| t.as_mut()) {
            if t.state == TaskState::Running {
                t.state = TaskState::Finished;
            }
        }
    });
    loop {
        crate::halt::hlt();
    }
}
