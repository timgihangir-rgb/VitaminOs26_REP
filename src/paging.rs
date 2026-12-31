use alloc::vec;
use x86_64::{
    registers::control::{Cr3, Cr3Flags},
    structures::paging::{
        FrameAllocator, FrameDeallocator, MappedPageTable, Mapper, Page, PageTable,
        PageTableFlags, PhysFrame, Size4KiB, Translate,
    },
    structures::paging::{
        mapper::{MapToError, PageTableFrameMapping},
        OffsetPageTable,
    },
    PhysAddr, VirtAddr,
};

use crate::memory::{FRAME_ALLOC, PHYS_MEM_OFFSET};
use crate::sync::SyncGuard;

// User pages live in the first pml4[0] subtree (below 512 GiB).
pub const USER_START: u64 = 0x400000;
pub const USER_END: u64 = PHYS_MEM_OFFSET;

// Стек user-задачи: 64 страницы (256 KiB), занимает диапазон
// [USER_STACK_BASE, USER_STACK_TOP) = [0x1FC0000, 0x2000000). Входной rsp
// user-задачи = USER_STACK_TOP - 8, а по адресу USER_STACK_TOP - 8 лежит адрес
// exit-стаба: программа, вернувшись из `_start` по `ret`, попадает на него и
// вызывает exit-сискол. Стек растёт вниз. Высоко, чтобы не мешать коду.
pub const USER_STACK_BASE: u64 = USER_STACK_TOP - USER_STACK_PAGES * 4096;
pub const USER_STACK_TOP: u64 = 0x2000000;
pub const USER_STACK_PAGES: u64 = 64;

/// Начало области анонимных отображений (mmap/brk): выше стека и образа
/// программы, с большим запасом. Растёт вверх; каждая задача получает свои
/// страницы в собственном адресном пространстве.
pub const USER_MMAP_BASE: u64 = 0x2000_0000;

/// Входной RSP user-задачи: уступаем 8 байт под адрес возврата в exit-стаб.
pub const USER_STACK_ENTRY_RSP: u64 = USER_STACK_TOP - 8;

fn table_flags() -> PageTableFlags {
    PageTableFlags::PRESENT | PageTableFlags::WRITABLE
}

fn identity_flags() -> PageTableFlags {
    PageTableFlags::PRESENT | PageTableFlags::WRITABLE | PageTableFlags::HUGE_PAGE
}

// Тень текстового экрана VGA: RAM-кадры, отображаемые на VA 0xB8000 и дальше.
// Нужна потому, что в графическом (VBE) режиме физический 0xB8000 —
// видеопамять, которая текст не хранит: всё, что пишется в 0xB8000, должно
// попадать в RAM, а композитор fb рисует из неё в линейный фреймбуфер.
//
// Сколько именно страниц отображать, решает вызывающий: `fb::init` к этому
// моменту уже знает сетку. Раньше тут стояло жёстко `(u64, u64)` — две
// страницы, которых хватало ровно на исторический экран 80x30 (4800 байт).
// Сетка по монитору бывает и 160x45 (12800 байт) — это уже восемь страниц,
// а писать за пределы тени нельзя: ring 3-программа поверх текста заделала
// бы чужие данные.
static VGA_SHADOW: crate::sync::Once<alloc::vec::Vec<u64>> = crate::sync::Once::new();

/// Физические адреса страниц тени по 4 КиБ, начиная с отображённой на
/// 0xB8000. Пустой срез — тени нет, система работает в текстовом режиме.
pub fn vga_shadow() -> &'static [u64] {
    VGA_SHADOW.get_ref().map_or(&[], |v| v.as_slice())
}

/// Разбивает huge-страницу ядра 0..2 МиБ на 4 КиБ записи и подменяет текстовый
/// экран на `pages` свежих RAM-кадров, отображаемых подряд с 0xB8000.
/// Возвращает их физические адреса. Вызывать один раз, до создания адресных
/// пространств задач: страницы тени копируются в каждое из них.
pub unsafe fn install_vga_shadow(pages: usize) -> Option<&'static [u64]> {
    if let Some(shadow) = VGA_SHADOW.get_ref() {
        return Some(shadow.as_slice());
    }
    let pages = pages.max(1);
    // Резерв кучи делаем до взятия IRQ-лока: аллокация под выключенными
    // прерываниями рискует навсегда встать, если лок кучи держит вытесненная
    // на этом же CPU задача.
    let mut frames = alloc::vec::Vec::with_capacity(pages);
    crate::sync::locked_with(|g| {
        if let Some(shadow) = VGA_SHADOW.get_ref() {
            return Some(shadow.as_slice());
        }
        let mut alloc = FRAME_ALLOC.adapter();
        for _ in 0..pages {
            let f = alloc.allocate_frame()?;
            zero_frame(f);
            frames.push(f.start_address().as_u64());
        }

        let root = active_level_4_table(g);
        let pdp0 = root[0].frame().ok()?;
        let pd0 = table_of(pdp0, g)[0].frame().ok()?;
        let pd0_t = table_of(pd0, g);
        if pd0_t[0].flags().contains(PageTableFlags::HUGE_PAGE) {
            let pt_frame = alloc.allocate_frame()?;
            let pt = table_of(pt_frame, g);
            pt.zero();
            for i in 0..512usize {
                let a = i as u64 * 0x1000;
                pt[i].set_addr(
                    PhysAddr::new(a),
                    PageTableFlags::PRESENT | PageTableFlags::WRITABLE,
                );
            }
            pd0_t[0].set_frame(pt_frame, table_flags());
        }
        let pt_frame = pd0_t[0].frame().ok()?;
        let pt = table_of(pt_frame, g);
        for (i, phys) in frames.iter().enumerate() {
            pt[0xB8 + i].set_addr(PhysAddr::new(*phys), shadow_leaf_flags());
        }
        let _ = VGA_SHADOW.init(frames);
        for i in 0..pages {
            x86_64::instructions::tlb::flush(VirtAddr::new(0xB8000 + (i * 0x1000) as u64));
        }
        Some(vga_shadow())
    })
}

fn shadow_leaf_flags() -> PageTableFlags {
    PageTableFlags::PRESENT | PageTableFlags::WRITABLE
}

unsafe fn zero_frame(frame: PhysFrame) {
    let p = VirtAddr::new(PHYS_MEM_OFFSET + frame.start_address().as_u64()).as_mut_ptr::<u8>();
    core::ptr::write_bytes(p, 0, 4096);
}

/// Личные буферы legacy-программы в TTY: своя VGA-тень и своя копия
/// страницы 0x7000 (сетка и EXIT_*). Кадры принадлежат мосту TTY, а не
/// адресному пространству: destroy_address_space не освобождает кадры
/// таблицы pt[0] при наличии глобальной тени, поэтому их освобождает
/// vgabridge::free.
pub struct TtyMapping {
    pub frames: alloc::vec::Vec<u64>,
}

unsafe fn user_pt_of<'a>(
    space: &AddressSpace,
    g: &'a SyncGuard<'_>,
) -> Option<&'a mut PageTable> {
    let root = table_of(space.root, g);
    let pdp0 = root[0].frame().ok()?;
    let pd0 = table_of(pdp0, g)[0].frame().ok()?;
    let pd0_t = table_of(pd0, g);
    if pd0_t[0].flags().contains(PageTableFlags::HUGE_PAGE) {
        return None;
    }
    let pt = pd0_t[0].frame().ok()?;
    Some(table_of(pt, g))
}

/// Выделяет задаче `space` личную VGA-тень (`pages` страниц, обнулённых) и
/// подменяет записи pt[0] на 0xB8000... Возвращает кадры, которые надо
/// освободить через `free_tty_buffers` (в том числе при ошибке внутри).
pub fn map_tty_buffers(space: &AddressSpace, pages: usize) -> Option<TtyMapping> {
    let pages = pages.max(1);
    // Ёмкость резервируем до захвата KERNEL_LOCK: под выключенными
    // прерываниями аллокация из кучи запрещена (см. wal.rs).
    let mut frames: alloc::vec::Vec<u64> = alloc::vec::Vec::with_capacity(pages);
    crate::sync::locked_with(|g| unsafe {
        for _ in 0..pages {
            match FRAME_ALLOC.allocate_frame() {
                Some(f) => {
                    zero_frame(f);
                    frames.push(f.start_address().as_u64());
                }
                None => {
                    free_frame_list(&frames);
                    return None;
                }
            }
        }
        let pt = match user_pt_of(space, g) {
            Some(pt) => pt,
            None => {
                free_frame_list(&frames);
                return None;
            }
        };
        let flags = shadow_leaf_flags() | PageTableFlags::USER_ACCESSIBLE;
        for (i, phys) in frames.iter().enumerate() {
            if 0xB8 + i < 512 {
                pt[0xB8 + i].set_addr(PhysAddr::new(*phys), flags);
            }
        }
        Some(TtyMapping { frames })
    })
}

unsafe fn free_frame_list(frames: &[u64]) {
    for &phys in frames {
        FRAME_ALLOC.deallocate_frame(PhysFrame::containing_address(PhysAddr::new(phys)));
    }
}

/// Освобождает кадры, выделенные `map_tty_buffers`.
pub fn free_tty_buffers(frames: &[u64]) {
    unsafe {
        free_frame_list(frames);
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SpaceError {
    OutOfRange,
    MapError,
}

#[derive(Debug, Clone, Copy)]
pub struct AddressSpace {
    root: PhysFrame,
    /// Следующий свободный виртуальный адрес в области mmap.
    mmap_next: u64,
}

impl AddressSpace {
    #[allow(dead_code)]
    pub fn root_frame(&self) -> PhysFrame {
        self.root
    }
}

// All physical memory is reachable through the high-half window, so any frame
// can be treated as a page table pointer directly.
struct PhysWindow;

unsafe impl PageTableFrameMapping for PhysWindow {
    fn frame_to_pointer(&self, frame: PhysFrame) -> *mut PageTable {
        let va = VirtAddr::new(PHYS_MEM_OFFSET + frame.start_address().as_u64());
        va.as_mut_ptr()
    }
}

unsafe fn table_of<'a>(frame: PhysFrame, _g: &'a SyncGuard<'_>) -> &'a mut PageTable {
    let va = VirtAddr::new(PHYS_MEM_OFFSET + frame.start_address().as_u64());
    &mut *va.as_mut_ptr()
}

fn active_level_4_table<'a>(g: &'a SyncGuard<'_>) -> &'a mut PageTable {
    let (frame, _) = Cr3::read();
    unsafe { table_of(frame, g) }
}

/// Проверяет, что страница `va` отображена в активном адресном пространстве
/// и доступна из ring 3 (а для записи — ещё и writable на всех уровнях).
/// Нужна системным вызовам: числовой проверки указателя мало, ring 3 не
/// должен заставлять ядро писать в таблицы страниц или в память ядра.
fn user_page_ok_g(va: u64, write: bool, g: &SyncGuard<'_>) -> bool {
    let p4_i = ((va >> 39) & 0x1FF) as usize;
    let p3_i = ((va >> 30) & 0x1FF) as usize;
    let p2_i = ((va >> 21) & 0x1FF) as usize;
    let p1_i = ((va >> 12) & 0x1FF) as usize;

    fn allowed(flags: PageTableFlags, write: bool) -> bool {
        flags.contains(PageTableFlags::PRESENT | PageTableFlags::USER_ACCESSIBLE)
            && (!write || flags.contains(PageTableFlags::WRITABLE))
    }

    let root = active_level_4_table(g);
    let e4 = &root[p4_i];
    if !allowed(e4.flags(), write) {
        return false;
    }
    let p3 = match e4.frame() {
        Ok(f) => unsafe { table_of(f, g) },
        Err(_) => return false,
    };
    let e3 = &p3[p3_i];
    let f3 = e3.flags();
    if !allowed(f3, write) {
        return false;
    }
    if f3.contains(PageTableFlags::HUGE_PAGE) {
        // 1 GiB huge mapping: выравнивание проверяется неявно индексом.
        return true;
    }
    let p2 = match e3.frame() {
        Ok(f) => unsafe { table_of(f, g) },
        Err(_) => return false,
    };
    let e2 = &p2[p2_i];
    let f2 = e2.flags();
    if !allowed(f2, write) {
        return false;
    }
    if f2.contains(PageTableFlags::HUGE_PAGE) {
        // 2 MiB huge mapping (identity low alias). Supervisor-страницы вроде
        // 2..4 МиБ сюда не пройдут из-за проверки USER_ACCESSIBLE выше.
        return true;
    }
    let p1 = match e2.frame() {
        Ok(f) => unsafe { table_of(f, g) },
        Err(_) => return false,
    };
    let e1 = &p1[p1_i];
    allowed(e1.flags(), write)
}

/// Проверяет весь диапазон [vaddr, vaddr + len) в активном адресном
/// пространстве. Для записи требуется WRITABLE на каждом уровне.
pub fn user_page_ok(va: u64, write: bool) -> bool {
    crate::sync::locked_with(|g| user_page_ok_g(va, write, g))
}

pub fn user_range_ok(vaddr: u64, len: usize, write: bool) -> bool {
    if vaddr < 0x5000 || vaddr >= PHYS_MEM_OFFSET {
        return false;
    }
    let end = match vaddr.checked_add(len as u64) {
        Some(e) => e,
        None => return false,
    };
    if end > PHYS_MEM_OFFSET {
        return false;
    }
    if len == 0 {
        return true;
    }
    crate::sync::locked_with(|g| {
        let mut page = vaddr & !0xFFF;
        let last = (end - 1) & !0xFFF;
        loop {
            if !user_page_ok_g(page, write, g) {
                return false;
            }
            if page == last {
                return true;
            }
            page = page.wrapping_add(0x1000);
            if page > last {
                return false;
            }
        }
    })
}

fn mapper<'a>(
    space: &mut AddressSpace,
    g: &'a SyncGuard<'_>,
) -> MappedPageTable<'a, PhysWindow> {
    let table = unsafe { table_of(space.root, g) };
    unsafe { MappedPageTable::new(table, PhysWindow) }
}

// Creates a new address space: a private pml4[0] subtree (identity 4 MiB for
// VGA/legacy access) plus the kernel high-half entries (pml4[256..512])
// mirrored from the active tables, so kernel code, the phys window and the heap
// stay reachable after a CR3 switch.
pub fn create_address_space() -> Option<AddressSpace> {
    // Атомарно против тика: три allocate_frame подряд и zero() таблиц не
    // должны перемежаться со спавном другой задачи.
    x86_64::instructions::interrupts::without_interrupts(|| crate::sync::locked_with(|g| unsafe {
        let mut alloc = FRAME_ALLOC.adapter();
        let root_frame = alloc.allocate_frame()?;
        let pdp0_frame = alloc.allocate_frame()?;
        let pd0_frame = alloc.allocate_frame()?;

        let root = table_of(root_frame, g);
        let pdp0 = table_of(pdp0_frame, g);
        let pd0 = table_of(pd0_frame, g);
        root.zero();
        pdp0.zero();
        pd0.zero();

        // Identity map the first 4 MiB as two 2 MiB huge pages. Доступен из
        // ring 3 ТОЛЬКО диапазон 0..2 МиБ: VGA, shared memory и ABI-трамплины.
        // Вторая страница (2..4 МиБ) - физическая память САМОГО ЯДРА
        // (.text/.data/.bss, boot-стек): она видна по low-alias, но запись
        // из ring 3 запрещена. Иначе любая сбойная user-программа (crashy!)
        // затирает ядро нулями и указателями - случайная порча статики.
        // Низ 0..2 МиБ: если активна тень экрана, это обычная 4 КиБ таблица
        // (identity, но страницы тени смотрят в RAM), иначе — одна
        // huge-страница. 4 КиБ вариант нужен, чтобы ring3-программы,
        // жёстко зашитые на 0xB8000, писали в ту же тень, что и ядро.
        let shadow = vga_shadow();
        if !shadow.is_empty() {
            let pt_frame = alloc.allocate_frame()?;
            let pt = table_of(pt_frame, g);
            pt.zero();
            for i in 0..512usize {
                let a = i as u64 * 0x1000;
                pt[i].set_addr(
                    PhysAddr::new(a),
                    PageTableFlags::PRESENT
                        | PageTableFlags::WRITABLE
                        | PageTableFlags::USER_ACCESSIBLE,
                );
            }
            for (i, phys) in shadow.iter().enumerate() {
                pt[0xB8 + i].set_addr(
                    PhysAddr::new(*phys),
                    shadow_leaf_flags() | PageTableFlags::USER_ACCESSIBLE,
                );
            }
            pd0[0].set_frame(pt_frame, table_flags() | PageTableFlags::USER_ACCESSIBLE);
        } else {
            pd0[0].set_addr(PhysAddr::new(0x0), identity_flags() | PageTableFlags::USER_ACCESSIBLE);
        }
        pd0[1].set_addr(PhysAddr::new(0x200000), identity_flags());
        pdp0[0].set_frame(pd0_frame, table_flags());
        root[0].set_frame(pdp0_frame, table_flags());

        // Mirror kernel + heap high-half entries from the active tables.
        let active = active_level_4_table(g);
        for i in 256..512 {
            let e = active[i].clone();
            root[i].set_addr(e.addr(), e.flags());
        }

        Some(AddressSpace {
            root: root_frame,
            mmap_next: USER_MMAP_BASE,
        })
    }))
}

// Releases every frame owned by the space: the pml4[0] subtree (page tables
// plus all mapped data pages, skipping the shared identity huge pages) and the
// root table frame. Kernel high-half frames are shared and never freed here.
pub fn destroy_address_space(space: &mut AddressSpace) {
    crate::sync::locked_with(|g| unsafe {
        let alloc = &FRAME_ALLOC;
        let root = table_of(space.root, g);

        if let Some(pdp0) = root[0].frame().ok() {
            let pdp0_t = table_of(pdp0, g);
            if let Some(pd) = pdp0_t[0].frame().ok() {
                let pd_t = table_of(pd, g);
                for i in 0..512 {
                    let e = pd_t[i].clone();
                    if !e.flags().contains(PageTableFlags::PRESENT) {
                        continue;
                    }
                    if e.flags().contains(PageTableFlags::HUGE_PAGE) {
                        continue; // shared identity mapping, not owned
                    }
                    if i == 0 && !vga_shadow().is_empty() {
                        // Низ 0..2 МиБ с тенью экрана: записи — identity и
                        // общие кадры тени, они не принадлежат пространству.
                        // Освобождаем только саму таблицу страниц.
                        if let Ok(pt) = e.frame() {
                            alloc.deallocate_frame(pt);
                        }
                        continue;
                    }
                    if let Some(pt) = e.frame().ok() {
                        let pt_t = table_of(pt, g);
                        for j in 0..512 {
                            let fe = pt_t[j].clone();
                            if fe.flags().contains(PageTableFlags::PRESENT) {
                                if let Ok(f) = fe.frame() {
                                    alloc.deallocate_frame(f);
                                }
                            }
                        }
                        alloc.deallocate_frame(pt);
                    }
                }
                alloc.deallocate_frame(pd);
            }
            alloc.deallocate_frame(pdp0);
        }

        root.zero();
        alloc.deallocate_frame(space.root);
    })
}

// Fork-style deep copy: identity huge pages are shared by reference, every
// mapped 4 KiB user page is copied into a fresh frame so the child gets its
// own writable snapshot.
pub fn copy_address_space(src: &AddressSpace) -> Option<AddressSpace> {
    crate::sync::locked_with(|g| unsafe {
        let alloc = &FRAME_ALLOC;
        let src_root = table_of(src.root, g);

        let mut dst = create_address_space()?;
        let dst_root = table_of(dst.root, g);

        let src_pdp0 = src_root[0].frame().ok()?;
        let dst_pdp0 = dst_root[0].frame().ok()?;
        let src_pd = table_of(src_pdp0, g)[0].frame().ok()?;
        let dst_pd = table_of(dst_pdp0, g)[0].frame().ok()?;

        let src_pd_t = table_of(src_pd, g);
        let dst_pd_t = table_of(dst_pd, g);

        for pd_idx in 0..512 {
            let s_pd_e = src_pd_t[pd_idx].clone();
            if !s_pd_e.flags().contains(PageTableFlags::PRESENT) {
                continue;
            }
            if s_pd_e.flags().contains(PageTableFlags::HUGE_PAGE) {
                // Shared identity mapping, reference it unchanged.
                dst_pd_t[pd_idx].set_addr(s_pd_e.addr(), s_pd_e.flags());
                continue;
            }
            if pd_idx == 0 && !vga_shadow().is_empty() {
                // Тень экрана общая: копируем записи по ссылке в таблицу,
                // которую уже выделил create_address_space.
                let src_pt = s_pd_e.frame().ok()?;
                let dst_pt = dst_pd_t[0].frame().ok()?;
                let st = table_of(src_pt, g);
                let dt = table_of(dst_pt, g);
                for j in 0..512 {
                    dt[j] = st[j].clone();
                }
                continue;
            }
            let src_pt = s_pd_e.frame().ok()?;
            let dst_pt = alloc.allocate_frame()?;
            let src_pt_t = table_of(src_pt, g);
            let dst_pt_t = table_of(dst_pt, g);
            dst_pt_t.zero();
            for pt_idx in 0..512 {
                let s_pt_e = src_pt_t[pt_idx].clone();
                if !s_pt_e.flags().contains(PageTableFlags::PRESENT) {
                    continue;
                }
                let s_frame = s_pt_e.frame().ok()?;
                let d_frame = alloc.allocate_frame()?;
                copy_frame(s_frame, d_frame);
                dst_pt_t[pt_idx].set_frame(d_frame, s_pt_e.flags());
            }
            dst_pd_t[pd_idx].set_frame(dst_pt, s_pd_e.flags());
        }

        dst.mmap_next = src.mmap_next;
        Some(dst)
    })
}

unsafe fn copy_frame(src: PhysFrame, dst: PhysFrame) {
    let s = VirtAddr::new(PHYS_MEM_OFFSET + src.start_address().as_u64()).as_ptr::<u8>();
    let d = VirtAddr::new(PHYS_MEM_OFFSET + dst.start_address().as_u64()).as_mut_ptr();
    core::ptr::copy_nonoverlapping(s, d, 4096);
}

/// Окно MMIO в верхней половине адресного пространства ядра: физический BAR
/// контроллера с адресом `p` отображается сюда по адресу
/// `KERNEL_MMIO_BASE + p`. Нужно контроллерам с memory-BAR: ABAR SATA-контроллера
/// стоит около 0xFEBF_1000, а это PCI-дыра вне RAM, и GRUB первые 4 ГиБ
/// разворачивает huge-страницами строго по карте памяти - под MMIO там ничего
/// нет, отображать его в PHYS_MEM_OFFSET нельзя.
///
/// Страницы помечаются NO_CACHE - содержимое MMIO не должно попадать в кэш CPU.
///
/// Окно должно быть отображено до создания адресных пространств задач: они
/// зеркалят верхнюю половину ядра из активных таблиц на момент создания.
pub const KERNEL_MMIO_BASE: u64 = 0xFFFF9000_00000000;

/// Размер окна MMIO: 4 ГиБ физических адресов, столько нужно PCI- BAR'ам.
pub const KERNEL_MMIO_SIZE: u64 = 0x1_0000_0000;

/// Отображает MMIO-диапазон физической памяти в окно KERNEL_MMIO_BASE.
/// Возвращает виртуальный адрес того же физического диапазона в ядре.
/// Диапазон выравнивается по границе страницы вниз: адрес ABAR может быть
/// не кратен 4 КиБ.
pub unsafe fn map_phys_in_kernel(phys: u64, len: u64) -> Option<u64> {
    map_phys_flags(
        phys,
        len,
        PageTableFlags::PRESENT | PageTableFlags::WRITABLE | PageTableFlags::NO_CACHE,
    )
}

/// То же окно, но с обычным кэшированием (write-back). Для линейного
/// кадрового буфера это обязательно: видеопамять - обычная RAM, и каждая
/// запись пикселя через NO_CACHE обходится в десятки раз дороже. На
/// 1280x800 со scale=1 это 10 тысяч записей на строку текста, и композитор
/// при такой цене успевает нарисовать одну строку за десятки миллисекунд -
/// вывод выглядит построчным, а система кажется заторможенной.
///
/// Для настоящего MMIO (AHCI, сетевая карта) кэширование недопустимо -
/// там остаётся `map_phys_in_kernel`.
pub unsafe fn map_phys_cached(phys: u64, len: u64) -> Option<u64> {
    map_phys_flags(phys, len, PageTableFlags::PRESENT | PageTableFlags::WRITABLE)
}

/// Как `map_phys_cached`, но страницы доступны из ring 3. Нужен графическим
/// клиентам: они пишут пиксели прямо в кадр, минуя syscall на каждую точку.
/// Адрес в окне `KERNEL_MMIO_BASE + phys` будут видеть все задачи, потому что
/// create_address_space() копирует высокие записи pml4 в каждое пространство.
pub unsafe fn map_phys_user(phys: u64, len: u64) -> Option<u64> {
    map_phys_flags(
        phys,
        len,
        PageTableFlags::PRESENT | PageTableFlags::WRITABLE | PageTableFlags::USER_ACCESSIBLE,
    )
}

/// Отображает физические страницы по заданному виртуальному адресу в верхней
/// половине (общей для всех адресных пространств). Нужно разделяемой памяти
/// окон: клиент и композитор видят одни и те же пиксели по одному адресу.
///
/// Вызывать только до создания адресных пространств задач или понимать, что
/// запись появится в общей таблице верхней половины и станет видна всем.
pub unsafe fn map_user_phys_at(phys: u64, virt: u64, len: u64) -> Option<()> {
    crate::sync::locked_with(|g| {
        let end = virt.checked_add(len)?;
        let mut pt = OffsetPageTable::new(active_level_4_table(g), VirtAddr::new(PHYS_MEM_OFFSET));
        let mut off = 0u64;
        while virt + off < end {
            let page = Page::<Size4KiB>::from_start_address(VirtAddr::new(virt + off)).ok()?;
            let frame = PhysFrame::containing_address(PhysAddr::new(phys + off));
            match OffsetPageTable::map_to(
                &mut pt,
                page,
                frame,
                PageTableFlags::PRESENT | PageTableFlags::WRITABLE | PageTableFlags::USER_ACCESSIBLE,
                &mut FRAME_ALLOC.adapter(),
            ) {
                Ok(tlb) => tlb.flush(),
                Err(_) => return None,
            }
            off += 0x1000;
        }
        Some(())
    })
}

unsafe fn map_phys_flags(phys: u64, len: u64, flags: PageTableFlags) -> Option<u64> {
    crate::sync::locked_with(|g| {
        let end = phys.checked_add(len)?;
        if end > KERNEL_MMIO_SIZE {
            dmap_u64("mmio out of window: phys=", phys, " len=", len);
            return None;
        }
        let mut pt = OffsetPageTable::new(active_level_4_table(g), VirtAddr::new(PHYS_MEM_OFFSET));
        let mut addr = phys & !0xFFF;
        while addr < end {
            // Адреса в нашем окне до этого ничем не заняты: отображаем без проверки.
            let virt = VirtAddr::new(KERNEL_MMIO_BASE + addr);
            let page: Page<Size4KiB> = match Page::from_start_address(virt) {
                Ok(p) => p,
                Err(_) => return None,
            };
            let frame: PhysFrame<Size4KiB> = PhysFrame::containing_address(PhysAddr::new(addr));
            match OffsetPageTable::map_to(&mut pt, page, frame, flags, &mut FRAME_ALLOC.adapter()) {
                Ok(tlb) => tlb.flush(),
                Err(MapToError::PageAlreadyMapped(_)) => {} // та же phys-страница уже в окне
                Err(e) => {
                    dmap_u64(
                        "mmio map phys=",
                        addr,
                        " free=",
                        FRAME_ALLOC.free_count() as u64,
                    );
                    dmap(match e {
                        MapToError::FrameAllocationFailed => " err=no-frame\n",
                        MapToError::ParentEntryHugePage => " err=huge-page\n",
                        MapToError::PageAlreadyMapped(_) => " err=already-mapped\n",
                    });
                    return None;
                }
            }
            addr += 0x1000;
        }
        Some(KERNEL_MMIO_BASE + phys)
    })
}

fn dmap(msg: &str) {
    crate::vga::serial_write_atomic("[P] ");
    crate::vga::serial_write_atomic(msg);
    crate::vga::serial_putchar(b'\n');
}

fn dmap_u64(prefix: &str, a: u64, mid: &str, b: u64) {
    crate::vga::serial_write_atomic("[P] ");
    crate::vga::serial_write_atomic(prefix);
    crate::vga::serial_u64(a);
    crate::vga::serial_write_atomic(mid);
    crate::vga::serial_u64(b);
    crate::vga::serial_putchar(b'\n');
}

pub fn map_page(
    space: &mut AddressSpace,
    page: Page<Size4KiB>,
    frame: PhysFrame<Size4KiB>,
    flags: PageTableFlags,
) -> Result<(), SpaceError> {
    let va = page.start_address().as_u64();
    if va < USER_START || va >= USER_END {
        return Err(SpaceError::OutOfRange);
    }
    crate::sync::locked_with(|g| {
        let mut m = mapper(space, g);
        unsafe {
            m.map_to(page, frame, flags, &mut FRAME_ALLOC.adapter())
                .map_err(|_| SpaceError::MapError)?
                .flush();
        }
        Ok(())
    })
}

/// Отображает `pages` свежих обнулённых user-страниц в область mmap задачи.
/// Возвращает виртуальный адрес начала или None (кончилась память/адрес).
pub fn alloc_user_pages(space: &mut AddressSpace, pages: usize) -> Option<u64> {
    if pages == 0 || pages > 32768 {
        return None;
    }
    let len = (pages as u64).checked_mul(4096)?;
    let base = (space.mmap_next + 4095) & !4095u64;
    let end = base.checked_add(len)?;
    if end > USER_END {
        return None;
    }
    let mut mapped = 0usize;
    while mapped < pages {
        let va = base + (mapped as u64) * 4096;
        let frame = match unsafe { FRAME_ALLOC.allocate_frame() } {
            Some(f) => f,
            None => {
                for j in 0..mapped {
                    let p = Page::<Size4KiB>::containing_address(VirtAddr::new(
                        base + (j as u64) * 4096,
                    ));
                    let _ = unmap_page(space, p);
                }
                return None;
            }
        };
        unsafe {
            let dst = (PHYS_MEM_OFFSET + frame.start_address().as_u64()) as *mut u8;
            core::ptr::write_bytes(dst, 0, 4096);
        }
        let page = Page::<Size4KiB>::containing_address(VirtAddr::new(va));
        if map_page(space, page, frame, user_flags()).is_err() {
            unsafe { FRAME_ALLOC.deallocate_frame(frame) };
            for j in 0..mapped {
                let p = Page::<Size4KiB>::containing_address(VirtAddr::new(
                    base + (j as u64) * 4096,
                ));
                let _ = unmap_page(space, p);
            }
            return None;
        }
        mapped += 1;
    }
    space.mmap_next = end;
    Some(base)
}

/// Освобождает диапазон, выделенный `alloc_user_pages`.
pub fn free_user_pages(space: &mut AddressSpace, addr: u64, pages: usize) -> bool {
    if pages == 0 || pages > 32768 || addr % 4096 != 0 || addr < USER_MMAP_BASE {
        return false;
    }
    let len = match (pages as u64).checked_mul(4096) {
        Some(l) => l,
        None => return false,
    };
    if addr.checked_add(len).map_or(true, |e| e > USER_END) {
        return false;
    }
    for i in 0..pages {
        let page = Page::<Size4KiB>::containing_address(VirtAddr::new(
            addr + (i as u64) * 4096,
        ));
        if unmap_page(space, page).is_err() {
            return false;
        }
    }
    true
}

#[allow(dead_code)]
pub fn unmap_page(space: &mut AddressSpace, page: Page<Size4KiB>) -> Result<(), SpaceError> {
    let va = page.start_address().as_u64();
    if va < USER_START || va >= USER_END {
        return Err(SpaceError::OutOfRange);
    }
    crate::sync::locked_with(|g| {
        let mut m = mapper(space, g);
        unsafe {
            if let Ok((frame, flush)) = m.unmap(page) {
                flush.flush();
                FRAME_ALLOC.deallocate_frame(frame);
            }
        }
        Ok(())
    })
}

fn user_flags() -> PageTableFlags {
    PageTableFlags::PRESENT | PageTableFlags::WRITABLE | PageTableFlags::USER_ACCESSIBLE
}

/// Копирует образ .bin-программы (плоский бинарник, секции не выровнены) в
/// страницы по адресу USER_START: выделяет фрейм на каждые 4 KiB кода,
/// нулит его, копирует байты и маппит в user-пространство.
pub fn map_user_image(space: &mut AddressSpace, data: &[u8]) -> Result<(), SpaceError> {
    unsafe {
        let len = data.len();
        let pages = (len + 4095) / 4096;
        for i in 0..pages {
            let frame = FRAME_ALLOC.allocate_frame().ok_or(SpaceError::MapError)?;
            let dst = (PHYS_MEM_OFFSET + frame.start_address().as_u64()) as *mut u8;
            core::ptr::write_bytes(dst, 0, 4096);
            let n = core::cmp::min(4096, len - i * 4096);
            core::ptr::copy_nonoverlapping(data.as_ptr().add(i * 4096), dst, n);
            let page = Page::<Size4KiB>::containing_address(VirtAddr::new(
                USER_START + (i as u64) * 4096,
            ));
            map_page(space, page, frame, user_flags())?;
        }
        Ok(())
    }
}

/// Копирует байты в user-память (все страницы обязаны быть уже замаплены).
/// Диапазон может пересекать границы страниц — пишется по кускам.
pub fn write_user_bytes(space: &AddressSpace, mut vaddr: u64, mut bytes: &[u8]) {
    while !bytes.is_empty() {
        let page_rem = 4096 - (vaddr % 4096) as usize;
        let n = page_rem.min(bytes.len());
        let pa = match translate_addr(space, VirtAddr::new(vaddr)) {
            Some(pa) => pa,
            None => return,
        };
        unsafe {
            let dst = (PHYS_MEM_OFFSET + pa.as_u64()) as *mut u8;
            core::ptr::copy_nonoverlapping(bytes.as_ptr(), dst, n);
        }
        vaddr += n as u64;
        bytes = &bytes[n..];
    }
}

/// Блок аргументов user-задачи на стеке (стандартный SysV-формат ELF).
pub struct UserStackArgs {
    /// Входной RSP: указывает на argc (rsp % 16 == 0).
    pub rsp: u64,
    /// Число аргументов (также читается crt0 из [rsp]).
    pub argc: u64,
    /// User-адрес массива указателей argv[0..argc] (rsp + 8).
    pub argv: u64,
}

/// Маппит стек user-задачи и строит стандартный начальный блок:
/// `argc, argv[0..], NULL, NULL(envp), auxv{AT_VITA_VGA,vga_offset}, AT_NULL`.
/// Вход в ELF — `_vstart` (crt0.S), который разбирает этот блок, вызывает
/// `_start(argc, argv, vga_offset)` и затем syscall exit.
pub fn setup_user_stack(
    space: &mut AddressSpace,
    argv: &[&str],
    vga_offset: u64,
) -> Result<UserStackArgs, SpaceError> {
    unsafe {
        for i in 0..USER_STACK_PAGES {
            let frame = FRAME_ALLOC.allocate_frame().ok_or(SpaceError::MapError)?;
            let dst = (PHYS_MEM_OFFSET + frame.start_address().as_u64()) as *mut u8;
            core::ptr::write_bytes(dst, 0, 4096);
            let page = Page::<Size4KiB>::containing_address(VirtAddr::new(
                USER_STACK_BASE + i * 4096,
            ));
            map_page(space, page, frame, user_flags())?;
        }
    }

    let n = argv.len();
    let strings_raw: usize = argv.iter().map(|s| s.len() + 1).sum();
    let strings_size = (strings_raw + 7) & !7;
    let top = USER_STACK_TOP;
    let strings_addr = top - strings_size as u64;
    // argc + argv[n] + NULL + envp NULL + auxv(AT_VITA_VGA) + auxv(AT_NULL)
    let block_bytes = 8u64 * (n as u64 + 7);
    let entry_rsp = (strings_addr
        .checked_sub(block_bytes)
        .ok_or(SpaceError::OutOfRange)?
        & !0xF) as u64;
    if entry_rsp < USER_STACK_BASE + 4096 {
        return Err(SpaceError::OutOfRange);
    }

    let mut strings = alloc::vec![0u8; strings_size];
    let mut off = 0usize;
    for s in argv {
        strings[off..off + s.len()].copy_from_slice(s.as_bytes());
        off += s.len() + 1;
    }
    write_user_bytes(space, strings_addr, &strings);

    let mut block = alloc::vec![0u8; block_bytes as usize];
    let put64 = |buf: &mut [u8], off: usize, v: u64| {
        buf[off..off + 8].copy_from_slice(&v.to_le_bytes());
    };
    put64(&mut block, 0, n as u64);
    for i in 0..n {
        let ptr = strings_addr + strings_offsets(argv, i);
        put64(&mut block, 8 + i * 8, ptr);
    }
    // argv[n] = NULL, envp[0] = NULL, уже нули.
    let aux = 8 + (n + 2) * 8;
    put64(&mut block, aux, 0x56544101);       // AT_VITA_VGA
    put64(&mut block, aux + 8, vga_offset);
    put64(&mut block, aux + 16, 0);           // AT_NULL
    put64(&mut block, aux + 24, 0);
    write_user_bytes(space, entry_rsp, &block);

    Ok(UserStackArgs {
        rsp: entry_rsp,
        argc: n as u64,
        argv: entry_rsp + 8,
    })
}

/// Смещение строки аргумента `i` от начала строкового блока.
fn strings_offsets(argv: &[&str], i: usize) -> u64 {
    argv[..i].iter().map(|s| s.len() as u64 + 1).sum()
}

#[allow(dead_code)]
pub fn translate(space: &mut AddressSpace, addr: VirtAddr) -> Option<PhysAddr> {
    crate::sync::locked_with(|g| {
        let m = mapper(space, g);
        m.translate_addr(addr)
    })
}

pub fn translate_addr(space: &AddressSpace, addr: VirtAddr) -> Option<PhysAddr> {
    crate::sync::locked_with(|g| unsafe {
        let m = MappedPageTable::new(table_of(space.root, g), PhysWindow);
        m.translate_addr(addr)
    })
}

pub fn switch_to(space: &AddressSpace) {
    switch_to_root(space.root);
}

pub fn switch_to_root(root: PhysFrame) {
    unsafe { Cr3::write(root, Cr3Flags::empty()) };
}

// Boot-time sanity check: create/fork a space, copy content, switch to it and
// back, then destroy everything. Runs before interrupts are enabled.
pub fn self_test(writer: &mut crate::vga::Writer) {
    use core::ptr;
    use x86_64::structures::paging::PageTableFlags as F;

    writer.write_string("paging self-test: ");

    let result = (|| -> Result<(), ()> {
        unsafe {
            // 1. Create a space and map two user pages.
            let mut a = create_address_space().ok_or(())?;
            let p1 = Page::<Size4KiB>::containing_address(VirtAddr::new(USER_START));
            let p2 = Page::<Size4KiB>::containing_address(VirtAddr::new(USER_START + 0x1000));
            let f1 = FRAME_ALLOC.allocate_frame().ok_or(())?;
            let f2 = FRAME_ALLOC.allocate_frame().ok_or(())?;
            map_page(&mut a, p1, f1, F::PRESENT | F::WRITABLE).map_err(|_| ())?;
            map_page(&mut a, p2, f2, F::PRESENT | F::WRITABLE).map_err(|_| ())?;

            // 2. Verify translate() resolves to the mapped frames.
            if translate_addr(&a, p1.start_address()) != Some(f1.start_address()) {
                return Err(());
            }

            // 3. Write a marker through the physical window.
            let w1 = (PHYS_MEM_OFFSET + f1.start_address().as_u64()) as *mut u8;
            ptr::write_bytes(w1, 0xAB, 16);

            // 4. Fork: the child must have an independent copy.
            let mut b = copy_address_space(&a).ok_or(())?;
            let b_frame = translate_addr(&b, p1.start_address()).ok_or(())?;
            let rb = (PHYS_MEM_OFFSET + b_frame.as_u64()) as *const u8;
            if ptr::read(rb) != 0xAB {
                return Err(());
            }

            // 5. Mutating the parent must not affect the child.
            ptr::write_bytes(w1, 0xCD, 16);
            if ptr::read(rb) != 0xAB {
                return Err(());
            }

            // 6. Switch to the child and read through the virtual address.
            let kernel_root = Cr3::read().0;
            switch_to(&b);
            let v1 = p1.start_address().as_u64() as *const u8;
            let ok = ptr::read(v1) == 0xAB;
            switch_to_root(kernel_root);
            if !ok {
                return Err(());
            }

            // 7. Cleanup: all frames must come back to the allocator.
            let freed_before = FRAME_ALLOC.free_count();
            destroy_address_space(&mut b);
            destroy_address_space(&mut a);
            let freed_after = FRAME_ALLOC.free_count();
            if freed_after < freed_before + 2 {
                return Err(()); // at least the two mapped data frames returned
            }
        }
        Ok(())
    })();

    if result.is_ok() {
        writer.write_string("OK\n");
    } else {
        writer.write_string("FAILED\n");
    }
}
