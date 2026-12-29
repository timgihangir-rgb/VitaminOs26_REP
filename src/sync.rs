//! Глобальный реентерабельный лок для коротких критических секций SMP.
//!
//! Заменяет `without_interrupts` там, где состояние общее для нескольких
//! процессоров: TASKS, TTY, клавиатура, звук, сеть, кадровый аллокатор и т.п.
//! Владелец хранится в том же атомике, что и глубина рекурсии: один CAS
//! исключает гонку «проверить владельца / захватить» и позволяет вложенные
//! вызовы с того же CPU. Прерывания на локальном CPU выключаются на всё
//! время удержания лока, поэтому обработчик прерывания не может отобрать
//! лок у того же CPU и получить дедлок.

use core::sync::atomic::{AtomicUsize, Ordering};

const OWNER_MASK: usize = 0xFFFF_FFFF;
const DEPTH_ONE: usize = 1usize << 32;

pub struct SyncLock {
    state: AtomicUsize,
}

impl SyncLock {
    pub const fn new() -> SyncLock {
        SyncLock {
            state: AtomicUsize::new(0),
        }
    }

    fn owner() -> usize {
        (crate::smp::current_cpu() + 1) & OWNER_MASK
    }

    pub fn lock(&self) -> SyncGuard<'_> {
        let restore_if = x86_64::instructions::interrupts::are_enabled();
        if restore_if {
            x86_64::instructions::interrupts::disable();
        }
        let me = Self::owner();
        loop {
            let cur = self.state.load(Ordering::Acquire);
            if cur == 0 {
                if self
                    .state
                    .compare_exchange(0, me | DEPTH_ONE, Ordering::AcqRel, Ordering::Acquire)
                    .is_ok()
                {
                    return SyncGuard {
                        lock: self,
                        me,
                        restore_if,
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
                    };
                }
                continue;
            }
            core::hint::spin_loop();
        }
    }

    fn release(&self, me: usize) {
        loop {
            let cur = self.state.load(Ordering::Acquire);
            if cur == 0 || (cur & OWNER_MASK) != me {
                return;
            }
            let depth = cur >> 32;
            let next = if depth <= 1 { 0 } else { cur - DEPTH_ONE };
            if self
                .state
                .compare_exchange(cur, next, Ordering::AcqRel, Ordering::Acquire)
                .is_ok()
            {
                return;
            }
        }
    }

}

pub struct SyncGuard<'a> {
    lock: &'a SyncLock,
    me: usize,
    restore_if: bool,
}

impl Drop for SyncGuard<'_> {
    fn drop(&mut self) {
        self.lock.release(self.me);
        if self.restore_if {
            x86_64::instructions::interrupts::enable();
        }
    }
}

pub static KERNEL_LOCK: SyncLock = SyncLock::new();

/// Захват глобального лока с выключением прерываний до конца области.
pub fn kernel_lock() -> SyncGuard<'static> {
    KERNEL_LOCK.lock()
}

/// Удобная замена `without_interrupts` для общих данных: снимает лок при
/// выходе из замыкания, в том числе по раннему `return`.
pub fn locked<R>(f: impl FnOnce() -> R) -> R {
    let _g = kernel_lock();
    f()
}

/// Снимает лок, захваченный планировщиком вручную перед переключением стека.
/// Вызывается из asm уже на стеке следующей задачи (см. scheduler/syscall).
#[no_mangle]
pub extern "C" fn sched_unlock() {
    KERNEL_LOCK.release((crate::smp::current_cpu() + 1) & OWNER_MASK);
}
