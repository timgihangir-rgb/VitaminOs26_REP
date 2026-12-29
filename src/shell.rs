//! Приглашение шелла и аварийный сброс ФС.
//!
//! Командная строка и все команды живут в ring3-программе `/bin/sh`
//! (programs/sh/main.c). Здесь осталось только то, что нужно терминалу и
//! обработчику паники: генерация текста приглашения по конфигу и best-effort
//! sync ФС при фатальной ошибке.

/// Приглашение графического терминала — то же самое, что печатает обычный
/// шелл, но без цветов: ring3-программа берёт готовую строку через
/// SYS_SHELL и рисует её в своём окне.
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
        match current_pwd() {
            Some(pwd) => s.push_str(pwd.as_str()),
            None => s.push('/'),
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
        let pwd = current_pwd().unwrap_or_else(|| alloc::string::String::from("/"));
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

/// Best-effort сброс кэшей ФС из panic-обработчика. Не ждёт VFS_LOCK:
/// если лок занят другой задачей, пропускаем sync (конкурентный доступ к
/// полуразобранному состоянию ФС/WAL опаснее потери последних записей).
pub fn panic_flush() {
    if let Some(_g) = crate::scheduler::try_vfs_lock() {
        let _ = crate::vitafs::sync_all();
    }
}

/// Текущий cwd под VFS_LOCK; None, если VFS ещё не установлен.
fn current_pwd() -> Option<alloc::string::String> {
    if crate::scheduler::vfs_ptr().is_null() {
        None
    } else {
        Some(crate::scheduler::with_vfs(|vfs| vfs.pwd()))
    }
}
