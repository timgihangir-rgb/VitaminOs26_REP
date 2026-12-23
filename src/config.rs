//! Центральный конфиг системы: `/etc/vita.conf`.
//!
//! Один файл `ключ = значение` для настроек, которые нужны разным частям
//! ядра: экрану загрузки, приглашению шелла, клавиатуре, init-системе,
//! рабочим столам и сети. Программные конфиги (`/etc/login.conf`,
//! `/etc/web.conf`, ...) остаются отдельными: у них свой формат и свои
//! потребители в ring 3.
//!
//! Модуль сознательно не трогает VFS под замком SETTINGS: `boot`, `reload`
//! и `set` получают `&mut Vfs` от вызывающего, когда тот и так держит
//! VFS_LOCK (шелл) либо работает до запуска задач (main).
//!
//! Горячие пути (обработчик IRQ клавиатуры) не читают SETTINGS напрямую:
//! `apply_runtime` перекладывает нужные флаги в атомики keyboard.rs, где их
//! можно читать без блокировки.

use alloc::string::{String, ToString};
use core::sync::atomic::{AtomicBool, Ordering};
use spinning_top::Spinlock;

use crate::vfs::Vfs;
use crate::vga::{Writer, COLOR_DARK_GREY, COLOR_LIGHT_CYAN, COLOR_LIGHT_GREEN,
                 COLOR_LIGHT_RED, COLOR_WHITE};

pub const PATH: &str = "/etc/vita.conf";

/// Заводской конфиг. Лежит отдельным файлом, чтобы его же читал tools/mkfs.py
/// при сборке образа и не приходилось держать две копии в синхронизации.
pub const DEFAULT_CONFIG: &str = include_str!("../config/vita.conf");

const MAX_TEXT: usize = 96;
const MAX_PATH: usize = 128;

#[derive(Clone)]
struct Settings {
    hostname: String,
    os_name: String,
    os_version: String,
    shell_name: String,
    shell_version: String,

    boot_splash: bool,
    boot_wait_enter: bool,
    boot_clear_after: bool,
    boot_pause: bool,
    boot_pad: usize,
    boot_subtitle: String,
    boot_press_key: String,
    boot_color_banner: u8,
    boot_color_text: u8,
    boot_color_ok: u8,
    boot_color_fail: u8,
    boot_color_hint: u8,

    keyboard_layout_ru: bool,
    keyboard_layout_switch: bool,
    keyboard_desk_switch: bool,
    keyboard_echo: bool,
    keyboard_history_size: usize,

    shell_show_desk: bool,
    shell_show_user: bool,
    shell_show_host: bool,
    shell_show_path: bool,
    shell_show_layout: bool,
    shell_show_symbol: bool,
    shell_user_symbol: String,
    shell_root_symbol: String,
    shell_user_host_sep: String,
    shell_host_path_sep: String,
    shell_color_default: u8,
    shell_color_desk: u8,
    shell_color_user: u8,
    shell_color_host: u8,
    shell_color_path: u8,
    shell_color_symbol: u8,
    shell_color_layout: u8,
    shell_color_error: u8,
    shell_color_success: u8,
    shell_history_batch: usize,
    shell_history_limit: usize,
    shell_history_file: String,

    desk_count: usize,
    desk_switch: bool,

    init_enabled: bool,
    init_max_services: usize,
    init_max_restarts: u32,
    init_restart_window: u64,
    init_supervise_interval: u64,

    fs_sync_on_command: bool,

    net_enabled: bool,
    net_ip: [u8; 4],
    net_gateway: [u8; 4],
    net_dns: [u8; 4],
    net_prefix: u8,
    net_arp_ttl: u64,
    net_tcp_handshake_timeout: u64,
    net_dns_timeout: u64,
    net_dns_attempts: u32,
    net_dns_max_answers: usize,

    login_mode: String,
    login_allow_root_console: bool,
}

impl Default for Settings {
    fn default() -> Self {
        Settings {
            hostname: "VitaminOS26".to_string(),
            os_name: "VitaminOS26".to_string(),
            os_version: "0.1.0".to_string(),
            shell_name: "VitaminShell".to_string(),
            shell_version: "0.1.0".to_string(),

            boot_splash: true,
            boot_wait_enter: true,
            boot_clear_after: true,
            boot_pause: true,
            boot_pad: 3,
            boot_subtitle: "booting subsystems...".to_string(),
            boot_press_key: "press Enter for login...".to_string(),
            boot_color_banner: COLOR_LIGHT_GREEN,
            boot_color_text: COLOR_WHITE,
            boot_color_ok: COLOR_LIGHT_GREEN,
            boot_color_fail: COLOR_LIGHT_RED,
            boot_color_hint: COLOR_LIGHT_CYAN,

            keyboard_layout_ru: false,
            keyboard_layout_switch: true,
            keyboard_desk_switch: true,
            keyboard_echo: true,
            keyboard_history_size: 100,

            shell_show_desk: true,
            shell_show_user: true,
            shell_show_host: false,
            shell_show_path: true,
            shell_show_layout: true,
            shell_show_symbol: true,
            shell_user_symbol: "$".to_string(),
            shell_root_symbol: "$".to_string(),
            shell_user_host_sep: "@".to_string(),
            shell_host_path_sep: ":".to_string(),
            shell_color_default: COLOR_WHITE,
            shell_color_desk: COLOR_DARK_GREY,
            shell_color_user: COLOR_LIGHT_GREEN,
            shell_color_host: COLOR_LIGHT_CYAN,
            shell_color_path: COLOR_LIGHT_CYAN,
            shell_color_symbol: COLOR_WHITE,
            shell_color_layout: COLOR_LIGHT_RED,
            shell_color_error: COLOR_LIGHT_RED,
            shell_color_success: COLOR_LIGHT_GREEN,
            shell_history_batch: 32,
            shell_history_limit: 8192,
            shell_history_file: "/var/log/history.log".to_string(),

            desk_count: 4,
            desk_switch: true,

            init_enabled: true,
            init_max_services: 16,
            init_max_restarts: 5,
            // Длительности задаются в тиках PIT (TICKS_PER_SEC = 1000, тик = 1 мс).
            init_restart_window: 20_000,      // 20 с
            init_supervise_interval: 500,     // 0.5 с

            fs_sync_on_command: true,

            net_enabled: true,
            net_ip: [10, 0, 2, 15],
            net_gateway: [10, 0, 2, 2],
            net_dns: [10, 0, 2, 3],
            net_prefix: 24,
            net_arp_ttl: 5_000,               // 5 с
            net_tcp_handshake_timeout: 4_000, // 4 с
            net_dns_timeout: 3_000,           // 3 с
            net_dns_attempts: 3,
            net_dns_max_answers: 8,

            login_mode: "auto".to_string(),
            login_allow_root_console: false,
        }
    }
}

static SETTINGS: Spinlock<Option<Settings>> = Spinlock::new(None);
/// Признак того, что после set/reload нужно заново разложить настройки,
/// которые живут в атомиках (их читает IRQ).
static APPLIED: AtomicBool = AtomicBool::new(false);

fn with<R>(f: impl FnOnce(&Settings) -> R) -> R {
    let guard = SETTINGS.lock();
    match guard.as_ref() {
        Some(s) => f(s),
        None => {
            let defaults = Settings::default();
            f(&defaults)
        }
    }
}

fn current() -> Settings {
    with(|s| s.clone())
}

fn unquote(value: &str) -> &str {
    let bytes = value.as_bytes();
    if bytes.len() >= 2 {
        let first = bytes[0];
        let last = bytes[bytes.len() - 1];
        if (first == b'"' && last == b'"') || (first == b'\'' && last == b'\'') {
            return &value[1..value.len() - 1];
        }
    }
    value
}

fn parse_bool(value: &str) -> bool {
    matches!(
        value.trim().to_ascii_lowercase().as_str(),
        "1" | "on" | "yes" | "true" | "enabled" | "enable"
    )
}

fn parse_u64(value: &str) -> Option<u64> {
    value.trim().parse::<u64>().ok()
}

fn parse_color(value: &str) -> Option<u8> {
    let v = value.trim().to_ascii_lowercase();
    let named = match v.as_str() {
        "black" => Some(0),
        "blue" => Some(1),
        "green" => Some(2),
        "cyan" => Some(3),
        "red" => Some(4),
        "magenta" => Some(5),
        "brown" => Some(6),
        "light_grey" | "light_gray" => Some(7),
        "dark_grey" | "dark_gray" => Some(8),
        "light_blue" => Some(9),
        "light_green" => Some(10),
        "light_cyan" => Some(11),
        "light_red" => Some(12),
        "light_magenta" => Some(13),
        "light_yellow" => Some(14),
        "white" => Some(15),
        _ => None,
    };
    if named.is_some() {
        return named;
    }
    let digits = v
        .strip_prefix("0x")
        .or_else(|| v.strip_prefix("0X"))
        .unwrap_or(&v);
    let radix = if digits.len() != v.len() { 16 } else { 10 };
    u8::from_str_radix(digits, radix).ok()
}

fn parse_ip(value: &str) -> Option<[u8; 4]> {
    let mut out = [0u8; 4];
    let mut n = 0;
    for part in value.trim().split('.') {
        if n >= 4 {
            return None;
        }
        out[n] = part.parse::<u8>().ok()?;
        n += 1;
    }
    if n == 4 {
        Some(out)
    } else {
        None
    }
}

fn set_text(dst: &mut String, value: &str, max: usize) {
    dst.clear();
    for c in unquote(value.trim()).chars().take(max) {
        dst.push(c);
    }
}

fn set_string_field(dst: &mut String, value: &str) {
    set_text(dst, value, MAX_TEXT);
}

impl Settings {
    fn apply(&mut self, key: &str, value: &str) {
        let v = value.trim();
        let lower = key.trim().to_ascii_lowercase();
        match lower.as_str() {
            "hostname" => set_string_field(&mut self.hostname, v),
            "os_name" => set_string_field(&mut self.os_name, v),
            "os_version" => set_string_field(&mut self.os_version, v),
            "shell_name" => set_string_field(&mut self.shell_name, v),
            "shell_version" => set_string_field(&mut self.shell_version, v),

            "boot.splash" => self.boot_splash = parse_bool(v),
            "boot.wait_enter" => self.boot_wait_enter = parse_bool(v),
            "boot.clear_after" => self.boot_clear_after = parse_bool(v),
            "boot.pause" => self.boot_pause = parse_bool(v),
            "boot.pad" => {
                if let Some(n) = parse_u64(v) {
                    self.boot_pad = (n as usize).min(20);
                }
            }
            "boot.subtitle" => set_string_field(&mut self.boot_subtitle, v),
            "boot.press_key" => set_string_field(&mut self.boot_press_key, v),
            "boot.color_banner" => {
                if let Some(c) = parse_color(v) { self.boot_color_banner = c }
            }
            "boot.color_text" => {
                if let Some(c) = parse_color(v) { self.boot_color_text = c }
            }
            "boot.color_ok" => {
                if let Some(c) = parse_color(v) { self.boot_color_ok = c }
            }
            "boot.color_fail" => {
                if let Some(c) = parse_color(v) { self.boot_color_fail = c }
            }
            "boot.color_hint" => {
                if let Some(c) = parse_color(v) { self.boot_color_hint = c }
            }

            "keyboard.layout" => {
                self.keyboard_layout_ru = matches!(
                    v.to_ascii_lowercase().as_str(),
                    "ru" | "rus" | "russian" | "ru-ru" | "йцукен"
                );
            }
            "keyboard.layout_switch" => self.keyboard_layout_switch = parse_bool(v),
            "keyboard.desk_switch" => self.keyboard_desk_switch = parse_bool(v),
            "keyboard.echo" => self.keyboard_echo = parse_bool(v),
            "keyboard.history_size" => {
                if let Some(n) = parse_u64(v) {
                    self.keyboard_history_size = (n as usize).clamp(1, 1000);
                }
            }

            "shell.show_desk" => self.shell_show_desk = parse_bool(v),
            "shell.show_user" => self.shell_show_user = parse_bool(v),
            "shell.show_host" => self.shell_show_host = parse_bool(v),
            "shell.show_path" => self.shell_show_path = parse_bool(v),
            "shell.show_layout" => self.shell_show_layout = parse_bool(v),
            "shell.show_symbol" => self.shell_show_symbol = parse_bool(v),
            "shell.user_symbol" => set_text(&mut self.shell_user_symbol, v, 8),
            "shell.root_symbol" => set_text(&mut self.shell_root_symbol, v, 8),
            "shell.user_host_sep" => set_text(&mut self.shell_user_host_sep, v, 8),
            "shell.host_path_sep" => set_text(&mut self.shell_host_path_sep, v, 8),
            "shell.color_default" => {
                if let Some(c) = parse_color(v) { self.shell_color_default = c }
            }
            "shell.color_desk" => {
                if let Some(c) = parse_color(v) { self.shell_color_desk = c }
            }
            "shell.color_user" => {
                if let Some(c) = parse_color(v) { self.shell_color_user = c }
            }
            "shell.color_host" => {
                if let Some(c) = parse_color(v) { self.shell_color_host = c }
            }
            "shell.color_path" => {
                if let Some(c) = parse_color(v) { self.shell_color_path = c }
            }
            "shell.color_symbol" => {
                if let Some(c) = parse_color(v) { self.shell_color_symbol = c }
            }
            "shell.color_layout" => {
                if let Some(c) = parse_color(v) { self.shell_color_layout = c }
            }
            "shell.color_error" => {
                if let Some(c) = parse_color(v) { self.shell_color_error = c }
            }
            "shell.color_success" => {
                if let Some(c) = parse_color(v) { self.shell_color_success = c }
            }
            "shell.history_batch" => {
                if let Some(n) = parse_u64(v) {
                    self.shell_history_batch = (n as usize).clamp(1, 512);
                }
            }
            "shell.history_limit" => {
                if let Some(n) = parse_u64(v) {
                    self.shell_history_limit = (n as usize).clamp(512, 1 << 20);
                }
            }
            "shell.history_file" => set_text(&mut self.shell_history_file, v, MAX_PATH),

            "desk.count" => {
                if let Some(n) = parse_u64(v) {
                    self.desk_count = (n as usize).clamp(1, 4);
                }
            }
            "desk.switch" => self.desk_switch = parse_bool(v),

            "init.enabled" => self.init_enabled = parse_bool(v),
            "init.max_services" => {
                if let Some(n) = parse_u64(v) {
                    self.init_max_services = (n as usize).clamp(1, 16);
                }
            }
            "init.max_restarts" => {
                if let Some(n) = parse_u64(v) {
                    self.init_max_restarts = n.min(u32::MAX as u64) as u32;
                }
            }
            "init.restart_window" => {
                if let Some(n) = parse_u64(v) {
                    self.init_restart_window = n;
                }
            }
            "init.supervise_interval" => {
                if let Some(n) = parse_u64(v) {
                    self.init_supervise_interval = n.max(1);
                }
            }

            "fs.sync_on_command" => self.fs_sync_on_command = parse_bool(v),

            "net.enabled" => self.net_enabled = parse_bool(v),
            "net.ip" => {
                if let Some(ip) = parse_ip(v) { self.net_ip = ip }
            }
            "net.gateway" => {
                if let Some(ip) = parse_ip(v) { self.net_gateway = ip }
            }
            "net.dns" => {
                if let Some(ip) = parse_ip(v) { self.net_dns = ip }
            }
            "net.prefix" => {
                if let Some(n) = parse_u64(v) {
                    self.net_prefix = (n as u8).clamp(1, 32);
                }
            }
            "net.arp_ttl" => {
                if let Some(n) = parse_u64(v) {
                    self.net_arp_ttl = n;
                }
            }
            "net.tcp_handshake_timeout" => {
                if let Some(n) = parse_u64(v) {
                    self.net_tcp_handshake_timeout = n;
                }
            }
            "net.dns_timeout" => {
                if let Some(n) = parse_u64(v) {
                    self.net_dns_timeout = n;
                }
            }
            "net.dns_attempts" => {
                if let Some(n) = parse_u64(v) {
                    self.net_dns_attempts = (n as u32).clamp(1, 10);
                }
            }
            "net.dns_max_answers" => {
                if let Some(n) = parse_u64(v) {
                    self.net_dns_max_answers = (n as usize).clamp(1, 8);
                }
            }

            "login.mode" => {
                let mode = v.to_ascii_lowercase();
                if matches!(mode.as_str(), "auto" | "always" | "never") {
                    self.login_mode = mode;
                }
            }
            "login.allow_root_console" => {
                self.login_allow_root_console = parse_bool(v);
            }
            _ => {}
        }
    }
}

/// Парсит текст конфига и раскладывает горячие флаги по атомикам.
fn load_text(text: &str) {
    let mut settings = Settings::default();
    for raw in text.lines() {
        let line = raw.trim();
        if line.is_empty() || line.starts_with('#') || line.starts_with(';') {
            continue;
        }
        let Some((key, value)) = line.split_once('=') else {
            continue;
        };
        settings.apply(key, unquote(value.trim()));
    }

    let layout_ru = settings.keyboard_layout_ru;
    let layout_switch = settings.keyboard_layout_switch;
    let desk_switch = settings.keyboard_desk_switch;
    let echo = settings.keyboard_echo;
    *SETTINGS.lock() = Some(settings);
    APPLIED.store(true, Ordering::SeqCst);

    crate::keyboard::set_layout_russian(layout_ru);
    crate::keyboard::set_layout_switch(layout_switch);
    crate::keyboard::set_desk_switch(desk_switch);
    crate::keyboard::echo_set(echo);
}

/// Загружает /etc/vita.conf, создавая заводской файл при первом запуске.
/// Вызывается из main после монтирования VITAFS и до старта задач.
pub fn boot(vfs: &mut Vfs) {
    if vfs.cat(PATH).is_none() {
        let _ = vfs.write_file(PATH, DEFAULT_CONFIG.as_bytes());
    }
    if let Some(data) = vfs.cat(PATH) {
        let text = String::from_utf8_lossy(&data).into_owned();
        load_text(&text);
    }
    APPLIED.store(true, Ordering::SeqCst);
}

/// Перечитывает файл (команда `config reload`).
pub fn reload(vfs: &mut Vfs) -> Result<(), &'static str> {
    let data = vfs.cat(PATH).ok_or("no /etc/vita.conf")?;
    let text = String::from_utf8_lossy(&data).into_owned();
    load_text(&text);
    Ok(())
}

/// Дописывает новое значение и перечитывает конфиг (команда `config set`).
/// Старая строка не заменяется: парсер применяет последнее значение, а вся
/// история изменений остаётся видна в файле.
pub fn set(vfs: &mut Vfs, key: &str, value: &str) -> Result<(), &'static str> {
    if key.is_empty() {
        return Err("empty key");
    }
    if key.len() > 64 || value.len() > MAX_PATH {
        return Err("key or value is too long");
    }
    if !key.chars().all(|c| c.is_ascii_alphanumeric() || c == '.' || c == '_' || c == '-') {
        return Err("bad key name");
    }
    let mut text = vfs
        .cat(PATH)
        .map(|d| String::from_utf8_lossy(&d).into_owned())
        .unwrap_or_else(|| DEFAULT_CONFIG.to_string());
    if !text.ends_with('\n') {
        text.push('\n');
    }
    text.push_str(key);
    text.push_str(" = ");
    text.push_str(value.trim());
    text.push('\n');
    vfs.write_file(PATH, text.as_bytes())
        .map_err(|_| "cannot write /etc/vita.conf")?;
    load_text(&text);
    Ok(())
}

// ─── Геттеры для подсистем ──────────────────────────────────────────────────

pub fn hostname() -> String { with(|s| s.hostname.clone()) }
pub fn os_name() -> String { with(|s| s.os_name.clone()) }
pub fn os_version() -> String { with(|s| s.os_version.clone()) }
pub fn shell_name() -> String { with(|s| s.shell_name.clone()) }
pub fn shell_version() -> String { with(|s| s.shell_version.clone()) }

pub fn boot_splash() -> bool { with(|s| s.boot_splash) }
pub fn boot_wait_enter() -> bool { with(|s| s.boot_wait_enter) }
pub fn boot_clear_after() -> bool { with(|s| s.boot_clear_after) }
pub fn boot_pause() -> bool { with(|s| s.boot_pause) }
pub fn boot_pad() -> usize { with(|s| s.boot_pad) }
pub fn boot_subtitle() -> String { with(|s| s.boot_subtitle.clone()) }
pub fn boot_press_key() -> String { with(|s| s.boot_press_key.clone()) }
pub fn boot_color_banner() -> u8 { with(|s| s.boot_color_banner) }
pub fn boot_color_text() -> u8 { with(|s| s.boot_color_text) }
pub fn boot_color_ok() -> u8 { with(|s| s.boot_color_ok) }
pub fn boot_color_fail() -> u8 { with(|s| s.boot_color_fail) }
pub fn boot_color_hint() -> u8 { with(|s| s.boot_color_hint) }

pub fn keyboard_history_size() -> usize { with(|s| s.keyboard_history_size) }

pub fn shell_show_desk() -> bool { with(|s| s.shell_show_desk) }
pub fn shell_show_user() -> bool { with(|s| s.shell_show_user) }
pub fn shell_show_host() -> bool { with(|s| s.shell_show_host) }
pub fn shell_show_path() -> bool { with(|s| s.shell_show_path) }
pub fn shell_show_layout() -> bool { with(|s| s.shell_show_layout) }
pub fn shell_show_symbol() -> bool { with(|s| s.shell_show_symbol) }
pub fn shell_user_symbol() -> String { with(|s| s.shell_user_symbol.clone()) }
pub fn shell_root_symbol() -> String { with(|s| s.shell_root_symbol.clone()) }
pub fn shell_user_host_sep() -> String { with(|s| s.shell_user_host_sep.clone()) }
pub fn shell_host_path_sep() -> String { with(|s| s.shell_host_path_sep.clone()) }
pub fn shell_color_default() -> u8 { with(|s| s.shell_color_default) }
pub fn shell_color_desk() -> u8 { with(|s| s.shell_color_desk) }
pub fn shell_color_user() -> u8 { with(|s| s.shell_color_user) }
pub fn shell_color_host() -> u8 { with(|s| s.shell_color_host) }
pub fn shell_color_path() -> u8 { with(|s| s.shell_color_path) }
pub fn shell_color_symbol() -> u8 { with(|s| s.shell_color_symbol) }
pub fn shell_color_layout() -> u8 { with(|s| s.shell_color_layout) }
pub fn shell_color_error() -> u8 { with(|s| s.shell_color_error) }
pub fn shell_color_success() -> u8 { with(|s| s.shell_color_success) }
pub fn shell_history_batch() -> usize { with(|s| s.shell_history_batch) }
pub fn shell_history_limit() -> usize { with(|s| s.shell_history_limit) }
pub fn shell_history_file() -> String { with(|s| s.shell_history_file.clone()) }

pub fn desk_count() -> usize { with(|s| s.desk_count) }
pub fn desk_switch() -> bool { with(|s| s.desk_switch) }

pub fn init_enabled() -> bool { with(|s| s.init_enabled) }
pub fn init_max_services() -> usize { with(|s| s.init_max_services) }
pub fn init_max_restarts() -> u32 { with(|s| s.init_max_restarts) }
pub fn init_restart_window() -> u64 { with(|s| s.init_restart_window) }
pub fn init_supervise_interval() -> u64 { with(|s| s.init_supervise_interval) }

pub fn fs_sync_on_command() -> bool { with(|s| s.fs_sync_on_command) }

pub fn net_enabled() -> bool { with(|s| s.net_enabled) }
pub fn net_ip() -> [u8; 4] { with(|s| s.net_ip) }
pub fn net_gateway() -> [u8; 4] { with(|s| s.net_gateway) }
pub fn net_dns() -> [u8; 4] { with(|s| s.net_dns) }
pub fn net_prefix() -> u8 { with(|s| s.net_prefix) }
pub fn net_arp_ttl() -> u64 { with(|s| s.net_arp_ttl) }
pub fn net_tcp_handshake_timeout() -> u64 { with(|s| s.net_tcp_handshake_timeout) }
pub fn net_dns_timeout() -> u64 { with(|s| s.net_dns_timeout) }
pub fn net_dns_attempts() -> u32 { with(|s| s.net_dns_attempts) }
pub fn net_dns_max_answers() -> usize { with(|s| s.net_dns_max_answers) }

pub fn login_mode() -> String { with(|s| s.login_mode.clone()) }
pub fn login_allow_root_console() -> bool { with(|s| s.login_allow_root_console) }

// ─── Команда шелла `config` ────────────────────────────────────────────────

fn line(writer: &mut Writer, key: &str, value: &str) {
    writer.write_string("  ");
    writer.write_string(key);
    writer.write_string(" = ");
    writer.write_string(value);
    writer.write_string("\n");
}

fn line_bool(writer: &mut Writer, key: &str, value: bool) {
    line(writer, key, if value { "on" } else { "off" });
}

fn line_num(writer: &mut Writer, key: &str, value: impl core::fmt::Display) {
    let text = alloc::format!("{}", value);
    line(writer, key, text.as_str());
}

fn line_ip(writer: &mut Writer, key: &str, ip: [u8; 4]) {
    let text = alloc::format!("{}.{}.{}.{}", ip[0], ip[1], ip[2], ip[3]);
    line(writer, key, text.as_str());
}

fn msg_ok(writer: &mut Writer, text: &str) {
    writer.set_color(shell_color_success());
    writer.write_string(text);
    writer.set_color(shell_color_default());
}

fn msg_err(writer: &mut Writer, text: &str) {
    writer.set_color(shell_color_error());
    writer.write_string(text);
    writer.set_color(shell_color_default());
}

fn dump(writer: &mut Writer) {
    let s = current();
    writer.write_string("system:\n");
    line(writer, "hostname", &s.hostname);
    line(writer, "os_name", &s.os_name);
    line(writer, "os_version", &s.os_version);
    line(writer, "shell_name", &s.shell_name);
    line(writer, "shell_version", &s.shell_version);

    writer.write_string("boot:\n");
    line_bool(writer, "boot.splash", s.boot_splash);
    line_bool(writer, "boot.wait_enter", s.boot_wait_enter);
    line_bool(writer, "boot.clear_after", s.boot_clear_after);
    line_bool(writer, "boot.pause", s.boot_pause);
    line_num(writer, "boot.pad", s.boot_pad);
    line(writer, "boot.subtitle", &s.boot_subtitle);
    line(writer, "boot.press_key", &s.boot_press_key);
    line_num(writer, "boot.color_banner", s.boot_color_banner);
    line_num(writer, "boot.color_text", s.boot_color_text);
    line_num(writer, "boot.color_ok", s.boot_color_ok);
    line_num(writer, "boot.color_fail", s.boot_color_fail);
    line_num(writer, "boot.color_hint", s.boot_color_hint);

    writer.write_string("keyboard:\n");
    line(writer, "keyboard.layout", if s.keyboard_layout_ru { "ru" } else { "us" });
    line_bool(writer, "keyboard.layout_switch", s.keyboard_layout_switch);
    line_bool(writer, "keyboard.desk_switch", s.keyboard_desk_switch);
    line_bool(writer, "keyboard.echo", s.keyboard_echo);
    line_num(writer, "keyboard.history_size", s.keyboard_history_size);

    writer.write_string("shell:\n");
    line_bool(writer, "shell.show_desk", s.shell_show_desk);
    line_bool(writer, "shell.show_user", s.shell_show_user);
    line_bool(writer, "shell.show_host", s.shell_show_host);
    line_bool(writer, "shell.show_path", s.shell_show_path);
    line_bool(writer, "shell.show_layout", s.shell_show_layout);
    line_bool(writer, "shell.show_symbol", s.shell_show_symbol);
    line(writer, "shell.user_symbol", &s.shell_user_symbol);
    line(writer, "shell.root_symbol", &s.shell_root_symbol);
    line(writer, "shell.user_host_sep", &s.shell_user_host_sep);
    line(writer, "shell.host_path_sep", &s.shell_host_path_sep);
    line_num(writer, "shell.color_default", s.shell_color_default);
    line_num(writer, "shell.color_desk", s.shell_color_desk);
    line_num(writer, "shell.color_user", s.shell_color_user);
    line_num(writer, "shell.color_host", s.shell_color_host);
    line_num(writer, "shell.color_path", s.shell_color_path);
    line_num(writer, "shell.color_symbol", s.shell_color_symbol);
    line_num(writer, "shell.color_layout", s.shell_color_layout);
    line_num(writer, "shell.color_error", s.shell_color_error);
    line_num(writer, "shell.color_success", s.shell_color_success);
    line_num(writer, "shell.history_batch", s.shell_history_batch);
    line_num(writer, "shell.history_limit", s.shell_history_limit);
    line(writer, "shell.history_file", &s.shell_history_file);

    writer.write_string("desk:\n");
    line_num(writer, "desk.count", s.desk_count);
    line_bool(writer, "desk.switch", s.desk_switch);

    writer.write_string("init:\n");
    line_bool(writer, "init.enabled", s.init_enabled);
    line_num(writer, "init.max_services", s.init_max_services);
    line_num(writer, "init.max_restarts", s.init_max_restarts);
    line_num(writer, "init.restart_window", s.init_restart_window);
    line_num(writer, "init.supervise_interval", s.init_supervise_interval);

    writer.write_string("filesystem:\n");
    line_bool(writer, "fs.sync_on_command", s.fs_sync_on_command);

    writer.write_string("network:\n");
    line_bool(writer, "net.enabled", s.net_enabled);
    line_ip(writer, "net.ip", s.net_ip);
    line_ip(writer, "net.gateway", s.net_gateway);
    line_ip(writer, "net.dns", s.net_dns);
    line_num(writer, "net.prefix", s.net_prefix);
    line_num(writer, "net.arp_ttl", s.net_arp_ttl);
    line_num(writer, "net.tcp_handshake_timeout", s.net_tcp_handshake_timeout);
    line_num(writer, "net.dns_timeout", s.net_dns_timeout);
    line_num(writer, "net.dns_attempts", s.net_dns_attempts);
    line_num(writer, "net.dns_max_answers", s.net_dns_max_answers);

    writer.write_string("login:\n");
    line(writer, "login.mode", &s.login_mode);
    line_bool(writer, "login.allow_root_console", s.login_allow_root_console);
}

fn get(key: &str) -> Option<String> {
    let s = current();
    let value = match key.to_ascii_lowercase().as_str() {
        "hostname" => s.hostname,
        "os_name" => s.os_name,
        "os_version" => s.os_version,
        "shell_name" => s.shell_name,
        "shell_version" => s.shell_version,
        "boot.splash" => bool_str(s.boot_splash),
        "boot.wait_enter" => bool_str(s.boot_wait_enter),
        "boot.clear_after" => bool_str(s.boot_clear_after),
        "boot.pause" => bool_str(s.boot_pause),
        "boot.pad" => alloc::format!("{}", s.boot_pad),
        "boot.subtitle" => s.boot_subtitle,
        "boot.press_key" => s.boot_press_key,
        "boot.color_banner" => alloc::format!("{}", s.boot_color_banner),
        "boot.color_text" => alloc::format!("{}", s.boot_color_text),
        "boot.color_ok" => alloc::format!("{}", s.boot_color_ok),
        "boot.color_fail" => alloc::format!("{}", s.boot_color_fail),
        "boot.color_hint" => alloc::format!("{}", s.boot_color_hint),
        "keyboard.layout" => String::from(if s.keyboard_layout_ru { "ru" } else { "us" }),
        "keyboard.layout_switch" => bool_str(s.keyboard_layout_switch),
        "keyboard.desk_switch" => bool_str(s.keyboard_desk_switch),
        "keyboard.echo" => bool_str(s.keyboard_echo),
        "keyboard.history_size" => alloc::format!("{}", s.keyboard_history_size),
        "shell.show_desk" => bool_str(s.shell_show_desk),
        "shell.show_user" => bool_str(s.shell_show_user),
        "shell.show_host" => bool_str(s.shell_show_host),
        "shell.show_path" => bool_str(s.shell_show_path),
        "shell.show_layout" => bool_str(s.shell_show_layout),
        "shell.show_symbol" => bool_str(s.shell_show_symbol),
        "shell.user_symbol" => s.shell_user_symbol,
        "shell.root_symbol" => s.shell_root_symbol,
        "shell.user_host_sep" => s.shell_user_host_sep,
        "shell.host_path_sep" => s.shell_host_path_sep,
        "shell.color_default" => alloc::format!("{}", s.shell_color_default),
        "shell.color_desk" => alloc::format!("{}", s.shell_color_desk),
        "shell.color_user" => alloc::format!("{}", s.shell_color_user),
        "shell.color_host" => alloc::format!("{}", s.shell_color_host),
        "shell.color_path" => alloc::format!("{}", s.shell_color_path),
        "shell.color_symbol" => alloc::format!("{}", s.shell_color_symbol),
        "shell.color_layout" => alloc::format!("{}", s.shell_color_layout),
        "shell.color_error" => alloc::format!("{}", s.shell_color_error),
        "shell.color_success" => alloc::format!("{}", s.shell_color_success),
        "shell.history_batch" => alloc::format!("{}", s.shell_history_batch),
        "shell.history_limit" => alloc::format!("{}", s.shell_history_limit),
        "shell.history_file" => s.shell_history_file,
        "desk.count" => alloc::format!("{}", s.desk_count),
        "desk.switch" => bool_str(s.desk_switch),
        "init.enabled" => bool_str(s.init_enabled),
        "init.max_services" => alloc::format!("{}", s.init_max_services),
        "init.max_restarts" => alloc::format!("{}", s.init_max_restarts),
        "init.restart_window" => alloc::format!("{}", s.init_restart_window),
        "init.supervise_interval" => alloc::format!("{}", s.init_supervise_interval),
        "fs.sync_on_command" => bool_str(s.fs_sync_on_command),
        "net.enabled" => bool_str(s.net_enabled),
        "net.ip" => ip_str(s.net_ip),
        "net.gateway" => ip_str(s.net_gateway),
        "net.dns" => ip_str(s.net_dns),
        "net.prefix" => alloc::format!("{}", s.net_prefix),
        "net.arp_ttl" => alloc::format!("{}", s.net_arp_ttl),
        "net.tcp_handshake_timeout" => alloc::format!("{}", s.net_tcp_handshake_timeout),
        "net.dns_timeout" => alloc::format!("{}", s.net_dns_timeout),
        "net.dns_attempts" => alloc::format!("{}", s.net_dns_attempts),
        "net.dns_max_answers" => alloc::format!("{}", s.net_dns_max_answers),
        "login.mode" => s.login_mode,
        "login.allow_root_console" => bool_str(s.login_allow_root_console),
        _ => return None,
    };
    Some(value)
}

fn bool_str(v: bool) -> String {
    String::from(if v { "on" } else { "off" })
}

fn ip_str(ip: [u8; 4]) -> String {
    alloc::format!("{}.{}.{}.{}", ip[0], ip[1], ip[2], ip[3])
}

/// Команда шелла `config [list|show|get KEY|set KEY VALUE|reload|path]`.
/// Вызывается, когда VFS_LOCK уже удерживает шелл, поэтому файл читается
/// и пишется через переданный `vfs` без дополнительной блокировки.
pub fn cmd(writer: &mut Writer, vfs: &mut Vfs, args: &[&str]) {
    match args {
        [] | ["list"] => {
            writer.write_string("VitaminOS26 system settings (");
            writer.write_string(PATH);
            writer.write_string("):\n");
            dump(writer);
        }
        ["show"] | ["cat"] => {
            match vfs.cat(PATH) {
                Some(data) => writer.write_raw_text(&data),
                None => {
                    msg_err(writer, &alloc::format!("config: no {}\n", PATH));
                }
            }
        }
        ["path"] => {
            writer.write_string(PATH);
            writer.write_string("\n");
        }
        ["reload"] => match reload(vfs) {
            Ok(()) => msg_ok(writer, "config: reloaded\n"),
            Err(e) => msg_err(writer, &alloc::format!("config: {}\n", e)),
        },
        ["get", key] => match get(key) {
            Some(value) => {
                writer.write_string(key);
                writer.write_string(" = ");
                writer.write_string(&value);
                writer.write_string("\n");
            }
            None => {
                msg_err(writer, &alloc::format!("config: unknown key: {}\n", key));
            }
        },
        ["set", key, rest @ ..] => {
            if rest.is_empty() {
                writer.write_string("usage: config set KEY VALUE\n");
                return;
            }
            let value = rest.join(" ");
            match set(vfs, key, &value) {
                Ok(()) => {
                    msg_ok(
                        writer,
                        &alloc::format!("config: {} = {}\n", key, value),
                    );
                }
                Err(e) => {
                    msg_err(writer, &alloc::format!("config: {}\n", e));
                }
            }
        }
        _ => {
            writer.write_string(
                "usage: config [list|show|path|reload|get KEY|set KEY VALUE]\n",
            );
        }
    }
}
