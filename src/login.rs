// src/login.rs
//
// Связка ядра с программой входа /bin/login.
//
// Сам диалог (приглашение, попытки, оформление) живёт в userspace -
// programs/login/main.c, а init-система выбирает программу из /etc/rc.conf
// (строка `login bin login session`). Здесь остаётся только то, что обязано
// быть в ring 0:
//
//   - проверка пароля по /etc/shadow и передача выбранной учётной записи
//     обратно ядру (SYS_LOGIN вызывает `attempt`);
//   - запуск программы входа и переход сеанса на выбранного пользователя.
//
// root за консолью по умолчанию не пускаем: он без пароля и существует только
// для внутренних нужд (установщик, фоновые службы) и для sudouser. Вход root
// разрешается ключом `login.allow_root_console` в /etc/vita.conf. Если пароль
// администратора забыт, путь восстановления один: загрузиться с live-образа
// и починить /etc/passwd вручную.
//
// Пока в /etc/passwd нет ни одной учётной записи (загрузка с live-образа или
// свежий диск, минуя установщик), вход не спрашивается: иначе систему было бы
// не запустить вовсе. Настоящую защиту даёт только установленная копия, у
// которой учётную запись создаёт установщик.

use alloc::string::ToString;
use spinning_top::Spinlock;

use crate::sysinfo::MemInfo;
use crate::user::{self, Account};
use crate::vga::{Writer, COLOR_DARK_GREY, COLOR_WHITE};

/// Учётная запись, выбранная программой входа в текущем сеансе. Заполняется
/// `attempt` (SYS_LOGIN) и забирается `take_session` после выхода /bin/login.
static PENDING_SESSION: Spinlock<Option<u16>> = Spinlock::new(None);

/// Итог входа в систему.
pub enum Outcome {
    /// Вход состоялся, работаем под этой учётной записью.
    LoggedIn(Account),
    /// Учётных записей на ФС нет (live-образ, диск мимо установщика):
    /// пароль не спрашиваем, работаем от root.
    NoAccounts,
    /// Попытки исчерпаны или программу входа запустить не удалось. Шелл
    /// запускать нельзя - иначе пароль оказался бы не защитой, а формальностью.
    Failed,
}

/// Сбрасывает выбранную учётную запись перед новым запуском /bin/login.
pub fn reset_session() {
    *PENDING_SESSION.lock() = None;
}

/// Забирает учётную запись, выбранную программой входа. None - вход не
/// состоялся.
pub fn take_session() -> Option<u16> {
    PENDING_SESSION.lock().take()
}

/// Проверяет пару имя/пароль для программы входа (SYS_LOGIN).
///
/// Возвращает uid при успехе или отрицательный код:
///   -1 - неверные имя/пароль, -2 - битая строка, -3 - учётных записей нет,
///   -4 - root за консолью запрещён.
pub fn attempt(name: &str, password: &str) -> i64 {
    if name.is_empty() {
        return -2;
    }
    if name == "root" && !crate::config::login_allow_root_console() {
        crate::vga::serial_write_atomic("[L] root console login denied\n");
        return -4;
    }
    match user::all() {
        Err(()) => {
            crate::vga::serial_write_atomic("[L] cannot read /etc/passwd\n");
            return -5;
        }
        Ok(accounts) if accounts.is_empty() => {
            crate::vga::serial_write_atomic("[L] no accounts\n");
            return -3;
        }
        Ok(_) => {}
    }
    if !user::verify(name, password) {
        crate::vga::serial_write_atomic("[L] auth FAILED\n");
        return -1;
    }
    let Some(account) = user::lookup(name) else {
        // Хеш есть, а записи в passwd нет - запись битая.
        crate::vga::serial_write_atomic("[L] auth FAILED (broken account)\n");
        return -1;
    };
    *PENDING_SESSION.lock() = Some(account.uid);
    crate::vga::serial_write_atomic("[L] auth OK\n");
    account.uid as i64
}

/// Запускает программу входа, выбранную init-системой, и переводит задачу
/// сеанса на выбранного пользователя.
pub fn login(writer: &mut Writer, mem: MemInfo) -> Outcome {
    let mode = crate::config::login_mode();
    if mode == "never" {
        writer.set_color(COLOR_DARK_GREY);
        writer.write_string(
            "\nlogin disabled (login.mode = never) - running as root\n\n",
        );
        writer.set_color(COLOR_WHITE);
        user::set_current_uid(user::ROOT_UID);
        return Outcome::NoAccounts;
    }
    crate::vga::serial_write_atomic("[L] login prompt\n");
    match user::all() {
        Err(()) => {
            crate::vga::serial_write_atomic("[L] cannot read /etc/passwd; login aborted\n");
            writer.set_color(COLOR_DARK_GREY);
            writer.write_string(
                "\ncannot read /etc/passwd - refusing to start shell\n\n",
            );
            writer.set_color(COLOR_WHITE);
            return Outcome::Failed;
        }
        Ok(accounts) if accounts.is_empty() && mode != "always" => {
            writer.set_color(COLOR_DARK_GREY);
            writer.write_string(
                "\nno user accounts on this filesystem - running as root\n\n",
            );
            writer.set_color(COLOR_WHITE);
            user::set_current_uid(user::ROOT_UID);
            return Outcome::NoAccounts;
        }
        Ok(_) => {}
    }

    // Служба `login` из /etc/rc.conf. Если строки нет (старый образ), берём
    // обычное имя: молча пускать в шелл без пароля нельзя.
    let program = match crate::init::login_program() {
        Some(p) => p,
        None => {
            crate::vga::serial_write_atomic(
                "[L] no login service in /etc/rc.conf; using /bin/login\n",
            );
            "login".to_string()
        }
    };

    reset_session();
    let ok = crate::exec::run_program(writer, &[program.as_str()], mem);
    if !ok {
        writer.set_color(COLOR_DARK_GREY);
        writer.write_string("\nlogin: cannot run /bin/");
        writer.write_string(program.as_str());
        writer.write_string("\n");
        writer.set_color(COLOR_WHITE);
        return Outcome::Failed;
    }

    let Some(uid) = take_session() else {
        return Outcome::Failed;
    };
    let Some(account) = user::lookup_uid(uid) else {
        return Outcome::Failed;
    };
    user::set_current_uid(account.uid);
    crate::vga::serial_write_atomic("[L] session user=");
    crate::vga::serial_write_atomic(&account.name);
    crate::vga::serial_write_atomic("\n");
    Outcome::LoggedIn(account)
}
