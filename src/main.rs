#![no_std]
#![no_main]
#![feature(default_alloc_error_handler)]
#![feature(abi_x86_interrupt)]

extern crate alloc;

use core::panic::PanicInfo;

mod acpi;
mod ahci;
mod audio;
mod bcache;
mod blockdev;
mod config;
mod cursor;
mod desk;
mod devices;
mod ehci;
mod elf;
mod exec;
mod fb;
mod fd;
mod fs;
mod gfx;
mod halt;
mod init;
mod install;
mod interrupts;
mod keyboard;
mod linein;
mod login;
mod memory;
mod mouse;
mod net;
mod paging;
mod part;
mod pci;
mod power;
mod progabi;
mod hmac;
mod pbkdf2;
mod rand;
mod ralloc;
mod rtc;
mod scheduler;
mod sha256;
mod shell;
mod smp;
mod splash;
mod sync;
mod syscall;
mod sysinfo;
mod tasks;
mod tty;
mod usb;
mod user;
mod vfs;
mod vga;
mod vgabridge;
mod vitafs;
mod wal;
mod win;

// Глобальный аллокатор - канареечная обёртка над linked_list_allocator
// (src/ralloc.rs): ловит переполнение блоков (zero-writer) и сохраняет
// атомарность операций по прерываниям.
use ralloc::Allocator;

#[global_allocator]
static ALLOCATOR: Allocator = Allocator;

#[no_mangle]
pub extern "C" fn kernel_main(_magic: u64, mb_info_ptr: u64) -> ! {
    // GS base/PerCpu нужны до первого лока/аллокатора (SyncLock, asm-входы).
    smp::init_bsp();
    let mut writer = vga::Writer::new();

    // COM1 нужен раньше разбора тегов: диагностика fb идёт в serial.
    vga::clear_screen_com1();

    // Если загрузчик поставил графический режим под монитор (GRUB + EDID,
    // multiboot2-тег 8), CRTC не переводим в текст: текстовый буфер 0xB8000
    // прочитает и отрисует модуль fb. Иначе — обычный текстовый режим 80x30.
    let fb_raw = fb::probe(mb_info_ptr);
    if fb_raw.is_none() {
        vga::set_80x30();
    }
    writer.clear_screen();

    let (phys_mem_offset, memory_regions) = unsafe { memory::boot_params(mb_info_ptr) };

    memory::init_allocator(memory_regions);
    match memory::init_heap(phys_mem_offset) {
        Ok(()) => unsafe {
            Allocator::init(memory::HEAP_START as *mut u8, memory::HEAP_SIZE);
        },
        Err(_) => {
            writer.write_string("KERNEL PANIC: heap initialization failed\n");
            writer.sync();
            halt_loop();
        }
    }

    // Линейный фреймбуфер: отображается после инициализации аллокатора
    // (map_phys_in_kernel берёт кадры), до создания адресных пространств задач.
    if let Some(raw) = fb_raw {
        if fb::init(raw) {
            vga::serial_write_atomic("[N] framebuffer active\n");
        }
    }

    // Самотест paging печатает на экран до сплэша — draw() затрёт его.
    paging::self_test(&mut writer);

    // ACPI (FADT + MADT со списком APIC ID) нужен до инициализации
    // прерываний/SMP, поэтому разбираем таблицы заранее.
    acpi::init();

    fs::init_filesystem();

    // Загрузочный экран: баннер + статусы подсистем.
    splash::draw(&mut writer);

    // Live-CD: GRUB передаёт VITAFS образом-модулем live.img. Он имеет
    // приоритет над физическими дисками, чтобы CD-загрузка не трогала
    // внутренний накопитель.
    blockdev::init_ramdisk();
    // Блочный бэкенд выбирается до первого обращения к диску: live-модуль,
    // AHCI/SATA, если контроллер есть, иначе legacy ATA PIO.
    blockdev::init();
    if blockdev::present() {
        let name = alloc::format!("block device: {}", blockdev::backend_name());
        splash::step(&mut writer, name.as_str());
    } else {
        splash::fail(&mut writer, "block device: no disk found");
    }

    let mem = sysinfo::MemInfo::from_memory_map(memory_regions);
    sysinfo::set_total_kb(mem.total_usable);
    sysinfo::set_boot_mem(mem);
    let mut vfs = vfs::Vfs::new();

    crate::vga::serial_write_atomic("[M] pre-mount\n");
    // Фаза 3: единственный источник истины - VITAFS на диске.
    if vitafs::mount_or_format() {
        splash::step(&mut writer, "vitafs filesystem mounted");
    } else {
        splash::fail(&mut writer, "vitafs: no disk - filesystem disabled");
    }

    // Центральный конфиг /etc/vita.conf: создаём заводской файл, если его нет,
    // и раскладываем настройки по подсистемам до запуска задач.
    config::boot(&mut vfs);
    if !config::boot_splash() {
        // Баннер нарисован до монтирования ФС, когда конфиг ещё недоступен:
        // если файл запрещает сплэш, убираем его сразу после чтения.
        writer.clear_screen();
        writer.sync();
    }
    splash::step(&mut writer, "system config: /etc/vita.conf");

    // Режим установщика: на установочной ФС лежит маркер /etc/installer.
    // Сам установщик - обычная программа /bin/installer (см. programs/installer),
    // ядро лишь запускает её вместо шелла. Привилегированную часть (копирование
    // ФС и загрузчика на цель) она просит системным вызовом SYS_INSTALL.
    let installer_mode = install::marker_present(&vfs);

    // Поверхности окон — часть графической оболочки, а не текстового вывода.
    // В издании установщика они не нужны: мастер работает с текстовой тенью
    // 0xB8000, а композитор fb всё равно дорисовывает её в кадр. Инициализируем
    // пул только для обычной системы и только до создания адресных пространств
    // задач (оттуда отображения верхней половины копируются в каждое новое).
    if fb::active() && !installer_mode {
        if !win::init() {
            vga::serial_write_atomic("[WIN] no window surfaces\n");
        }
    }

    audio::init();

    scheduler::init();
    scheduler::set_vfs(vfs);
    interrupts::init();
    smp::start_aps();
    rand::init();
    splash::step(&mut writer, "entropy pool seeded");
    // USB-клавиатура поднимается отдельной задачей: сброс порта по USB-специ
    // требует паузы в десятки миллисекунд, а загрузку тормозить нельзя.
    let _ = scheduler::spawn("usbkbd", alloc::boxed::Box::new(|| usb::run()));
    // Фоновый приём сети: TCP/ARP/DNS должны продвигаться и без вызовов
    // приложения (иначе пакеты стоят в кольце, ACK не уходят).
    let _ = scheduler::spawn("netrx", alloc::boxed::Box::new(|| net::run()));
    let smp_line = alloc::format!(
        "multitasking ready ({} CPUs online, 1000 Hz)",
        smp::online_cpus()
    );
    splash::step(&mut writer, smp_line.as_str());

    // ACPI уже разобран в начале загрузки (FADT + MADT).
    splash::step(&mut writer, acpi::describe());

    crate::vga::serial_write_atomic("[M] pre-boot\n");

    // Диагностика этапа 0 (блочный слой, кэш, RTC) - в serial, экран не пачкаем.
    #[cfg(debug_assertions)]
    stage0_diag();

    init::boot(&mut writer);
    crate::vga::serial_write_atomic("[M] post-boot\n");

    // Задача-композитор: раз в 2 тика дорисовывает изменившиеся строки в
    // линейный фреймбуфер. В текстовом режиме не нужна.
    if fb::active() {
        let _ = scheduler::spawn("fbflush", alloc::boxed::Box::new(|| fb::run_compositor()));
        crate::vga::serial_write_atomic("[M] fb compositor task started\n");
    }

    // Загрузочный экран держим до Enter: иначе логотип и статусы подсистем
    // не успевают отрисоваться композитором и проскакивают за один кадр.
    splash::wait_enter(&mut writer);
    splash::finish(&mut writer);
    // Вход в систему. Диалог и оформление живут в /bin/login (служба
    // `login ... session` из /etc/rc.conf, см. programs/login), ядро только
    // проверяет пароль и переводит сеанс на выбранную учётную запись.
    match login::login(&mut writer, mem) {
        login::Outcome::LoggedIn(account) => {
            // Рабочий каталог - домашний. Если его нет (удалённая запись в
            // passwd), остаёмся в корне, а не падаем.
            crate::scheduler::with_vfs(|vfs| {
                vfs.cd(&account.home);
            });
        }
        login::Outcome::NoAccounts => {}
        login::Outcome::Failed => {
            // Пароль не введён - система остаётся закрытой. Шелл не запускаем:
            // иначе несколько нажатий Enter дали бы полный доступ.
            writer.write_string("\nSystem halted: no login.\n");
            writer.sync();
            halt_loop();
        }
    }
    // Сеанс и хук горячих клавиш. Сами шеллы — ring3-программы /bin/sh;
    // текстовые столы поднимаются ниже, только если графический сервер не
    // забрал экран и клавиатуру.
    let session_uid = user::current_uid();
    desk::boot(mem, session_uid);
    // Графическая оболочка — init-служба с флагом `desktop` в /etc/rc.conf.
    // Стартует после входа и работает от имени вошедшего пользователя.
    // В издании установщика она НЕ поднимается вместе со всеми своими
    // компонентами (gfxsrv -> wm -> term): мастер сам владеет экраном и
    // клавиатурой, а графический стол перехватил бы ввод у него.
    let desktop_started = if installer_mode {
        vga::serial_write_atomic("[M] installer: desktop disabled\n");
        false
    } else {
        init::boot_desktop(session_uid)
    };
    // На установочном носителе сразу запускаем /bin/installer: это обычная
    // ring3-программа, поэтому ей доступны композитор, клавиатура и syscalls.
    // На live/установленной системе маркера нет, и установщик можно запустить
    // вручную из шелла.
    if installer_mode {
        crate::vga::serial_write_atomic("[M] installer mode\n");
        exec::run_program(&mut writer, &["installer"], mem);
        // После установки (или отмены) обычная система не нужна - перезагрузка.
        if !crate::scheduler::with_vfs(|_| crate::vitafs::sync_all()) {
            vga::serial_write_atomic("[M] warn: sync before reboot failed\n");
        }
        power::reboot(&mut writer);
    }
    if desktop_started {
        // Даём графическому серверу время включить режим. Если кадра нет
        // (BIOS без VBE), пул окон не готов или сервер не поднялся,
        // возвращаемся к обычному текстовому шеллу, иначе система выглядела
        // бы зависшей на пустом экране.
        let deadline = crate::scheduler::ticks() + 3 * crate::scheduler::TICKS_PER_SEC;
        while !crate::gfx::active() && crate::scheduler::ticks() < deadline {
            crate::halt::hlt();
        }
        if crate::gfx::active() && task_alive_by_name("gfxsrv") {
            // Графический стол забрал клавиатуру и экран. Ядерный шелл не
            // должен запускаться: он читал бы тот же буфер сканкодов и крал
            // бы нажатия у терминала. Если композитор упал, откатываемся
            // в текстовый шелл, а не висим без него.
            let mut next_check = crate::scheduler::ticks() + 100;
            loop {
                crate::halt::hlt();
                if crate::scheduler::ticks() >= next_check {
                    next_check = crate::scheduler::ticks() + 100;
                    if !task_alive_by_name("gfxsrv") {
                        crate::vga::serial_write_atomic("[M] gfxsrv died, text shell\n");
                        kill_by_name("wm");
                        kill_by_name("term");
                        crate::gfx::disable();
                        break;
                    }
                }
            }
        } else {
            crate::gfx::disable();
        }
        crate::vga::serial_write_atomic("[M] desktop failed, text shell\n");
    }
    // Текстовый режим (или откат после падения gfxsrv): поднимаем ring3-шелы
    // рабочих столов. Ядро остаётся планировщиком/сервисами и в шелл не
    // вмешивается.
    crate::fb::set_quiet(false);
    let started = crate::scheduler::with_vfs(|vfs| {
        desk::start_text_shells(vfs, session_uid).is_some()
    });
    if !started {
        crate::vga::serial_write_atomic("[M] text shell failed to start\n");
    }
    crate::vga::serial_write_atomic("[M] text shell running in ring3\n");
    halt_loop();
}

fn halt_loop() -> ! {
    loop {
        crate::halt::hlt();
    }
}

/// Жива ли задача с таким именем (для проверки, что композитор не умер).
fn task_alive_by_name(name: &str) -> bool {
    let mut procs = alloc::vec::Vec::new();
    crate::scheduler::list(&mut procs);
    procs.iter().any(|p| {
        p.state != "finished"
            && core::str::from_utf8(&p.name)
                .unwrap_or("")
                .split('\0')
                .next()
                == Some(name)
    })
}

/// Убирает графические клиенты при откате в текстовый шелл, чтобы они не
/// крали сканкоды у ядерного шелла.
fn kill_by_name(name: &str) {
    let mut procs = alloc::vec::Vec::new();
    crate::scheduler::list(&mut procs);
    for p in procs {
        if core::str::from_utf8(&p.name)
            .unwrap_or("")
            .split('\0')
            .next()
            == Some(name)
        {
            crate::scheduler::kill(p.pid);
        }
    }
}

#[cfg(debug_assertions)]
fn stage0_diag() {
    use core::fmt::Write;
    // RTC: unix-time должен быть разумным (2020..2100).
    let t = rtc::now_unix();
    let mut msg = alloc::format!("stage0: rtc unix={} ", t);
    if (1_577_836_800..=4_102_444_800).contains(&t) {
        msg.push_str("OK");
    } else {
        msg.push_str("BAD");
    }
    {
        let imr = unsafe { x86_64::instructions::port::Port::<u8>::new(0x21).read() };
        msg.push_str(" | PIC IMR=");
        msg.push_str(&alloc::format!("{:02x}", imr));
        // Дисковые самотесты vitafs (bm/inode/icache/dir/fileops) УБРАНЫ из
    // загрузки: они пишут в реальную ФС и их "восстановление" неполно -
    // оставляли живой inode 1000 + блок 130 при откаченных битмапах, что
    // давало "[fsck] fixed" каждую загрузку и рассинхрон bcache/диска.
    // Запускать вручную при разработке ФС.
    msg.push_str(" | blockdev=");
    msg.push_str(blockdev::backend_name());
    msg.push_str(" disks:");
    for d in blockdev::scan() {
        msg.push_str(&alloc::format!(
            " {}={}blk{}",
            d.name(),
            d.blocks,
            if d.id == blockdev::active() { "*" } else { "" }
        ));
    }
    msg.push_str(" cap=");
    match blockdev::capacity_blocks() {
        Some(b) => msg.push_str(&alloc::format!("{} blk", b)),
        None => msg.push_str("?"),
    }
    msg.push_str(" selftest=");
    msg.push_str(if blockdev::selftest() { "OK" } else { "FAIL" });
    msg.push_str(" bcache selftest=");
    msg.push_str(if bcache::selftest() { "OK" } else { "FAIL" });
    msg.push_str(" vitafs-sb selftest=");
    msg.push_str(if vitafs::selftest() { "OK" } else { "FAIL" });
    // Сетевой стек: карта (rtl8139) в этом прогоне может отсутствовать —
    // это диагностика, а не ошибка.
    msg.push_str(" | pci=");
    match crate::pci::find_device(0x10EC, 0x8139) {
        Some(d) => {
            msg.push_str(&alloc::format!(
                "rtl8139 {:02x}:{:02x}:{:02x} bar0={:08x}",
                d.bus, d.slot, d.func, d.bar0
            ));
            msg.push_str(" | nic=");
            msg.push_str(if crate::net::init() { "ready" } else { "init-fail" });
        }
        None => msg.push_str("no-rtl8139"),
    }
    }
    let st = blockdev::stats();
    let _ = write!(
        msg,
        " (rd={} wr={} err={})",
        st.reads, st.writes, st.errors
    );
    // Ввод: usb=hid-kbd значит, что клавиатуру обслуживает драйвер UHCI, и
    // 8042 в этом случае молчит (см. keyboard.rs). kbd_irq — счётчик IRQ1.
    msg.push_str(" | usb=");
    msg.push_str(if usb::owns_keyboard() {
        "hid-kbd"
    } else {
        "none/ps2"
    });
    msg.push_str(" usb_reports=");
    msg.push_str(&alloc::format!("{}", usb::reports()));
    msg.push_str(" kbd_irq=");
    msg.push_str(&alloc::format!("{}", keyboard::kbd_irq_count()));
    // RNG: два подряд вызова разные, распределение битов в пределах шума.
    let (ok_repeat, ones) = rand::selftest();
    msg.push_str(if ok_repeat { " | rand: OK" } else { " | rand: FAIL(repeat)" });
    if !(900..=1150).contains(&ones) {
        msg.push_str(&alloc::format!(" suspicious-ones={}", ones));
    }
    // PBKDF2-HMAC-SHA256: векторы RFC 6070. Если они не сходятся, схема
    // паролей в /etc/shadow читалась бы, но пароль не подходил бы.
    let vectors: [(&str, &str, u32, &str); 3] = [
        ("password", "salt", 1,
         "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b"),
        ("password", "salt", 2,
         "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43"),
        ("password", "salt", 4096,
         "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a"),
    ];
    let mut ok = true;
    for (p, s, it, want) in vectors.iter() {
        let got = crate::sha256::hex(&crate::pbkdf2::pbkdf2_sha256(
            p.as_bytes(),
            s.as_bytes(),
            *it,
        ));
        if got != *want {
            ok = false;
        }
    }
    msg.push_str(if ok { " | pbkdf2: OK" } else { " | pbkdf2: FAIL" });
    bcache::stats_line(&mut msg);
    for b in msg.bytes() {
        vga::serial_putchar(b);
    }
    vga::serial_putchar(b'\n');
}

#[panic_handler]
fn panic(info: &PanicInfo) -> ! {
    // Последний шанс сохранить данные до вывода паники (C-4): без ожидания
    // VFS_LOCK, best-effort.
    x86_64::instructions::interrupts::without_interrupts(|| {
        crate::shell::panic_flush();
    });
    let mut writer = vga::Writer::new();
    writer.write_string("KERNEL PANIC: ");

    if let Some(location) = info.location() {
        writer.write_string(location.file());
        writer.write_string(":");
        writer.write_string(&alloc::format!("{}", location.line()));
    } else {
        writer.write_string("Kernel panic occurred");
    }
    writer.write_string("\n");
    // Паника - последнее, что увидит человек: выводим на экран до записи
    // в COM1, дальше система встаёт и перерисовывать будет уже некому.
    writer.sync();

    // Дублируем на COM1: в headless-прогоне (-display none) VGA не виден.
    let mut msg = alloc::string::String::from("KERNEL PANIC\n");
    if let Some(location) = info.location() {
        msg.push_str(&alloc::format!("at {}:{}\n", location.file(), location.line()));
    }
    // Сообщение паники - главное для диагноза (что именно упало).
    let payload = info.payload();
    if let Some(s) = payload.downcast_ref::<&str>() {
        msg.push_str("msg: ");
        msg.push_str(s);
        msg.push_str("\n");
    } else if let Some(s) = payload.downcast_ref::<alloc::string::String>() {
        msg.push_str("msg: ");
        msg.push_str(s);
        msg.push_str("\n");
    }
    for b in msg.bytes() {
        vga::serial_putchar(b);
    }

    // Стоп в панике только для отладки: int3 без подключённого GDB —
    // молчаливое зависание. В debug-сборке сообщение уже напечатано
    // (VGA + COM1), дальше gdb получает полный контекст на int3.
    #[cfg(debug_assertions)]
    unsafe { core::arch::asm!("int3", options(nomem)) };

    halt_loop()
}
