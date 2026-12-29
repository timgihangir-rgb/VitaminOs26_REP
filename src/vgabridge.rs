//! Мост между legacy-программами (пишут в 0xB8000) и TTY-окном term.
//!
//! Каждой user-задаче с контролирующим TTY выделяется личная VGA-тень и
//! приватная копия страницы 0x7000 (GRID_COLS/ROWS и EXIT_*). Мост
//! периодически сравнивает тень со снимком и отправляет в TTY ANSI-диффы:
//! CSI H + SGR + текст. term рисует их своим VT-парсером.

use alloc::vec::Vec;

use crate::memory::PHYS_MEM_OFFSET;
use crate::paging;
use crate::scheduler;
use crate::tty::{self, TTY_NONE};

const MAX_BRIDGES: usize = scheduler::MAX_TASKS;
const SCAN_INTERVAL_TICKS: u64 = 8;
const SCAN_MAX_BYTES: usize = 4096;


struct Bridge {
    pid: usize,
    tty: u16,
    cols: usize,
    rows: usize,
    frames: Vec<u64>,
    snapshot: Vec<u8>,
    scan_row: usize,
    scan_col: usize,
    scan_in_run: bool,
    scan_sgr: i32,
    last_scan_tick: u64,
    busy: bool,
    exit_pending: bool,
    exiting: bool,
    exit_row: i32,
    exit_col: i32,
    final_done: bool,
    cursor_sent: bool,
    last_hw_cursor: u16,
    hw_cursor_active: bool,
    cursor_need_sync: bool,
    scan_changed: bool,
    frames_freed: bool,
    drop_requested: bool,
}

static mut BRIDGES: [Option<Bridge>; MAX_BRIDGES] = [
    None, None, None, None, None, None, None, None,
    None, None, None, None, None, None, None, None,
    None, None, None, None, None, None, None, None,
    None, None, None, None, None, None, None, None,
];

unsafe fn bridges_mut() -> &'static mut [Option<Bridge>; MAX_BRIDGES] {
    &mut *core::ptr::addr_of_mut!(BRIDGES)
}

fn shadow_byte(frames: &[u64], off: usize) -> u8 {
    let fi = off >> 12;
    let rem = off & 0xFFF;
    unsafe { *((PHYS_MEM_OFFSET + frames[fi] + rem as u64) as *const u8) }
}

const ANSI_TO_VGA: [u8; 16] = [0, 4, 2, 6, 1, 5, 3, 7, 8, 12, 10, 14, 9, 13, 11, 15];

fn vga_to_ansi(idx: u8) -> u8 {
    ANSI_TO_VGA
        .iter()
        .position(|&v| v == idx)
        .unwrap_or(0) as u8
}

fn attr_sgr_id(attr: u8) -> i32 {
    let fg = vga_to_ansi(attr & 0x0F);
    let bg = vga_to_ansi((attr >> 4) & 0x0F);
    let fg_code = if fg < 8 { 30 + fg as i32 } else { 90 + fg as i32 - 8 };
    let bg_code = if bg < 8 { 40 + bg as i32 } else { 100 + bg as i32 - 8 };
    (fg_code << 8) | bg_code
}

fn push_raw(buf: &mut [u8], len: &mut usize, src: &[u8]) {
    for &b in src {
        if *len < buf.len() {
            buf[*len] = b;
            *len += 1;
        }
    }
}

fn push_u32(buf: &mut [u8], len: &mut usize, mut v: u32) {
    let mut tmp = [0u8; 10];
    let mut n = 0usize;
    if v == 0 {
        push_raw(buf, len, b"0");
        return;
    }
    while v > 0 && n < tmp.len() {
        tmp[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    while n > 0 {
        n -= 1;
        push_raw(buf, len, &tmp[n..n + 1]);
    }
}

fn append_csi_pos(buf: &mut [u8], len: &mut usize, row: usize, col: usize) {
    push_raw(buf, len, b"\x1b[");
    push_u32(buf, len, (row + 1) as u32);
    push_raw(buf, len, b";");
    push_u32(buf, len, (col + 1) as u32);
    push_raw(buf, len, b"H");
}

fn append_sgr(buf: &mut [u8], len: &mut usize, attr: u8) {
    let id = attr_sgr_id(attr);
    let fg_code = (id >> 8) as u32;
    let bg_code = (id & 0xFF) as u32;
    push_raw(buf, len, b"\x1b[0;");
    push_u32(buf, len, fg_code);
    push_raw(buf, len, b";");
    push_u32(buf, len, bg_code);
    push_raw(buf, len, b"m");
}

fn append_char_utf8(buf: &mut [u8], len: &mut usize, ch: u8) {
    if ch < 0x20 || ch == 0x7F {
        push_raw(buf, len, b" ");
    } else if ch < 0x80 {
        push_raw(buf, len, &[ch]);
    } else {
        let cp = crate::vga::cp1251_to_unicode(ch);
        if let Some(c) = core::char::from_u32(cp) {
            let mut tmp = [0u8; 4];
            let s = c.encode_utf8(&mut tmp);
            push_raw(buf, len, s.as_bytes());
        } else {
            push_raw(buf, len, b"?");
        }
    }
}

impl Bridge {
    fn try_queue(&self, bytes: &[u8]) -> bool {
        tty::queue_output_all(self.tty, bytes)
    }

    /// Один проход сравнения тени со снимком. Возвращает true, если проход
    /// завершён; false — если упёрлись в лимит/переполнение вывода (состояние
    /// scan_row/scan_col сохраняется для продолжения).
    fn scan_step(&mut self, max_bytes: usize) -> bool {
        if self.cols == 0 || self.rows == 0 {
            return true;
        }
        let mut sent = 0usize;
        let mut buf = [0u8; 48];
        let mut paused = false;

        while self.scan_row < self.rows && !paused {
            let row = self.scan_row;
            let base = row * self.cols * 2;

            if self.scan_col == 0 {
                let mut same = true;
                let mut blank = true;
                let mut first_attr = 0u8;
                let mut first = true;
                for c in 0..self.cols {
                    let off = base + c * 2;
                    let ch = shadow_byte(&self.frames, off);
                    let attr = shadow_byte(&self.frames, off + 1);
                    if ch != self.snapshot[off] || attr != self.snapshot[off + 1] {
                        same = false;
                    }
                    if ch != b' ' {
                        blank = false;
                    }
                    if first {
                        first_attr = attr;
                        first = false;
                    } else if attr != first_attr {
                        blank = false;
                    }
                }
                if same {
                    self.scan_row += 1;
                    self.scan_col = 0;
                    self.scan_in_run = false;
                    self.scan_sgr = -1;
                    continue;
                }
                if blank {
                    let mut len = 0usize;
                    append_csi_pos(&mut buf, &mut len, row, 0);
                    append_sgr(&mut buf, &mut len, first_attr);
                    push_raw(&mut buf, &mut len, b"\x1b[2K");
                    if !self.try_queue(&buf[..len]) {
                        paused = true;
                        break;
                    }
                    sent += len;
                    for c in 0..self.cols {
                        let off = base + c * 2;
                        self.snapshot[off] = b' ';
                        self.snapshot[off + 1] = first_attr;
                    }
                    self.scan_row += 1;
                    self.scan_col = 0;
                    self.scan_in_run = false;
                    self.scan_sgr = -1;
                    if sent >= max_bytes {
                        paused = true;
                    }
                    continue;
                }
            }

            let mut col = self.scan_col;
            while col < self.cols {
                let off = base + col * 2;
                let ch = shadow_byte(&self.frames, off);
                let attr = shadow_byte(&self.frames, off + 1);
                if ch == self.snapshot[off] && attr == self.snapshot[off + 1] {
                    self.scan_in_run = false;
                    self.scan_sgr = -1;
                    col += 1;
                    self.scan_col = col;
                    continue;
                }
                let mut len = 0usize;
                if !self.scan_in_run {
                    append_csi_pos(&mut buf, &mut len, row, col);
                }
                let sgr = attr_sgr_id(attr);
                if sgr != self.scan_sgr {
                    append_sgr(&mut buf, &mut len, attr);
                }
                append_char_utf8(&mut buf, &mut len, ch);
                if !self.try_queue(&buf[..len]) {
                    self.scan_col = col;
                    paused = true;
                    break;
                }
                sent += len;
                self.scan_in_run = true;
                self.scan_sgr = sgr;
                self.snapshot[off] = ch;
                self.snapshot[off + 1] = attr;
                col += 1;
                self.scan_col = col;
                if sent >= max_bytes {
                    paused = true;
                    break;
                }
            }
            if paused {
                break;
            }
            self.scan_row += 1;
            self.scan_col = 0;
            self.scan_in_run = false;
            self.scan_sgr = -1;
        }

        if sent > 0 {
            self.scan_changed = true;
        }
        if !paused && self.scan_row >= self.rows {
            self.scan_row = 0;
            self.scan_col = 0;
            self.scan_in_run = false;
            self.scan_sgr = -1;
            // Текстовый дифф двигает курсор терминала по последней
            // изменённой ячейке; если программой управляет аппаратный
            // курсор, его позицию нужно вернуть заново.
            if self.hw_cursor_active && self.scan_changed {
                self.cursor_need_sync = true;
            }
            self.scan_changed = false;
            return true;
        }
        false
    }

    /// Переносит позицию аппаратного курсора VGA (программы вроде vita
    /// двигают его через порты CRTC) в CSI CUP терминала: иначе в TTY-окне
    /// текстовый курсор стоял бы там, где закончился последний дифф текста.
    fn sync_hw_cursor(&mut self) {
        if self.cols == 0 || self.rows == 0 || self.cursor_sent {
            return;
        }
        let pos = crate::cursor::get_position();
        if pos != self.last_hw_cursor {
            // Программа сама двигает аппаратный курсор через CRTC —
            // значит, она им пользуется (vita и подобные full-screen).
            self.last_hw_cursor = pos;
            self.hw_cursor_active = true;
            self.cursor_need_sync = true;
        }
        if !self.hw_cursor_active || !self.cursor_need_sync {
            return;
        }
        let row = (pos as usize / self.cols).min(self.rows - 1);
        let col = (pos as usize % self.cols).min(self.cols - 1);
        let mut buf = [0u8; 32];
        let mut len = 0usize;
        append_csi_pos(&mut buf, &mut len, row, col);
        if self.try_queue(&buf[..len]) {
            self.cursor_need_sync = false;
        }
    }

    fn queue_exit_cursor(&mut self) -> bool {
        if self.cursor_sent {
            return true;
        }
        if self.exit_row < 0 {
            self.cursor_sent = true;
            return true;
        }
        let row = self.exit_row.max(0) as usize;
        let col = self.exit_col.max(0) as usize;
        let mut buf = [0u8; 32];
        let mut len = 0usize;
        append_csi_pos(&mut buf, &mut len, row, col);
        if self.try_queue(&buf[..len]) {
            self.cursor_sent = true;
            true
        } else {
            false
        }
    }

    fn free_frames(&mut self) {
        if self.frames_freed {
            return;
        }
        paging::free_tty_buffers(&self.frames);
        self.frames.clear();
        self.frames_freed = true;
    }

    /// Финализация завершившейся задачи: досканировать экран, поставить
    /// курсор в EXIT_ROW/COL и освободить кадры. Возвращает true, когда всё
    /// сделано и запись можно удалить.
    fn finalize(&mut self) -> bool {
        if !self.final_done {
            if self.scan_step(SCAN_MAX_BYTES) {
                self.sync_hw_cursor();
                self.final_done = true;
            }
        }
        if self.final_done {
            let _ = self.queue_exit_cursor();
        }
        if self.final_done && self.cursor_sent && !self.frames_freed {
            self.free_frames();
        }
        self.final_done && self.cursor_sent && self.frames_freed
    }
}

fn try_lock(slot: usize) -> bool {
    crate::sync::locked(|| unsafe {
        let bs = bridges_mut();
        match bs.get_mut(slot).and_then(|x| x.as_mut()) {
            Some(b) if !b.busy => {
                b.busy = true;
                true
            }
            _ => false,
        }
    })
}

fn unlock(slot: usize) {
    crate::sync::locked(|| unsafe {
        if let Some(b) = bridges_mut().get_mut(slot).and_then(|x| x.as_mut()) {
            b.busy = false;
        }
    });
}

fn take_slot(slot: usize) -> Option<Bridge> {
    crate::sync::locked(|| unsafe {
        bridges_mut().get_mut(slot).and_then(|x| x.take())
    })
}

/// Выделяет личную тень и приватную страницу 0x7000 для задачи, готовит
/// запись моста. Вызывать до spawn_user (задача ещё не запущена).
pub fn prepare(
    tty: u16,
    space: &paging::AddressSpace,
    cols: usize,
    rows: usize,
) -> Option<usize> {
    if tty == TTY_NONE || cols == 0 || rows == 0 {
        return None;
    }
    let pages = paging::vga_shadow().len();
    if pages == 0 {
        return None;
    }
    let bytes = cols.checked_mul(rows)?.checked_mul(2)?;
    if bytes > pages * 4096 {
        return None;
    }
    let slot = unsafe {
        let bs = bridges_mut();
        (0..MAX_BRIDGES).find(|&i| bs[i].is_none())?
    };
    let mapping = paging::map_tty_buffers(space, pages)?;
    unsafe {
        // Тень и снимок остаются нулевыми: так запись пробелов с attr 0x07
        // (clear_screen у top/help/installer) отличается от «ещё не писали»
        // и реально очищает экран терминала.
    }
    let snapshot = alloc::vec![0u8; bytes];
    let mut bridge = Some(Bridge {
        pid: usize::MAX,
        tty,
        cols,
        rows,
        frames: mapping.frames,
        snapshot,
        scan_row: 0,
        scan_col: 0,
        scan_in_run: false,
        scan_sgr: -1,
        last_scan_tick: scheduler::ticks(),
        busy: false,
        exit_pending: false,
        exiting: false,
        exit_row: -1,
        exit_col: 0,
        final_done: false,
        cursor_sent: false,
        last_hw_cursor: crate::cursor::get_position(),
        hw_cursor_active: false,
        cursor_need_sync: false,
        scan_changed: false,
        frames_freed: false,
        drop_requested: false,
    });
    unsafe {
        let bs = bridges_mut();
        if bs[slot].is_some() {
            if let Some(mut b) = bridge.take() {
                b.free_frames();
            }
            return None;
        }
        bs[slot] = bridge.take();
    }
    Some(slot)
}

pub fn bind(slot: usize, pid: usize) {
    crate::sync::locked(|| unsafe {
        if let Some(b) = bridges_mut().get_mut(slot).and_then(|x| x.as_mut()) {
            b.pid = pid;
        }
    });
}

pub fn discard(slot: usize) {
    if let Some(mut b) = take_slot(slot) {
        b.free_frames();
    }
}

pub fn is_attached(pid: usize) -> bool {
    crate::sync::locked(|| unsafe {
        for slot in bridges_mut().iter() {
            if let Some(b) = slot.as_ref() {
                if b.pid == pid && !b.exiting && !b.exit_pending {
                    return true;
                }
            }
        }
        false
    })
}

/// Хук завершения/убийства задачи: запускает финальный проход по тени.
pub fn on_task_exit(pid: usize) {
    let slot = unsafe {
        let bs = bridges_mut();
        (0..MAX_BRIDGES).find(|&i| {
            bs[i]
                .as_ref()
                .map_or(false, |b| b.pid == pid && !b.exiting && !b.exit_pending)
        })
    };
    let Some(slot) = slot else { return };

    let (er, ec) = scheduler::exit_status_of(pid)
        .map_or((-1, 0), |(_code, row, col)| (row, col));

    if !try_lock(slot) {
        crate::sync::locked(|| unsafe {
            if let Some(b) = bridges_mut()[slot].as_mut() {
                if !b.exiting && !b.exit_pending {
                    b.exit_pending = true;
                    b.exit_row = er;
                    b.exit_col = ec;
                }
            }
        });
        return;
    }

    let mut remove = false;
    unsafe {
        let b = bridges_mut()[slot].as_mut().unwrap();
        if !b.exiting && !b.exit_pending {
            b.exiting = true;
            b.exit_row = er;
            b.exit_col = ec;
            b.final_done = false;
            b.cursor_sent = false;
            remove = b.finalize();
        }
    }
    if remove {
        let taken = take_slot(slot);
        drop(taken);
    } else {
        unlock(slot);
    }
}

/// Продвигает мосты TTY: сканирует активные (с троттлингом) и завершает
/// завершившиеся. Вызывается из master_read/poll терминала и wait_drain.
pub fn pump_for_tty(tty: u16) {
    if tty == TTY_NONE {
        return;
    }
    for slot in 0..MAX_BRIDGES {
        let matches = unsafe {
            bridges_mut()[slot]
                .as_ref()
                .map_or(false, |b| b.tty == tty)
        };
        if !matches {
            continue;
        }
        if !try_lock(slot) {
            continue;
        }
        let mut remove = false;
        unsafe {
            let b = bridges_mut()[slot].as_mut().unwrap();
            if b.drop_requested {
                b.free_frames();
                b.final_done = true;
                b.cursor_sent = true;
                remove = true;
            } else {
                if b.exit_pending && !b.exiting {
                    b.exiting = true;
                    b.exit_pending = false;
                    b.final_done = false;
                    b.cursor_sent = false;
                }
                if b.exiting {
                    remove = b.finalize();
                } else {
                    let now = scheduler::ticks();
                    if now >= b.last_scan_tick.saturating_add(SCAN_INTERVAL_TICKS) {
                        if b.scan_step(SCAN_MAX_BYTES) {
                            b.sync_hw_cursor();
                            b.last_scan_tick = now;
                        }
                    }
                    if b.drop_requested {
                        b.free_frames();
                        b.final_done = true;
                        b.cursor_sent = true;
                        remove = true;
                    }
                }
            }
        }
        if remove {
            let taken = take_slot(slot);
            drop(taken);
        } else {
            unlock(slot);
        }
    }
}

fn has_pending_exit(tty: u16) -> bool {
    crate::sync::locked(|| unsafe {
        for slot in bridges_mut().iter() {
            if let Some(b) = slot.as_ref() {
                if b.tty == tty && (b.exiting || b.exit_pending || b.drop_requested) {
                    return true;
                }
            }
        }
        false
    })
}

/// Ждёт, пока финальный вывод завершившейся программы не уйдёт в TTY,
/// чтобы следующая запись шелла (приглашение) не обогнала его.
pub fn wait_drain(tty: u16) {
    if tty == TTY_NONE {
        return;
    }
    let deadline = scheduler::ticks() + 2000;
    loop {
        pump_for_tty(tty);
        if !has_pending_exit(tty) {
            break;
        }
        if scheduler::ticks() >= deadline {
            force_drop_tty(tty);
            break;
        }
        let target = scheduler::ticks() + 1;
        scheduler::block_until_tick(target);
        while scheduler::ticks() < target {
            crate::halt::hlt();
        }
    }
}

fn force_drop_tty(tty: u16) {
    for slot in 0..MAX_BRIDGES {
        let matches = unsafe {
            bridges_mut()[slot]
                .as_ref()
                .map_or(false, |b| b.tty == tty)
        };
        if !matches {
            continue;
        }
        if let Some(mut b) = take_slot(slot) {
            b.free_frames();
        }
    }
}

/// Закрытие TTY (term закрыл окно / умер): убрать все мосты этого TTY.
pub fn drop_tty(tty: u16) {
    if tty == TTY_NONE {
        return;
    }
    for slot in 0..MAX_BRIDGES {
        let matches = unsafe {
            bridges_mut()[slot]
                .as_ref()
                .map_or(false, |b| b.tty == tty)
        };
        if !matches {
            continue;
        }
        if try_lock(slot) {
            let taken = take_slot(slot);
            if let Some(mut b) = taken {
                b.free_frames();
            }
        } else {
            crate::sync::locked(|| unsafe {
                if let Some(b) = bridges_mut()[slot].as_mut() {
                    b.drop_requested = true;
                }
            });
        }
    }
}
