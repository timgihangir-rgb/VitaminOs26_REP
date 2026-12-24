use crate::exec;
use crate::fs;
use crate::keyboard;
use crate::sysinfo;
use crate::vfs::Vfs;
use crate::vga::{
    COLOR_LIGHT_CYAN, COLOR_WHITE, Writer,
};
use alloc::vec::Vec;
use core::sync::atomic::{AtomicBool, Ordering};
/// Восьмеричное число из строки ("755" -> 0o755). None, если в строке есть
/// что-то кроме цифр 0..7.
fn parse_octal(s: &str) -> Option<u16> {
    if s.is_empty() || s.len() > 6 {
        return None;
    }
    let mut v: u16 = 0;
    for b in s.bytes() {
        if !(b'0'..=b'7').contains(&b) {
            return None;
        }
        v = v.checked_mul(8)?.checked_add((b - b'0') as u16)?;
    }
    Some(v)
}

/// Отказ команды. Отказ по правам отличаем от прочих ошибок: «permission
/// denied» прямо подсказывает, что поможет sudo, а «no such file» - про
/// другое, и смешивать их в одну формулировку незачем.
fn refused(writer: &mut crate::vga::Writer, cmd: &str, action: &str, detail: &str) {
    if crate::vfs::permission_denied() {
        writer.write_string(cmd);
        writer.write_string(": permission denied: ");
        writer.write_string(detail);
        writer.write_string("\n");
    } else {
        writer.write_string(cmd);
        writer.write_string(": cannot ");
        writer.write_string(action);
        writer.write_string(" '");
        writer.write_string(detail);
        writer.write_string("'\n");
    }
}

/// Три попытки ввести пароль указанной учётной записи для `su <user>`.
/// Ввод без эха: пароль не должен оставаться на экране. Проверяет его ядро
/// (`user::verify`), отдельному setuid-бинрнику пароль не передаётся.
fn ask_user_password(writer: &mut Writer, name: &str) -> bool {
    for _ in 0..3 {
        writer.set_color(COLOR_LIGHT_CYAN);
        writer.write_string("[su] password for ");
        writer.set_color(COLOR_WHITE);
        writer.write_string(name);
        writer.write_string(": ");
        let pass = crate::linein::read_line(writer, false);
        if crate::user::verify(name, &pass) {
            return true;
        }
        writer.set_color(crate::config::shell_color_error());
        writer.write_string("Sorry, try again.\n");
    }
    writer.set_color(crate::config::shell_color_error());
    writer.write_string("su: 3 incorrect password attempts\n");
    false
}

pub fn run_shell(
    writer: &mut Writer,
    mem: sysinfo::MemInfo,
    vfs: &mut Vfs,
    desk_index: u8,
) -> ! {
    // Основной шелл не выходит: если по какой-то причине сессия вернулась
    // (например, кто-то набрал exit), просто начинаем её заново. Выход из
    // root-сессии (su) возвращает управление сюда, в родительский шелл.
    loop {
        run_session(writer, mem, vfs, desk_index, false);
    }
}

/// Kernel-задача шелла, привязанная к TTY окна терминала.
/// Вывод идёт через Writer::tty, ввод — через tty::read_line_kernel.
pub fn run_tty_session(tty: u16, desk_index: u8) -> ! {
    let mut writer = Writer::tty(tty);
    let mem = crate::desk::session_mem().unwrap_or(crate::sysinfo::MemInfo {
        total_usable: 0,
        usable_regions: 0,
    });
    let vfs: &mut Vfs = unsafe { &mut *crate::scheduler::vfs_ptr() };
    crate::tty::set_prompt_desk(desk_index);
    let mut history = keyboard::History::with_limit(crate::config::keyboard_history_size());
    loop {
        write_prompt(&mut writer, desk_index);
        let input = keyboard::read_line(&mut writer, &mut history);
        if input.is_empty() {
            continue;
        }
        if let Some(_g) = crate::scheduler::try_vfs_lock() {
            append_history(vfs, input.as_str());
        }
        if input.trim() == "exit" {
            break;
        }
        handle_command(input.as_str(), &mut writer, mem, vfs, desk_index);
    }
    crate::tty::session_ended(tty);
    // Просто вернуться из замыкания нельзя: задача станет Finished, но её
    // слот останется занятым до reap. Ждём, пока владелец TTY закроет её.
    loop {
        crate::scheduler::sleep_until(crate::scheduler::ticks() + 100);
    }
}

/// Печатает приглашение шелла (общее для текстового и TTY-режима).
/// В TTY-режиме `set_color` превращает VGA-атрибут в ANSI SGR.
pub fn write_prompt(writer: &mut Writer, desk_index: u8) {
    let show_desk = crate::config::shell_show_desk();
    let show_user = crate::config::shell_show_user();
    let show_host = crate::config::shell_show_host();
    let show_path = crate::config::shell_show_path();
    let show_layout = crate::config::shell_show_layout();
    let show_symbol = crate::config::shell_show_symbol();
    let color_default = crate::config::shell_color_default();

    writer.set_color(color_default);
    if show_desk {
        writer.set_color(crate::config::shell_color_desk());
        writer.write_string("[");
        writer.set_color(crate::config::shell_color_user());
        writer.write_string(alloc::format!("{}", desk_index + 1).as_str());
        writer.set_color(crate::config::shell_color_desk());
        writer.write_string("] ");
    }
    if show_user {
        writer.set_color(crate::config::shell_color_user());
        writer.write_string(crate::user::current_name().as_str());
    }
    if show_host {
        writer.set_color(color_default);
        writer.write_string(crate::config::shell_user_host_sep().as_str());
        writer.set_color(crate::config::shell_color_host());
        writer.write_string(crate::config::hostname().as_str());
    }
    if show_path {
        let p = crate::scheduler::vfs_ptr();
        if !p.is_null() {
            if show_user || show_host {
                writer.set_color(color_default);
                let sep = if show_host {
                    crate::config::shell_host_path_sep()
                } else {
                    crate::config::shell_user_host_sep()
                };
                writer.write_string(sep.as_str());
            }
            writer.set_color(crate::config::shell_color_path());
            writer.write_string(unsafe { (*p).pwd() }.as_str());
        }
    }
    if show_symbol {
        writer.set_color(crate::config::shell_color_symbol());
        let symbol = if crate::user::current_uid() == crate::user::ROOT_UID {
            crate::config::shell_root_symbol()
        } else {
            crate::config::shell_user_symbol()
        };
        writer.write_string(symbol.as_str());
    }
    writer.set_color(color_default);
    writer.write_string(" ");
    // Активная раскладка. Метку печатаем только в русской: иначе
    // приглашение в обычном случае длиннее на четыре символа ради
    // информации, которой и так нет.
    if show_layout && keyboard::layout_russian() {
        writer.set_color(crate::config::shell_color_layout());
        writer.write_string("[RU] ");
        writer.set_color(color_default);
    }
}

/// Одна сессия шелла. `can_exit` - это вложенная root-сессия `su`: набирать
/// `exit` там осмысленно, в основной сессии - нет (иначе пропал бы вход).
fn run_session(
    writer: &mut Writer,
    mem: sysinfo::MemInfo,
    vfs: &mut Vfs,
    desk_index: u8,
    can_exit: bool,
) {
    let mut history = keyboard::History::with_limit(crate::config::keyboard_history_size());
    loop {
        write_prompt(writer, desk_index);
        // Один кадр на всю команду: и весь её вывод, и новое приглашение
        // появляются вместе. Отрисовка на каждой строке означала бы, что
        // текст «печатается» на глазах — ровно то, чего здесь быть не должно.
        writer.sync();

        let input = keyboard::read_line(writer, &mut history);
        if input.is_empty() {
            // Пустая строка — и нажатие Ctrl+C: ничего не выполняем, но
            // и историю не портим.
            continue;
        }
        #[cfg(debug_assertions)]
        {
            let msg = alloc::format!("shell got line: {:?}\n", input);
            for b in msg.bytes() {
                crate::vga::serial_putchar(b);
            }
        }
        {
            // История — best effort: не блокируемся на VFS_LOCK, если его
            // держит фоновая задача. Иначе шелл не смог бы выполнить `kill`
            // для зависшего владельца лока и завис бы сам (CRITICAL-3).
            if let Some(_g) = crate::scheduler::try_vfs_lock() {
                append_history(vfs, input.as_str());
            }
        }
        // exit закрывает только вложенную root-сессию. В основной сессии
        // выходить некуда: пусть будет сказано, что делать вместо этого.
        if input.trim() == "exit" {
            if can_exit {
                return;
            }
            writer.write_string("exit: this is the system shell; use shutdown or reboot\n");
            continue;
        }
        // Сейчас начинается вывод команды. Занимаем экран: пока шелл печатает,
        // композитор не вмешивается, иначе он поймает экран на середине
        // вывода — а дисковый ввод-вывод внутри команды отдаёт планировщик
        // — и текст поедет по строкам. Свой кадр шелт показывает один раз,
        // в конце команды.
        if !writer.is_tty() {
            crate::fb::set_quiet(true);
        }
        handle_command(input.as_str(), writer, mem, vfs, desk_index);
        // Вывод закончен: экран снова свободен. Пока он был занят, его
        // освобождали `exec::run_program` и `bg` — там, где экран переходит
        // к ring3-программе, которая рисует себя сама.
        if !writer.is_tty() {
            crate::fb::set_quiet(false);
        }
    }
}

/// Приглашение графического терминала — то же самое, что печатает обычный
/// шелл в `run_session`, но без цветов: ring3-программа берёт готовую строку
/// через SYS_SHELL и рисует её в своём окне.
pub fn prompt_text() -> alloc::string::String {
    let mut s = alloc::string::String::new();
    if crate::config::shell_show_desk() {
        s.push('[');
        s.push_str(&alloc::format!("{}", crate::desk::focused() + 1));
        s.push_str("] ");
    }
    if crate::config::shell_show_user() {
        s.push_str(&crate::user::current_name());
    }
    if crate::config::shell_show_host() {
        s.push_str(crate::config::shell_user_host_sep().as_str());
        s.push_str(crate::config::hostname().as_str());
    }
    if crate::config::shell_show_path() {
        if crate::config::shell_show_user() || crate::config::shell_show_host() {
            let sep = if crate::config::shell_show_host() {
                crate::config::shell_host_path_sep()
            } else {
                crate::config::shell_user_host_sep()
            };
            s.push_str(sep.as_str());
        }
        let p = crate::scheduler::vfs_ptr();
        if p.is_null() {
            s.push('/');
        } else {
            s.push_str(unsafe { (*p).pwd().as_str() });
        }
    }
    if crate::config::shell_show_symbol() {
        let symbol = if crate::user::current_uid() == crate::user::ROOT_UID {
            crate::config::shell_root_symbol()
        } else {
            crate::config::shell_user_symbol()
        };
        s.push_str(symbol.as_str());
    }
    s.push(' ');
    if crate::config::shell_show_layout() && crate::keyboard::layout_russian() {
        s.push_str("[RU] ");
    }
    s
}

fn prompt_put(buf: &mut [u8], n: &mut usize, s: &str, color: u8) {
    for c in s.chars() {
        if *n + 2 <= buf.len() {
            buf[*n] = crate::vga::code_page(c);
            buf[*n + 1] = color;
            *n += 2;
        }
    }
}

/// Приглашение с цветами для графического терминала: пары (символ CP1251,
/// атрибут VGA) в точности с теми цветами, какими обычный шелл печатает
/// приглашение. Фон у всех ячеек чёрный — зелёной подложки нет.
pub fn prompt_into(buf: &mut [u8]) -> usize {
    use crate::config as cfg;
    let mut n = 0usize;
    if cfg::shell_show_desk() {
        prompt_put(buf, &mut n, "[", cfg::shell_color_desk());
        prompt_put(
            buf,
            &mut n,
            &alloc::format!("{}", crate::desk::focused() + 1),
            cfg::shell_color_user(),
        );
        prompt_put(buf, &mut n, "] ", cfg::shell_color_desk());
    }
    if cfg::shell_show_user() {
        prompt_put(buf, &mut n, &crate::user::current_name(), cfg::shell_color_user());
    }
    if cfg::shell_show_host() {
        prompt_put(buf, &mut n, &cfg::shell_user_host_sep(), cfg::shell_color_default());
        prompt_put(buf, &mut n, &crate::config::hostname(), cfg::shell_color_host());
    }
    if cfg::shell_show_path() {
        if cfg::shell_show_user() || cfg::shell_show_host() {
            let sep = if cfg::shell_show_host() {
                cfg::shell_host_path_sep()
            } else {
                cfg::shell_user_host_sep()
            };
            prompt_put(buf, &mut n, &sep, cfg::shell_color_default());
        }
        let p = crate::scheduler::vfs_ptr();
        let pwd = if p.is_null() {
            alloc::string::String::from("/")
        } else {
            unsafe { (*p).pwd() }
        };
        prompt_put(buf, &mut n, &pwd, cfg::shell_color_path());
    }
    if cfg::shell_show_symbol() {
        let symbol = if crate::user::current_uid() == crate::user::ROOT_UID {
            cfg::shell_root_symbol()
        } else {
            cfg::shell_user_symbol()
        };
        prompt_put(buf, &mut n, &symbol, cfg::shell_color_symbol());
    }
    prompt_put(buf, &mut n, " ", cfg::shell_color_default());
    if cfg::shell_show_layout() && crate::keyboard::layout_russian() {
        prompt_put(buf, &mut n, "[RU] ", cfg::shell_color_layout());
    }
    n
}

/// Графический терминал не сбрасывает ФС на диск после каждой команды: это
/// давало заметную паузу (десятки миллисекунд дискового PIO) на каждом Enter.
/// Данные всё равно попадают в кэш VFS и фиксируются при выключении/перезагрузке.
static SKIP_SYNC: AtomicBool = AtomicBool::new(false);

/// Выполняет одну команду от имени графического терминала (/bin/term).
///
/// Шелл в графическом сеансе не запущен: его клавиатура и текстовый экран
/// отданы окну. Вместо этого term передаёт сюда набранную строку, а ядро
/// исполняет её всеми обычными командами — `ls`, `cd`, `cat`, `echo` и
/// остальными — и печатает вывод в текстовую тень 0xB8000. Оттуда term
/// забирает результат и показывает в своём окне.
pub fn exec_line(cmd: &str, writer: &mut Writer) {
    if cmd.trim().is_empty() {
        return;
    }
    let cmd = cmd.trim();
    /* Историю ведёт сам терминал (стрелки вверх/вниз): писать её ещё и на
     * диск ядром перед каждой командой — лишний вызов ФС. */
    let mem = crate::desk::session_mem().unwrap_or(crate::sysinfo::MemInfo {
        total_usable: 0,
        usable_regions: 0,
    });
    let vfs: &mut Vfs = unsafe { &mut *crate::scheduler::vfs_ptr() };
    SKIP_SYNC.store(true, Ordering::SeqCst);
    handle_command(cmd, writer, mem, vfs, crate::desk::focused() as u8);
    SKIP_SYNC.store(false, Ordering::SeqCst);
}

/// Разбирает и исполняет командную строку. Поддерживает цепочки `&&`:
/// сегменты выполняются по порядку, первый неуспех останавливает цепочку.
fn handle_command(
    command: &str,
    writer: &mut Writer,
    mem: sysinfo::MemInfo,
    vfs: &mut Vfs,
    desk_index: u8,
) {
    let raw = tokenize(command.trim());
    if raw.is_empty() {
        return;
    }

    let mut start = 0;
    for i in 0..=raw.len() {
        if i == raw.len() || raw[i] == "&&" {
            let seg = &raw[start..i];
            start = i + 1;
            if seg.is_empty() {
                continue;
            }
            if !run_one(seg, writer, mem, vfs, desk_index) {
                break;
            }
        }
    }
}

/// Исполняет один сегмент (без "&&"). false - команда не удалась.
fn run_one(
    raw: &[&str],
    writer: &mut Writer,
    mem: sysinfo::MemInfo,
    vfs: &mut Vfs,
    desk_index: u8,
) -> bool {
    // Перенаправления: `> file` (перезапись), `>> file` (дозапись),
    // `< file` (ввод из файла). Операторы вырезаются из args и обрабатываются
    // отдельно для команд, поддерживающих редирект (echo, cat).
    let mut out_overwrite: Option<&str> = None;
    let mut out_append: Option<&str> = None;
    let mut in_file: Option<&str> = None;
    let mut args: Vec<&str> = Vec::new();
    let mut i = 0;
    while i < raw.len() {
        match raw[i] {
            ">" => {
                out_overwrite = raw.get(i + 1).copied();
                i += 2;
            }
            ">>" => {
                out_append = raw.get(i + 1).copied();
                i += 2;
            }
            "<" => {
                in_file = raw.get(i + 1).copied();
                i += 2;
            }
            a => {
                args.push(a);
                i += 1;
            }
        }
    }

    // adduser/removeuser — исторические имена. Обе команды теперь подкоманды
    // /bin/sudouser, поэтому подставляем имя программы, а дальше работает
    // обычная ветка запуска. Так же, как `sudo`, эти имена остаются удобными
    // псевдонимами одной программы.
    if matches!(args.first(), Some(&"adduser") | Some(&"removeuser")) {
        args.insert(0, "sudouser");
    }

    // sudo <команда>. Пароль проверяет настоящая программа /bin/sudouser (она
    // одна умеет спросить пароль и не может быть подменена: /bin принадлежит
    // root), а сама команда выполняется уже с правами root.
    //
    // Права поднимаются на время одной команды и возвращаются обратно. Так
    // работают и встроенные команды шелла (ls, rm, cp), которых в /bin нет,
    // и настоящие программы (/bin/sudouser) — последние дополнительно
    // запускаются от uid 0 через exec::run_program.
    if let ["sudo", rest @ ..] = args.as_slice() {
        if rest.is_empty() {
            writer.write_string("usage: sudo <command> [arguments...]\n");
            return false;
        }
        // Редиректы разобраны выше; собираем внутреннюю команду заново,
        // операторы можно поставить в конец - порядок для них безразличен.
        let mut inner: Vec<&str> = rest.to_vec();
        if let Some(f) = out_overwrite {
            inner.push(">");
            inner.push(f);
        }
        if let Some(f) = out_append {
            inner.push(">>");
            inner.push(f);
        }
        if let Some(f) = in_file {
            inner.push("<");
            inner.push(f);
        }
        // -v: только спросить пароль (sudo -v), без запуска команды.
        let asked = exec::run_program(writer, &["sudouser", "-v"], mem);
        if !asked {
            writer.write_string("sudo: cannot run /bin/sudouser\n");
            return false;
        }
        if exec::last_exit_code() != 0 {
            return false;
        }
        // `sudo -v` только проверяет пароль, inner = ["-v"] не команда.
        if inner.len() == 1 && inner[0] == "-v" {
            return true;
        }
        let saved = crate::user::current_uid();
        crate::user::set_current_uid(crate::user::ROOT_UID);
        let ok = run_one(inner.as_slice(), writer, mem, vfs, desk_index);
        crate::user::set_current_uid(saved);
        let _g = crate::scheduler::vfs_lock();
        sync_if_configured();
        return ok;
    }

    // su [пользователь] — войти в сессию другого пользователя (вложенный
    // шелл). Без аргумента или с `root` — root-сессия: своего пароля у неё
    // нет, право входа даёт только уже полученный uid 0 (`sudo su` или работа
    // из-под root), иначе это был бы обход пароля sudo.
    //
    // Для обычной учётной записи: root переключается без пароля, остальные
    // вводят пароль этой учётной записи (как в обычном su). Проверка идёт
    // прямо здесь, в ядре: шелл — ядерная задача, и пароль не нужно передавать
    // отдельной программе.
    //
    // Сессия выполняется БЕЗ VFS_LOCK (как и любая foreground-программа):
    // вложенный шелл берёт лок на каждую свою команду сам, а нереентерабельный
    // лок, взятый здесь, запер бы его навсегда.
    if let ["su", rest @ ..] = args.as_slice() {
        let target = match rest {
            [] => "root",
            [name] => *name,
            _ => {
                writer.write_string("usage: su [user]\n");
                return false;
            }
        };
        let current = crate::user::current_uid();
        let target_uid = if target == "root" {
            if current != crate::user::ROOT_UID {
                writer.write_string("su: permission denied (use 'sudo su')\n");
                return false;
            }
            crate::user::ROOT_UID
        } else {
            match crate::user::lookup(target) {
                Some(account) if !account.is_root() => account.uid,
                _ => {
                    writer.write_string("su: no such user: ");
                    writer.write_string(target);
                    writer.write_string("\n");
                    return false;
                }
            }
        };
        // Чужой пароль нужен, только если мы не root и входим не в свою же
        // учётную запись.
        if current != crate::user::ROOT_UID
            && target_uid != current
            && !ask_user_password(writer, target)
        {
            return false;
        }
        crate::user::set_current_uid(target_uid);
        run_session(writer, mem, vfs, desk_index, true);
        crate::user::set_current_uid(current);
        // Вернулись из вложенной сессии по exit: экран снова занят
        // родительской командой, она освободит его в конце своего вывода.
        if !writer.is_tty() {
            crate::fb::set_quiet(true);
        }
        let _g = crate::scheduler::vfs_lock();
        sync_if_configured();
        return true;
    }

    // Foreground-программы (`run X` и неизвестные команды) исполняются БЕЗ
    // VFS_LOCK: лок нереентерабельный, а программа сама читает/пишет файлы
    // через ABI (with_vfs). Внутренние команды шелла — под локом.
    if let ["run", rest @ ..] = args.as_slice() {
        let run_args: Vec<&str> = rest.to_vec();
        let ok = !run_args.is_empty() && exec::run_program(writer, &run_args, mem);
        if !ok {
            writer.write_string("run: file not found\n");
        }
        let _g = crate::scheduler::vfs_lock();
        sync_if_configured();
        return ok;
    }

    // `bg` тоже запускается БЕЗ VFS_LOCK: бинарник читается через with_vfs
    // (лок только на время чтения), а сам spawn (создание адресного
    // пространства) не трогает VFS. Иначе фоновая задача в этот момент
    // крутилась бы на VFS_LOCK и отъедала у шелла CPU.
    if let ["bg", name, args @ ..] = args.as_slice() {
        bg_task(writer, name, args);
        let _g = crate::scheduler::vfs_lock();
        sync_if_configured();
        // Фоновая задача рисует себя сама (пишет в 0xB8000 напрямую, её
        // кадры рисует композитор), поэтому на её время экран свободен.
        crate::fb::set_quiet(false);
        return true;
    }

    // `kill` исполняется БЕЗ VFS_LOCK: жертва может держать лок, а лок
    // нереентерабельный — под ним шелл не смог бы убить владельца и система
    // зависла бы навсегда (CRITICAL-3). kill() сам принудительно снимает лок
    // жертвы. Ветку размещаем ДО захвата _vfs_guard.
    if let ["kill", pid] = args.as_slice() {
        match crate::tasks::parse_u64(Some(pid)) {
            Some(p) if p > 0 => {
                if crate::scheduler::kill(p as usize) {
                    writer.write_string("Killed task ");
                    writer.write_string(pid);
                    writer.write_string("\n");
                } else {
                    writer.write_string("kill: no such task: ");
                    writer.write_string(pid);
                    writer.write_string("\n");
                }
            }
            _ => {
                writer.write_string("kill: bad pid: ");
                writer.write_string(pid);
                writer.write_string("\n");
            }
        }
        return true;
    }

    // `ping` — сетевой стек: живёт на портах и в статической памяти ядра,
    // VFS не трогает. Выполняем БЕЗ VFS_LOCK (как `kill`): запрос может
    // ждать ARP/ICMP до пары секунд, и фоновые задачи с ФС не должны
    // крутиться на локе в это время.
    if let ["ping", addr] = args.as_slice() {
        crate::net::ping(writer, addr);
        let _g = crate::scheduler::vfs_lock();
        sync_if_configured();
        return true;
    }

    // Весь доступ к VFS из шелла сериализуется с фоновыми задачами.
    let _vfs_guard = crate::scheduler::vfs_lock();

    match args.as_slice() {
        ["clear"] => {
            writer.clear_screen();
        }
        ["version"] => {
            writer.write_string(&alloc::format!(
                "{} v{}\n",
                crate::config::os_name(),
                crate::config::os_version()
            ));
        }
        ["ls", path] => {
            fs::list_files(writer, vfs, path);
        }
        ["ls"] => {
            fs::list_files(writer, vfs, vfs.pwd().as_str());
        }
        ["pwd"] => {
            writer.write_string(vfs.pwd().as_str());
            writer.write_string("\n");
        }
        ["cd", path] => {
            if fs::change_directory(vfs, path) {
                writer.write_string("");
            } else {
                writer.write_string("cd: no such file or directory: ");
                writer.write_string(path);
                writer.write_string("\n");
            }
        }
        ["mkdir", dirs @ ..] => {
            for dir in dirs {
                if fs::make_directory(vfs, dir).is_err() {
                    refused(writer, "mkdir", "create directory", dir);
                }
            }
        }
        ["rmdir", dirs @ ..] => {
            for dir in dirs {
                if fs::remove_directory(vfs, dir).is_err() {
                    refused(writer, "rmdir", "remove directory", dir);
                }
            }
        }
        ["touch", files @ ..] => {
            for file in files {
                if fs::create_file(vfs, file).is_err() {
                    refused(writer, "touch", "touch", file);
                }
            }
        }
        ["rm", files @ ..] => {
            for file in files {
                if fs::remove_file(vfs, file).is_err() {
                    refused(writer, "rm", "remove", file);
                }
            }
        }
        ["cp", src, dst] => {
            if vfs.copy(src, dst).is_err() {
                if crate::vfs::permission_denied() {
                    writer.write_string("cp: permission denied: ");
                    writer.write_string(src);
                    writer.write_string("\n");
                } else {
                    writer.write_string("cp: cannot copy '");
                    writer.write_string(src);
                    writer.write_string("' to '");
                    writer.write_string(dst);
                    writer.write_string("'\n");
                }
            }
        }
        ["mv", src, dst] => {
            if vfs.mv(src, dst).is_err() {
                if crate::vfs::permission_denied() {
                    writer.write_string("mv: permission denied: ");
                    writer.write_string(src);
                    writer.write_string("\n");
                } else {
                    writer.write_string("mv: cannot move '");
                    writer.write_string(src);
                    writer.write_string("' to '");
                    writer.write_string(dst);
                    writer.write_string("'\n");
                }
            }
        }
        ["find", name] => {
            let results = vfs.find(name);
            if results.is_empty() {
                writer.write_string("find: no such file: ");
                writer.write_string(name);
                writer.write_string("\n");
            } else {
                for path in results {
                    writer.write_string(&path);
                    writer.write_string("\n");
                }
            }
        }
        ["echo", rest @ ..] => {
            let out = out_append.or(out_overwrite);
            if let Some(file) = out {
                let msg = rest.join(" ") + "\n";
                let res = if out_append.is_some() {
                    vfs.append(file, msg.as_bytes())
                } else {
                    vfs.write_file(file, msg.as_bytes())
                };
                if res.is_err() {
                    refused(writer, "echo", "write to", file);
                }
            } else {
                writer.write_string(&rest.join(" "));
                writer.write_string("\n");
            }
        }
        ["cat", files @ ..] => {
            let mut files: Vec<&str> = files.to_vec();
            if files.is_empty() {
                if let Some(f) = in_file {
                    files.push(f);
                }
            }
            let out = out_append.or(out_overwrite);
            if let Some(out_path) = out {
                let mut out_data: Vec<u8> = Vec::new();
                let mut ok = true;
                for file in &files {
                    match vfs.cat(file) {
                        Some(d) => out_data.extend_from_slice(&d),
                        None => {
                            writer.write_string("cat: no such file: ");
                            writer.write_string(file);
                            writer.write_string("\n");
                            ok = false;
                        }
                    }
                }
                if ok {
                    let res = if out_append.is_some() {
                        vfs.append(out_path, &out_data)
                    } else {
                        vfs.write_file(out_path, &out_data)
                    };
                    if res.is_err() {
                        refused(writer, "cat", "write to", out_path);
                    }
                }
            } else {
                for file in &files {
                    fs::read_file(writer, vfs, file);
                }
            }
        }
        ["history"] => {
            // Показываем не только то, что уже лежит на диске, но и накопленное
            // в памяти: иначе команда, отданная несколько шагов назад, была бы
            // не видна до следующей пачки (HISTORY_BATCH) или до выключения.
            let mut data = vfs
                .cat(crate::config::shell_history_file().as_str())
                .map(|d| d.to_vec())
                .unwrap_or_default();
            unsafe {
                if let Some(p) = PENDING.as_ref() {
                    data.extend_from_slice(p.as_bytes());
                }
            }
            let mut n = 1;
            let mut start = 0;
            for (i, b) in data.iter().enumerate() {
                if *b == b'\n' {
                    writer.write_string(&alloc::format!("{:>3}  ", n));
                    writer.write_string(core::str::from_utf8(&data[start..i]).unwrap_or(""));
                    writer.write_string("\n");
                    n += 1;
                    start = i + 1;
                }
            }
        }
        ["ps"] => {
            ps(writer);
        }
        ["init", sub @ ..] => {
            crate::init::cmd(writer, vfs, sub);
        }
        ["config", sub @ ..] => {
            crate::config::cmd(writer, vfs, sub);
        }
        ["ln", "-s", target, link] => {
            if vfs.symlink(target, link).is_err() {
                refused(writer, "ln", "create symlink", link);
            }
        }
        ["whoami"] => {
            writer.write_string(crate::user::current_name().as_str());
            writer.write_string("\n");
        }
        ["id"] => {
            let uid = crate::user::current_uid();
            writer.write_string(&alloc::format!(
                "uid={} ({})\n",
                uid,
                crate::user::current_name()
            ));
        }
        ["chown", path, uid] => match uid.parse::<u16>() {
            Ok(u) => {
                if vfs.chown(path, u).is_err() {
                    refused(writer, "chown", "change owner of", path);
                }
            }
            Err(_) => writer.write_string("chown: uid must be a number\n"),
        },
        ["chmod", path, mode] => match parse_octal(mode) {
            Some(m) => {
                if vfs.chmod(path, m).is_err() {
                    refused(writer, "chmod", "change mode of", path);
                }
            }
            None => writer.write_string("chmod: mode must be octal, e.g. 755\n"),
        },
        ["chroot", path] => {
            if vfs.chroot(path) {
                writer.write_string("chroot: new root is ");
                writer.write_string(path);
                writer.write_string("\n");
            } else {
                writer.write_string("chroot: not a directory\n");
            }
        }
        ["ioctl", sub, rest @ ..] => match *sub {
            // Управление терминалом. Те же номера команд доступны C-программам
            // через int 0x80 / трамплин ioctl() (см. src/syscall.rs).
            "cursor" => {
                let (row, col) = crate::vga::hw_cursor_pos();
                writer.write_string(&alloc::format!("cursor: row={} col={}\n", row, col));
            }
            "goto" => {
                let r: usize = rest.first().and_then(|s| s.parse().ok()).unwrap_or(0);
                let c: usize = rest.get(1).and_then(|s| s.parse().ok()).unwrap_or(0);
                crate::vga::set_hw_cursor(r, c);
            }
            "clear" => {
                writer.clear_screen();
            }
            "size" => {
                let (row, _) = crate::vga::hw_cursor_pos();
                let _ = row;
                writer.write_string(&alloc::format!(
                    "screen: {}x{}\n",
                    crate::vga::screen_cols(),
                    crate::vga::screen_rows()
                ));
            }
            "echo" => match rest.first() {
                Some(&"on") => {
                    crate::keyboard::echo_set(true);
                    writer.write_string("echo: on\n");
                }
                Some(&"off") => {
                    // Подсказку пишем ДО отключения - дальше шелл молчит,
                    // пока не наберёшь вслепую: ioctl echo on
                    writer.write_string("echo: off (restore: ioctl echo on)\n");
                    crate::keyboard::echo_set(false);
                }
                _ => {
                    writer.write_string(&alloc::format!(
                        "echo: {}\n",
                        if crate::keyboard::echo_get() { "on" } else { "off" }
                    ));
                }
            },
            _ => {
                writer.write_string("ioctl: unknown op (cursor|goto|clear|size|echo)\n");
            }
        },
        // Выключение и перезагрузка. Синхронизируем ФС под локом (он у нас
        // уже взят), а потом передаём управление в power: обе функции не
        // возвращаются, и после sync_all() писать в ФС уже нельзя.
        ["shutdown"] | ["poweroff"] => {
            flush_history(vfs);
            crate::vitafs::sync_all();
            drop(_vfs_guard);
            crate::power::shutdown(writer);
        }
        ["reboot"] => {
            flush_history(vfs);
            crate::vitafs::sync_all();
            drop(_vfs_guard);
            crate::power::reboot(writer);
        }
        ["disks"] => {
            let list = crate::blockdev::scan();
            if list.is_empty() {
                writer.write_string("no block devices\n");
            }
            let active = crate::blockdev::active();
            for d in &list {
                let mark = if d.id == active { "*" } else { " " };
                let desc = d.describe();
                writer.write_string(
                    alloc::format!(
                        "{} {}: {} MiB ({} sectors){}\n",
                        mark,
                        d.name(),
                        d.sectors / 2048,
                        d.sectors,
                        if desc.is_empty() {
                            alloc::string::String::new()
                        } else {
                            alloc::format!(" — {}", desc)
                        }
                    )
                    .as_str(),
                );
            }
        }
        ["install"] => {
            // Установщик - отдельная программа /bin/installer. VFS_LOCK
            // отпускаем: программа работает через ABI и сама вызывает
            // привилегированный SYS_INSTALL, который блокирует ФС на время
            // копирования.
            drop(_vfs_guard);
            if !exec::run_program(writer, &["installer"], mem) {
                writer.write_string("install: /bin/installer not found\n");
            }
        }
        _ => {
            // Неизвестная команда: пробуем .bin-программу в foreground.
            // VFS_LOCK освобождаем — программа сама работает с VFS через ABI.
            drop(_vfs_guard);
            let ok = exec::run_program(writer, &args, mem);
            if !ok {
                writer.write_string("Unknown command: ");
                writer.write_string(args[0]);
                writer.write_string("\nType 'help' for available commands.\n");
            }
            let _g = crate::scheduler::vfs_lock();
            sync_if_configured();
            return ok;
        }
    }

    sync_if_configured();
    true
}

/// Сброс ФС на диск после команды, если включён `fs.sync_on_command`.
/// Выключение и перезагрузка всегда синхронизируются отдельно: там пропуск
/// означал бы потерю только что записанных данных.
fn sync_if_configured() {
    if SKIP_SYNC.load(Ordering::SeqCst) {
        return;
    }
    if crate::config::fs_sync_on_command() {
        crate::vitafs::sync_all();
    }
}

fn tokenize(command: &str) -> Vec<&str> {
    command.split_whitespace().collect()
}

/// Кэш журнала истории в ОЗУ.
///
/// Раньше история писалась на диск перед КАЖДОЙ командой: файл целиком
/// перечитывался, перезаписывался и синхронно фиксировался через WAL. Это
/// десятки миллисекунд на команду на реальном диске, и всё это время тик
/// таймера стоит (дисковый PIO идёт с IF=0, плюс `commit_portion` замораживает
/// планирование) - экран не обновляется, и вывод команды выглядит построчным.
/// Теперь строки копятся в памяти и уходят на диск пачками по
/// `shell.history_batch` (см. /etc/vita.conf).
fn history_batch() -> usize {
    crate::config::shell_history_batch().max(1)
}

/// Незаписанные строки журнала. Доступ только под VFS_LOCK (см. вызовы).
static mut PENDING: Option<alloc::string::String> = None;
static mut PENDING_LINES: usize = 0;

/// Сбрасывает накопленный журнал на диск. Вызывается при выключении и
/// перезагрузке, а также автоматически каждые `shell.history_batch` команд.
fn flush_history(vfs: &mut Vfs) {
    unsafe {
        let pending = match PENDING.as_mut() {
            Some(p) if !p.is_empty() => core::mem::take(p),
            _ => {
                PENDING_LINES = 0;
                return;
            }
        };
        PENDING_LINES = 0;
        let path = crate::config::shell_history_file();
        let limit = crate::config::shell_history_limit();
        let mut out = vfs
            .cat(path.as_str())
            .map(|d| d.to_vec())
            .unwrap_or_default();
        // Журнал ограничен по размеру: обрезаем начало, а не конец.
        if out.len() + pending.len() > limit {
            let keep = limit / 2;
            out = out[out.len().saturating_sub(keep)..].to_vec();
        }
        out.extend_from_slice(pending.as_bytes());
        let _ = vfs.write_file(path.as_str(), &out);
    }
}

/// Дописывает команду в журнал истории (в RAM; на диск - пачками).
fn append_history(vfs: &mut Vfs, line: &str) {
    if line.trim().is_empty() {
        return;
    }
    unsafe {
        let p = PENDING.get_or_insert_with(alloc::string::String::new);
        p.push_str(line);
        p.push('\n');
        PENDING_LINES += 1;
        if PENDING_LINES >= history_batch() {
            flush_history(vfs);
        }
    }
}

fn bg_task(writer: &mut Writer, name: &str, args: &[&str]) {
    if let Some(pid) = crate::tasks::spawn(name, args) {
        writer.write_string("Started background task ");
        writer.write_string(name);
        writer.write_string(&alloc::format!(" (pid {})\n", pid));
        return;
    }
    // Программа из /bin (ELF или legacy raw machine code). Работает в фоне в
    // ring 3, в собственном адресном пространстве; может рисовать в VGA — с
    // одним экраном это пересекается с выводом шелла.
    let binpath = alloc::format!("/bin/{}", name);
    let code = crate::scheduler::with_vfs(|vfs| vfs.cat(&binpath).map(|d| d.to_vec()));
    if let Some(code) = code {
        crate::progabi::install();
        let argv = [binpath.as_str()];
        let uid = crate::user::current_uid();
        match crate::exec::launch_user(name, &code, &argv, 0, uid) {
            Some(pid) => {
                writer.write_string("Started background task ");
                writer.write_string(name);
                writer.write_string(&alloc::format!(" (pid {})\n", pid));
            }
            None => writer.write_string("bg: no free task slots\n"),
        }
    } else {
        writer.write_string("bg: unknown program: ");
        writer.write_string(name);
        writer.write_string("\n");
    }
}

fn ps(writer: &mut Writer) {
    let mut procs = Vec::new();
    crate::scheduler::list(&mut procs);
    if procs.is_empty() {
        writer.write_string("no tasks\n");
        return;
    }
    writer.write_string("  PID  NAME                STATE       TICKS\n");
    for p in &procs {
        let name_str = core::str::from_utf8(&p.name).unwrap_or("?");
        let name_str = name_str.split('\0').next().unwrap_or("");
        // Приостановленные задачи (неактивные рабочие столы) показываем
        // отдельным состоянием: их `ready` вводит в заблуждение — квантов
        // CPU они не получают вовсе.
        let state = if p.suspended { "paused" } else { p.state };
        writer.write_string(&alloc::format!(
            "{:>5}  {:<20}  {:<10}  {}\n",
            p.pid,
            name_str,
            state,
            p.ticks
        ));
    }
}