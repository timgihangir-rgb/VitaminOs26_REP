//! TTY-канал между окном терминала (master) и шелл-сессией/программами (slave).
//!
//! Один TTY на одно окно `term`. Владелец (`owner`) — pid терминала, который
//! читает `out_ring` и пишет байты клавиатуры в line discipline. `session` —
//! kernel-задача шелла, `fg` — текущий foreground-процесс (по умолчанию session).
//!
//! Правило синхронизации: любая работа с TTYS идёт в короткой критической
//! секции `without_interrupts`. Никогда не спать, не убивать задачи и не
//! аллоцировать под ней: ожидание места/данных — `sleep_one_tick()` снаружи.

use alloc::string::String;
use alloc::vec::Vec;

pub const TTY_NONE: u16 = 0xFFFF;
pub const MAX_TTYS: usize = 8;
pub const TTY_IN_SIZE: usize = 1024;
pub const TTY_OUT_SIZE: usize = 8192;
pub const TTY_PEND_SIZE: usize = 16384;
pub const TTY_LINE_MAX: usize = 512;
pub const TTY_KEYQ_SIZE: usize = 256;
pub const TTY_RAWIN_SIZE: usize = 64;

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
    pend: [u8; TTY_PEND_SIZE],
    pend_head: usize,
    pend_tail: usize,
    pend_len: usize,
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
    // Курсор терминала по потоку вывода (упрощённый VT-трекер).
    cur_row: u16,
    cur_col: u16,
    wrap_pending: bool,
    vt_state: u8,
    vt_params: [u16; 4],
    vt_nparams: u8,
    vt_private: u8,
    saved_row: u16,
    saved_col: u16,
    // Очередь сканкодов для legacy-программ в TTY (kbhit/kbread).
    key_q: [u8; TTY_KEYQ_SIZE],
    key_head: usize,
    key_tail: usize,
    key_len: usize,
    raw_in: [u8; TTY_RAWIN_SIZE],
    raw_len: usize,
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
            pend: [0; TTY_PEND_SIZE],
            pend_head: 0,
            pend_tail: 0,
            pend_len: 0,
            edit: [0; TTY_LINE_MAX],
            edit_len: 0,
            flags: TTY_ECHO | TTY_ICANON | TTY_ISIG | TTY_ONLCR,
            cols: 80,
            rows: 24,
            hangup: false,
            intr: false,
            eof_pending: false,
            pending_kill: 0,
            cur_row: 0,
            cur_col: 0,
            wrap_pending: false,
            vt_state: 0,
            vt_params: [0; 4],
            vt_nparams: 0,
            vt_private: 0,
            saved_row: 0,
            saved_col: 0,
            key_q: [0; TTY_KEYQ_SIZE],
            key_head: 0,
            key_tail: 0,
            key_len: 0,
            raw_in: [0; TTY_RAWIN_SIZE],
            raw_len: 0,
        }
    }

    fn push_out_raw(&mut self, b: u8) -> bool {
        if self.out_len >= TTY_OUT_SIZE {
            return false;
        }
        self.out_ring[self.out_tail] = b;
        self.out_tail = (self.out_tail + 1) % TTY_OUT_SIZE;
        self.out_len += 1;
        true
    }

    fn pend_push(&mut self, b: u8) -> bool {
        if self.pend_len >= TTY_PEND_SIZE {
            return false;
        }
        self.pend[self.pend_tail] = b;
        self.pend_tail = (self.pend_tail + 1) % TTY_PEND_SIZE;
        self.pend_len += 1;
        true
    }

    fn pend_pop(&mut self) -> Option<u8> {
        if self.pend_len == 0 {
            return None;
        }
        let b = self.pend[self.pend_head];
        self.pend_head = (self.pend_head + 1) % TTY_PEND_SIZE;
        self.pend_len -= 1;
        Some(b)
    }

    fn pump_pending(&mut self) {
        while self.pend_len > 0 && self.out_len < TTY_OUT_SIZE {
            let Some(b) = self.pend_pop() else { break };
            if !self.push_out_raw(b) {
                break;
            }
        }
    }

    fn queue_byte(&mut self, b: u8) -> bool {
        self.pump_pending();
        let ok = if self.pend_len == 0 {
            if self.push_out_raw(b) {
                true
            } else {
                self.pend_push(b)
            }
        } else {
            self.pend_push(b)
        };
        if ok {
            self.track_byte(b);
        }
        ok
    }

    fn queue_bytes(&mut self, bytes: &[u8]) -> usize {
        let mut n = 0usize;
        while n < bytes.len() {
            if !self.queue_byte(bytes[n]) {
                break;
            }
            n += 1;
        }
        n
    }

    fn push_out_bytes(&mut self, bytes: &[u8]) {
        let _ = self.queue_bytes(bytes);
    }

    fn push_out_onlcr(&mut self, b: u8) -> bool {
        if b == b'\n' && (self.flags & TTY_ONLCR) != 0 {
            self.pump_pending();
            let direct = self.pend_len == 0 && self.out_len + 2 <= TTY_OUT_SIZE;
            let pended = self.pend_len + 2 <= TTY_PEND_SIZE;
            if !direct && !pended {
                return false;
            }
            if direct {
                self.push_out_raw(b'\r');
                self.push_out_raw(b'\n');
            } else {
                self.pend_push(b'\r');
                self.pend_push(b'\n');
            }
            self.track_byte(b'\r');
            self.track_byte(b'\n');
            true
        } else {
            self.queue_byte(b)
        }
    }

    // ─── Упрощённый VT-трекер курсора (для vga_offset и ioctl) ────────────
    fn line_feed(&mut self) {
        self.wrap_pending = false;
        if self.cur_row + 1 < self.rows {
            self.cur_row += 1;
        } else {
            self.cur_row = self.rows.saturating_sub(1);
        }
    }

    fn put_tracked(&mut self) {
        if self.wrap_pending {
            self.cur_col = 0;
            self.line_feed();
        }
        let last = self.cols.saturating_sub(1);
        if self.cur_col >= last {
            self.cur_col = last;
            self.wrap_pending = true;
        } else {
            self.cur_col += 1;
        }
    }

    fn track_csi_final(&mut self, b: u8) {
        let p0 = if self.vt_nparams >= 1 { self.vt_params[0] } else { 0 } as u16;
        let p1 = if self.vt_nparams >= 2 { self.vt_params[1] } else { 0 } as u16;
        let n = if p0 == 0 { 1 } else { p0 };
        let m = if p1 == 0 { 1 } else { p1 };
        if self.vt_private != 0 {
            return;
        }
        let max_row = self.rows.saturating_sub(1);
        let max_col = self.cols.saturating_sub(1);
        match b {
            b'A' => {
                self.cur_row = self.cur_row.saturating_sub(n);
                self.wrap_pending = false;
            }
            b'B' => {
                self.cur_row = self.cur_row.saturating_add(n).min(max_row);
                self.wrap_pending = false;
            }
            b'C' => {
                self.cur_col = self.cur_col.saturating_add(n).min(max_col);
                self.wrap_pending = false;
            }
            b'D' => {
                self.cur_col = self.cur_col.saturating_sub(n);
                self.wrap_pending = false;
            }
            b'E' => {
                self.cur_row = self.cur_row.saturating_add(n).min(max_row);
                self.cur_col = 0;
                self.wrap_pending = false;
            }
            b'F' => {
                self.cur_row = self.cur_row.saturating_sub(n);
                self.cur_col = 0;
                self.wrap_pending = false;
            }
            b'G' => {
                self.cur_col = n.saturating_sub(1).min(max_col);
                self.wrap_pending = false;
            }
            b'd' => {
                self.cur_row = n.saturating_sub(1).min(max_row);
                self.wrap_pending = false;
            }
            b'H' | b'f' => {
                self.cur_row = n.saturating_sub(1).min(max_row);
                self.cur_col = m.saturating_sub(1).min(max_col);
                self.wrap_pending = false;
            }
            b's' => {
                self.saved_row = self.cur_row;
                self.saved_col = self.cur_col;
            }
            b'u' => {
                self.cur_row = self.saved_row.min(max_row);
                self.cur_col = self.saved_col.min(max_col);
                self.wrap_pending = false;
            }
            _ => {}
        }
    }

    fn track_byte(&mut self, b: u8) {
        if self.vt_state == 2 {
            if b >= b'0' && b <= b'9' {
                if self.vt_nparams == 0 {
                    self.vt_nparams = 1;
                    self.vt_params[0] = 0;
                }
                let idx = (self.vt_nparams - 1) as usize;
                let v = (self.vt_params[idx] as u32) * 10 + (b - b'0') as u32;
                self.vt_params[idx] = v.min(65535) as u16;
            } else if b == b';' {
                if self.vt_nparams < 4 {
                    self.vt_nparams += 1;
                    self.vt_params[(self.vt_nparams - 1) as usize] = 0;
                }
            } else if b == b'?' || b == b'=' || b == b'>' || b == b'<' {
                self.vt_private = b;
            } else if b >= 0x20 && b <= 0x2F {
                // промежуточные байты игнорируем
            } else if b >= 0x40 && b <= 0x7E {
                self.track_csi_final(b);
                self.vt_state = 0;
            } else {
                self.vt_state = 0;
            }
            return;
        }
        if self.vt_state == 1 {
            match b {
                b'[' => {
                    self.vt_state = 2;
                    self.vt_nparams = 0;
                    self.vt_params = [0; 4];
                    self.vt_private = 0;
                }
                b'7' => {
                    self.saved_row = self.cur_row;
                    self.saved_col = self.cur_col;
                    self.vt_state = 0;
                }
                b'8' => {
                    self.cur_row = self.saved_row.min(self.rows.saturating_sub(1));
                    self.cur_col = self.saved_col.min(self.cols.saturating_sub(1));
                    self.wrap_pending = false;
                    self.vt_state = 0;
                }
                _ => self.vt_state = 0,
            }
            return;
        }
        match b {
            0x1B => self.vt_state = 1,
            0x0D => {
                self.cur_col = 0;
                self.wrap_pending = false;
            }
            0x0A | 0x0B | 0x0C => self.line_feed(),
            0x08 => {
                if self.cur_col > 0 {
                    self.cur_col -= 1;
                }
                self.wrap_pending = false;
            }
            0x09 => {
                let mut c = ((self.cur_col as usize + 8) & !7) as u16;
                let max = self.cols.saturating_sub(1);
                if c > max {
                    c = max;
                }
                self.cur_col = c;
                self.wrap_pending = false;
            }
            0x18 | 0x1A => self.vt_state = 0,
            b if b < 0x20 || b == 0x7F => {}
            b if b >= 0x80 && b < 0xC0 => {} // UTF-8 continuation
            _ => self.put_tracked(),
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

    fn key_free(&self) -> usize {
        TTY_KEYQ_SIZE - self.key_len
    }

    fn push_key(&mut self, sc: u8) {
        if self.key_len >= TTY_KEYQ_SIZE {
            return;
        }
        self.key_q[self.key_tail] = sc;
        self.key_tail = (self.key_tail + 1) % TTY_KEYQ_SIZE;
        self.key_len += 1;
    }

    fn emit_key(&mut self, sc: u8) {
        self.push_key(sc);
        self.push_key(sc | 0x80);
    }

    fn emit_shift_key(&mut self, sc: u8) {
        self.push_key(0x2A);
        self.push_key(sc);
        self.push_key(sc | 0x80);
        self.push_key(0xAA);
    }

    fn emit_ctrl_key(&mut self, sc: u8) {
        self.push_key(0x1D);
        self.push_key(sc);
        self.push_key(sc | 0x80);
        self.push_key(0x9D);
    }

    fn emit_e0_key(&mut self, sc: u8) {
        self.push_key(0xE0);
        self.push_key(sc);
        self.push_key(0xE0);
        self.push_key(sc | 0x80);
    }

    fn pop_key(&mut self) -> Option<u8> {
        if self.key_len == 0 {
            return None;
        }
        let b = self.key_q[self.key_head];
        self.key_head = (self.key_head + 1) % TTY_KEYQ_SIZE;
        self.key_len -= 1;
        Some(b)
    }

    fn refill_keys(&mut self) {
        while self.raw_len < TTY_RAWIN_SIZE && self.in_len > 0 && self.key_free() >= 8 {
            let Some(b) = self.pop_in() else { break };
            self.raw_in[self.raw_len] = b;
            self.raw_len += 1;
        }
        let mut consumed = 0usize;
        while consumed < self.raw_len && self.key_free() >= 8 {
            let b = self.raw_in[consumed];
            let mut step = 1usize;
            if b == 0x1B {
                if consumed + 1 >= self.raw_len {
                    self.emit_key(0x01);
                } else {
                    let b1 = self.raw_in[consumed + 1];
                    if b1 == b'[' || b1 == b'O' {
                        let mut j = consumed + 2;
                        while j < self.raw_len
                            && !(self.raw_in[j] >= 0x40 && self.raw_in[j] <= 0x7E)
                        {
                            j += 1;
                        }
                        if j >= self.raw_len {
                            if self.raw_len - consumed >= 8 {
                                self.emit_key(0x01);
                            } else {
                                break;
                            }
                        } else {
                            let final_b = self.raw_in[j];
                            let mut num: u32 = 0;
                            let mut k = consumed + 2;
                            while k < j {
                                let c = self.raw_in[k];
                                if c >= b'0' && c <= b'9' {
                                    num = (num * 10 + (c - b'0') as u32).min(9999);
                                }
                                k += 1;
                            }
                            let e0 = match final_b {
                                b'A' => Some(0x48),
                                b'B' => Some(0x50),
                                b'C' => Some(0x4D),
                                b'D' => Some(0x4B),
                                b'H' => Some(0x47),
                                b'F' => Some(0x4F),
                                b'~' => match num {
                                    1 | 7 => Some(0x47),
                                    4 | 8 => Some(0x4F),
                                    5 => Some(0x49),
                                    6 => Some(0x51),
                                    2 => Some(0x52),
                                    3 => Some(0x53),
                                    _ => None,
                                },
                                _ => None,
                            };
                            if let Some(sc) = e0 {
                                self.emit_e0_key(sc);
                            }
                            step = j - consumed + 1;
                        }
                    } else {
                        self.emit_key(0x01);
                    }
                }
            } else {
                match b {
                    0x0D | 0x0A => self.emit_key(0x1C),
                    0x7F | 0x08 => self.emit_key(0x0E),
                    0x09 => self.emit_key(0x0F),
                    0x00 => {}
                    0x01..=0x1A => {
                        let letter = b + 0x60;
                        if let Some((sc, _)) = ascii_to_scancode(letter) {
                            self.emit_ctrl_key(sc);
                        }
                    }
                    0x1C..=0x1F => {}
                    0x20..=0x7E => {
                        if let Some((sc, shift)) = ascii_to_scancode(b) {
                            if shift {
                                self.emit_shift_key(sc);
                            } else {
                                self.emit_key(sc);
                            }
                        }
                    }
                    0x80..=0xBF => {}
                    _ => {
                        let need = if b < 0xE0 {
                            2
                        } else if b < 0xF0 {
                            3
                        } else {
                            4
                        };
                        if consumed + need <= self.raw_len {
                            step = need;
                        } else {
                            break;
                        }
                    }
                }
            }
            consumed += step;
        }
        if consumed > 0 {
            self.raw_in.copy_within(consumed..self.raw_len, 0);
            self.raw_len -= consumed;
        }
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
        self.pend_head = 0;
        self.pend_tail = 0;
        self.pend_len = 0;
        self.edit_len = 0;
        self.hangup = true;
        self.intr = false;
        self.eof_pending = false;
        self.pending_kill = 0;
        self.cur_row = 0;
        self.cur_col = 0;
        self.wrap_pending = false;
        self.vt_state = 0;
        self.vt_nparams = 0;
        self.vt_private = 0;
        self.saved_row = 0;
        self.saved_col = 0;
        self.key_head = 0;
        self.key_tail = 0;
        self.key_len = 0;
        self.raw_len = 0;
    }
}

/// ASCII-символ -> (сканкод набора 1, нужен ли Shift).
fn ascii_to_scancode(c: u8) -> Option<(u8, bool)> {
    match c {
        b'a' => Some((0x1E, false)),
        b'b' => Some((0x30, false)),
        b'c' => Some((0x2E, false)),
        b'd' => Some((0x20, false)),
        b'e' => Some((0x12, false)),
        b'f' => Some((0x21, false)),
        b'g' => Some((0x22, false)),
        b'h' => Some((0x23, false)),
        b'i' => Some((0x17, false)),
        b'j' => Some((0x24, false)),
        b'k' => Some((0x25, false)),
        b'l' => Some((0x26, false)),
        b'm' => Some((0x32, false)),
        b'n' => Some((0x31, false)),
        b'o' => Some((0x18, false)),
        b'p' => Some((0x19, false)),
        b'q' => Some((0x10, false)),
        b'r' => Some((0x13, false)),
        b's' => Some((0x1F, false)),
        b't' => Some((0x14, false)),
        b'u' => Some((0x16, false)),
        b'v' => Some((0x2F, false)),
        b'w' => Some((0x11, false)),
        b'x' => Some((0x2D, false)),
        b'y' => Some((0x15, false)),
        b'z' => Some((0x2C, false)),
        b'A' => Some((0x1E, true)),
        b'B' => Some((0x30, true)),
        b'C' => Some((0x2E, true)),
        b'D' => Some((0x20, true)),
        b'E' => Some((0x12, true)),
        b'F' => Some((0x21, true)),
        b'G' => Some((0x22, true)),
        b'H' => Some((0x23, true)),
        b'I' => Some((0x17, true)),
        b'J' => Some((0x24, true)),
        b'K' => Some((0x25, true)),
        b'L' => Some((0x26, true)),
        b'M' => Some((0x32, true)),
        b'N' => Some((0x31, true)),
        b'O' => Some((0x18, true)),
        b'P' => Some((0x19, true)),
        b'Q' => Some((0x10, true)),
        b'R' => Some((0x13, true)),
        b'S' => Some((0x1F, true)),
        b'T' => Some((0x14, true)),
        b'U' => Some((0x16, true)),
        b'V' => Some((0x2F, true)),
        b'W' => Some((0x11, true)),
        b'X' => Some((0x2D, true)),
        b'Y' => Some((0x15, true)),
        b'Z' => Some((0x2C, true)),
        b'1' => Some((0x02, false)),
        b'2' => Some((0x03, false)),
        b'3' => Some((0x04, false)),
        b'4' => Some((0x05, false)),
        b'5' => Some((0x06, false)),
        b'6' => Some((0x07, false)),
        b'7' => Some((0x08, false)),
        b'8' => Some((0x09, false)),
        b'9' => Some((0x0A, false)),
        b'0' => Some((0x0B, false)),
        b'-' => Some((0x0C, false)),
        b'=' => Some((0x0D, false)),
        b'[' => Some((0x1A, false)),
        b']' => Some((0x1B, false)),
        b';' => Some((0x27, false)),
        b'\'' => Some((0x28, false)),
        b'`' => Some((0x29, false)),
        b'\\' => Some((0x2B, false)),
        b',' => Some((0x33, false)),
        b'.' => Some((0x34, false)),
        b'/' => Some((0x35, false)),
        b' ' => Some((0x39, false)),
        b'!' => Some((0x02, true)),
        b'@' => Some((0x03, true)),
        b'#' => Some((0x04, true)),
        b'$' => Some((0x05, true)),
        b'%' => Some((0x06, true)),
        b'^' => Some((0x07, true)),
        b'&' => Some((0x08, true)),
        b'*' => Some((0x09, true)),
        b'(' => Some((0x0A, true)),
        b')' => Some((0x0B, true)),
        b'_' => Some((0x0C, true)),
        b'+' => Some((0x0D, true)),
        b'{' => Some((0x1A, true)),
        b'}' => Some((0x1B, true)),
        b':' => Some((0x27, true)),
        b'"' => Some((0x28, true)),
        b'~' => Some((0x29, true)),
        b'|' => Some((0x2B, true)),
        b'<' => Some((0x33, true)),
        b'>' => Some((0x34, true)),
        b'?' => Some((0x35, true)),
        _ => None,
    }
}

static TTYS: crate::sync::Cell<[Tty; MAX_TTYS], crate::sync::TtyLock> = crate::sync::Cell::new([
    Tty::empty(),
    Tty::empty(),
    Tty::empty(),
    Tty::empty(),
    Tty::empty(),
    Tty::empty(),
    Tty::empty(),
    Tty::empty(),
]);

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
    let id = crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let slot = (0..MAX_TTYS).find(|&i| !ttys[i].used)?;
        let t = &mut ttys[slot];
        *t = Tty::empty();
        t.used = true;
        t.owner = owner;
        t.cols = 80;
        t.rows = 24;
        Some(slot as u16)
    })?;

    let session = crate::exec::launch_shell_task("sh", uid, Some(id), false, None);
    let Some(pid) = session else {
        crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
            ttys[id as usize].reset();
        });
        return None;
    };

    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &mut ttys[id as usize];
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
    let (owner, session, fg, was_used) = crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &mut ttys[id as usize];
        let r = (t.owner, t.session, t.fg, t.used);
        t.reset();
        r
    });
    if !was_used {
        return false;
    }
    let _ = owner;
    kill_descendants(session, fg);
    crate::vgabridge::drop_tty(id);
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
    let owner = crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        ttys[id as usize].owner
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
    crate::vgabridge::pump_for_tty(id);
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &mut ttys[id as usize];
        if !t.used {
            return 1 << 3;
        }
        t.pump_pending();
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
    crate::vgabridge::pump_for_tty(id);
    let n = crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &mut ttys[id as usize];
        if !t.used {
            return 0;
        }
        t.pump_pending();
        let n = dst.len().min(t.out_len);
        for b in dst.iter_mut().take(n) {
            *b = t.pop_out().unwrap_or(0);
        }
        t.pump_pending();
        n
    });
    if n < dst.len() {
        crate::vgabridge::pump_for_tty(id);
    }
    n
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
        let (accepted, kill_pid) = crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
            let t = &mut ttys[id as usize];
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
                            let _ = t.queue_byte(b);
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
                    let _ = t.queue_byte(b);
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
        let written = crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
            let t = &mut ttys[id as usize];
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
        let step = crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
            let t = &mut ttys[id as usize];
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
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &mut ttys[id as usize];
        if !t.used {
            return false;
        }
        t.cols = cols.clamp(1, 512);
        t.rows = rows.clamp(1, 512);
        if t.cur_col >= t.cols {
            t.cur_col = t.cols - 1;
        }
        if t.cur_row >= t.rows {
            t.cur_row = t.rows - 1;
        }
        t.wrap_pending = false;
        true
    })
}

/// Позиция курсора терминала по потоку вывода (row, col).
pub fn get_cursor(id: u16) -> Option<(usize, usize)> {
    if !valid(id) {
        return None;
    }
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &ttys[id as usize];
        if t.used {
            Some((t.cur_row as usize, t.cur_col as usize))
        } else {
            None
        }
    })
}

pub fn set_cursor(id: u16, row: usize, col: usize) -> bool {
    if !valid(id) {
        return false;
    }
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &mut ttys[id as usize];
        if !t.used {
            return false;
        }
        let max_r = t.rows.saturating_sub(1) as usize;
        let max_c = t.cols.saturating_sub(1) as usize;
        let r = row.min(max_r);
        let c = col.min(max_c);
        let mut buf = [0u8; 24];
        let mut len = 0usize;
        buf[len] = 0x1B; len += 1;
        buf[len] = b'['; len += 1;
        append_uint_ascii(&mut buf, &mut len, (r + 1) as u32);
        buf[len] = b';'; len += 1;
        append_uint_ascii(&mut buf, &mut len, (c + 1) as u32);
        buf[len] = b'H'; len += 1;
        t.push_out_bytes(&buf[..len]);
        t.cur_row = r as u16;
        t.cur_col = c as u16;
        t.wrap_pending = false;
        true
    })
}

/// Байтовое смещение текущей позиции курсора в сетке TTY (для vga_offset).
pub fn cursor_offset(id: u16) -> usize {
    if !valid(id) {
        return 0;
    }
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &ttys[id as usize];
        if !t.used {
            return 0;
        }
        let cols = t.cols.max(1) as usize;
        let row = (t.cur_row as usize).min(t.rows.saturating_sub(1) as usize);
        let col = (t.cur_col as usize).min(cols.saturating_sub(1));
        (row * cols + col) * 2
    })
}

/// Атомарно кладёт в TTY весь буфер вывода (без ONLCR) либо ничего, если
/// в out_ring + pending не хватает места. Возвращает true и при закрытом
/// TTY: тогда вывод просто отбрасывается, чтобы мост мог завершиться.
pub fn queue_output_all(id: u16, bytes: &[u8]) -> bool {
    if !valid(id) {
        return false;
    }
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &mut ttys[id as usize];
        if !t.used || t.hangup {
            return true;
        }
        t.pump_pending();
        let room = if t.pend_len == 0 {
            (TTY_OUT_SIZE - t.out_len) + TTY_PEND_SIZE
        } else {
            TTY_PEND_SIZE - t.pend_len
        };
        if bytes.len() > room {
            return false;
        }
        let _ = t.queue_bytes(bytes);
        true
    })
}

/// kbhit для legacy-программы в TTY: вход TTY переводится в сканкоды.
pub fn kb_hit(id: u16) -> bool {
    if !valid(id) {
        return false;
    }
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &mut ttys[id as usize];
        if !t.used {
            return false;
        }
        t.refill_keys();
        t.key_len > 0
    })
}

/// kbread для legacy-программы в TTY. 0 — очередь пуста.
pub fn kb_read(id: u16) -> u8 {
    if !valid(id) {
        return 0;
    }
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &mut ttys[id as usize];
        if !t.used {
            return 0;
        }
        t.refill_keys();
        t.pop_key().unwrap_or(0)
    })
}

pub fn get_winsize(id: u16) -> Option<(u16, u16)> {
    if !valid(id) {
        return None;
    }
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &ttys[id as usize];
        if t.used { Some((t.cols, t.rows)) } else { None }
    })
}

pub fn get_flags(id: u16) -> Option<u32> {
    if !valid(id) {
        return None;
    }
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &ttys[id as usize];
        if t.used { Some(t.flags) } else { None }
    })
}

pub fn set_flags(id: u16, flags: u32) -> bool {
    if !valid(id) {
        return false;
    }
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &mut ttys[id as usize];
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
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &ttys[id as usize];
        if t.used { Some(t.owner) } else { None }
    })
}

pub fn set_fg(id: u16, pid: usize) {
    if !valid(id) {
        return;
    }
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &mut ttys[id as usize];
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
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &mut ttys[id as usize];
        if t.used {
            t.hangup = true;
            t.fg = 0;
        }
    });
}

/// Хук завершения/убийства задачи. NEVER вызывать под without_interrupts.
pub fn on_task_exit(pid: usize) {
    crate::vgabridge::on_task_exit(pid);
    for id in 0..MAX_TTYS {
        let (owner, session, fg, used) = crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
            let t = &ttys[id];
            (t.owner, t.session, t.fg, t.used)
        });
        if !used {
            continue;
        }
        if pid == owner {
            close(id as u16);
        } else if pid == session {
            crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
                let t = &mut ttys[id];
                if t.used && t.session == pid {
                    t.hangup = true;
                    t.fg = 0;
                }
            });
        } else if pid == fg {
            crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
                let t = &mut ttys[id];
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
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &mut ttys[id as usize];
        if t.used {
            t.push_out_bytes(bytes);
        }
    });
}

fn take_intr(id: u16) -> bool {
    if !valid(id) {
        return false;
    }
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &mut ttys[id as usize];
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

fn append_uint_ascii(buf: &mut [u8], len: &mut usize, mut v: u32) {
    let mut tmp = [0u8; 10];
    let mut n = 0usize;
    if v == 0 {
        if *len < buf.len() {
            buf[*len] = b'0';
            *len += 1;
        }
        return;
    }
    while v > 0 && n < tmp.len() {
        tmp[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    while n > 0 {
        n -= 1;
        if *len < buf.len() {
            buf[*len] = tmp[n];
            *len += 1;
        }
    }
}

/// Перевод курсора терминала в (row, col), нумерация с нуля.
fn echo_cup(id: u16, row: usize, col: usize) {
    let mut buf = [0u8; 24];
    let mut len = 0usize;
    buf[len] = 0x1B;
    len += 1;
    buf[len] = b'[';
    len += 1;
    append_uint_ascii(&mut buf, &mut len, (row + 1) as u32);
    buf[len] = b';';
    len += 1;
    append_uint_ascii(&mut buf, &mut len, (col + 1) as u32);
    buf[len] = b'H';
    len += 1;
    echo_bytes(id, &buf[..len]);
}

fn cursor_state(id: u16) -> Option<(usize, usize, bool)> {
    if !valid(id) {
        return None;
    }
    crate::sync::locked_with_kind::<crate::sync::TtyLock, _>(|g| {
        let ttys = TTYS.get(g);
        let t = &ttys[id as usize];
        if t.used {
            Some((t.cur_row as usize, t.cur_col as usize, t.wrap_pending))
        } else {
            None
        }
    })
}

/// Редактор строки TTY-шелла: тот же набор операций, что у обычного шелла
/// (стрелки, Home/End/Delete, Ctrl+A/E/U/K/W, история, UTF-8), но вместо
/// прямой записи в VGA-тень он шлёт ANSI-последовательности в terminal.
struct TtyLineEditor {
    chars: Vec<char>,
    cursor: usize,
    start_row: usize,
    start_col: usize,
    cols: usize,
    rows: usize,
}

impl TtyLineEditor {
    fn byte_len(&self) -> usize {
        self.chars.iter().map(|c| c.len_utf8()).sum()
    }

    fn text(&self) -> String {
        self.chars.iter().collect()
    }

    /// Перерисовывает ввод от его начала (промпт слева не трогаем), ставит
    /// курсор в позицию `cur` и очищает всё, что осталось от старой строки.
    fn redraw_at(&mut self, id: u16, cur: usize) {
        let end_abs = self.start_col + self.chars.len();
        let need_rows = end_abs / self.cols + 1;
        if self.start_row + need_rows > self.rows {
            let up = self.start_row + need_rows - self.rows;
            // Прокручиваем терминал вниз/содержимое вверх через LF в нижней
            // строке; после этого якорь ввода поднимается на `up` строк.
            echo_cup(id, self.rows - 1, 0);
            for _ in 0..up {
                echo_bytes(id, b"\n");
            }
            self.start_row = self.start_row.saturating_sub(up);
        }
        echo_cup(id, self.start_row, self.start_col);
        let mut ubuf = [0u8; 4];
        for ch in &self.chars {
            let s = ch.encode_utf8(&mut ubuf);
            echo_bytes(id, s.as_bytes());
        }
        let mut erow = self.start_row + end_abs / self.cols;
        let ecol = end_abs % self.cols;
        if erow >= self.rows {
            erow = self.rows - 1;
        }
        echo_cup(id, erow, ecol);
        echo_bytes(id, b"\x1b[J");
        let cur_abs = self.start_col + cur;
        let mut crow = self.start_row + cur_abs / self.cols;
        let ccol = cur_abs % self.cols;
        if crow >= self.rows {
            crow = self.rows - 1;
        }
        echo_cup(id, crow, ccol);
    }

    fn redraw(&mut self, id: u16) {
        let cur = self.cursor;
        self.redraw_at(id, cur);
    }

    fn insert(&mut self, ch: char) {
        if self.byte_len() + ch.len_utf8() > TTY_LINE_MAX {
            return;
        }
        self.chars.insert(self.cursor, ch);
        self.cursor += 1;
    }

    fn backspace(&mut self) {
        if self.cursor > 0 {
            self.cursor -= 1;
            self.chars.remove(self.cursor);
        }
    }

    fn delete(&mut self) {
        if self.cursor < self.chars.len() {
            self.chars.remove(self.cursor);
        }
    }

    fn kill_before(&mut self) {
        if self.cursor > 0 {
            self.chars.drain(0..self.cursor);
            self.cursor = 0;
        }
    }

    fn kill_after(&mut self) {
        if self.cursor < self.chars.len() {
            self.chars.truncate(self.cursor);
        }
    }

    fn kill_word_before(&mut self) {
        let mut i = self.cursor;
        while i > 0 && self.chars[i - 1] == ' ' {
            i -= 1;
        }
        while i > 0 && self.chars[i - 1] != ' ' {
            i -= 1;
        }
        if i < self.cursor {
            self.chars.drain(i..self.cursor);
            self.cursor = i;
        }
    }

    fn set_text(&mut self, s: &str) {
        self.chars = s.chars().take(TTY_LINE_MAX).collect();
        while self.byte_len() > TTY_LINE_MAX {
            self.chars.pop();
        }
        self.cursor = self.chars.len();
    }
}

/// Редактор командной строки шелла поверх TTY (raw-режим, UTF-8, история).
/// Возвращает введённую строку; Ctrl+C возвращает пустую строку.
pub fn read_line_kernel(
    id: u16,
    _writer: &mut crate::vga::Writer,
    history: &mut crate::keyboard::History,
) -> String {
    let saved = get_flags(id).unwrap_or(TTY_ECHO | TTY_ICANON | TTY_ISIG | TTY_ONLCR);
    // Пока шелл редактирует строку, line discipline не перехватывает Ctrl+C
    // и не дублирует эхо: редактор делает и то, и другое сам.
    set_flags(id, TTY_ONLCR);
    let (cols, rows) = get_winsize(id).unwrap_or((80, 24));
    let cols = cols.max(1) as usize;
    let rows = rows.max(1) as usize;
    let (mut start_row, mut start_col, wrap) =
        cursor_state(id).unwrap_or((0, 0, false));
    if start_col >= cols {
        start_col = cols - 1;
    }
    if wrap {
        start_row += 1;
        start_col = 0;
        if start_row >= rows {
            start_row = rows - 1;
        }
    }
    let mut ed = TtyLineEditor {
        chars: Vec::new(),
        cursor: 0,
        start_row,
        start_col,
        cols,
        rows,
    };
    let mut buf = [0u8; 1];
    let mut utf8 = [0u8; 4];
    let mut utf8_len = 0usize;
    let mut utf8_need = 0usize;

    loop {
        if take_intr(id) {
            ed.chars.clear();
            ed.cursor = 0;
            ed.redraw(id);
            echo_bytes(id, b"^C\r\n");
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

        if utf8_need > 0 {
            if b & 0xC0 == 0x80 {
                utf8[utf8_len] = b;
                utf8_len += 1;
                utf8_need -= 1;
                if utf8_need == 0 {
                    if let Ok(s) = core::str::from_utf8(&utf8[..utf8_len]) {
                        if let Some(ch) = s.chars().next() {
                            if ch >= ' ' && ch != '\x7f' {
                                ed.insert(ch);
                                ed.redraw(id);
                            }
                        }
                    }
                    utf8_len = 0;
                }
                continue;
            }
            utf8_need = 0;
            utf8_len = 0;
        }

        match b {
            b'\r' | b'\n' => {
                ed.cursor = ed.chars.len();
                ed.redraw(id);
                echo_bytes(id, b"\r\n");
                let s = ed.text();
                history.add(s.clone());
                set_flags(id, saved);
                return s;
            }
            0x03 => {
                ed.chars.clear();
                ed.cursor = 0;
                ed.redraw(id);
                echo_bytes(id, b"^C\r\n");
                set_flags(id, saved);
                return String::new();
            }
            0x7f | 0x08 => {
                ed.backspace();
                ed.redraw(id);
            }
            0x01 => {
                if ed.cursor != 0 {
                    ed.cursor = 0;
                    ed.redraw(id);
                }
            }
            0x05 => {
                let end = ed.chars.len();
                if ed.cursor != end {
                    ed.cursor = end;
                    ed.redraw(id);
                }
            }
            0x0B => {
                ed.kill_after();
                ed.redraw(id);
            }
            0x15 => {
                ed.kill_before();
                ed.redraw(id);
            }
            0x17 => {
                ed.kill_word_before();
                ed.redraw(id);
            }
            0x1B => {
                let Some(b1) = read_byte_timeout(id, 10) else { continue };
                if b1 != b'[' && b1 != b'O' {
                    continue;
                }
                let mut param: u32 = 0;
                let mut final_b = 0u8;
                loop {
                    match read_byte_timeout(id, 10) {
                        Some(c) => {
                            if c >= b'0' && c <= b'9' {
                                param = param.saturating_mul(10)
                                    .saturating_add((c - b'0') as u32);
                            } else if c == b';' {
                                param = 0;
                            } else if c >= 0x40 && c <= 0x7E {
                                final_b = c;
                                break;
                            }
                        }
                        None => break,
                    }
                }
                match final_b {
                    b'A' => {
                        let cur = ed.text();
                        let line = history.up(cur.as_str()).map(String::from);
                        if let Some(line) = line {
                            ed.set_text(line.as_str());
                            ed.redraw(id);
                        }
                    }
                    b'B' => {
                        let line = history.down().map(String::from);
                        if let Some(line) = line {
                            ed.set_text(line.as_str());
                            ed.redraw(id);
                        }
                    }
                    b'C' => {
                        if ed.cursor < ed.chars.len() {
                            ed.cursor += 1;
                            ed.redraw(id);
                        }
                    }
                    b'D' => {
                        if ed.cursor > 0 {
                            ed.cursor -= 1;
                            ed.redraw(id);
                        }
                    }
                    b'H' => {
                        if ed.cursor != 0 {
                            ed.cursor = 0;
                            ed.redraw(id);
                        }
                    }
                    b'F' => {
                        let end = ed.chars.len();
                        if ed.cursor != end {
                            ed.cursor = end;
                            ed.redraw(id);
                        }
                    }
                    b'~' => match param {
                        1 | 7 => {
                            if ed.cursor != 0 {
                                ed.cursor = 0;
                                ed.redraw(id);
                            }
                        }
                        3 => {
                            ed.delete();
                            ed.redraw(id);
                        }
                        4 | 8 => {
                            let end = ed.chars.len();
                            if ed.cursor != end {
                                ed.cursor = end;
                                ed.redraw(id);
                            }
                        }
                        _ => {}
                    },
                    _ => {}
                }
            }
            0x00..=0x1F => {}
            0x20..=0x7E => {
                ed.insert(b as char);
                ed.redraw(id);
            }
            0xC2..=0xDF => {
                utf8[0] = b;
                utf8_len = 1;
                utf8_need = 1;
            }
            0xE0..=0xEF => {
                utf8[0] = b;
                utf8_len = 1;
                utf8_need = 2;
            }
            0xF0..=0xF4 => {
                utf8[0] = b;
                utf8_len = 1;
                utf8_need = 3;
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
