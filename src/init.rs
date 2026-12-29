//! Init-система (аналог sysinit/supervisord): задача-супервизор, которая при
//! загрузке читает /etc/rc.conf, запускает фоновые службы и перезапускает
//! упавшие (с лимитом рестартов и защитой от шторма).
//!
//! `init status` показывает не только службы из rc.conf, но и системные
//! задачи ядра (shell, init, usbkbd, fbflush, рабочие столы) и остальные
//! живые задачи. Любую из них можно остановить и поднять заново по имени
//! через `init stop`/`init start`.
//!
//! Таблица служб защищена спинлоком SERVICES. Правило порядка локов, чтобы
//! не было дедлока:
//!   - никогда не держать SERVICES лок, выполняя VFS-операции (with_vfs):
//!     VFS_LOCK реентерабелен для одной задачи, но два разных лока в разном
//!     порядке всё равно дали бы взаимную блокировку.
//!
//! Супервизор проверяет службы каждые SUPERVISE_INTERVAL тиков. Служба с
//! `respawn` перезапускается максимум MAX_RESTARTS раз за RESTART_WINDOW
//! тиков; если служба живёт дольше окна, счётчик сбрасывается. После
//! превышения лимита служба переходит в состояние failed и требует ручного
//! `init start`.

use alloc::boxed::Box;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use spinning_top::Spinlock;

use crate::scheduler::{ProcInfo, TaskState};
use crate::vfs::Vfs;
use crate::vga::Writer;

const MAX_SERVICES: usize = 16;

// TEMP(3.2): clock/crashy исключены - латентная порча контекста при спавне
// задач под вытеснением (см. bigtodo, блокер zero-ctx). Вернуть после фикса.
// Держать синхронно с RC_CONF в tools/mkfs.py.
//
// `login ... session` - не фоновая служба, а программа входа: init запускает
// её на этапе сеанса и ждёт, пока пользователь войдёт. Оформление входа
// настраивается в /etc/login.conf (см. programs/login).
const DEFAULT_RC_CONF: &[u8] =
    b"# VitaminOS26 init services\nticker builtin respawn\nlogin bin login session\ngfxsrv bin desktop\nsndsrv bin desktop\n";

#[derive(Clone, Copy, PartialEq, Debug)]
enum Kind {
    Builtin,
    Bin,
}

#[derive(Clone, Copy, PartialEq, Debug)]
enum ServiceState {
    Stopped,
    Running,
    Failed,
}

#[derive(Clone)]
struct ServiceEntry {
    name: String,
    kind: Kind,
    args: Vec<u64>,
    respawn: bool,
    /// Служба рабочего стола: стартует не при загрузке, а сразу после входа
    /// пользователя (см. `boot_desktop`).
    desktop: bool,
    pid: usize,
    state: ServiceState,
    restarts: u32,
    window_start: u64,
}

struct ServiceTable {
    entries: Vec<ServiceEntry>,
}

static SERVICES: Spinlock<ServiceTable> = Spinlock::new(ServiceTable { entries: Vec::new() });

/// Программа входа из /etc/rc.conf (служба с флагом `session`). Запускается
/// не супервизором, а на этапе сеанса (см. login::login).
static LOGIN_PROGRAM: Spinlock<Option<String>> = Spinlock::new(None);

/// Имя программы входа для `login::login`. None - в rc.conf службы нет.
pub fn login_program() -> Option<String> {
    LOGIN_PROGRAM.lock().clone()
}

fn kind_str(k: Kind) -> &'static str {
    match k {
        Kind::Builtin => "builtin",
        Kind::Bin => "bin",
    }
}

/// Читает /etc/rc.conf и заполняет таблицу служб. Вызывается при загрузке.
fn load_config() {
    let text = scheduler_with_vfs(|vfs| {
        vfs.cat("/etc/rc.conf")
            .map(|d| String::from_utf8_lossy(&d).into_owned())
    })
    .unwrap_or_default();

    let mut entries = Vec::new();
    let mut login = None;
    for raw in text.lines() {
        let line = raw.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let mut toks = line.split_whitespace();
        let name = match toks.next() {
            Some(n) => n,
            None => continue,
        };
        let kind = match toks.next() {
            Some("builtin") => Kind::Builtin,
            Some("bin") => Kind::Bin,
            _ => continue,
        };
        let mut args = Vec::new();
        let mut respawn = false;
        let mut session = false;
        let mut desktop = false;
        for t in toks {
            if t == "respawn" {
                respawn = true;
            } else if t == "session" {
                session = true;
            } else if t == "desktop" {
                desktop = true;
            } else if let Ok(v) = t.parse::<u64>() {
                args.push(v);
            }
        }
        // `login bin login session`: программа входа, а не фоновая служба.
        // Строку без флага тоже понимаем - так выглядят старые rc.conf.
        if kind == Kind::Bin && (session || name == "login") {
            login = Some(name.to_string());
            continue;
        }
        entries.push(ServiceEntry {
            name: name.to_string(),
            kind,
            args,
            respawn,
            desktop,
            pid: 0,
            state: ServiceState::Stopped,
            restarts: 0,
            window_start: 0,
        });
    }

    *LOGIN_PROGRAM.lock() = login;
    let mut g = SERVICES.lock();
    g.entries = entries;
    let limit = crate::config::init_max_services().min(MAX_SERVICES);
    if g.entries.len() > limit {
        g.entries.truncate(limit);
    }
}

/// Старт init-системы: создаёт /var/log, дефолтный /etc/rc.conf (если нет),
/// запускает службы и задачу-супервизор. Вызывается из main перед run_shell.
pub fn boot(writer: &mut Writer) {
    crate::vga::serial_write_atomic("[B] enter\n");
    crate::devices::install();
    scheduler_with_vfs(|vfs| {
        let _ = vfs.mkdir("/var");
        let _ = vfs.mkdir("/var/log");
        if vfs.cat("/etc/rc.conf").is_none() {
            let _ = vfs.write_file("/etc/rc.conf", DEFAULT_RC_CONF);
        }
    });

    crate::vga::serial_write_atomic("[B] cfg-done\n");
    crate::progabi::install();
    if !crate::config::init_enabled() {
        log_line(None, "[init] disabled in /etc/vita.conf\n");
        crate::vga::serial_write_atomic("[B] init disabled\n");
        return;
    }
    load_config();
    crate::vga::serial_write_atomic("[B] conf-loaded\n");

    let n = SERVICES.lock().entries.len();
    for i in 0..n {
        // Стол поднимается только после входа пользователя (boot_desktop).
        if SERVICES.lock().entries[i].desktop {
            continue;
        }
        let svc = SERVICES.lock().entries[i].name.clone();
        crate::vga::serial_write_atomic("[B] spawn ");
        crate::vga::serial_write_atomic(&svc);
        crate::vga::serial_write_atomic("\n");
        if start_service(i, None, true) {
            crate::vga::serial_write_atomic("[B] started ");
            crate::vga::serial_write_atomic(&svc);
            crate::vga::serial_write_atomic("\n");
            let name = SERVICES.lock().entries[i].name.clone();
            log_line(None, &alloc::format!("[init] boot: {} started\n", name));
            writer.set_color(crate::vga::COLOR_LIGHT_CYAN);
            writer.write_string("  [ ** ] ");
            writer.set_color(crate::vga::COLOR_WHITE);
            writer.write_string(&alloc::format!("service: {}", svc));
            writer.write_string("\n");
            // Старт сервиса занимает заметное время; без кадра пользователь
            // смотрит на застывший экран и не понимает, что идёт загрузка.
            writer.sync();
        }
        crate::vga::serial_write_atomic("[B] logged ");
        crate::vga::serial_write_atomic(&svc);
        crate::vga::serial_write_atomic("\n");
    }

    if crate::scheduler::spawn("init", Box::new(|| supervisor_loop())).is_some() {
        log_line(None, "[init] boot: supervisor started\n");
        crate::splash::step(
            writer,
            &alloc::format!("init: {} service(s) configured", n),
        );
    } else {
        crate::splash::fail(writer, "init: no free task slot for supervisor");
    }
}

/// Поднимает службы рабочего стола (строки `... desktop` в /etc/rc.conf)
/// после успешного входа. Вызывается из main сразу за desktop-переключением
/// сеанса: графическая оболочка работает от имени вошедшего пользователя.
pub fn boot_desktop(uid: u16) -> bool {
    if !crate::config::init_enabled() {
        return false;
    }
    let mut started = false;
    let n = SERVICES.lock().entries.len();
    for i in 0..n {
        if !SERVICES.lock().entries[i].desktop {
            continue;
        }
        let name = SERVICES.lock().entries[i].name.clone();
        crate::vga::serial_write_atomic("[B] desktop start ");
        crate::vga::serial_write_atomic(&name);
        crate::vga::serial_write_atomic("\n");
        if start_service_as(i, None, true, uid) {
            started = true;
            crate::vga::serial_write_atomic("[B] desktop started ");
            crate::vga::serial_write_atomic(&name);
            crate::vga::serial_write_atomic("\n");
            log_line(None, &alloc::format!("[init] desktop: {} started\n", name));
        } else {
            crate::vga::serial_write_atomic("[B] desktop FAILED ");
            crate::vga::serial_write_atomic(&name);
            crate::vga::serial_write_atomic("\n");
            log_line(None, &alloc::format!("[init] desktop: {} FAILED\n", name));
        }
    }
    started
}

/// Цикл супервизора: раз в SUPERVISE_INTERVAL тиков проверяет службы.
fn supervisor_loop() -> ! {
    loop {
        let target = crate::scheduler::ticks() + crate::config::init_supervise_interval();
        crate::scheduler::sleep_until(target);
        supervise_once();
    }
}

/// Один проход супервизора: находит умершие службы и запускает рестарт.
fn supervise_once() {
    let now = crate::scheduler::ticks();
    let mut respawn_indices: Vec<usize> = Vec::new();
    let mut logs: Vec<String> = Vec::new();

    {
        let mut g = SERVICES.lock();
        for (i, e) in g.entries.iter_mut().enumerate() {
            if e.state != ServiceState::Running || e.pid == 0 {
                continue;
            }
            let alive = crate::scheduler::task_state(e.pid)
                .map_or(false, |s| s != TaskState::Finished);
            if alive {
                if e.restarts > 0
                    && now.saturating_sub(e.window_start) > crate::config::init_restart_window()
                {
                    e.restarts = 0;
                }
                continue;
            }

            if e.respawn && e.restarts < crate::config::init_max_restarts() {
                e.restarts += 1;
                if e.restarts == 1 {
                    e.window_start = now;
                }
                respawn_indices.push(i);
            } else if e.respawn {
                e.state = ServiceState::Failed;
                e.pid = 0;
                logs.push(alloc::format!(
                    "[init] {} exceeded restart limit, marked failed\n",
                    e.name
                ));
            } else {
                e.state = ServiceState::Stopped;
                e.pid = 0;
                logs.push(alloc::format!("[init] {} exited (no respawn)\n", e.name));
            }
        }
    }

    // VFS-операции выполняются только вне критической секции SERVICES, иначе
    // возможен дедлок: шелл держит VFS_LOCK, супервизор держит SERVICES.
    for l in &logs {
        log_line(None, l);
    }
    for i in respawn_indices {
        respawn_service(i);
    }
}

/// Перезапуск умершей службы: убивает старую задачу (освобождает слот) и
/// спавнит новую, сохраняя счётчик рестартов.
fn respawn_service(i: usize) {
    let entry = SERVICES.lock().entries[i].clone();
    if entry.state != ServiceState::Running || entry.pid == 0 {
        return;
    }
    if entry.pid != 0 {
        crate::scheduler::kill(entry.pid);
    }
    let pid = do_spawn(entry.kind, &entry.name, &entry.args, None, crate::user::ROOT_UID);
    {
        let mut g = SERVICES.lock();
        let e = &mut g.entries[i];
        e.pid = pid.unwrap_or(0);
        if pid.is_none() {
            e.state = ServiceState::Failed;
        }
    }
    match pid {
        Some(pid) => log_line(None, &alloc::format!(
            "[init] respawn {} pid={} attempt={}\n",
            entry.name,
            pid,
            entry.restarts
        )),
        None => log_line(None, &alloc::format!(
            "[init] respawn {} FAILED (no free slot)\n",
            entry.name
        )),
    }
}

/// Запуск службы по индексу. `reset=true` обнуляет счётчик рестартов
/// (первоначальный запуск и ручной `init start`), `false` — рестарт супервизора.
fn start_service(i: usize, vfs: Option<&mut Vfs>, reset: bool) -> bool {
    start_service_as(i, vfs, reset, crate::user::ROOT_UID)
}

/// То же, но от имени конкретного пользователя. Используется для служб
/// рабочего стола, которые поднимаются после входа (boot_desktop).
fn start_service_as(i: usize, vfs: Option<&mut Vfs>, reset: bool, uid: u16) -> bool {
    let (name, kind, args) = {
        let mut g = SERVICES.lock();
        let e = &mut g.entries[i];
        if e.state == ServiceState::Running {
            return true;
        }
        e.state = ServiceState::Running;
        if reset {
            e.restarts = 0;
            e.window_start = crate::scheduler::ticks();
        }
        (e.name.clone(), e.kind, e.args.clone())
    };

    match do_spawn(kind, &name, &args, vfs, uid) {
        Some(pid) => {
            SERVICES.lock().entries[i].pid = pid;
            true
        }
        None => {
            SERVICES.lock().entries[i].state = ServiceState::Failed;
            false
        }
    }
}

/// Запуск задачи под службу: builtin через `tasks::spawn`, bin — чтение
/// /bin/имя и запуск как сырого машинного кода (как `bg`).
fn do_spawn(
    kind: Kind,
    name: &str,
    args: &[u64],
    vfs: Option<&mut Vfs>,
    uid: u16,
) -> Option<usize> {
    match kind {
        Kind::Builtin => {
            let strs: Vec<String> = args.iter().map(|v| v.to_string()).collect();
            let refs: Vec<&str> = strs.iter().map(|s| s.as_str()).collect();
            crate::tasks::spawn(name, &refs)
        }
        Kind::Bin => start_bin_service(name, vfs, uid),
    }
}

fn start_bin_service(name: &str, vfs: Option<&mut Vfs>, uid: u16) -> Option<usize> {
    crate::progabi::install();
    let path = alloc::format!("/bin/{}", name);
    let code = match vfs {
        Some(v) => v.cat(&path).map(|d| d.to_vec()),
        None => scheduler_with_vfs(|v| v.cat(&path).map(|d| d.to_vec())),
    }?;
    let argv = [path.as_str()];
    // Обычные службы поднимаются до входа (root). Службы с флагом `desktop`
    // получают uid вошедшего пользователя — см. boot_desktop.
    crate::exec::launch_user(name, &code, &argv, 0, uid)
}

/// Оборачивает VFS-доступ общим локом (безопасно вне шелла и без вложения
/// в SERVICES лок).
fn scheduler_with_vfs<R>(f: impl FnOnce(&mut Vfs) -> R) -> R {
    crate::scheduler::with_vfs(f)
}

/// Дописывает строку в /var/log/init.log (с ограничением размера).
///
/// Из шелла передаётся `Some(vfs)` — шелл уже держит VFS_LOCK; реентерабельный
/// лок допустил бы вложенный with_vfs, но передача `&mut Vfs` короче и
/// избавляет от лишнего захвата. Из задач супервизора/загрузки — `None`
/// (берёт общий лок).
fn log_line(vfs: Option<&mut Vfs>, line: &str) {
    match vfs {
        Some(v) => append_log(v, line),
        None => scheduler_with_vfs(|v| append_log(v, line)),
    }
}

fn append_log(vfs: &mut Vfs, line: &str) {
    let mut out = vfs
        .cat("/var/log/init.log")
        .map(|d| d.to_vec())
        .unwrap_or_default();
    if out.len() + line.len() > 8192 {
        out = out[out.len().saturating_sub(4096)..].to_vec();
    }
    out.extend_from_slice(line.as_bytes());
    let _ = vfs.write_file("/var/log/init.log", &out);
}

/// Результат запуска программы по имени (не службы из /etc/rc.conf).
enum Spawned {
    Ok(usize),
    Failed,
    Unknown,
}

/// Команда шелла `init ...`. Вызывается с уже удерживаемым шеллом VFS_LOCK,
/// поэтому bin-чтения идут через `vfs` напрямую.
pub fn cmd(writer: &mut Writer, vfs: &mut Vfs, args: &[&str]) {
    match args {
        [] | ["status"] => status(writer),
        ["list"] => list(writer),
        ["start", name, rest @ ..] => start_cmd(writer, vfs, name, rest),
        ["stop", arg] => stop_cmd(writer, vfs, arg),
        ["restart", name] => restart_cmd(writer, vfs, name),
        _ => {
            writer.write_string(
                "usage: init status|list|start NAME [ARGS]|stop NAME|PID|restart NAME\n",
            );
        }
    }
}

fn find_index(name: &str) -> Option<usize> {
    SERVICES.lock().entries.iter().position(|e| e.name == name)
}

fn find_index_by_pid(pid: usize) -> Option<usize> {
    if pid == 0 {
        return None;
    }
    // PID мог достаться другой задаче после kill без respawn: службу
    // опознаём только когда совпало и имя.
    let name = task_name(pid)?;
    SERVICES
        .lock()
        .entries
        .iter()
        .position(|e| e.pid == pid && e.name == name)
}

/// Снимает службу с учёта и убивает её задачу. Возвращает имя и старый pid.
/// VFS-логирование идёт после отпускания SERVICES (порядок локов, см. шапку).
fn service_stop(i: usize, vfs: &mut Vfs) -> (String, usize) {
    let (name, pid) = {
        let mut g = SERVICES.lock();
        let e = &mut g.entries[i];
        let pid = e.pid;
        e.pid = 0;
        e.state = ServiceState::Stopped;
        (e.name.clone(), pid)
    };
    if pid != 0 {
        crate::scheduler::kill(pid);
    }
    log_line(
        Some(vfs),
        &alloc::format!("[init] stop {} pid={}\n", name, pid),
    );
    (name, pid)
}

/// Имя задачи по PID (для сообщений). None — слота нет.
fn task_name(pid: usize) -> Option<String> {
    let mut procs = Vec::new();
    crate::scheduler::list(&mut procs);
    procs
        .iter()
        .find(|p| p.pid == pid)
        .map(|p| String::from(proc_name(p)))
}

/// Все задачи с указанным именем (включая завершившиеся, ждущие reap).
fn tasks_by_name(name: &str) -> Vec<ProcInfo> {
    let mut procs = Vec::new();
    crate::scheduler::list(&mut procs);
    procs
        .into_iter()
        .filter(|p| proc_name(p) == name)
        .collect()
}

fn live_task_by_name(name: &str) -> Option<usize> {
    tasks_by_name(name)
        .into_iter()
        .find(|p| p.state != "finished")
        .map(|p| p.pid)
}

fn proc_name(p: &ProcInfo) -> &str {
    let s = core::str::from_utf8(&p.name).unwrap_or("?");
    s.split('\0').next().unwrap_or("?")
}

/// Задачи, которые поднимает само ядро (в /etc/rc.conf их нет). Показываются
/// в `init status` всегда — как службы, даже если сейчас остановлены.
fn system_task_names() -> Vec<String> {
    let mut names = Vec::new();
    names.push(String::from("shell"));
    names.push(String::from("init"));
    names.push(String::from("usbkbd"));
    if crate::fb::active() {
        names.push(String::from("fbflush"));
    }
    for i in 1..crate::desk::count() {
        names.push(alloc::format!("desk{}", i + 1));
    }
    names
}

/// Системные задачи-одиночки: второй экземпляр не нужен.
fn system_singleton(name: &str) -> bool {
    matches!(
        name,
        "init" | "usbkbd" | "fbflush" | "desk2" | "desk3" | "desk4"
    )
}

/// Встроенные программы из `tasks::spawn` (их же запускает `bg`).
fn builtin_program(name: &str) -> bool {
    matches!(
        name,
        "prime" | "fib" | "parallel" | "ticker" | "crashy" | "vfslocktest" | "holdlock"
    )
}

fn spawn_closure(name: &str, entry: Box<dyn FnOnce()>) -> Spawned {
    match crate::scheduler::spawn(name, entry) {
        Some(pid) => Spawned::Ok(pid),
        None => Spawned::Failed,
    }
}

/// Запускает программу по имени, которой нет в /etc/rc.conf.
fn spawn_named(name: &str, args: &[&str], vfs: &mut Vfs) -> Spawned {
    match name {
        "usbkbd" => spawn_closure(name, Box::new(|| crate::usb::run())),
        "fbflush" => spawn_closure(name, Box::new(|| crate::fb::run_compositor())),
        "init" => spawn_closure(name, Box::new(|| supervisor_loop())),
        "desk2" | "desk3" | "desk4" => match name[4..].parse::<usize>() {
            Ok(n) => match crate::desk::respawn(n - 1, vfs) {
                Some(pid) => Spawned::Ok(pid),
                None => Spawned::Failed,
            },
            Err(_) => Spawned::Unknown,
        },
        _ if builtin_program(name) => match crate::tasks::spawn(name, args) {
            Some(pid) => Spawned::Ok(pid),
            None => Spawned::Failed,
        },
        _ => Spawned::Unknown,
    }
}

/// Печатает результат запуска. `action` — "start" или "restart".
fn report_spawn(writer: &mut Writer, name: &str, action: &str, args: &[&str], vfs: &mut Vfs) {
    match spawn_named(name, args, vfs) {
        Spawned::Ok(pid) => {
            writer.write_string(&alloc::format!("init: {}ed {} (pid {})\n", action, name, pid))
        }
        Spawned::Failed => writer.write_string(&alloc::format!(
            "init: failed to {} {} (no free task slot)\n",
            action,
            name
        )),
        Spawned::Unknown => writer.write_string(&alloc::format!(
            "init: no such program: {}\n",
            name
        )),
    }
}

fn start_cmd(writer: &mut Writer, vfs: &mut Vfs, name: &str, args: &[&str]) {
    if let Some(i) = find_index(name) {
        if start_service(i, Some(vfs), true) {
            writer.write_string(&alloc::format!("init: started {}\n", name));
        } else {
            writer.write_string(&alloc::format!(
                "init: failed to start {} (no free task slot)\n",
                name
            ));
        }
        return;
    }
    if name == "shell" || name == "desk1" {
        writer.write_string("init: cannot start the main shell\n");
        return;
    }
    if system_singleton(name) {
        if let Some(pid) = live_task_by_name(name) {
            writer.write_string(&alloc::format!(
                "init: {} already running (pid {})\n",
                name,
                pid
            ));
            return;
        }
    }
    report_spawn(writer, name, "start", args, vfs);
}

fn stop_cmd(writer: &mut Writer, vfs: &mut Vfs, arg: &str) {
    if let Some(i) = find_index(arg) {
        let (name, _) = service_stop(i, vfs);
        writer.write_string(&alloc::format!("init: stopped {}\n", name));
        return;
    }
    if arg == "shell" {
        writer.write_string("init: cannot stop the main shell (pid 0)\n");
        return;
    }
    if let Ok(pid) = arg.parse::<usize>() {
        if let Some(i) = find_index_by_pid(pid) {
            let (name, _) = service_stop(i, vfs);
            writer.write_string(&alloc::format!("init: stopped {} (pid {})\n", name, pid));
        } else {
            kill_task(writer, pid);
        }
        return;
    }
    let pids: Vec<usize> = tasks_by_name(arg).into_iter().map(|p| p.pid).collect();
    match pids.as_slice() {
        [] => writer.write_string(&alloc::format!(
            "init: no such task or service: {}\n",
            arg
        )),
        [pid] => kill_task(writer, *pid),
        _ => {
            writer.write_string(&alloc::format!("init: several tasks named {}: ", arg));
            for (n, pid) in pids.iter().enumerate() {
                if n > 0 {
                    writer.write_string(" ");
                }
                writer.write_string(&pid.to_string());
            }
            writer.write_string("; use: init stop PID\n");
        }
    }
}

fn kill_task(writer: &mut Writer, pid: usize) {
    if pid == 0 {
        writer.write_string("init: cannot stop the main shell (pid 0)\n");
        return;
    }
    if pid == crate::scheduler::current_pid() {
        writer.write_string("init: cannot stop the current task\n");
        return;
    }
    let name = task_name(pid).unwrap_or_else(|| String::from("?"));
    if crate::scheduler::kill(pid) {
        writer.write_string(&alloc::format!("init: stopped {} (pid {})\n", name, pid));
    } else {
        writer.write_string(&alloc::format!("init: no such task: pid {}\n", pid));
    }
}

fn restart_cmd(writer: &mut Writer, vfs: &mut Vfs, name: &str) {
    if let Some(i) = find_index(name) {
        let (n, _) = service_stop(i, vfs);
        if start_service(i, Some(vfs), true) {
            writer.write_string(&alloc::format!("init: restarted {}\n", n));
        } else {
            writer.write_string(&alloc::format!("init: failed to restart {}\n", n));
        }
        return;
    }
    if name == "shell" || name == "desk1" {
        writer.write_string("init: cannot restart the main shell\n");
        return;
    }
    if name.parse::<usize>().is_ok() {
        writer.write_string("init: restart takes a name, not a pid\n");
        return;
    }
    let me = crate::scheduler::current_pid();
    for p in tasks_by_name(name) {
        if p.pid == me {
            writer.write_string("init: cannot restart the current task\n");
            return;
        }
        crate::scheduler::kill(p.pid);
    }
    report_spawn(writer, name, "restart", &[], vfs);
}

fn display_state(e: &ServiceEntry) -> &'static str {
    match e.state {
        ServiceState::Stopped => "stopped",
        ServiceState::Failed => "failed",
        ServiceState::Running => {
            let alive = crate::scheduler::task_state(e.pid)
                .map_or(false, |s| s != TaskState::Finished);
            if alive {
                "running"
            } else {
                "restarting"
            }
        }
    }
}

fn status(writer: &mut Writer) {
    let mut procs = Vec::new();
    crate::scheduler::list(&mut procs);

    writer.write_string("  NAME       KIND     PID  STATE      RESTARTS  RESP\n");
    let mut shown: Vec<usize> = Vec::new();
    {
        let g = SERVICES.lock();
        for e in &g.entries {
            if e.pid != 0
                && procs
                    .iter()
                    .any(|p| p.pid == e.pid && proc_name(p) == e.name.as_str())
            {
                shown.push(e.pid);
            }
            let pid = if e.pid == 0 {
                String::from("-")
            } else {
                e.pid.to_string()
            };
            let resp = if e.respawn { "yes" } else { "no" };
            writer.write_string(&alloc::format!(
                "  {:<10} {:<8} {:>4} {:<10} {:>3}       {}\n",
                e.name,
                kind_str(e.kind),
                pid,
                display_state(e),
                e.restarts,
                resp
            ));
        }
    }

    // Системные задачи ядра: показываем и остановленные, чтобы их можно было
    // поднять обратно через `init start`.
    for name in system_task_names() {
        let found = procs.iter().find(|p| proc_name(p) == name.as_str());
        let pid = found.map(|p| p.pid);
        if let Some(pid) = pid {
            if shown.contains(&pid) {
                continue;
            }
            shown.push(pid);
        }
        let pid_s = pid
            .map(|p| p.to_string())
            .unwrap_or_else(|| String::from("-"));
        let state = match found {
            Some(p) if p.suspended => "paused",
            Some(p) => p.state,
            None => "stopped",
        };
        writer.write_string(&alloc::format!(
            "  {:<10} {:<8} {:>4} {:<10} {:>3}       {}\n",
            name,
            "task",
            pid_s,
            state,
            "-",
            "-"
        ));
    }

    // Остальные задачи (bg-программы, foreground-программы и т.п.).
    for p in &procs {
        if shown.contains(&p.pid) {
            continue;
        }
        let state = if p.suspended { "paused" } else { p.state };
        writer.write_string(&alloc::format!(
            "  {:<10} {:<8} {:>4} {:<10} {:>3}       {}\n",
            proc_name(p),
            "task",
            p.pid,
            state,
            "-",
            "-"
        ));
    }
}

fn list(writer: &mut Writer) {
    {
        let g = SERVICES.lock();
        writer.write_string("  NAME       KIND     ARGS            RESP\n");
        for e in &g.entries {
            let args: Vec<String> = e.args.iter().map(|v| v.to_string()).collect();
            let resp = if e.respawn { "respawn" } else { "-" };
            writer.write_string(&alloc::format!(
                "  {:<10} {:<8} {:<15} {}\n",
                e.name,
                kind_str(e.kind),
                args.join(" "),
                resp
            ));
        }
    }
    if let Some(login) = login_program() {
        writer.write_string(&alloc::format!(
            "  {:<10} {:<8} {:<15} {}\n",
            login, "bin", "", "session"
        ));
    }
    writer.write_string("\n  system tasks (start/stop by name):\n");
    for name in system_task_names() {
        writer.write_string("    ");
        writer.write_string(&name);
        writer.write_string("\n");
    }
    writer.write_string("\n  builtin programs (start by name, optional numeric args):\n");
    writer.write_string("    prime fib parallel ticker crashy vfslocktest holdlock\n");
}
