//! TTY-канал между окном терминала (master) и шелл-сессией/программами (slave).
//!
//! Один TTY на одно окно `term`. Владелец (`owner`) — pid терминала, который
//! читает `out_ring` и пишет байты клавиатуры в line discipline. `session` —
//! kernel-задача шелла, `fg` — текущий foreground-процесс (по умолчанию session).
//!
//! Правило синхронизации: любая работа с TTYS идёт в короткой критической
//! секции `without_interrupts`. Никогда не спать, не убивать задачи и не
//! аллоцировать под ней: ожидание места/данных — `sleep_one_tick()` снаружи.

use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec::Vec;

pub const TTY_NONE: u16 = 0xFFFF;
pub const MAX_TTYS: usize = 4;
pub const TTY_IN_SIZE: usize = 1024;
pub const TTY_OUT_SIZE: usize = 8192;
pub const TTY_LINE_MAX: usize = 512;

pub const TTY_ECHO: u32 = 1 << 0;
pub const TTY_ICANON: u32 = 1 << 1;
pub const TTY_ISIG: u32 = 1 << 2;
pub const TTY_ONLCR: u32 = 1 << 3;

struct Tty {
    used: bool,
    owner: usize,
    session: usize,
    fg: usize,
    in_ring: [u8; TTY_IN_SIZE],
    in_head: usize,
    in_tail: usize,
    in_len: usize,
    out_ring: [u8; TTY_OUT_SIZE],
    out_head: usize,
    out_tail: usize,
    out_len: usize,
    edit: [u8; TTY_LINE_MAX],
    edit_len: usize,
    flags: u32,
    cols: u16,
    rows: u16,
    hangup: bool,
    intr: bool,
    eof_pending: bool,
    /// Foreground-процесс, который надо убить после выхода из critical section.
    pending_kill: usize,
}

impl Tty {
    const fn empty() -> Tty {
        Tty {
            used: false,
            owner: 0,
            session: 0,
            fg: 0,
            in_ring: [0; TTY_IN_SIZE],
            in_head: 0,
            in_tail: 0,
            in_len: 0,
            out_ring: [0; TTY_OUT_SIZE],
            out_head: 0,
            out_tail: 0,
            out_len: 0,
            edit: [0; TTY_LINE_MAX],
            edit_len: 0,
            flags: TTY_ECHO | TTY_ICANON | TTY_ISIG | TTY_ONLCR,
            cols: 80,
            rows: 24,
            hangup: false,
            intr: false,
            eof_pending: false,
            pending_kill: 0,
        }
    }

    fn push_out(&mut self, b: u8) -> bool {
        if self.out_len >= TTY_OUT_SIZE {
            return false;
        }
        self.out_ring[self.out_tail] = b;
        self.out_tail = (self.out_tail + 1) % TTY_OUT_SIZE;
        self.out_len += 1;
        true
    }

    fn push_out_bytes(&mut self, bytes: &[u8]) {
        for &b in bytes {
            if !self.push_out(b) {
                break;
            }
        }
    }

    fn push_out_onlcr(&mut self, b: u8) -> bool {
        if b == b'\n' && (self.flags & TTY_ONLCR) != 0 {
            if self.out_len + 2 > TTY_OUT_SIZE {
                return false;
            }
            self.push_out(b'\r');
            self.push_out(b'\n');
            true
        } else {
            self.push_out(b)
        }
    }

    fn push_in(&mut self, b: u8) -> bool {
        if self.in_len >= TTY_IN_SIZE {
            return false;
        }
        self.in_ring[self.in_tail] = b;
        self.in_tail = (self.in_tail + 1) % TTY_IN_SIZE;
        self.in_len += 1;
        true
    }

    fn pop_in(&mut self) -> Option<u8> {
        if self.in_len == 0 {
            return None;
        }
        let b = self.in_ring[self.in_head];
        self.in_head = (self.in_head + 1) % TTY_IN_SIZE;
        self.in_len -= 1;
        Some(b)
    }

    fn pop_out(&mut self) -> Option<u8> {
        if self.out_len == 0 {
            return None;
        }
        let b = self.out_ring[self.out_head];
        self.out_head = (self.out_head + 1) % TTY_OUT_SIZE;
        self.out_len -= 1;
        Some(b)
    }

    fn reset(&mut self) {
        self.used = false;
        self.owner = 0;
        self.session = 0;
        self.fg = 0;
        self.in_head = 0;
        self.in_tail = 0;
        self.in_len = 0;
        self.out_head = 0;
        self.out_tail = 0;
        self.out_len = 0;
        self.edit_len = 0;
        self.hangup = true;
        self.intr = false;
        self.eof_pending = false;
        self.pending_kill = 0;
    }
}

static mut TTYS: [Tty; MAX_TTYS] = [
    Tty::empty(),
    Tty::empty(),
    Tty::empty(),
    Tty::empty(),
];

/// Приглашение для перерисовки строки при навигации по истории. Ставится
/// kernel-задачей шелла один раз при старте сессии.
static PROMPT_DESK: core::sync::atomic::AtomicU8 = core::sync::atomic::AtomicU8::new(0);

fn valid(id: u16) -> bool {
    (id as usize) < MAX_TTYS
}

fn sleep_one_tick() {
    let target = crate::scheduler::ticks() + 1;
    crate::scheduler::block_until_tick(target);
    while crate::scheduler::ticks() < target {
        crate::halt::hlt();
    }
}

/// Открывает TTY для `owner` и запускает kernel-задачу шелла с uid вызывающего.
pub fn open(owner: usize, uid: u16) -> Option<u16> {
    let id = x86_64::instructions::interrupts::without_interrupts(|| unsafe {
        let slot = (0..MAX_TTYS).find(|&i| !TTYS[i].used)?;
        let t = &mut TTYS[slot];
        *t = Tty::empty();
        t.used = true;
        t.owner = owner;
        t.cols = 80;
        t.rows = 24;
        Some(slot as u16)
    })?;

    let session = crate::scheduler::spawn_kernel_with_tty(
        "ttyshell",
        uid,
        id,
        Box::new(move || crate::shell::run_tty_session(id, PROMPT_DESK.load(Ordering::Relaxed))),
    );
    let Some(pid) = session else {
        x86_64::instructions::interrupts::without_interrupts(|| unsafe {
            TTYS[id as usize].reset();
        });
        return None;
    };

    x86_64::instructions::interrupts::without_interrupts(|| unsafe {
        let t = &mut TTYS[id as usize];
        t.session = pid;
        t.fg = pid;
    });
    // Чистый экран при старте сессии. Кольцо вывода пустое, запись не блокируется.
    let _ = slave_write(id, b"\x1b[2J\x1b[H");
    Some(id)
}

/// Закрывает TTY и убивает сессию и foreground-процесс (вне критической секции).
pub fn close(id: u16) -> bool {
    if !valid(id) {
        return false;
    }
    let (owner, session, fg, was_used) = x86_64::instructions::interrupts::without_interrupts(|| unsafe {
        let t = &mut TTYS[id as usize];
        let r = (t.owner, t.session, t.fg, t.used);
        t.reset();
        r
    });
    if !was_used {
        return false;
    }
    let _ = owner;
    kill_descendants(session, fg);
    true
}

fn kill_descendants(session: usize, fg: usize) {
    let me = crate::scheduler::current_pid();
    for pid in [fg, session] {
        if pid == 0 || pid == me {
            continue;
        }
        if crate::scheduler::task_state(pid).is_none() {
            continue;
        }
        if crate::scheduler::task_state(pid) == Some(crate::scheduler::TaskState::Finished) {
            // Kernel-задача шелла, завершившаяся сама: освобождаем слот.
            crate::scheduler::reap(pid);
        } else {
            crate::scheduler::kill(pid);
        }
    }
}

/// Дополнительная страховка: если владелец (term) умер, закрываем TTY,
/// чтобы не осталось сирот-сессий. Вызывается только вне critical section.
fn owner_alive(id: u16) -> bool {
    let owner = x86_64::instructions::interrupts::without_interrupts(|| unsafe {
        TTYS[id as usize].owner
    });
    owner == 0 || crate::scheduler::task_alive(owner)
}

fn ensure_owner(id: u16) -> bool {
    if owner_alive(id) {
        true
    } else {
        close(id);
        false
    }
}

pub fn poll(id: u16) -> u32 {
    if !valid(id) || !ensure_owner(id) {
        return 1 << 3;
    }
    x86_64::instructions::interrupts::without_interrupts(|| unsafe {
        let t = &TTYS[id as usize];
        if !t.used {
            return 1 << 3;
        }
        let mut mask = 0u32;
        if t.out_len > 0 {
            mask |= 1;
        }
        if t.in_len + t.edit_len < TTY_IN_SIZE {
            mask |= 2;
        }
        if t.hangup || !crate::scheduler::task_alive(t.session) {
            mask |= 4;
        }
        if !crate::scheduler::task_alive(t.owner) {
            mask |= 8;
        }
        mask
    })
}

/// Неблокирующее чтение вывода TTY мастером (term).
pub fn master_read(id: u16, dst: &mut [u8]) -> usize {
    if !valid(id) || !ensure_owner(id) {
        return 0;
    }
    x86_64::instructions::interrupts::without_interrupts(|| unsafe {
        let t = &mut TTYS[id as usize];
        if !t.used {
            return 0;
        }
        let n = dst.len().min(t.out_len);
        for b in dst.iter_mut().take(n) {
            *b = t.pop_out().unwrap_or(0);
        }
        n
    })
}

/// Принимает байты ввода от мастера, применяя line discipline.
/// Возвращает число принятых байтов; при заполнении in_ring ожидает места.
pub fn master_write(id: u16, src: &[u8]) -> usize {
    if !valid(id) || !ensure_owner(id) {
        return 0;
    }
    let mut done = 0usize;
    while done < src.len() {
        if !ensure_owner(id) {
            break;
        }
        let b = src[done];
        let (accepted, kill_pid) = x86_64::instructions::interrupts::without_interrupts(|| unsafe {
            let t = &mut TTYS[id as usize];
            if !t.used || t.hangup {
                return (false, 0);
            }
            let mut kill_pid = 0usize;
            if (t.flags & TTY_ICANON) != 0 {
                match b {
                    b'\r' | b'\n' => {
                        if t.edit_len + 1 > TTY_IN_SIZE - t.in_len {
                            return (false, 0);
                        }
                        if (t.flags & TTY_ECHO) != 0 {
                            t.push_out_bytes(b"\r\n");
                        }
                        for i in 0..t.edit_len {
                            t.push_in(t.edit[i]);
                        }
                        t.push_in(b'\n');
                        t.edit_len = 0;
                    }
                    0x7f | 0x08 => {
                        if t.edit_len > 0 {
                            let mut n = t.edit_len - 1;
                            while n > 0 && (t.edit[n] & 0xC0) == 0x80 {
                                n -= 1;
                            }
                            t.edit_len = n;
                            if (t.flags & TTY_ECHO) != 0 {
                                t.push_out_bytes(b"\x08 \x08");
                            }
                        }
                    }
                    0x15 => {
                        t.edit_len = 0;
                    }
                    0x03 => {
                        t.edit_len = 0;
                        t.push_out_bytes(b"^C\r\n");
                        if (t.flags & TTY_ISIG) != 0 {
                            if t.fg != 0 && t.fg != t.session {
                                kill_pid = t.fg;
                                t.fg = t.session;
                            } else {
                                t.intr = true;
                            }
                        } else {
                            // ISIG выключен (редактор строки / пароль): отдаём
                            // 0x03 байтом, чтобы читающий мог отменить ввод.
                            t.push_in(0x03);
                            t.push_in(b'\n');
                        }
                    }
                    0x04 => {
                        if t.edit_len == 0 {
                            t.eof_pending = true;
                            if (t.flags & TTY_ECHO) != 0 {
                                t.push_out_bytes(b"\r\n");
                            }
                        } else if t.edit_len + 1 <= TTY_IN_SIZE - t.in_len {
                            for i in 0..t.edit_len {
                                t.push_in(t.edit[i]);
                            }
                            t.push_in(b'\n');
                            t.edit_len = 0;
                        } else {
                            return (false, 0);
                        }
                    }
                    _ => {
                        if t.edit_len >= TTY_LINE_MAX - 1 {
                            return (true, 0);
                        }
                        t.edit[t.edit_len] = b;
                        t.edit_len += 1;
                        if (t.flags & TTY_ECHO) != 0 {
                            t.push_out(b);
                        }
                    }
                }
            } else if b == 0x03 && (t.flags & TTY_ISIG) != 0 {
                t.push_out_bytes(b"^C\r\n");
                if t.fg != 0 && t.fg != t.session {
                    kill_pid = t.fg;
                    t.fg = t.session;
                } else {
                    t.intr = true;
                }
            } else if t.in_len < TTY_IN_SIZE {
                t.push_in(b);
                if (t.flags & TTY_ECHO) != 0 {
                    t.push_out(b);
                }
            } else {
                return (false, 0);
            }
            (true, kill_pid)
        });
        if kill_pid != 0 {
            crate::scheduler::kill(kill_pid);
        }
        if accepted {
            done += 1;
        } else {
            sleep_one_tick();
        }
    }
    done
}

/// Блокирующая запись вывода шелла/программы в out_ring (ONLCR).
pub fn slave_write(id: u16, src: &[u8]) -> Result<usize, i64> {
    if !valid(id) {
        return Err(-1);
    }
    let mut done = 0usize;
    while done < src.len() {
        if !ensure_owner(id) {
            return Err(-1);
        }
        let written = x86_64::instructions::interrupts::without_interrupts(|| unsafe {
            let t = &mut TTYS[id as usize];
            if !t.used || t.hangup {
                return -1isize;
            }
            let mut n = 0usize;
            while done + n < src.len() {
                if !t.push_out_onlcr(src[done + n]) {
                    break;
                }
                n += 1;
            }
            n as isize
        });
        if written < 0 {
            return Err(-1);
        }
        if written > 0 {
            done += written as usize;
            continue;
        }
        sleep_one_tick();
    }
    Ok(done)
}

/// Чтение ввода slave-стороной. В ICANON возвращает строки до '\n'.
pub fn slave_read(id: u16, dst: &mut [u8], blocking: bool) -> Result<usize, i64> {
    if !valid(id) || dst.is_empty() {
        return Err(-1);
    }
    loop {
        if !ensure_owner(id) {
            return Err(-1);
        }
        enum Step { Data(usize), Eof, NoData, Error }
        let step = x86_64::instructions::interrupts::without_interrupts(|| unsafe {
            let t = &mut TTYS[id as usize];
            if !t.used {
                return Step::Error;
            }
            if t.hangup {
                return Step::Eof;
            }
            if t.in_len == 0 && t.eof_pending {
                t.eof_pending = false;
                return Step::Eof;
            }
            let mut n = 0usize;
            while n < dst.len() {
                let Some(b) = t.pop_in() else { break };
                dst[n] = b;
                n += 1;
                if (t.flags & TTY_ICANON) != 0 && b == b'\n' {
                    break;
                }
            }
            if n > 0 { Step::Data(n) } else { Step::NoData }
        });
        match step {
            Step::Data(n) => return Ok(n),
            Step::Eof => return Ok(0),
            Step::NoData => {
                if !blocking {
                    return Ok(0);
                }
                sleep_one_tick();
            }
            Step::Error => {
                if !blocking {
                    return Ok(0);
                }
                sleep_one_tick();
            }
        }
    }
}

pub fn set_winsize(id: u16, cols: u16, rows: u16) -> bool {
    if !valid(id) {
        return false;
    }
    x86_64::instructions::interrupts::without_interrupts(|| unsafe {
        let t = &mut TTYS[id as usize];
        if !t.used {
            return false;
        }
        t.cols = cols.clamp(1, 512);
        t.rows = rows.clamp(1, 512);
        true
    })
}

pub fn get_winsize(id: u16) -> Option<(u16, u16)> {
    if !valid(id) {
        return None;
    }
    x86_64::instructions::interrupts::without_interrupts(|| unsafe {
        let t = &TTYS[id as usize];
        if t.used { Some((t.cols, t.rows)) } else { None }
    })
}

pub fn get_flags(id: u16) -> Option<u32> {
    if !valid(id) {
        return None;
    }
    x86_64::instructions::interrupts::without_interrupts(|| unsafe {
        let t = &TTYS[id as usize];
        if t.used { Some(t.flags) } else { None }
    })
}

pub fn set_flags(id: u16, flags: u32) -> bool {
    if !valid(id) {
        return false;
    }
    x86_64::instructions::interrupts::without_interrupts(|| unsafe {
        let t = &mut TTYS[id as usize];
        if !t.used {
            return false;
        }
        t.flags = flags;
        true
    })
}

pub fn owner_of(id: u16) -> Option<usize> {
    if !valid(id) {
        return None;
    }
    x86_64::instructions::interrupts::without_interrupts(|| unsafe {
        let t = &TTYS[id as usize];
        if t.used { Some(t.owner) } else { None }
    })
}

pub fn set_fg(id: u16, pid: usize) {
    if !valid(id) {
        return;
    }
    x86_64::instructions::interrupts::without_interrupts(|| unsafe {
        let t = &mut TTYS[id as usize];
        if t.used {
            t.fg = pid;
        }
    });
}

pub fn set_prompt_desk(desk: u8) {
    PROMPT_DESK.store(desk, Ordering::Relaxed);
}

use core::sync::atomic::Ordering;

/// ТTY-сессия завершилась (`exit` в шелле): помечаем hangup,-term закроет окно.
pub fn session_ended(id: u16) {
    if !valid(id) {
        return;
    }
    x86_64::instructions::interrupts::without_interrupts(|| unsafe {
        let t = &mut TTYS[id as usize];
        if t.used {
            t.hangup = true;
            t.fg = 0;
        }
    });
}

/// Хук завершения/убийства задачи. NEVER вызывать под without_interrupts.
pub fn on_task_exit(pid: usize) {
    for id in 0..MAX_TTYS {
        let (owner, session, fg, used) = x86_64::instructions::interrupts::without_interrupts(|| unsafe {
            let t = &TTYS[id];
            (t.owner, t.session, t.fg, t.used)
        });
        if !used {
            continue;
        }
        if pid == owner {
            close(id as u16);
        } else if pid == session {
            x86_64::instructions::interrupts::without_interrupts(|| unsafe {
                let t = &mut TTYS[id];
                if t.used && t.session == pid {
                    t.hangup = true;
                    t.fg = 0;
                }
            });
        } else if pid == fg {
            x86_64::instructions::interrupts::without_interrupts(|| unsafe {
                let t = &mut TTYS[id];
                if t.used && t.fg == pid {
                    t.fg = t.session;
                }
            });
        }
    }
}

/// Выводит байты напрямую в out_ring (для эха редактора строки).
fn echo_bytes(id: u16, bytes: &[u8]) {
    if !valid(id) {
        return;
    }
    x86_64::instructions::interrupts::without_interrupts(|| unsafe {
        let t = &mut TTYS[id as usize];
        if t.used {
            t.push_out_bytes(bytes);
        }
    });
}

fn take_intr(id: u16) -> bool {
    if !valid(id) {
        return false;
    }
    x86_64::instructions::interrupts::without_interrupts(|| unsafe {
        let t = &mut TTYS[id as usize];
        if t.used && t.intr {
            t.intr = false;
            true
        } else {
            false
        }
    })
}

/// Ждёт не более `ticks` тиков один байт (для разбора ESC-последовательностей).
fn read_byte_timeout(id: u16, timeout_ticks: u64) -> Option<u8> {
    let deadline = crate::scheduler::ticks() + timeout_ticks;
    let mut buf = [0u8; 1];
    loop {
        if let Ok(n) = slave_read(id, &mut buf, false) {
            if n > 0 {
                return Some(buf[0]);
            }
        }
        if crate::scheduler::ticks() >= deadline {
            return None;
        }
        sleep_one_tick();
    }
}

/// Редактор командной строки шелла поверх TTY (raw-режим, UTF-8, история).
/// Возвращает введённую строку; Ctrl+C возвращает пустую строку.
pub fn read_line_kernel(
    id: u16,
    writer: &mut crate::vga::Writer,
    history: &mut crate::keyboard::History,
) -> String {
    let saved = get_flags(id).unwrap_or(TTY_ECHO | TTY_ICANON | TTY_ISIG | TTY_ONLCR);
    // Пока шелл редактирует строку, line discipline не перехватывает Ctrl+C
    // и не дублирует эхо: редактор делает и то, и другое сам.
    set_flags(id, TTY_ONLCR);
    let mut raw: Vec<u8> = Vec::new();
    let mut buf = [0u8; 1];
    loop {
        if take_intr(id) {
            echo_bytes(id, b"^C\r\n");
            raw.clear();
            set_flags(id, saved);
            return String::new();
        }
        let b = match slave_read(id, &mut buf, true) {
            Ok(n) if n > 0 => buf[0],
            _ => {
                set_flags(id, saved);
                return String::new();
            }
        };
        match b {
            b'\r' | b'\n' => {
                echo_bytes(id, b"\r\n");
                let s = String::from_utf8_lossy(&raw).into_owned();
                set_flags(id, saved);
                return s;
            }
            0x03 => {
                echo_bytes(id, b"^C\r\n");
                raw.clear();
                set_flags(id, saved);
                return String::new();
            }
            0x7f | 0x08 => {
                if !raw.is_empty() {
                    let mut n = raw.len() - 1;
                    while n > 0 && (raw[n] & 0xC0) == 0x80 {
                        n -= 1;
                    }
                    raw.truncate(n);
                    echo_bytes(id, b"\x08 \x08");
                }
            }
            0x15 => {
                if !raw.is_empty() {
                    echo_bytes(id, b"\r\x1b[K");
                    crate::shell::write_prompt(writer, PROMPT_DESK.load(Ordering::Relaxed));
                    raw.clear();
                }
            }
            0x1b => {
                let a = read_byte_timeout(id, 10);
                let b2 = if a == Some(b'[') { read_byte_timeout(id, 10) } else { None };
                let key = match (a, b2) {
                    (Some(b'['), Some(b'A')) => Some(1), // Up
                    (Some(b'['), Some(b'B')) => Some(2), // Down
                    _ => None,
                };
                if let Some(k) = key {
                    let line = if k == 1 {
                        history.up(core::str::from_utf8(&raw).unwrap_or(""))
                    } else {
                        history.down()
                    };
                    if let Some(line) = line {
                        raw = line.as_bytes().to_vec();
                        echo_bytes(id, b"\r\x1b[K");
                        crate::shell::write_prompt(writer, PROMPT_DESK.load(Ordering::Relaxed));
                        echo_bytes(id, &raw);
                    }
                }
            }
            b if b >= 0x20 && raw.len() < TTY_LINE_MAX => {
                raw.push(b);
                echo_bytes(id, &[b]);
            }
            _ => {}
        }
    }
}

/// Ввод пароля (или строки с эхом) в TTY-режиме, без истории.
pub fn read_line_password(id: u16, _writer: &mut crate::vga::Writer, echo: bool) -> String {
    let saved = get_flags(id).unwrap_or(TTY_ECHO | TTY_ICANON | TTY_ISIG | TTY_ONLCR);
    set_flags(id, if echo { TTY_ONLCR | TTY_ECHO } else { TTY_ONLCR });
    let mut raw: Vec<u8> = Vec::new();
    let mut buf = [0u8; 1];
    loop {
        if take_intr(id) {
            echo_bytes(id, b"^C\r\n");
            raw.clear();
            set_flags(id, saved);
            return String::new();
        }
        let b = match slave_read(id, &mut buf, true) {
            Ok(n) if n > 0 => buf[0],
            _ => {
                set_flags(id, saved);
                return String::new();
            }
        };
        match b {
            b'\r' | b'\n' => {
                echo_bytes(id, b"\r\n");
                set_flags(id, saved);
                return String::from_utf8_lossy(&raw).into_owned();
            }
            0x03 => {
                echo_bytes(id, b"^C\r\n");
                raw.clear();
                set_flags(id, saved);
                return String::new();
            }
            0x7f | 0x08 => {
                if !raw.is_empty() {
                    let mut n = raw.len() - 1;
                    while n > 0 && (raw[n] & 0xC0) == 0x80 {
                        n -= 1;
                    }
                    raw.truncate(n);
                    if echo {
                        echo_bytes(id, b"\x08 \x08");
                    }
                }
            }
            b if b >= 0x20 && raw.len() < TTY_LINE_MAX => {
                raw.push(b);
                if echo {
                    echo_bytes(id, &[b]);
                }
            }
            _ => {}
        }
    }
}
