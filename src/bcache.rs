// src/bcache.rs
//
// Write-back кэш 4-КиБ блоков поверх blockdev.
//
// Политика:
//   - фиксированное число буферов в .bss (без аллокаций);
//   - LRU по монотонному счётчику обращений;
//   - запись попадает только в кэш и помечает буфер грязным;
//     на диск грязные буферы выгоняет flush_all();
//   - вытеснение чистого буфера бесплатное, грязного требует записи.
//
// Реентерабельность: рантайм-доступ к bcache идёт под реентерабельным
// VFS_LOCK (единая точка входа — with_vfs), поэтому долгие дисковые операции
// выполняются с включёнными прерываниями и не морозят планировщик/UI.
// Короткие служебные операции (drop_all) по-прежнему под without_interrupts.

use crate::blockdev::{self, BLOCK_SIZE};

pub const NBUFS: usize = 32;

#[derive(Clone, Copy, PartialEq)]
enum State {
    Free,
    Clean,
    Dirty,
}

#[derive(Clone, Copy)]
struct Entry {
    block: u64,
    state: State,
    stamp: u64,
    data: [u8; BLOCK_SIZE],
}

pub struct CacheStats {
    pub hits: u64,
    pub misses: u64,
    pub dirty_evictions: u64,
}

struct CacheInner {
    clock: u64,
    entries: [Entry; NBUFS],
    stats: CacheStats,
}

impl CacheInner {
    const EMPTY: CacheInner = CacheInner {
        clock: 0,
        entries: [Entry {
            block: u64::MAX,
            state: State::Free,
            stamp: 0,
            data: [0; BLOCK_SIZE],
        }; NBUFS],
        stats: CacheStats {
            hits: 0,
            misses: 0,
            dirty_evictions: 0,
        },
    };

    fn tick(&mut self) -> u64 {
        self.clock = self.clock.wrapping_add(1);
        self.clock
    }

    /// Индекс свободного или самого старого буфера для захвата.
    /// Грязную жертву выгоняет на диск до возврата.
    fn pick_victim(&mut self, for_block: u64) -> Option<usize> {
        let mut free_idx = None;
        let mut lru_idx = None;
        let mut lru_stamp = u64::MAX;
        for i in 0..NBUFS {
            let e = &self.entries[i];
            match e.state {
                State::Free => {
                    if free_idx.is_none() {
                        free_idx = Some(i);
                    }
                }
                _ => {
                    // Тот же блок всегда переиспользуем напрямую.
                    if e.block == for_block {
                        return Some(i);
                    }
                    if e.stamp < lru_stamp {
                        lru_stamp = e.stamp;
                        lru_idx = Some(i);
                    }
                }
            }
        }
        let idx = free_idx.or(lru_idx)?;
        if self.entries[idx].state == State::Dirty {
            let block = self.entries[idx].block;
            let ok = blockdev::write_block(block, &self.entries[idx].data);
            if ok.is_err() {
                return None;
            }
            self.stats.dirty_evictions = self.stats.dirty_evictions.saturating_add(1);
        }
        Some(idx)
    }
}

static CACHE: crate::sync::TaskCell<CacheInner> = crate::sync::TaskCell::new(CacheInner::EMPTY);

fn stats() -> CacheStats {
    crate::sync::vfs_locked(|g| {
        let s = &CACHE.get(g).stats;
        CacheStats {
            hits: s.hits,
            misses: s.misses,
            dirty_evictions: s.dirty_evictions,
        }
    })
}

/// Читает блок через кэш: сначала ищет в кэше, при промахе тянет с диска.
pub fn read(block_no: u64, out: &mut [u8; BLOCK_SIZE]) -> Result<(), ()> {
    crate::sync::vfs_locked(|g| {
        let c = CACHE.get(g);
        let idx = match c.pick_victim(block_no) {
            Some(i) => i,
            None => return Err(()),
        };
        {
            let e = &mut c.entries[idx];
            // ВАЖНО: попадание засчитываем ТОЛЬКО если слот реально хранит
            // наш блок. pick_victim для отсутствующего блока возвращает
            // жертву (Clean/Dirty с чужим номером) - раньше это приводило к
            // ложному "попаданию" и возврату чужих данных.
            if e.state != State::Free && e.block == block_no {
                c.stats.hits = c.stats.hits.saturating_add(1);
                let stamp = c.tick();
                c.entries[idx].stamp = stamp;
                out.copy_from_slice(&c.entries[idx].data);
                return Ok(());
            }
        }
        // Промах: читаем с диска прямо в слот.
        c.stats.misses = c.stats.misses.saturating_add(1);
        match blockdev::read_block(block_no, &mut c.entries[idx].data) {
            Ok(()) => {
                let stamp = c.tick();
                let e = &mut c.entries[idx];
                e.block = block_no;
                e.state = State::Clean;
                e.stamp = stamp;
                out.copy_from_slice(&e.data);
                Ok(())
            }
            Err(_) => {
                c.entries[idx].state = State::Free;
                Err(())
            }
        }
    })
}

/// Пишет блок в кэш (грязный). Дисковая запись откладывается до flush_all().
pub fn write(block_no: u64, data: &[u8; BLOCK_SIZE]) -> Result<(), ()> {
    crate::sync::vfs_locked(|g| {
        let c = CACHE.get(g);
        let idx = match c.pick_victim(block_no) {
            Some(i) => i,
            None => return Err(()),
        };
        let stamp = c.tick();
        let e = &mut c.entries[idx];
        e.block = block_no;
        e.data.copy_from_slice(data);
        e.state = State::Dirty;
        e.stamp = stamp;
        Ok(())
    })
}

/// Кладёт блок в кэш как чистый. Нужно WAL после синхронной записи блока
/// на диск: содержимое кэша и носителя совпадает, и следующий commit не
/// должен повторно стягивать этот блок в журнал как «грязный».
pub fn put_clean(block_no: u64, data: &[u8; BLOCK_SIZE]) -> Result<(), ()> {
    crate::sync::vfs_locked(|g| {
        let c = CACHE.get(g);
        let idx = match c.pick_victim(block_no) {
            Some(i) => i,
            None => return Err(()),
        };
        let stamp = c.tick();
        let e = &mut c.entries[idx];
        e.block = block_no;
        e.data.copy_from_slice(data);
        e.state = State::Clean;
        e.stamp = stamp;
        Ok(())
    })
}

/// Выгоняет все грязные буферы на диск.
pub fn flush_all() -> bool {
    crate::sync::vfs_locked(|g| {
        let c = CACHE.get(g);
        let mut ok = true;
        for i in 0..NBUFS {
            let e = &mut c.entries[i];
            if e.state == State::Dirty {
                if blockdev::write_block(e.block, &e.data).is_err() {
                    ok = false;
                } else {
                    e.state = State::Clean;
                }
            }
        }
        ok
    })
}

/// Сбрасывает содержимое кэша без записи грязных буферов (для тестов).
#[allow(dead_code)]
pub fn drop_all() {
    crate::sync::vfs_locked(|g| {
        for e in CACHE.get(g).entries.iter_mut() {
            e.state = State::Free;
            e.block = u64::MAX;
        }
    });
}

/// Захватывает грязные буферы в WAL-staging (вызывается из wal::commit_all).
/// Буфер помечается чистым: данные уходят в журнал, apply вернёт их грязными
/// с тем же содержимым. false - staging отказал (буфер остаётся грязным).
pub fn capture_dirty_into_wal() -> bool {
    // Копия буфера жертвы: статика вместо стека (экономия 4 КиБ).
    // ВАЖНО: ссылка на ENTRIES[i].data нельзя держать через stage() -
    // тот может зафиксировать порцию, чей apply вытеснит ЭТОТ же слот
    // кэша и перезапишет данные (алиасинг -> мусор в журнале).
    static CAP_BUF: crate::sync::TaskCell<[u8; BLOCK_SIZE]> =
        crate::sync::TaskCell::new([0; BLOCK_SIZE]);
    crate::sync::vfs_locked(|g| {
        let buf = CAP_BUF.get(g);
        for i in 0..NBUFS {
            let b = {
                let c = CACHE.get(g);
                let e = &c.entries[i];
                if e.state != State::Dirty {
                    continue;
                }
                buf.copy_from_slice(&e.data);
                e.block
            };
            // Блок, изменённый ТЕКУЩЕЙ транзакцией, в bcache лежит в СТАРОЙ
            // редакции (мутации идут в staging, минуя кэш). stage() дедуплицирует
            // по номеру и ЗАМЕНИЛ бы свежий staging-контент устаревшим из кэша —
            // тогда битмапы/данные «ревертились» бы между транзакциями и
            // alloc_inode повторно выдавал занятые иноды. Версия из staging всегда
            // новее: пропускаем её.
            if crate::wal::is_staged(b) {
                continue;
            }
            if !crate::wal::stage_ref(b, buf) {
                return false;
            }
            CACHE.get(g).entries[i].state = State::Clean;
        }
        true
    })
}

/// Строка статистики кэша для диагностики (serial).
pub fn stats_line(buf: &mut alloc::string::String) {
    let s = stats();
    use core::fmt::Write;
    let _ = write!(
        buf,
        "bcache: hits={} misses={} dirty_evict={}",
        s.hits, s.misses, s.dirty_evictions
    );
}

/// Самопроверка семантики write-back: запись видна через кэш сразу,
/// на диске - только после flush_all(). Тестовый блок в конце образа
/// (ёмкость берём с устройства, но не выше 8-МиБ лимита 2046).
pub fn selftest() -> bool {
    let b: u64 = blockdev::capacity_blocks()
        .map(|c| core::cmp::max(1, core::cmp::min(c, 2048) - 2) as u64)
        .unwrap_or(2046);
    let mut w = [0u8; BLOCK_SIZE];
    let mut out = [0u8; BLOCK_SIZE];
    let mut raw = [0u8; BLOCK_SIZE];
    for (i, x) in w.iter_mut().enumerate() {
        *x = (i as u8).wrapping_add(0xA5);
    }
    // 1) Пишем в кэш, читаем оттуда же - должно совпасть.
    if write(b, &w).is_err() {
        return false;
    }
    if read(b, &mut out).is_err() || out != w {
        return false;
    }
    // 2) На диске данных ещё быть не должно (write-back).
    if blockdev::read_block(b, &mut raw).is_err() {
        return false;
    }
    drop_all();
    if raw == w {
        return false;
    }
    // 3) После flush_all диск обязан совпадать.
    if write(b, &w).is_err() || !flush_all() {
        return false;
    }
    drop_all();
    if blockdev::read_block(b, &mut raw).is_err() {
        return false;
    }
    let ok = raw == w;
    // 4) Чистим за собой.
    let zeros = [0u8; BLOCK_SIZE];
    let _ = blockdev::write_block(b, &zeros);
    ok
}
