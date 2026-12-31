//! Таблица открытых файлов задач (SYS_OPEN/SYS_READ/SYS_WRITE/SYS_SEEK/CLOSE).
//!
//! Файловый дескриптор не хранит указатель на inode: VFS работает по пути,
//! поэтому запись содержит путь, смещение и размер. Таблица статическая и
//! без аллокаций, чтобы её можно было безопасно менять под crate::sync::locked.

pub const MAX_FDS: usize = 8;
pub const FD_BASE: usize = 3;
const PATH_MAX: usize = 512;

#[derive(Clone, Copy)]
struct OpenFile {
    used: bool,
    flags: u32,
    offset: u64,
    size: u64,
    path_len: u16,
    path: [u8; PATH_MAX],
}

impl OpenFile {
    const EMPTY: OpenFile = OpenFile {
        used: false,
        flags: 0,
        offset: 0,
        size: 0,
        path_len: 0,
        path: [0; PATH_MAX],
    };
}

#[derive(Clone, Copy)]
pub struct FdSnapshot {
    pub flags: u32,
    pub offset: u64,
    pub size: u64,
    pub path_len: usize,
    pub path: [u8; PATH_MAX],
}

impl FdSnapshot {
    pub fn path_str(&self) -> Option<&str> {
        core::str::from_utf8(&self.path[..self.path_len]).ok()
    }
}

static FILES: crate::sync::Cell<
    [OpenFile; crate::scheduler::MAX_TASKS * MAX_FDS],
    crate::sync::FdLock,
> = crate::sync::Cell::new([OpenFile::EMPTY; crate::scheduler::MAX_TASKS * MAX_FDS]);

fn slot_index(pid: usize, idx: usize) -> Option<usize> {
    if pid >= crate::scheduler::MAX_TASKS || idx >= MAX_FDS {
        None
    } else {
        Some(pid * MAX_FDS + idx)
    }
}

/// Занимает свободный fd (возвращает его номер, начиная с 3).
pub fn alloc(
    pid: usize,
    path: &str,
    flags: u32,
    offset: u64,
    size: u64,
) -> Option<usize> {
    if path.is_empty() || path.len() >= PATH_MAX {
        return None;
    }
    crate::sync::locked_with_kind::<crate::sync::FdLock, _>(|g| {
        let files = FILES.get(g);
        for idx in 0..MAX_FDS {
            let at = match slot_index(pid, idx) {
                Some(a) => a,
                None => return None,
            };
            let f = &mut files[at];
            if f.used {
                continue;
            }
            f.used = true;
            f.flags = flags;
            f.offset = offset;
            f.size = size;
            f.path_len = path.len() as u16;
            f.path = [0; PATH_MAX];
            f.path[..path.len()].copy_from_slice(path.as_bytes());
            return Some(FD_BASE + idx);
        }
        None
    })
}

pub fn get(pid: usize, fd: usize) -> Option<FdSnapshot> {
    if fd < FD_BASE {
        return None;
    }
    let idx = fd - FD_BASE;
    crate::sync::locked_with_kind::<crate::sync::FdLock, _>(|g| {
        let files = FILES.get(g);
        let at = slot_index(pid, idx)?;
        let f = &files[at];
        if !f.used {
            return None;
        }
        Some(FdSnapshot {
            flags: f.flags,
            offset: f.offset,
            size: f.size,
            path_len: f.path_len as usize,
            path: f.path,
        })
    })
}

pub fn set_pos(pid: usize, fd: usize, offset: Option<u64>, size: Option<u64>) -> bool {
    if fd < FD_BASE {
        return false;
    }
    let idx = fd - FD_BASE;
    crate::sync::locked_with_kind::<crate::sync::FdLock, _>(|g| {
        let files = FILES.get(g);
        let at = match slot_index(pid, idx) {
            Some(a) => a,
            None => return false,
        };
        let f = &mut files[at];
        if !f.used {
            return false;
        }
        if let Some(o) = offset {
            f.offset = o;
        }
        if let Some(s) = size {
            f.size = s;
        }
        true
    })
}

pub fn close(pid: usize, fd: usize) -> bool {
    if fd < FD_BASE {
        return false;
    }
    let idx = fd - FD_BASE;
    crate::sync::locked_with_kind::<crate::sync::FdLock, _>(|g| {
        let files = FILES.get(g);
        let at = match slot_index(pid, idx) {
            Some(a) => a,
            None => return false,
        };
        let f = &mut files[at];
        if !f.used {
            return false;
        }
        f.used = false;
        f.path_len = 0;
        true
    })
}

pub fn clear(pid: usize) {
    crate::sync::locked_with_kind::<crate::sync::FdLock, _>(|g| {
        let files = FILES.get(g);
        if pid >= crate::scheduler::MAX_TASKS {
            return;
        }
        for idx in 0..MAX_FDS {
            let at = pid * MAX_FDS + idx;
            files[at] = OpenFile::EMPTY;
        }
    });
}
