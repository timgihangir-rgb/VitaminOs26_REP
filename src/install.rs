// src/install.rs
//
// Установщик VitaminOS26 на диск (MBR + собственный загрузчик + VITAFS).
//
// Раскладка на цели повторяет src/bootldr/layout.inc:
//   LBA 0            stage1 + таблица разделов + 0x55AA
//   LBA 1..16        stage2
//   LBA 256..        сырой ELF ядра (читается из /boot установочной ФС)
//   LBA 32768..      раздел 1: VITAFS (клон рабочей ФС)
//
// Рабочая (live) ФС и цель - разные устройства, поэтому при копировании
// приходится переключать blockdev::select. Пока выбрана цель, к live-ФС
// обращаться нельзя (кэш bcache/inode привязан к активному устройству);
// поэтому порядок всегда такой: читаем с live -> select(target) -> пишем ->
// select(live).

use alloc::string::String;

use crate::blockdev::{self, DeviceId, BLOCK_SIZE, SECTORS_PER_BLOCK};
use crate::part::{self, Entry, ENTRY_COUNT, TYPE_VITAFS};
use crate::vfs::Vfs;

const STAGE2_LBA: u32 = 1;
const KERNEL_LBA: u32 = 256;
const PART1_LBA: u32 = 32768;
const KERNEL_NAME: &str = "vitamin_os26.elf";
const MARKER_PATH: &str = "/etc/installer";

static STAGE1: &[u8] = include_bytes!(concat!(env!("OUT_DIR"), "/stage1.bin"));
static STAGE2: &[u8] = include_bytes!(concat!(env!("OUT_DIR"), "/stage2.bin"));

/// Секторный буфер копирования живёт в .bss: на стеке 4 КиБ в глубокой
/// цепочке вызовов нежелательны.
static mut COPY_BUF: [u8; BLOCK_SIZE] = [0; BLOCK_SIZE];

/// Диагностика установщика в COM1: меню рисует /bin/installer, а ход
/// установки виден в serial (и при отладке в QEMU).
fn ser(msg: &str) {
    crate::vga::serial_write_atomic("[I] ");
    crate::vga::serial_write_atomic(msg);
    crate::vga::serial_putchar(b'\n');
}

/// Есть ли на смонтированной ФС маркер установщика.
pub fn marker_present(vfs: &Vfs) -> bool {
    vfs.cat(MARKER_PATH).is_some()
}

/// Пишет произвольный буфер с LBA, добивая последний сектор нулями.
fn write_at(lba: u32, data: &[u8]) -> Result<(), &'static str> {
    let sectors = (data.len() + 511) / 512;
    for i in 0..sectors {
        let mut sec = [0u8; 512];
        let start = i * 512;
        let end = core::cmp::min(start + 512, data.len());
        sec[..end - start].copy_from_slice(&data[start..end]);
        blockdev::write_sectors_pub(lba + i as u32, 1, &sec).map_err(|_| "write failed")?;
    }
    Ok(())
}

/// Основная операция: клонирует live-ФС на раздел цели, пишет загрузчик и
/// ядро. `drop_programs` - имена в /bin, которые на цель НЕ ставить.
pub fn install_to(
    target: DeviceId,
    drop_programs: &[String],
    account_name: &str,
    account_password: &str,
    vfs: &mut crate::vfs::Vfs,
) -> Result<(), &'static str> {
    if crate::user::current_uid() != crate::user::ROOT_UID {
        return Err("permission denied");
    }
    let live = blockdev::active();
    if live == target {
        return Err("target is the live device");
    }
    // Смещение live-ФС внутри устройства (0 для live-образа, LBA/8 для
    // установленной системы). blockdev::select() сбрасывает его, поэтому
    // после каждого выбора live его нужно вернуть.
    let live_offset = blockdev::block_offset();
    let live_on = || {
        blockdev::select(live);
        blockdev::set_block_offset(live_offset);
    };
    // Любой выход из установки (включая ранний `?`) обязан вернуть live-ФС
    // и её смещение, сбросить кэши и перемонтировать live.
    struct LiveRestore {
        live: DeviceId,
        live_offset: u64,
    }
    impl Drop for LiveRestore {
        fn drop(&mut self) {
            crate::bcache::drop_all();
            crate::vitafs::idrop_all();
            blockdev::select(self.live);
            blockdev::set_block_offset(self.live_offset);
            crate::vitafs::try_mount();
        }
    }
    let _restore = LiveRestore { live, live_offset };

    ser("install: start");
    ser(&alloc::format!("live={} target={}", blockdev::device_name(live), blockdev::device_name(target)));

    // Синхронизируем live-ФС и сбрасываем кэши: смена устройства делает их
    // невалидными.
    if !crate::vitafs::sync_all() {
        return Err("cannot sync live filesystem");
    }
    crate::bcache::drop_all();

    let sb = *crate::vitafs::mounted_sb().ok_or("no mounted filesystem")?;
    let live_blocks = sb.total_blocks as u64;
    let live_sectors = live_blocks * SECTORS_PER_BLOCK as u64;
    ser(&alloc::format!("live blocks={} sectors={}", live_blocks, live_sectors));

    // Ёмкость цели.
    if !blockdev::select(target) {
        live_on();
        return Err("cannot select target device");
    }
    let target_blocks = blockdev::capacity_blocks().ok_or("cannot read target capacity")?;
    let target_sectors = target_blocks as u64 * SECTORS_PER_BLOCK as u64;
    if target_sectors < PART1_LBA as u64 + live_sectors {
        return Err("target is too small");
    }
    ser(&alloc::format!("target blocks={} ok", target_blocks));

    // Ядро на live-ФС (/boot/vitamin_os26.elf).
    live_on();
    let boot_ino = crate::vitafs::dir_lookup(&sb, crate::vitafs::ROOT_INODE, "boot")
        .ok_or("live filesystem has no /boot")?;
    let kernel_ino = crate::vitafs::dir_lookup(&sb, boot_ino, KERNEL_NAME)
        .ok_or("live filesystem has no kernel")?;
    let knode = crate::vitafs::iget(&sb, kernel_ino).ok_or("bad kernel inode")?;
    let kernel_blocks = ((knode.size as usize + BLOCK_SIZE - 1) / BLOCK_SIZE) as u32;
    let kernel_sectors = (knode.size as u64 + 511) / 512;
    if KERNEL_LBA as u64 + kernel_sectors > PART1_LBA as u64 {
        return Err("kernel does not fit before the partition");
    }
    ser(&alloc::format!("kernel bytes={} blocks={}", knode.size, kernel_blocks));

    // MBR: stage1 + таблица разделов. stage1 сам обнуляет хвост, поэтому
    // таблицу накладываем после него.
    let part_sectors = live_sectors as u32;
    let mut entries = [Entry::empty(); ENTRY_COUNT];
    entries[0] = Entry {
        bootable: true,
        ptype: TYPE_VITAFS,
        start_lba: PART1_LBA,
        sectors: part_sectors,
    };
    let mbr = part::build_mbr(STAGE1, &entries);
    // Дальше пишем на цель: сначала MBR и stage2.
    blockdev::select(target);
    if blockdev::write_sectors_pub(0, 1, &mbr).is_err() {
        return Err("cannot write MBR");
    }

    // stage2.
    write_at(STAGE2_LBA, STAGE2)?;

    // Ядро: блок за блоком с live, сразу на цель.
    let mut kbuf = [0u8; BLOCK_SIZE];
    for bi in 0..kernel_blocks {
        live_on();
        if crate::vitafs::file_read_block(&sb, kernel_ino, bi, &mut kbuf).is_none() {
            return Err("cannot read kernel");
        }
        blockdev::select(target);
        let lba = KERNEL_LBA + bi * SECTORS_PER_BLOCK as u32;
        let ok = blockdev::write_sectors_pub(lba, SECTORS_PER_BLOCK as u8, &kbuf).is_ok();
        if !ok {
            return Err("cannot write kernel");
        }
    }
    ser("kernel written");

    // Клон ФС: блок за блоком. Сырые секторные вызовы абсолютны, поэтому
    // к их адресу добавляем базу live-ФС внутри устройства (не 0, если live
    // сам установлен в разделе).
    let live_base = (live_offset * SECTORS_PER_BLOCK as u64) as u32;
    let buf = unsafe { &mut *core::ptr::addr_of_mut!(COPY_BUF) };
    let mut b: u64 = 0;
    while b < live_blocks {
        live_on();
        let src_lba = live_base + (b * SECTORS_PER_BLOCK as u64) as u32;
        if blockdev::read_sectors_pub(src_lba, SECTORS_PER_BLOCK as u8, buf).is_err() {
            return Err("cannot read live filesystem");
        }
        blockdev::select(target);
        let dst_lba = PART1_LBA + (b * SECTORS_PER_BLOCK as u64) as u32;
        let ok = blockdev::write_sectors_pub(dst_lba, SECTORS_PER_BLOCK as u8, buf).is_ok();
        if !ok {
            return Err("cannot write target filesystem");
        }
        b += 1;
    }
    ser("filesystem cloned");

    // Целевая ФС: обязательно убираем маркер установщика (иначе система
    // будет при каждой загрузке снова запускать установщик), а заодно
    // снимаем программы, которые пользователь отключил в меню.
    crate::bcache::drop_all();
    crate::vitafs::idrop_all();
    blockdev::select(target);
    if crate::vitafs::try_mount() {
        let tsb = *crate::vitafs::mounted_sb().unwrap();
        if let Some(etc) = crate::vitafs::dir_lookup(&tsb, crate::vitafs::ROOT_INODE, "etc") {
            crate::vitafs::destroy_node(&tsb, etc, "installer", crate::vitafs::TYPE_FILE);
        }
        if !drop_programs.is_empty() {
            if let Some(bin) = crate::vitafs::dir_lookup(&tsb, crate::vitafs::ROOT_INODE, "bin") {
                for name in drop_programs {
                    crate::vitafs::destroy_node(&tsb, bin, name, crate::vitafs::TYPE_FILE);
                }
            }
        }
        // Учётная запись администратора: без неё на цели никто не войдёт.
        // Пишем прямо в иноды целевой ФС, пока смонтирована цель: VFS
        // сейчас смотрит на live-образ, а смены смонтированной ФС тут нет.
        crate::vitafs::idrop_all();
        if let Some(acc) = setup_account(vfs, account_name, account_password) {
            // Ярлыки рабочего стола - только для реально установленных программ.
            seed_desktop(vfs, &acc.home, acc.uid);
        }
        if !crate::vitafs::sync_all() {
            crate::vitafs::idrop_all();
            crate::vitafs::sync_all();
            return Err("cannot sync target filesystem");
        }
    } else {
        ser("warn: cannot mount target to finalize");
    }
    ser("target finalized");
    // Возврат на live-ФС выполняет Drop LiveRestore.
    Ok(())
}

// Установщик как отдельная программа: общий код копирования остаётся
// в ядре за привилегированным системным вызовом SYS_INSTALL.

/// Стандартные ярлыки рабочего стола: (имя файла, подпись, имя программы).
/// Ярлык создаётся только если соответствующая программа реально попала
/// на цель (не снята галочкой в меню установщика).
const DESK_SEEDS: [(&str, &str, &str); 7] = [
    ("Terminal.shortcut", "Terminal", "term"),
    ("Files.shortcut", "Files", "files"),
    ("Browser.shortcut", "Browser", "browser"),
    ("VITAWM.shortcut", "VITAWM", "vitawm"),
    ("Doom.shortcut", "DOOM", "doom"),
    ("Settings.shortcut", "Settings", "settings"),
    ("Viewer.shortcut", "Viewer", "viewer"),
];

/// Расставляет ярлыки на рабочий стол новой учётки на смонтированной цели.
/// Вызывается из `install_to` после создания аккаунта: список /bin уже
/// отражает итоговый набор программ (снятые галочкой удалены выше).
fn seed_desktop(vfs: &mut crate::vfs::Vfs, home: &str, uid: u16) {
    let installed: alloc::vec::Vec<alloc::string::String> = match vfs.ls("/bin") {
        Some(entries) => entries
            .into_iter()
            .filter(|(_, kind, _)| *kind == crate::vfs::EntryType::File)
            .map(|(name, _, _)| name)
            .collect(),
        None => alloc::vec::Vec::new(),
    };
    if installed.is_empty() {
        return;
    }
    let desktop = alloc::format!("{}/Desktop", home);
    let _ = vfs.mkdir(&desktop);
    let _ = vfs.chown(&desktop, uid);
    for (fname, title, exe) in DESK_SEEDS {
        if !installed.iter().any(|n| n == exe) {
            continue;
        }
        let path = alloc::format!("{}/{}", desktop, fname);
        if vfs.cat(&path).is_some() {
            continue;
        }
        let text = alloc::format!(
            "title = {}\ntarget = /bin/{}\nargs = \n",
            title, exe
        );
        if vfs.write_file(&path, text.as_bytes()).is_ok() {
            let _ = vfs.chown(&path, uid);
        }
    }
}

/// Создаёт учётную запись и домашний каталог на смонтированной целевой ФС.
/// Вызывается из `install_to`, пока цель смонтирована и текущий uid - root.
/// Возвращает созданную учётку (None - ошибка уже отмечена в serial).
fn setup_account(
    vfs: &mut crate::vfs::Vfs,
    name: &str,
    password: &str,
) -> Option<crate::user::Account> {
    match crate::user::add_with_home_vfs(vfs, name, password) {
        Ok(acc) => {
            ser(&alloc::format!("account: created {} uid={}", acc.name, acc.uid));
            Some(acc)
        }
        Err(e) => {
            ser(&alloc::format!("account: ERR {}", e));
            None
        }
    }
}

