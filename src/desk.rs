// src/desk.rs
//
// Виртуальные рабочие столы: четыре независимых терминала, переключаются
// Ctrl+Shift+1..4.
//
// У каждого стола своя задача-шелл, и одновременно активен только один из
// них: неактивные столы приостановлены (`scheduler::pause`) и не получают
// квантов CPU. Это ключевое условие — иначе четыре шелла делили бы один
// буфер клавиатуры (все четверо читали бы одни и те же нажатия) и один
// текстовый экран.
//
// Экран переключается копированием: уходящий стол снимает содержимое
// видеопамяти себе, новый — выводит своё. Поэтому активный стол всегда
// рисует прямо в 0xB8000, и ring3-программы (vita, web, snake), которые
// пишут туда напрямую, работают без всяких переадресаций.
//
// Активен ровно один стол, и его задача никогда не приостановлена: пока фокус
// не вернулся, стол вместе со своей foreground-программой просто спит.

use crate::keyboard;
use crate::scheduler;
use crate::vga;
use alloc::boxed::Box;
use alloc::format;
use alloc::string::String;
use core::sync::atomic::{AtomicU16, AtomicUsize, Ordering};
use spinning_top::Spinlock;

/// Максимум рабочих столов (массивы и горячие клавиши рассчитаны на четыре).
pub const COUNT: usize = 4;

/// Сколько столов реально поднимать: `desk.count` из /etc/vita.conf.
pub fn count() -> usize {
    crate::config::desk_count().clamp(1, COUNT)
}

/// Состояние одного рабочего стола.
struct Desk {
    /// Копия текстового экрана: символ + атрибут на ячейку.
    screen: Box<[u8]>,
    /// Позиция аппаратного курсора, чтобы вернуть её при возврате.
    cur: (usize, usize),
    /// Рабочий каталог: он хранится в общем Vfs, поэтому при переключении
    /// мы его выгружаем и загружаем заново — иначе у всех столов был бы
    /// один и тот же `cd`.
    cwd: String,
    /// PID задачи-шелла этого стола.
    shell: usize,
    /// PID foreground-программы стола (vita/web/snake), если она работает.
    fg: Option<usize>,
}

static DESKS: crate::sync::Cell<[Option<Desk>; COUNT], crate::sync::DeskLock> =
    crate::sync::Cell::new([None, None, None, None]);
/// Индекс активного стола.
static FOCUS: AtomicUsize = AtomicUsize::new(0);

/// Параметры сеанса (память для sysinfo и uid), нужные для перезапуска
/// стола из init после `init stop deskN`.
static SESSION_MEM: Spinlock<Option<crate::sysinfo::MemInfo>> = Spinlock::new(None);
static SESSION_UID: AtomicU16 = AtomicU16::new(0);

fn with_desks<R>(f: impl FnOnce(&mut [Option<Desk>; COUNT]) -> R) -> R {
    crate::sync::locked_with_kind::<crate::sync::DeskLock, _>(|g| f(DESKS.get(g)))
}

/// Активный стол.
pub fn focused() -> usize {
    FOCUS.load(Ordering::SeqCst)
}

/// Параметры памяти сеанса для шелла графического терминала: он выполняет
/// команды ядерного шелла по запросу ring3, а сам шелл в графическом режиме
/// не работает и доступ к `SESSION_MEM` из `run_session` не получает.
pub fn session_mem() -> Option<crate::sysinfo::MemInfo> {
    *SESSION_MEM.lock()
}

/// Индекс стола, в котором работает текущая задача. Обычно совпадает с
/// `focused()`, но не сразу после переключения: старый стол ещё выполняет
/// `wait_for_polled` у программы, которую он только что запустил, и должен
/// знать, что foreground — его, а не активного.
pub fn current() -> usize {
    let pid = scheduler::current_pid();
    for i in 0..COUNT {
        if with_desks(|ds| ds[i].as_ref().map_or(false, |d| d.shell == pid)) {
            return i;
        }
    }
    focused()
}

/// Активен ли стол текущей задачи.
pub fn is_current_active() -> bool {
    current() == focused()
}

/// Ждёт, пока активным станет стол текущей задачи. Нужен `top`: он занимает
/// весь экран, поэтому пока на экране чужой стол — обязан молчать. Обычно
/// задача в этот момент уже приостановлена (`activate` вызывает `pause`), и
/// цикл просто не исполняется до возврата стола.
pub fn wait_while_inactive() {
    while !is_current_active() {
        let now = scheduler::ticks();
        scheduler::sleep_until(now + 1);
    }
}

fn new_desk(shell: usize, cwd: String) -> Desk {
    let mut screen = alloc::vec![0u8; vga::screen_bytes()].into_boxed_slice();
    vga::screen_blank(&mut screen);
    Desk {
        screen,
        cur: (0, 0),
        cwd,
        shell,
        fg: None,
    }
}

/// Снимает содержимое экрана стола `i` в его личный буфер.
fn save(i: usize) {
    let cwd = if scheduler::vfs_ready() {
        Some(scheduler::with_vfs(|vfs| vfs.pwd()))
    } else {
        None
    };
    let cur = vga::hw_cursor_pos();
    with_desks(|ds| {
        if let Some(d) = ds.get_mut(i).and_then(|x| x.as_mut()) {
            vga::screen_snapshot(&mut d.screen);
            d.cur = cur;
            if let Some(c) = cwd {
                d.cwd = c;
            }
        }
    });
}

/// Выводит сохранённый экран стола `i` на дисплей.
fn load(i: usize) {
    let cwd = with_desks(|ds| {
        let d = ds.get_mut(i).and_then(|x| x.as_mut())?;
        vga::screen_restore(&d.screen);
        vga::set_hw_cursor(d.cur.0, d.cur.1);
        Some(core::mem::take(&mut d.cwd))
    });
    if let Some(cwd) = cwd {
        if scheduler::vfs_ready() {
            scheduler::with_vfs(|vfs| vfs.set_cwd(&cwd));
        }
        with_desks(|ds| {
            if let Some(d) = ds.get_mut(i).and_then(|x| x.as_mut()) {
                d.cwd = cwd;
            }
        });
    }
}

/// Забывает foreground-программу стола текущей задачи: она завершилась, и
/// стол снова свободен для следующей.
pub fn clear_fg() {
    let me = current();
    with_desks(|ds| {
        if let Some(d) = ds.get_mut(me).and_then(|x| x.as_mut()) {
            d.fg = None;
        }
    });
}

/// Запоминает foreground-программу стола текущей задачи. Вызывается из
/// `exec::run_program` перед `wait_for_polled`, чтобы переключение стола
/// приостановило и её тоже.
pub fn set_fg(pid: usize) {
    let me = current();
    with_desks(|ds| {
        if let Some(d) = ds.get_mut(me).and_then(|x| x.as_mut()) {
            d.fg = Some(pid);
        }
    });
}

/// Ставит стол `n` активным. false — если такой стол есть, но он уже активен
/// или не создан.
///
/// Вызывается из хука клавиатуры, поэтому здесь нельзя блокироваться: всё
/// делается без аллокаций и без захвата VFS (cwd читаем/пишем напрямую).
pub fn activate(n: usize) -> bool {
    // В графическом сеансе текстовых столов нет: их шеллы писали бы в
    // текстовую тень и воровали клавиатуру у окна терминала.
    if crate::gfx::active() {
        return false;
    }
    if n >= count() || !crate::config::desk_switch() {
        return false;
    }
    let prev = FOCUS.load(Ordering::SeqCst);
    if n == prev {
        return false;
    }
    if !with_desks(|ds| ds.get(n).and_then(|x| x.as_ref()).is_some()) {
        return false;
    }
    FOCUS.store(n, Ordering::SeqCst);

    // 1. Уходящий стол запоминает экран и засыпает. Его foreground-программа
    //    тоже засыпает: она пишет прямо в 0xB8000 и иначе затирала бы экран
    //    нового стола.
    save(prev);
    let (prev_fg, prev_shell) = with_desks(|ds| {
        let d = ds[prev].as_ref().unwrap();
        (d.fg, d.shell)
    });
    if let Some(pid) = prev_fg {
        scheduler::pause(pid);
    }
    scheduler::pause(prev_shell);

    // 2. Новый стол выводит своё и просыпается.
    load(n);
    let (next_fg, next_shell) = with_desks(|ds| {
        let d = ds[n].as_ref().unwrap();
        (d.fg, d.shell)
    });
    if let Some(pid) = next_fg {
        scheduler::resume(pid);
    }
    scheduler::resume(next_shell);
    true
}

/// Хук клавиатуры: Ctrl+Shift+1..4 приходит сюда как индекс стола.
fn on_hotkey(target: usize) {
    activate(target);
}
/// Подготавливает сеанс: запоминает параметры и вешает хук горячих клавиш.
/// Сами шеллы — ring3-программы, их запускает `start_text_shells` после того,
/// как стало ясно, что система остаётся в текстовом режиме (в графическом
/// сеансе рабочие столы не нужны и не должны воровать клавиатуру у term).
pub fn boot(mem: crate::sysinfo::MemInfo, uid: u16) {
    *SESSION_MEM.lock() = Some(mem);
    SESSION_UID.store(uid, Ordering::SeqCst);
    keyboard::set_hotkey_hook(on_hotkey);
    // Клавиши, нажатые на экране загрузки, не должны всплыть в промпте.
    keyboard::clear_hotkeys();
}

/// Поднимает ring3-шелы всех рабочих столов. Стол 0 активен с первого
/// кадра, остальные стартуют приостановленными, чтобы не рисовать своё
/// приглашение поверх первого экрана.
pub fn start_text_shells(
    vfs: &mut crate::vfs::Vfs,
    uid: u16,
) -> Option<usize> {
    let root = vfs.pwd();
    let pid0 = crate::exec::launch_shell_task(
        "shell",
        uid,
        Some(crate::tty::TTY_NONE),
        false,
        Some(vfs),
    )?;
    let d0 = new_desk(pid0, root);
    with_desks(|ds| ds[0] = Some(d0));

    let total = count();
    for i in 1..total {
        let cwd = vfs.pwd();
        let name = format!("desk{}", i + 1);
        match crate::exec::launch_shell_task(
            &name,
            uid,
            Some(crate::tty::TTY_NONE),
            true,
            Some(vfs),
        ) {
            Some(pid) => {
                let d = new_desk(pid, cwd);
                with_desks(|ds| {
                    if let Some(slot) = ds.get_mut(i) {
                        *slot = Some(d);
                    }
                });
            }
            None => {
                vga::serial_write_atomic("[desk] no free task slot for desk");
                vga::serial_u64(i as u64);
                vga::serial_write_atomic("\n");
            }
        }
    }
    Some(pid0)
}

/// Поднимает шелл стола `index` заново после `init stop deskN`.
/// Стол 0 — основной шелл, его перезапуск не поддерживается.
pub fn respawn(index: usize, vfs: &mut crate::vfs::Vfs) -> Option<usize> {
    if index == 0 || index >= COUNT {
        return None;
    }
    let uid = SESSION_UID.load(Ordering::SeqCst);
    let desk_cwd = with_desks(|ds| {
        ds.get_mut(index)
            .and_then(|x| x.as_mut())
            .map(|d| core::mem::take(&mut d.cwd))
    })?;
    let cwd = desk_cwd.clone();
    with_desks(|ds| {
        if let Some(d) = ds.get_mut(index).and_then(|x| x.as_mut()) {
            d.cwd = desk_cwd;
        }
    });
    let name = format!("desk{}", index + 1);
    let pid = crate::exec::launch_shell_task(
        &name,
        uid,
        Some(crate::tty::TTY_NONE),
        true,
        Some(vfs),
    )?;
    let resume = with_desks(|ds| {
        if let Some(d) = ds.get_mut(index).and_then(|x| x.as_mut()) {
            d.shell = pid;
            d.fg = None;
            d.cwd = cwd;
            focused() == index
        } else {
            false
        }
    });
    if resume {
        scheduler::resume(pid);
    }
    Some(pid)
}
