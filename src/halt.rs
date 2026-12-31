//! Пауза до следующего прерывания.
//!
//! `crate::halt::hlt()` объявлен как
//! `asm!("hlt", options(nomem, nostack, preserves_flags))`, и это НЕВЕРНО для
//! ядра: `nomem` говорит компилятору, что инструкция не читает и не пишет
//! память. Из-за этого оптимизатор выносит из цикла вида
//!
//! ```text
//! loop { if kb_hit() { ... }; hlt(); }
//! ```
//!
//! чтение `BUF_HEAD`/`BUF_TAIL` наружу — цикл начинает вечно крутиться на
//! одном устаревшем значении и перестаёт замечать данные, записываемые
//! обработчиком прерывания. На `opt-level = 0` цикл не трогается и всё
//! работает, при `opt-level >= 1` система зависает на экране загрузки:Enter
//! не доходит, `ps`/`wait` не возвращаются.
//!
//! Наш `hlt` объявляет только `nostack`: чтение и запись памяти после него
//! компилятор считать не может, поэтому все обращения к разделяемому
//! состоянию остаются в цикле.

/// Останавливает CPU до ближайшего прерывания (таймер 1000 Гц, IRQ1 и т.п.).
///
/// Вызывать только с `IF = 1`: с выключенными прерываниями следующий
/// прерывания не будет, и CPU остановится навсегда.
#[inline]
pub fn hlt() {
    unsafe {
        core::arch::asm!("hlt", options(nostack, preserves_flags));
    }
}

/// Ожидание железа без busy-wait: раз в 256 итераций hlt отдаёт CPU
/// планировщику (при IF=1), а таймаут считается по тикам, когда таймер
/// уже идёт; до init прерываний остаётся ограничение по числу итераций.
/// shortcut: всё ещё опрос без IRQ; следующий шаг — waitqueue/IRQ.
pub struct Wait {
    i: u32,
    max_spins: u32,
    timed: bool,
    deadline: u64,
}

impl Wait {
    pub fn new(max_ms: u64, max_spins: u32) -> Wait {
        let timed = x86_64::instructions::interrupts::are_enabled()
            && crate::scheduler::ticks() > 0;
        Wait {
            i: 0,
            max_spins,
            timed,
            deadline: crate::scheduler::ticks() + max_ms,
        }
    }

    pub fn expired(&self) -> bool {
        self.i >= self.max_spins || (self.timed && crate::scheduler::ticks() >= self.deadline)
    }

    #[inline]
    pub fn step(&mut self) {
        self.i = self.i.wrapping_add(1);
        if self.i & 0xFF == 0 && x86_64::instructions::interrupts::are_enabled() {
            hlt();
        } else {
            core::hint::spin_loop();
        }
    }
}