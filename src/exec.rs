use crate::scheduler;
use crate::sysinfo;
use crate::vfs::EntryType;
use crate::vga::Writer;
use core::cmp;

#[cfg(debug_assertions)]
fn dbg(msg: &str) {
    let ticks = crate::scheduler::ticks();
    for b in msg.bytes() {
        crate::vga::serial_putchar(b);
    }
    for b in alloc::format!(" [{:?}]\n", ticks).bytes() {
        crate::vga::serial_putchar(b);
    }
}

/// Опрос клавиатуры, пока шелл ждёт foreground-программу.
///
/// Возвращает true — пора убить программу. Сейчас это только Ctrl+C:
/// программы типа snake/web/vita Ctrl+C не понимают, поэтому перехватываем
/// его в IRQ-обработчике клавиатуры (см. keyboard::HOTKEY_CTRL_C).
///
/// Переключение рабочих столов (Ctrl+Shift+1..4) здесь не прерывает
/// ожидание — стол меняется, а программа просто засыпает вместе с ним.
pub(crate) fn foreground_poll(_pid: usize) -> bool {
    // В TTY-режиме Ctrl+C приходит байтом 0x03 через line discipline,
    // которая сама убиваетforeground-процесс; глобальный hotkey не трогаем.
    if crate::scheduler::current_tty() != crate::tty::TTY_NONE {
        return false;
    }
    if crate::keyboard::take_hotkey(crate::keyboard::HOTKEY_CTRL_C) {
        return true;
    }
    if crate::keyboard::take_hotkey(crate::keyboard::HOTKEY_DESK) {
        let target = crate::keyboard::desk_target();
        crate::desk::activate(target);
    }
    false
}

/// Готовит адресное пространство программы и запускает её в ring 3.
/// ELF-файл (магия \x7fELF) грузится сегментами PT_LOAD по e_entry; иначе
/// данные считаются legacy flat .bin и копируются целиком на USER_START.
///
/// Регистры при входе:
///   ELF : rdi=argc, rsi=&argv[0], rdx=vga_offset
///   .bin: rdi=vga_offset, rsi=rdx=0 (старая конвенция)
///
/// Возвращает PID или None (нет свободного слота / битый образ / нет памяти).
/// uid — под кем запускать программу. Обычно это uid вызывающего (программа
/// идёт от имени пользователя), но после `sys_auth` вызывающий сам root, и
/// тогда запущенная им программа тоже работает с полными правами.
pub fn launch_user(
    name: &str,
    data: &[u8],
    argv: &[&str],
    vga_offset: u64,
    uid: u16,
) -> Option<usize> {
    launch_user_ex(name, data, argv, vga_offset, uid, None, false)
}

/// Как launch_user, но задача не наследует TTY вызывающего. Нужно для
/// графических программ, запущенных из терминала (`sudo files`): окно им уже
/// создал WM, а чтение клавиатуры не должно конкурировать с term.
pub fn launch_user_detached(
    name: &str,
    data: &[u8],
    argv: &[&str],
    vga_offset: u64,
    uid: u16,
) -> Option<usize> {
    launch_user_ex(name, data, argv, vga_offset, uid, Some(crate::tty::TTY_NONE), false)
}

/// Запускает задачу с явным TTY (None — наследовать) и при необходимости
/// сразу приостановленной (рабочие столы).
pub fn launch_user_with_tty(
    name: &str,
    data: &[u8],
    argv: &[&str],
    vga_offset: u64,
    uid: u16,
    tty_override: Option<u16>,
    suspended: bool,
) -> Option<usize> {
    launch_user_ex(name, data, argv, vga_offset, uid, tty_override, suspended)
}

/// Встроенная копия /bin/sh: нужна, когда системы запускают с пустого диска
/// (ФС только что отформатирована и /bin пуст). Исполняется всё равно в ring 3
/// из собственного адресного пространства, как обычная программа.
const FALLBACK_SHELL: &[u8] =
    include_bytes!(concat!(env!("OUT_DIR"), "/sh.elf"));

/// Запускает /bin/sh с диска (или встроенную копию, если диска/файла нет).
pub fn launch_shell_task(
    task_name: &str,
    uid: u16,
    tty_override: Option<u16>,
    suspended: bool,
    vfs: Option<&mut crate::vfs::Vfs>,
) -> Option<usize> {
    let disk_data = match vfs {
        Some(v) => v.cat("/bin/sh").map(|d| d.to_vec()),
        None => scheduler::with_vfs(|v| v.cat("/bin/sh").map(|d| d.to_vec())),
    };
    let data: alloc::vec::Vec<u8> = match disk_data {
        Some(d) => d,
        None => {
            let mut d = alloc::vec::Vec::with_capacity(FALLBACK_SHELL.len());
            d.extend_from_slice(FALLBACK_SHELL);
            d
        }
    };
    let argv = ["/bin/sh"];
    launch_user_with_tty(task_name, &data, &argv, 0, uid, tty_override, suspended)
}

fn launch_user_ex(
    name: &str,
    data: &[u8],
    argv: &[&str],
    vga_offset: u64,
    uid: u16,
    tty_override: Option<u16>,
    suspended: bool,
) -> Option<usize> {
    if !crate::scheduler::slot_free() {
        return None;
    }
    crate::sysinfo::refresh();
    let mut space = crate::paging::create_address_space()?;
    let elf = crate::elf::is_elf(data);
    let entry = if elf {
        match crate::elf::load_elf(&mut space, data) {
            Ok(e) => e,
            Err(_) => {
                crate::paging::destroy_address_space(&mut space);
                return None;
            }
        }
    } else if crate::paging::map_user_image(&mut space, data).is_err() {
        crate::paging::destroy_address_space(&mut space);
        return None;
    } else {
        crate::paging::USER_START
    };
    let stack = match crate::paging::setup_user_stack(&mut space, argv, vga_offset) {
        Ok(s) => s,
        Err(_) => {
            crate::paging::destroy_address_space(&mut space);
            return None;
        }
    };
    let (rdi, rsi, rdx) = if elf {
        (stack.argc, stack.argv, vga_offset)
    } else {
        (vga_offset, 0, 0)
    };

    let tty = tty_override.unwrap_or_else(|| crate::scheduler::current_tty());
    let graphical = matches!(
        name,
        "term" | "files" | "vitawm" | "wm" | "gfxsrv" | "termtest" | "ttytest"
            | "sh" | "shell"
    );
    let mut bridge_slot = None;
    if tty != crate::tty::TTY_NONE
        && !graphical
        && !crate::paging::vga_shadow().is_empty()
    {
        if let Some((cols, rows)) = crate::tty::get_winsize(tty) {
            bridge_slot = crate::vgabridge::prepare(tty, &space, cols as usize, rows as usize);
        }
    }

    // Привязка моста к pid должна произойти до того, как новая задача
    // получит квант: иначе её первый syscall/вывод мог бы опередить bind.
    let _f = crate::scheduler::FreezeGuard::new();
    let pid = crate::scheduler::spawn_user_with_tty(
        name,
        space,
        entry,
        stack.rsp,
        rdi,
        rsi,
        rdx,
        uid,
        tty_override,
    );
    match (pid, bridge_slot) {
        (Some(pid), Some(slot)) => crate::vgabridge::bind(slot, pid),
        (None, Some(slot)) => crate::vgabridge::discard(slot),
        _ => {}
    }
    // Новая user-задача создаётся приостановленной (см. spawn_user_inner):
    // будим её только после привязки моста/решения о старте.
    if let Some(p) = pid {
        if !suspended {
            crate::scheduler::resume(p);
        }
    }
    pid
}

/// Запускает .bin-программу в foreground (ring 3, собственное адресное
/// пространство).
///
/// VFS_LOCK берётся только на время собственных операций ядра (чтение файла,
/// подготовка shared memory для vita/help, сохранение vita). Сама программа
/// исполняется без удержания лока на всё время работы: её ABI-вызовы сами
/// берут реентерабельный VFS_LOCK на короткую операцию.
/// Код возврата последней запущенной программы (слот EXIT_CODE). Значим
/// сразу после `run_program`: следующий запуск его перезапишет.
static LAST_EXIT: core::sync::atomic::AtomicI32 = core::sync::atomic::AtomicI32::new(0);

pub fn last_exit_code() -> i32 {
    LAST_EXIT.load(core::sync::atomic::Ordering::SeqCst)
}

fn set_last_exit(code: i32) {
    LAST_EXIT.store(code, core::sync::atomic::Ordering::SeqCst);
}

const UI_SHARED: usize = 0x8500;
const UI_MAGIC: u32 = 0x5549_574E;
const UI_OPEN_REQ: usize = 0x8510;
const UI_OPEN_DONE: usize = 0x8514;
const UI_OPEN_PATH: usize = 0x8518;
const UI_OPEN_PATH_MAX: usize = 256;
const UI_OPEN_KIND: usize = 0x8618;
const UI_OPEN_SLOT: usize = 0x861C;
const UI_OPEN_EXE: usize = 0x8620;
const UI_OPEN_EXE_MAX: usize = 32;
const UI_KIND_APP: u32 = 2;

/// Просит WM открыть окно приложения по имени бинарника / по пути.
/// Возвращает false, если рабочий стол не запущен или WM не ответил.
fn request_ui_open(kind: u32, path: &str, exe: &str) -> bool {
    unsafe {
        if (UI_SHARED as *const u32).read_volatile() != UI_MAGIC {
            return false;
        }
    }
    let abs = if path.is_empty() || path.starts_with('/') {
        alloc::string::String::from(path)
    } else {
        let pwd = scheduler::vfs_pwd().unwrap_or_else(|| alloc::string::String::from("/"));
        let mut s = pwd;
        if !s.ends_with('/') {
            s.push('/');
        }
        s.push_str(path);
        s
    };
    let bytes = abs.as_bytes();
    let n = cmp::min(bytes.len(), UI_OPEN_PATH_MAX - 1);
    let exe_bytes = exe.as_bytes();
    let en = cmp::min(exe_bytes.len(), UI_OPEN_EXE_MAX - 1);
    unsafe {
        for i in 0..n {
            (UI_OPEN_PATH as *mut u8).add(i).write_volatile(bytes[i]);
        }
        (UI_OPEN_PATH as *mut u8).add(n).write_volatile(0);
        for i in 0..en {
            (UI_OPEN_EXE as *mut u8).add(i).write_volatile(exe_bytes[i]);
        }
        (UI_OPEN_EXE as *mut u8).add(en).write_volatile(0);
        (UI_OPEN_KIND as *mut u32).write_volatile(kind);
        let req = (UI_OPEN_REQ as *const u32)
            .read_volatile()
            .wrapping_add(1);
        (UI_OPEN_REQ as *mut u32).write_volatile(req);
        let start = crate::scheduler::ticks();
        while (UI_OPEN_DONE as *const u32).read_volatile() != req {
            if crate::scheduler::ticks().wrapping_sub(start) >= 1000 {
                return false;
            }
            crate::scheduler::sleep_until(crate::scheduler::ticks() + 1);
        }
    }
    true
}

/// Просит WM создать окно приложения по имени бинарника (реестр DESK_APPS)
/// и возвращает номер слота поверхности или -1, если WM не знает такого
/// приложения / рабочий стол не запущен.
fn request_app_window_slot(exe: &str) -> i32 {
    if !request_ui_open(UI_KIND_APP, "", exe) {
        return -1;
    }
    let slot = unsafe { (UI_OPEN_SLOT as *const u32).read_volatile() };
    if slot == 0xFFFF_FFFFu32 {
        -1
    } else {
        slot as i32
    }
}

/// Запускает графическое приложение в уже созданный WM слот, не наследуя
/// TTY терминала (иначе term и приложение подерутся за клавиатуру).
/// argv: [полный путь, номер слота, остальные аргументы команды...].
fn launch_graphical_app(
    writer: &mut Writer,
    binpath: &str,
    name: &str,
    args: &[&str],
    slot: i32,
) -> bool {
    if slot < 0 {
        return false;
    }
    let data = scheduler::with_vfs(|vfs| vfs.cat(binpath).map(|d| d.to_vec()));
    let Some(data) = data else {
        writer.write_string(&alloc::format!("{}: cannot load\n", name));
        return false;
    };
    let slot_str = alloc::format!("{}", slot);
    let mut refs: alloc::vec::Vec<&str> =
        alloc::vec::Vec::with_capacity(args.len() + 1);
    refs.push(binpath);
    refs.push(slot_str.as_str());
    for a in args.iter().skip(1) {
        refs.push(*a);
    }
    crate::progabi::install();
    crate::keyboard::flush();
    let uid = crate::user::current_uid();
    if launch_user_detached(name, &data, &refs, 0, uid).is_some() {
        true
    } else {
        writer.write_string(&alloc::format!("{}: cannot start\n", name));
        false
    }
}

pub fn run_program(writer: &mut Writer, args: &[&str], mem: sysinfo::MemInfo) -> bool {
    // Сбрасываем код прошлой программы: любой ранний отказ не должен
    // оставлять в LAST_EXIT чужой ноль (на него смотрит sudo в шелле).
    set_last_exit(127);
    if args.is_empty() {
        return false;
    }

    let path = args[0];
    let name = path.rsplit('/').next().unwrap_or(path);
    let binpath = if path.starts_with('/') {
        alloc::string::String::from(path)
    } else {
        alloc::format!("/bin/{}", path)
    };
    // Любая графическая программа — обычное приложение в реестре WM.
    // Спрашиваем WM, умеет ли он открыть окно для этого имени; если да,
    // окно уже создано, остаётся запустить бинарник и передать ему слот.
    let slot = request_app_window_slot(name);
    if slot >= 0 && launch_graphical_app(writer, &binpath, name, args, slot) {
        set_last_exit(0);
        return true;
    }

    let data = scheduler::with_vfs(|vfs| vfs.cat(&binpath).map(|d| d.to_vec()));
    if let Some(data) = data {
        // Клавиатура: сбрасываем буфер сканкодов, чтобы foreground-программа не
        // получила остатки (break-коды Enter и т.п.) от командной строки шелла.
        let tty = scheduler::current_tty();
        if tty == crate::tty::TTY_NONE {
            crate::keyboard::flush();
        }

        crate::progabi::install();

        // argv[0] — полный путь, дальше — аргументы командной строки.
        let mut argv: alloc::vec::Vec<&str> = alloc::vec::Vec::with_capacity(args.len());
        argv.push(binpath.as_str());
        for a in &args[1..] {
            argv.push(a);
        }

        // Legacy-программе в TTY нужен неканонический ввод без эха: она сама
        // разбирает сканкоды через kbhit/kbread. После выхода вернём флаги.
        let saved_flags = if tty != crate::tty::TTY_NONE {
            let saved = crate::tty::get_flags(tty);
            crate::tty::set_flags(tty, crate::tty::TTY_ISIG | crate::tty::TTY_ONLCR);
            saved
        } else {
            None
        };

        let mut vga_offset = writer.vga_offset() as u64;
        if tty != crate::tty::TTY_NONE && vga_offset == 0 {
            vga_offset = 2;
        }
        let uid = crate::user::current_uid();
        let pid = match launch_user(name, &data, &argv, vga_offset, uid) {
            Some(pid) => pid,
            None => {
                if let Some(f) = saved_flags {
                    crate::tty::set_flags(tty, f);
                }
                writer.write_string("exec: cannot load (no free task slot or out of memory)\n");
                set_last_exit(127);
                return true;
            }
        };

        dbg("exec: spawned, waiting");
        if tty == crate::tty::TTY_NONE {
            crate::desk::set_fg(pid);
            // Экран отдаём программе: она пишет в 0xB8000 напрямую и показать
            // себя может только композитор (`fb::tick`), а он молчит, пока экран
            // занят выводом шелла.
            crate::fb::set_quiet(false);
        } else {
            crate::tty::set_fg(tty, pid);
        }
        let interrupted = scheduler::wait_for_polled(pid, foreground_poll);
        if tty == crate::tty::TTY_NONE {
            // Шелл забирает экран обратно: то, что он напишет дальше, должно
            // появиться одним кадром.
            crate::fb::set_quiet(true);
            crate::desk::clear_fg();
        } else {
            crate::tty::set_fg(tty, scheduler::current_pid());
            if let Some(f) = saved_flags {
                crate::tty::set_flags(tty, f);
            }
            crate::vgabridge::wait_drain(tty);
        }
        dbg("exec: wait done");

        if interrupted {
            // Ctrl+C: kill() уже снял задачу, reap'уть нечего — слот и
            // адресное пространство освобождены внутри kill.
            writer.write_string(&alloc::format!("\n^C {} terminated\n", name));
            set_last_exit(130);
            return true;
        }

        let (exit_code, exit_row, exit_col) =
            scheduler::exit_status_of(pid).unwrap_or((0, -1, 0));
        set_last_exit(exit_code);

        if tty == crate::tty::TTY_NONE && exit_row >= 0 {
            writer.set_cursor(exit_row as usize, exit_col as usize);
        }

        scheduler::reap(pid);
        writer.write_string("\n");
        true
    } else {
        false
    }
}
