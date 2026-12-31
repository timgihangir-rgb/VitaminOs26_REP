//! Сетевой стек: polled-драйвер Realtek rtl8139 + микро-стек ARP/IPv4/ICMP
//! + TCP-клиент (один активный сокет, ECMA-стиль: строго in-order приём
//! с выбросом дубликатов/пропусков — пир ретрамитит сам, мы только ACKим).
//!
//! TCP живёт в статике и продвигается фоновой задачей `netrx` (`run`),
//! которая раз в пару тиков делает rx_poll(), а также вызовами ABI-функций
//! (net_connect/net_send/net_recv/net_close): сисколы НЕ блокируют диспетчер,
//! программа сама крутит цикл connect/recv со `sleep`-отпуском CPU до
//! получения EAGAIN-результата.
//! Результаты ABI: 0 = ок, NET_EAGAIN(-2) = ещё в процессе/нет данных,
//! NET_EOF(-1) = данные закончились (FIN получен), NET_ERR(-3) = ошибка/RST.
//!
//! Первый милстоун — `ping 10.0.2.2` под QEMU user-net (`-netdev user,id=n0
//! -device rtl8139,netdev=n0`). Регистры, биты и семантика TX/RX выверены по
//! исходнику эмуляции QEMU (hw/net/rtl8139.c):
//!
//! - BAR0 (I/O space) берём из PCI-конфигурации (см. `crate::pci`);
//! - RX: кольцо 8 КиБ с запасом 16 байт, RBSTART = физический адрес буфера.
//!   CAPR у QEMU «off by 16»: пишем (rx_cur - 16), чтобы внутренний указатель
//!   совпадал с позицией записи чипа (тогда avail == 0 — кольцо «пусто», и
//!   эмуляция не считает первое принятое кольцо переполненным);
//! - TX: пишем TxAddr[i], затем TxStatus[i] = длина — запись в TSAD служит
//!   триггером передачи (QEMU передаёт синхронно). Бит 13 (TxHostOwns =
//!   0x2000) ставить НЕЛЬЗЯ: с ним эмуляция отказывается передавать.
//!   Завершение — когда чип выставит TxHostOwns;
//! - прерывания не используем (IMR = 0), приём опрашивает фоновая задача
//!   `netrx` и сетевые вызовы.
//! shortcut: опрос вместо IRQ — потолок в 1-2 мс задержки; следующий шаг —
//! включить IMR и будить worker из обработчика IRQ.

use crate::memory::PHYS_MEM_OFFSET;
use crate::sync::{Cell, Once};
use core::sync::atomic::{AtomicBool, AtomicU16, Ordering};
use x86_64::instructions::port::Port;

// ─── Смещения регистров от I/O base ─────────────────────────────────────────
const REG_IDR0: u16 = 0x00; // MAC, 6 байт
const REG_TX_STATUS0: u16 = 0x10;
const REG_TX_ADDR0: u16 = 0x20;
const REG_RBSTART: u16 = 0x30;
const REG_CHIP_CMD: u16 = 0x37;
const REG_CAPR: u16 = 0x38; // RxBufPtr: «off by 16»
const REG_CBR: u16 = 0x3A; // RxBufAddr: позиция записи чипа
const REG_IMR: u16 = 0x3C;
const REG_ISR: u16 = 0x3E;
const REG_RX_CONFIG: u16 = 0x44;

const CMD_RESET: u8 = 0x10;
const CMD_RX_ENB: u8 = 0x08;
const CMD_TX_ENB: u8 = 0x04;

// RxConfig (биты из QEMU enum rx_mode_bits)
const RCR_ACCEPT_MY_PHYS: u32 = 0x02;
const RCR_ACCEPT_MULTICAST: u32 = 0x04;
const RCR_ACCEPT_BROADCAST: u32 = 0x08;

// TxStatus: эмуляция ставит TxHostOwns, когда забрала дескриптор
const TX_HOST_OWNS: u32 = 0x2000;
const TX_STAT_OK: u32 = 0x8000;

// Поле статуса в заголовке кадра RX-кольца (младшее слово)
const RX_STATUS_OK: u32 = 0x0001;

const RX_RING_SIZE: usize = 8192;
const ICMP_ID: u16 = 0x1234;
const ICMP_SEQ: u16 = 0x0001;

/// Наш адрес. По умолчанию — user-net QEMU (10.0.2.0/24, шлюз 10.0.2.2),
/// переопределяется ключом `net.ip` в /etc/vita.conf.
pub fn own_ip() -> [u8; 4] {
    crate::config::net_ip()
}

// ─── DMA-буферы в .bss ядра (физический адрес < 1 ГиБ, окно PHYS_MEM_OFFSET) ─
#[repr(align(16))]
struct RxBuf([u8; RX_RING_SIZE + 16]);

/// Приёмное/передающее состояние контроллера и DMA-буферы.
struct NetTx {
    rx_ring: RxBuf,
    tx_buf: [u8; 1600],
    /// Сборка кадра, перенесённого чипом через конец кольца (см. rx_poll).
    rx_frame: [u8; 2048],
    rx_cur: usize,
    next_tx_desc: u32,
}

impl NetTx {
    const fn new() -> NetTx {
        NetTx {
            rx_ring: RxBuf([0; RX_RING_SIZE + 16]),
            tx_buf: [0; 1600],
            rx_frame: [0; 2048],
            rx_cur: 0,
            next_tx_desc: 0,
        }
    }
}

static NET_TX: Cell<NetTx, crate::sync::NetLock> = Cell::new(NetTx::new());
static IO_BASE: AtomicU16 = AtomicU16::new(0);
static INITIALIZED: AtomicBool = AtomicBool::new(false);
static MAC: Once<[u8; 6]> = Once::new();

// Флаги ответов ping-сессии (живут в shell-потоке, конкурентности нет)
static GOT_ICMP: AtomicBool = AtomicBool::new(false);
static ICMP_SRC: Cell<[u8; 4], crate::sync::NetLock> = Cell::new([0; 4]);

// ─── ARP-кэш и маршрутизация ────────────────────────────────────────────────
const ARP_SLOTS: usize = 4;

struct ArpCache {
    ip: [[u8; 4]; ARP_SLOTS],
    mac: [[u8; 6]; ARP_SLOTS],
    tick: [u64; ARP_SLOTS],
}

impl ArpCache {
    const fn new() -> ArpCache {
        ArpCache {
            ip: [[0; 4]; ARP_SLOTS],
            mac: [[0; 6]; ARP_SLOTS],
            tick: [0; ARP_SLOTS],
        }
    }
}

static ARP: Cell<ArpCache, crate::sync::NetLock> = Cell::new(ArpCache::new());

fn our_mac() -> [u8; 6] {
    MAC.get_ref().copied().unwrap_or([0; 6])
}

/// Лежит ли ip в нашей подсети (`net.ip` + `net.prefix`).
fn in_local_net(ip: &[u8; 4]) -> bool {
    let own = own_ip();
    let bits = crate::config::net_prefix().min(32) as usize;
    let whole = bits / 8;
    let rest = bits % 8;
    for i in 0..whole.min(4) {
        if ip[i] != own[i] {
            return false;
        }
    }
    if rest > 0 && whole < 4 {
        let mask = 0xFFu8 << (8 - rest);
        if ip[whole] & mask != own[whole] & mask {
            return false;
        }
    }
    true
}

/// Кто владеет mac для ip: сам ip в нашей сети либо шлюз.
fn arp_next_hop(ip: &[u8; 4]) -> [u8; 4] {
    if in_local_net(ip) {
        *ip
    } else {
        crate::config::net_gateway()
    }
}

/// Свежая запись кэша для ip (0 = записи нет).
fn arp_lookup(ip: &[u8; 4]) -> [u8; 6] {
    let now = crate::scheduler::ticks();
    let ttl = crate::config::net_arp_ttl();
    crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| {
        let arp = ARP.get(g);
        for i in 0..ARP_SLOTS {
            if arp.ip[i] == *ip && now.saturating_sub(arp.tick[i]) < ttl {
                return arp.mac[i];
            }
        }
        [0; 6]
    })
}

/// Запомнить развязку из ARP-ответа (перезаписывая слот с тем же ip).
fn arp_learn(ip: &[u8; 4], mac: &[u8; 6]) {
    let now = crate::scheduler::ticks();
    let ttl = crate::config::net_arp_ttl();
    crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| {
        let arp = ARP.get(g);
        for i in 0..ARP_SLOTS {
            if arp.ip[i] == *ip && now.saturating_sub(arp.tick[i]) < ttl {
                arp.mac[i].copy_from_slice(mac);
                arp.tick[i] = now;
                return;
            }
        }
        for i in 0..ARP_SLOTS {
            if arp.ip[i] != [0; 4] && now.saturating_sub(arp.tick[i]) < ttl {
                continue; // занята живая запись — вытесняем только устаревшую
            }
            arp.ip[i].copy_from_slice(ip);
            arp.mac[i].copy_from_slice(mac);
            arp.tick[i] = now;
            return;
        }
        // Кэш полон живых записей: затираем самую старую.
        let mut oldest = 0;
        for i in 1..ARP_SLOTS {
            if arp.tick[i] < arp.tick[oldest] {
                oldest = i;
            }
        }
        arp.ip[oldest].copy_from_slice(ip);
        arp.mac[oldest].copy_from_slice(mac);
        arp.tick[oldest] = now;
    });
}

/// Развязка для ip: из кэша либо ARP-запрос и ожидание ответа.
fn arp_resolve(ip: &[u8; 4], timeout: u64) -> Option<[u8; 6]> {
    let mac = arp_lookup(ip);
    if mac != [0; 6] {
        return Some(mac);
    }
    if !arp_request(ip) {
        return None;
    }
    let deadline = crate::scheduler::ticks() + timeout;
    while crate::scheduler::ticks() < deadline {
        rx_poll();
        let mac = arp_lookup(ip);
        if mac != [0; 6] {
            return Some(mac);
        }
        crate::scheduler::sleep_until(crate::scheduler::ticks() + 1);
    }
    None
}

// ─── TCP-клиент: единственное активное соединение ───────────────────────────
/// Коды результатов ABI (см. tcp_connect/tcp_recv).
pub const NET_EAGAIN: i32 = -2; // ещё идёт рукопожатие / данных пока нет
pub const NET_EOF: i32 = -1; // конец данных (FIN получен, всё прочитано)
pub const NET_ERR: i32 = -3; // фатальная ошибка (нет карты/RST/не установлено)

/// Буфер принятых данных. Реальные страницы (example.com ~1 КБ, iana.org —
/// десятки КБ) не влезали в прежние 16 КиБ: переполнение молча обрезало хвост
/// документа. 96 КиБ — с запасом на типичную HTML-страницу целиком.
/// 4 c на ARP+SYN-фазу рукопожатия задаётся ключом net.tcp_handshake_timeout.
pub const MAX_SOCKETS: usize = 16;

#[derive(Clone, Copy, PartialEq)]
pub enum SocketState {
    Free,
    ArpPending,
    SynSent,
    Established,
    Closing,
    Closed,
    Error,
}

const RX_CAP_PER_SOCKET: usize = 98304; // как у TCP_RX_CAP, но на сокет

struct Socket {
    state: SocketState,
    dst_ip: [u8; 4],
    dst_mac: [u8; 6],
    dst_port: u16,
    src_port: u16,
    seq_send: u32,
    seq_recv: u32,
    isn: u32,
    start_tick: u64,
    rx: alloc::vec::Vec<u8>,
    rx_len: usize,
    rx_read: usize,
    fin_received: bool,
    rst_received: bool,
    owner_pid: usize,
}

impl Socket {
    fn new() -> Socket {
        Socket {
            state: SocketState::Free,
            dst_ip: [0; 4],
            dst_mac: [0; 6],
            dst_port: 0,
            src_port: 0,
            seq_send: 0,
            seq_recv: 0,
            isn: 0,
            start_tick: 0,
            rx: alloc::vec![0u8; RX_CAP_PER_SOCKET],
            rx_len: 0,
            rx_read: 0,
            fin_received: false,
            rst_received: false,
            owner_pid: crate::scheduler::current_pid(),
        }
    }
}

static SOCKETS: Cell<[Option<Socket>; MAX_SOCKETS], crate::sync::NetLock> = Cell::new([
    None, None, None, None,
    None, None, None, None,
    None, None, None, None,
    None, None, None, None,
]);

pub type SocketId = usize;

fn with_socket<R>(id: SocketId, f: impl FnOnce(&Socket) -> R) -> Option<R> {
    if id >= MAX_SOCKETS {
        return None;
    }
    crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| {
        let sockets = SOCKETS.get(g);
        sockets[id].as_ref().map(f)
    })
}

fn with_socket_mut<R>(id: SocketId, f: impl FnOnce(&mut Socket) -> R) -> Option<R> {
    if id >= MAX_SOCKETS {
        return None;
    }
    crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| {
        let sockets = SOCKETS.get(g);
        sockets[id].as_mut().map(f)
    })
}

fn alloc_socket() -> Option<SocketId> {
    // Буфер сокета (96 КиБ) выделяем до IRQ-лока: под NetLock аллокации
    // из кучи запрещены.
    let mut fresh = Some(Socket::new());
    let slot = crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| {
        let sockets = SOCKETS.get(g);
        for i in 0..MAX_SOCKETS {
            if sockets[i].is_none() {
                sockets[i] = fresh.take();
                return Some(i);
            }
        }
        None
    });
    if slot.is_none() {
        drop(fresh);
    }
    slot
}

fn free_socket(id: SocketId) {
    let old = crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| {
        if id < MAX_SOCKETS {
            SOCKETS.get(g)[id].take()
        } else {
            None
        }
    });
    drop(old);
}

// ─── Доступ к портам чипа ───────────────────────────────────────────────────
fn io_base() -> u16 {
    IO_BASE.load(Ordering::Relaxed)
}
unsafe fn inb(reg: u16) -> u8 {
    Port::<u8>::new(io_base() + reg).read()
}
unsafe fn inw(reg: u16) -> u16 {
    Port::<u16>::new(io_base() + reg).read()
}
unsafe fn inl(reg: u16) -> u32 {
    Port::<u32>::new(io_base() + reg).read()
}
unsafe fn outb(reg: u16, val: u8) {
    Port::<u8>::new(io_base() + reg).write(val);
}
unsafe fn outw(reg: u16, val: u16) {
    Port::<u16>::new(io_base() + reg).write(val);
}
unsafe fn outl(reg: u16, val: u32) {
    Port::<u32>::new(io_base() + reg).write(val);
}

/// Сбрасывает строки кэша в память: публикует TX-буфер перед «DMA-чтением»
/// эмулятора и инвалидирует RX-кольцо перед чтением данных, записанных QEMU
/// (под KVM запись эмулятора в guest-RAM не трогает кэш vCPU).
fn clflush_range(addr: usize, len: usize) {
    let mut a = addr;
    let end = addr.wrapping_add(len);
    while a < end {
        unsafe {
            core::arch::asm!("clflush [{}]", in(reg) a, options(nostack, preserves_flags));
        }
        a += 64;
    }
}

/// RFC 1071: ones-complement контрольная сумма (IP/ICMP).
fn checksum(data: &[u8]) -> u16 {
    let mut sum: u32 = 0;
    let mut i = 0;
    while i + 1 < data.len() {
        sum += u16::from_be_bytes([data[i], data[i + 1]]) as u32;
        i += 2;
    }
    if i < data.len() {
        sum += (data[i] as u32) << 8;
    }
    while sum >> 16 != 0 {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    !(sum as u16)
}

/// Ищет rtl8139 на PCI (vendor 0x10EC / device 0x8139) и настраивает чип.
/// Повторные вызовы — no-op; если карты нет (или BAR0 не I/O) — false.
pub fn init() -> bool {
    if !crate::config::net_enabled() {
        return false;
    }
    crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| unsafe {
        if INITIALIZED.load(Ordering::Acquire) {
            return io_base() != 0;
        }
        let Some(dev) = crate::pci::find_device(0x10EC, 0x8139) else {
            return false;
        };
        if dev.bar0 & 1 == 0 {
            return false; // BAR0 — не I/O space, этот драйвер такое не берёт
        }
        // Bus master обязателен: QEMU 11.x проводит PCI DMA (и TX, и RX) через
        // пер-устройственное адресное пространство, чей алиас на системную
        // память включается ТОЛЬКО битом 2 (PCI_COMMAND_MASTER) в COMMAND.
        // Без него все DMA-чтения возвращают MEMTX_DECODE_ERROR, и кадры
        // уходят нулями. Ставим I/O | Memory | BusMaster (0x07).
        let cmd = crate::pci::read_u16(dev.bus, dev.slot, dev.func, 0x04);
        crate::pci::write_u16(dev.bus, dev.slot, dev.func, 0x04, cmd | 0x0007);
        IO_BASE.store((dev.bar0 & 0xFFFC) as u16, Ordering::Release);
        let mut mac = [0u8; 6];
        for i in 0..6 {
            mac[i] = inb(REG_IDR0 + i as u16);
        }
        let _ = MAC.init(mac);
        let st = NET_TX.get(g);
        st.rx_cur = 0;
        rtl_hw_init(st);
        INITIALIZED.store(true, Ordering::Release);
        true
    })
}

/// MAC-адрес карты (6 байт) или `None`, если rtl8139 не найдена.
/// Для sysinfo/fetch: без этого программа ring 3 не может узнать даже то,
/// что сетевой драйвер вообще поднялся.
pub fn mac() -> Option<[u8; 6]> {
    if ready() {
        MAC.get_ref().copied()
    } else {
        None
    }
}

/// Драйвер поднялся и карта на конфигурации rtl8139.
pub fn ready() -> bool {
    INITIALIZED.load(Ordering::Acquire) && io_base() != 0
}

/// Последовательность конфигурации чипа (выверена по hw/net/rtl8139.c).
unsafe fn rtl_hw_init(st: &mut NetTx) {
    // 1) Аппаратный сброс.
    outb(REG_CHIP_CMD, CMD_RESET);
    let mut spins = 0;
    while (inb(REG_CHIP_CMD) & CMD_RESET) != 0 && spins < 1000 {
        spins += 1;
    }

    // 2) Кольцо RX: физический адрес буфера.
    st.rx_cur = 0;
    let rx_phys = (st.rx_ring.0.as_ptr() as u64 - PHYS_MEM_OFFSET) as u32;
    outl(REG_RBSTART, rx_phys);

    // 3) Приём: свой unicast + broadcast + multicast, кольцо 8 КиБ.
    outl(
        REG_RX_CONFIG,
        RCR_ACCEPT_MY_PHYS | RCR_ACCEPT_BROADCAST | RCR_ACCEPT_MULTICAST,
    );

    // 4) CAPR «off by 16»: пишем -16, чтобы внутренний указатель стал 0 и
    //    совпал с позицией записи чипа (avail == 0 = кольцо пусто).
    outw(REG_CAPR, 0xFFF0);

    // 5) Прерывания не используем (polled): маска 0, статус сброшен.
    outw(REG_ISR, 0xFFFF);
    outw(REG_IMR, 0x0000);

    // 6) Включить приём и передачу.
    outb(REG_CHIP_CMD, CMD_RX_ENB | CMD_TX_ENB);
}

/// Собирает Ethernet-кадр в `st.tx_buf`: dst MAC + наш MAC + ethertype + payload.
/// Возвращает длину кадра. Кадр НЕ паддится до минимума Ethernet: emulated
/// slirp считает длину TCP-данных по длине кадра (а не по полю IP total-length),
/// и байты паддинга читаются ему как «данные» потоков (они двигают rcv_nxt и
/// приводят к отбрасыванию настоящих данных как out-of-order).
unsafe fn build_eth(st: &mut NetTx, dst: &[u8; 6], ethertype: u16, payload: &[u8]) -> usize {
    let n = payload.len() + 14;
    let mac = our_mac();
    st.tx_buf[..6].copy_from_slice(dst);
    st.tx_buf[6..12].copy_from_slice(&mac);
    st.tx_buf[12..14].copy_from_slice(&ethertype.to_be_bytes());
    st.tx_buf[14..n].copy_from_slice(payload);
    n
}

/// Готовит кадр `st.tx_buf[..len]` к передаче через «текущий» дескриптор.
/// QEMU (в отличие от железа) передаёт ТОЛЬКО `currTxDesc` и после удачной
/// передачи переходит к следующему дескриптору — поэтому драйвер ведёт свой
/// счётчик и пишет в свой TSAD. Возвращает номер дескриптора.
unsafe fn tx_submit(st: &mut NetTx, mut len: usize) -> Option<u32> {
    // Ethernet требует кадр длиной НЕ МЕНЕЕ 60 байт (без FCS); короткие
    // добиваются нулями. Без этого первая половина TLS-записи (5 байт:
    // заголовок 16 03 03 00 c4) даёт кадр 14+20+20+5 = 59 байт, и QEMU/slirp
    // такой кадр доставляет не целиком: у сервера пропадал первый байт
    // ClientHello, и он отвечал alert вместо ServerHello.
    if len < 60 {
        let n = core::cmp::min(60, st.tx_buf.len());
        let mut i = len;
        while i < n {
            st.tx_buf[i] = 0;
            i += 1;
        }
        len = n;
    }
    // Публикуем данные в гостевой памяти перед «DMA-чтением» эмулятора.
    let buf = st.tx_buf.as_ptr();
    clflush_range(buf as usize, len);
    let desc = st.next_tx_desc % 4;
    let phys = (buf as u64 - PHYS_MEM_OFFSET) as u32;
    // TxAddr-регистр для этого дескриптора.
    outl(REG_TX_ADDR0 + 4 * desc as u16, phys);
    // Запись длины в свой TSAD — триггер передачи (QEMU передаёт синхронно).
    outl(REG_TX_STATUS0 + 4 * desc as u16, len as u32);
    Some(desc)
}

/// Сериализует отправителей: спящий лок вместо KERNEL_LOCK, чтобы ожидание
/// железа шло с включёнными прерываниями и не жгло CPU.
static TX_LOCK: crate::scheduler::TaskLock =
    crate::scheduler::TaskLock::named(5, crate::scheduler::task_rank::NET_TX, "net_tx");

/// Забирает TX_LOCK у остановленной задачи (kill/reap/pause).
pub unsafe fn reclaim_lock(pid: usize) -> bool {
    TX_LOCK.reclaim_quiesced(pid)
}

/// Собирает и отправляет один Ethernet-кадр, не отпуская TX-буфер.
fn send_frame(dst: &[u8; 6], ethertype: u16, payload: &[u8]) -> bool {
    let _tx = TX_LOCK.acquire();
    let Some(desc) = crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| unsafe {
        let st = NET_TX.get(g);
        let len = build_eth(st, dst, ethertype, payload);
        tx_submit(st, len)
    }) else {
        return false;
    };
    let status = REG_TX_STATUS0 + 4 * desc as u16;
    let mut w = crate::halt::Wait::new(1000, 1_000_000);
    while unsafe { inl(status) } & TX_HOST_OWNS == 0 {
        if w.expired() {
            return false;
        }
        w.step();
    }
    let ts = unsafe { inl(status) };
    if (ts & TX_STAT_OK) == 0 {
        return false;
    }
    crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| NET_TX.get(g).next_tx_desc += 1);
    true
}

/// ARP-запрос «кто имеет target_ip?» (broadcast).
fn arp_request(target_ip: &[u8; 4]) -> bool {
    let mut pkt = [0u8; 28];
    pkt[0..2].copy_from_slice(&1u16.to_be_bytes()); // htype = Ethernet
    pkt[2..4].copy_from_slice(&0x0800u16.to_be_bytes()); // ptype = IPv4
    pkt[4] = 6; // hlen
    pkt[5] = 4; // plen
    pkt[6..8].copy_from_slice(&1u16.to_be_bytes()); // oper = request
    pkt[8..14].copy_from_slice(&our_mac());
    pkt[14..18].copy_from_slice(&own_ip());
    pkt[24..28].copy_from_slice(target_ip);
    send_frame(&[0xFF; 6], 0x0806, &pkt)
}

/// ICMP echo-request на target_mac / target_ip.
fn icmp_echo(target_mac: &[u8; 6], target_ip: &[u8; 4]) -> bool {
    // ICMP: type=8, code=0, checksum, id, seq, payload 4 байта
    let mut icmp = [0u8; 12];
    icmp[0] = 8; // echo request
    icmp[4..6].copy_from_slice(&ICMP_ID.to_be_bytes());
    icmp[6..8].copy_from_slice(&ICMP_SEQ.to_be_bytes());
    icmp[8..12].copy_from_slice(&[0x56, 0x49, 0x54, 0x41]); // "VITA"
    let icmp_sum = checksum(&icmp).to_be_bytes();
    icmp[2..4].copy_from_slice(&icmp_sum);

    // IPv4: 45 00 len id 00 00 40 01 cksum src dst
    let mut ip = [0u8; 20];
    ip[0] = 0x45;
    ip[2..4].copy_from_slice(&(20u16 + icmp.len() as u16).to_be_bytes());
    ip[4..6].copy_from_slice(&0x0001u16.to_be_bytes()); // id
    ip[8] = 64; // TTL
    ip[9] = 1; // ICMP
    ip[12..16].copy_from_slice(&own_ip());
    ip[16..20].copy_from_slice(target_ip);
    let ip_sum = checksum(&ip).to_be_bytes();
    ip[10..12].copy_from_slice(&ip_sum);

    let mut payload = [0u8; 20 + 12];
    payload[..20].copy_from_slice(&ip);
    payload[20..].copy_from_slice(&icmp);
    send_frame(target_mac, 0x0800, &payload)
}

/// Опрашивает кольцо RX, диспетчеризует новые кадры. Возвращает их число.
fn rx_poll() -> u32 {
    let mut count = 0;
    loop {
        let next = crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| unsafe {
            let st = NET_TX.get(g);
            // Позицию записи чипа перечитываем НА КАЖДОЙ итерации, а не один
            // раз: запись в CAPR вызывает в QEMU `qemu_flush_queued_packets()`,
            // и чип дописывает в кольцо прямо посреди нашего обхода. Со снятым
            // однажды значением мы уезжали за реальную границу и читали остатки
            // прошлой «революции» кольца.
            // CBR (RxBufAddr) НЕ «off by 16» — это позиция записи чипа.
            let cbr = inw(REG_CBR) as usize;
            let new = (cbr as isize - st.rx_cur as isize).rem_euclid(RX_RING_SIZE as isize) as usize;
            if new == 0 {
                return None; // свежих пакетов больше нет
            }
            // Инвалидируем кэш кольца: данные писал эмулятор (DMA).
            clflush_range(st.rx_ring.0.as_ptr() as usize, RX_RING_SIZE + 16);

            let off = st.rx_cur;
            let hdr = u32::from_le_bytes(st.rx_ring.0[off..off + 4].try_into().unwrap());
            let size_field = ((hdr >> 16) & 0x3FFF) as usize;
            // Дескриптор без флага «готов», битая длина или кадр длиннее
            // оставшегося места — рассинхронизация с чипом. Раньше здесь был
            // `break` без продвижения RX_CUR, и это убивало сеть НАВСЕГДА:
            // RxBufPtr уезжал вперёд RxBufAddr, `rtl8139_can_receive()` возвращал
            // `avail < 1514` → false навсегда, кольцо больше не принимало пакетов
            // («cannot resolve host» на втором и всех следующих запусках).
            // Лечение: прыгаем указателем чтения на позицию записи чипа.
            if (hdr & RX_STATUS_OK) == 0
                || !(4..=2048).contains(&size_field)
                || size_field + 4 > new
            {
                st.rx_cur = cbr;
                outw(REG_CAPR, (st.rx_cur as u16).wrapping_sub(16));
                return None;
            }
            let payload_len = size_field - 4; // минус CRC, который доливает чип
            let mut frame = [0u8; 2048];
            let mut len = 0usize;
            if off + 4 + payload_len <= RX_RING_SIZE {
                frame[..payload_len].copy_from_slice(&st.rx_ring.0[off + 4..off + 4 + payload_len]);
                len = payload_len;
            } else {
                // Кадр перенесён через конец кольца: чип записал голову в хвост
                // кольца, а остаток — с нуля, но в дескрипторе указана полная
                // длина (см. rtl8139_write_buffer в hw/net/rtl8139.c). Собираем
                // кадр из двух кусков, иначе в стек уйдёт мусор.
                let head = RX_RING_SIZE - (off + 4);
                let tail = payload_len - head;
                if payload_len <= st.rx_frame.len() && tail <= RX_RING_SIZE {
                    frame[..head].copy_from_slice(&st.rx_ring.0[off + 4..off + 4 + head]);
                    frame[head..payload_len].copy_from_slice(&st.rx_ring.0[..tail]);
                    len = payload_len;
                }
            }
            // Чип выравнивает указатель записи по 4 и приводит по модулю кольца.
            // Занимает кадр 4 (заголовок) + size_field (данные с CRC).
            st.rx_cur = (off + 4 + size_field + 3) & !3;
            st.rx_cur %= RX_RING_SIZE;
            // CAPR «off by 16»: внутренний указатель чипа = RX_CUR.
            outw(REG_CAPR, (st.rx_cur as u16).wrapping_sub(16));
            Some((frame, len))
        });
        let Some((frame, len)) = next else {
            break;
        };
        handle_frame(&frame[..len]);
        count += 1;
        if count > 64 {
            break;
        }
    }
    count
}

/// Фоновая задача сетевого приёма: разбирает входящие пакеты, даже если
/// приложение не вызывает сетевые сисколы (TCP ACK, ARP, DNS-ответы).
/// shortcut: опрос раз в 2 тика; потолок — задержка ~2 мс и лишние
/// пробуждения, следующий шаг — IRQ от rtl8139 + waitqueue сокетов.
pub fn run() {
    if !init() {
        return;
    }
    loop {
        rx_poll();
        crate::scheduler::sleep_until(crate::scheduler::ticks() + 2);
    }
}

/// Разбирает Ethernet-кадр и диспетчеризует по ethertype.
fn handle_frame(frame: &[u8]) {
    if frame.len() < 14 {
        return;
    }
    let etype = u16::from_be_bytes([frame[12], frame[13]]);
    match etype {
        0x0806 => handle_arp(&frame[14..]),
        0x0800 => handle_ipv4(&frame[14..]),
        _ => {}
    }
}

/// ARP-ответ: фиксируем MAC отправителя (sha) цели.
fn handle_arp(pkt: &[u8]) {
    unsafe {
        if pkt.len() < 28 {
            return;
        }
        let oper = u16::from_be_bytes([pkt[6], pkt[7]]);
        if oper != 2 {
            return; // не reply
        }
        // Отвечают именно на наш запрос: tha == наш MAC, tpa == наш IP.
        if pkt[18..24] != our_mac() {
            return;
        }
        if pkt[24..28] != own_ip() {
            return;
        }
        // sha отправителя — его MAC, spa (14..18) — его IP. 18..24 — это tha
        // (наш MAC), туда IP отправителя не лежит.
        let spa: [u8; 4] = pkt[14..18].try_into().unwrap();
        let sha: [u8; 6] = pkt[8..14].try_into().unwrap();
        arp_learn(&spa, &sha);
    }
}

/// IPv4: ICMP echo-reply нам навстречу или TCP для активного соединения.
fn handle_ipv4(pkt: &[u8]) {
    unsafe {
        if pkt.len() < 20 {
            return;
        }
        if pkt[0] >> 4 != 4 {
            return;
        }
        let ihl = (pkt[0] & 0x0F) as usize * 4;
        if pkt.len() < ihl + 8 {
            return;
        }
        if pkt[16..20] != own_ip() {
            return; // не нам
        }
        // Режем «хвост» кадра по длине IP-датаграммы из заголовка: короткие
        // кадры (< 60 байт) Ethernet дополняет паддингом до минимума, и этот
        // паддинг не должен читаться как данные TCP/ICMP (иначе каждый чистый
        // ACK пира «отдаёт» нам 6 фантомных байт).
        let iplen = u16::from_be_bytes([pkt[2], pkt[3]]) as usize;
        if iplen < ihl + 8 {
            return;
        }
        let pkt = if iplen < pkt.len() { &pkt[..iplen] } else { pkt };
        if pkt[9] == 1 {
            let icmp = &pkt[ihl..];
            if icmp[0] != 0 {
                return; // не echo-reply
            }
            if icmp[4..6] != ICMP_ID.to_be_bytes() {
                return;
            }
            crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| {
                ICMP_SRC.get(g).copy_from_slice(&pkt[12..16]);
            });
            GOT_ICMP.store(true, Ordering::Release);
        } else if pkt[9] == 6 {
            handle_tcp(pkt, ihl);
        } else if pkt[9] == 17 {
            handle_udp(pkt, ihl);
        }
    }
}

/// UDP к нашему DNS-порту: сохраняем датаграмму для резолвера.
fn handle_udp(pkt: &[u8], ihl: usize) {
    unsafe {
        if pkt.len() < ihl + 8 {
            return;
        }
        let udp = &pkt[ihl..];
        let sport = u16::from_be_bytes([udp[0], udp[1]]);
        let dport = u16::from_be_bytes([udp[2], udp[3]]);
        let ulen = u16::from_be_bytes([udp[4], udp[5]]) as usize;
        if dport != DNS_SRC_PORT || sport != DNS_PORT {
            return; // не наш DNS-обмен
        }
        let data = &udp[8..ulen.min(udp.len())];
        let n = data.len().min(DNS_RX_CAP);
        crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| {
            let dns = DNS.get(g);
            dns.reply[..n].copy_from_slice(&data[..n]);
            dns.len = n;
        });
    }
}

// ─── TCP: сборка/отправка сегментов и разбор входящих ───────────────────────

/// Собирает и отправляет Ethernet+IPv4+TCP-сегмент (data — в `body`, которое
/// кладётся сразу после TCP-заголовка: для SYN это опции, для данных —
/// payload). `data_off` — длина TCP-заголовка в 4-байтовых словах
/// (SYN c MSS = 6, обычные сегменты = 5).
unsafe fn tcp_seg_for(s: &Socket, flags: u8, data_off: u8, seq: u32, ack: u32, body: &[u8]) -> bool {
    let hdr = (data_off as usize) * 4;
    let tcp_len = hdr + body.len();
    if tcp_len > 1400 {
        return false;
    }
    let mut seg = [0u8; 1400];
    seg[0..2].copy_from_slice(&s.src_port.to_be_bytes());
    seg[2..4].copy_from_slice(&s.dst_port.to_be_bytes());
    seg[4..8].copy_from_slice(&seq.to_be_bytes());
    seg[8..12].copy_from_slice(&ack.to_be_bytes());
    seg[12] = data_off << 4;
    seg[13] = flags;
    // Окно = реально свободное место в приёмном буфере. При нулевом окне пир
    // приостанавливает передачу, пока приложение не прочитает данные и не
    // пришлёт ACK с обновлённым окном (см. tcp_recv).
    let free = RX_CAP_PER_SOCKET.saturating_sub(s.rx_len);
    let win = free.min(0xFFFF) as u16;
    seg[14..16].copy_from_slice(&win.to_be_bytes()); // window
    // checksum (16..18) и urgent (18..20) остаются нулевыми до подсчёта.
    // Опции живут ВНУТРИ TCP-заголовка (hdr = 4*data_off). Для SYN c MSS
    // (data_off == 6) пишем опцию в seg[20..24]; иначе заголовок 20 байт.
    if data_off == 6 {
        seg[20..24].copy_from_slice(&[2, 4, 0x05, 0xB4]); // MSS 1460
    }
    seg[hdr..tcp_len].copy_from_slice(body);

    // TCP checksum: псевдозаголовок (src, dst, 0, 6, tcp_len) + сегмент.
    let mut c = [0u8; 12 + 1400];
    c[0..4].copy_from_slice(&own_ip());
    c[4..8].copy_from_slice(&s.dst_ip);
    c[8] = 0;
    c[9] = 6;
    c[10..12].copy_from_slice(&(tcp_len as u16).to_be_bytes());
    c[12..12 + tcp_len].copy_from_slice(&seg[..tcp_len]);
    let sum = checksum(&c[..12 + tcp_len]);
    seg[16..18].copy_from_slice(&sum.to_be_bytes());

    // IPv4-заголовок.
    let mut ip = [0u8; 20];
    ip[0] = 0x45;
    ip[2..4].copy_from_slice(&(20u16 + tcp_len as u16).to_be_bytes());
    ip[4..6].copy_from_slice(&0x0002u16.to_be_bytes()); // id
    ip[8] = 64; // TTL
    ip[9] = 6; // TCP
    ip[12..16].copy_from_slice(&own_ip());
    ip[16..20].copy_from_slice(&s.dst_ip);
    let ip_sum = checksum(&ip);
    ip[10..12].copy_from_slice(&ip_sum.to_be_bytes());

    let mut frame = [0u8; 1420];
    frame[..20].copy_from_slice(&ip);
    frame[20..20 + tcp_len].copy_from_slice(&seg[..tcp_len]);
    send_frame(&s.dst_mac, 0x0800, &frame[..20 + tcp_len])
}

/// Шлёт SYN с опцией MSS 1460 внутри TCP-заголовка (seq = socket.isn).
unsafe fn send_syn_for(sid: SocketId) {
    with_socket_mut(sid, |s| {
        let _ = tcp_seg_for(&*s, 0x02, 6, s.isn, 0, &[]);
        // SYN занимает один номер последовательности: следующий сегмент
        // обязан идти с isn+1. Без этого пир считал первый байт данных
        // повтором байта SYN и отбрасывал РОВНО ЕГО — TLS-клиент терял
        // первый байт ClientHello (тип записи 0x16), и сервер отвечал
        // alert вместо ServerHello.
        s.seq_send = s.isn.wrapping_add(1);
    });
}

/// Разбор входящего TCP-сегмента: по четвёрке (src_ip,src_port,dst_port)
/// находим сокет-владельца и обрабатываем сегмент в его контексте.
fn handle_tcp(pkt: &[u8], ihl: usize) {
    unsafe {
        if pkt.len() < ihl + 20 {
            return;
        }
        let seg = &pkt[ihl..];
        if seg.len() < 20 {
            return;
        }
        let src_port = u16::from_be_bytes([seg[0], seg[1]]);
        let dst_port = u16::from_be_bytes([seg[2], seg[3]]);
        let src_ip: [u8; 4] = match pkt.get(12..16).and_then(|b| b.try_into().ok()) {
            Some(v) => v,
            None => return,
        };

        // Точный поиск: сегмент должен ссылаться на один из живых сокетов.
        let mut target: Option<SocketId> = None;
        crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| {
            let sockets = SOCKETS.get(g);
            for i in 0..MAX_SOCKETS {
                if let Some(s) = sockets[i].as_ref() {
                    if s.dst_ip == src_ip && s.dst_port == src_port && s.src_port == dst_port
                        && s.state != SocketState::Free && s.state != SocketState::Error
                    {
                        target = Some(i);
                        return;
                    }
                }
            }
        });
        let Some(sid) = target else {
            return; // не наш поток
        };
        process_tcp_segment(sid, seg);
    }
}

/// Обработка входящего сегмента для конкретного сокета. Принимаем строго
/// in-order данные (выброс дубликатов/пропусков заставляет пира ретрамитить),
/// ACKим всё принятое; FIN закрывает поток (EOF для приложения).
fn process_tcp_segment(sid: SocketId, seg: &[u8]) {
    with_socket_mut(sid, |s| {
        if s.state == SocketState::Free || s.state == SocketState::Error {
            return;
        }
        if seg.len() < 20 {
            return;
        }
        let seq = u32::from_be_bytes([seg[4], seg[5], seg[6], seg[7]]);
        let ack = u32::from_be_bytes([seg[8], seg[9], seg[10], seg[11]]);
        let off = ((seg[12] >> 4) as usize) * 4;
        if off < 20 || off > seg.len() {
            return;
        }
        let flags = seg[13];
        let syn = flags & 0x02 != 0;
        let ackf = flags & 0x10 != 0;
        let fin = flags & 0x01 != 0;
        let rst = flags & 0x04 != 0;
        let payload = &seg[off..];

        if rst {
            s.state = SocketState::Error;
            s.rst_received = true;
            return;
        }
        // SYN+ACK на наш SYN: их ack обязан быть ISN+1.
        if syn && s.state == SocketState::SynSent {
            if ackf && ack == s.isn.wrapping_add(1) {
                s.seq_recv = seq.wrapping_add(1);
                s.state = SocketState::Established;
                unsafe { let _ = tcp_seg_for(&*s, 0x10, 5, s.seq_send, s.seq_recv, &[]); } // ACK
            }
            return; // SYN-сегменты данных не несут
        }
        if s.state != SocketState::Established {
            return;
        }

        // Данные строго по порядку. Раньше при переполнении буфера мы ACKили
        // весь сегмент, а данные молча выбрасывали — при больших загрузках
        // (больше 96 КиБ) это выглядело как «файл скачался, но короче». Теперь
        // ACK идёт ТОЛЬКО на реально принятые байты; если места нет вовсе,
        // сегмент не ACKится, и пир ретрамитит его, когда приложение прочитает
        // данные из сокета. Примитивный, но рабочий flow control.
        if !payload.is_empty() && seq == s.seq_recv {
            let space = RX_CAP_PER_SOCKET.saturating_sub(s.rx_len);
            if space > 0 {
                let n = payload.len().min(space);
                s.rx[s.rx_len..s.rx_len + n].copy_from_slice(&payload[..n]);
                s.rx_len += n;
                s.seq_recv = s.seq_recv.wrapping_add(n as u32);
                unsafe { let _ = tcp_seg_for(&*s, 0x10, 5, s.seq_send, s.seq_recv, &[]); } // ACK
            }
        }
        // FIN занимает собственный номер seq (после данных того же сегмента).
        if fin && seq.wrapping_add(payload.len() as u32) == s.seq_recv {
            s.seq_recv = s.seq_recv.wrapping_add(1);
            s.fin_received = true;
            s.state = SocketState::Closed;
            unsafe { let _ = tcp_seg_for(&*s, 0x10, 5, s.seq_send, s.seq_recv, &[]); } // ACK FIN
        }
    });
}

// ─── TCP: ABI-функции (вызываются из syscall.rs, не блокируют CPU) ──────────

/// Инициирует (или продвигает) соединение. Возвращает:
///   >= 0 — SocketId, соединение в процессе или установлено;
///   NET_ERR — фатальная ошибка, сокет не создан.
/// Клиентские программы потом опрашивают `tcp_state(sid)`, чтобы понять,
/// когда соединение станет Established.
pub fn tcp_connect(ip: &[u8; 4], port: u16) -> i32 {
    unsafe {
        if !init() {
            return NET_ERR;
        }

        // Ищем сокет в состоянии ArpPending/SynSent на тот же адрес/порт —
        // это «продолжение» того же вызова.
        let mut existing: Option<SocketId> = None;
        let mut to_free: Option<SocketId> = None;
        crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| {
            let sockets = SOCKETS.get(g);
            for i in 0..MAX_SOCKETS {
                if let Some(s) = sockets[i].as_ref() {
                    if s.dst_ip != *ip || s.dst_port != port {
                        continue;
                    }
                    if matches!(s.state, SocketState::ArpPending | SocketState::SynSent | SocketState::Established) {
                        existing = Some(i);
                        return;
                    }
                    if matches!(s.state, SocketState::Closed | SocketState::Error | SocketState::Closing) {
                        if to_free.is_none() {
                            to_free = Some(i);
                        }
                    }
                }
            }
        });
        if let Some(dead) = to_free {
            free_socket(dead);
        }

        let sid = match existing {
            Some(i) => i,
            None => {
                let Some(i) = alloc_socket() else { return NET_ERR; };
                with_socket_mut(i, |s| {
                    s.state = SocketState::ArpPending;
                    s.dst_ip = *ip;
                    s.dst_port = port;
                    s.start_tick = crate::scheduler::ticks();
                    s.src_port = 0xC000 + ((s.start_tick as u16) % 0x3FFF);
                    s.isn = (s.start_tick as u32).wrapping_mul(0x9E37_79B9) | 0x0001_0000;
                    s.seq_send = s.isn;
                });
                i
            }
        };

        let now = crate::scheduler::ticks();
        let state = with_socket(sid, |s| s.state).unwrap();
        match state {
            SocketState::ArpPending => {
                // Сначала продвигаем приём: возможно, ARP-ответ уже прилетел,
                // и handle_arp обновил таблицу (arp_lookup - только кеш).
                rx_poll();
                let hop = arp_next_hop(ip);
                let mac = arp_lookup(&hop);
                if mac != [0; 6] {
                    with_socket_mut(sid, |s| {
                        s.dst_mac = mac;
                        s.state = SocketState::SynSent;
                    });
                    send_syn_for(sid);
                } else if now
                    > with_socket(sid, |s| s.start_tick).unwrap() + 2 * crate::scheduler::TICKS_PER_SEC
                {
                    free_socket(sid);
                    return NET_ERR;
                } else if !arp_request(&hop) {
                    free_socket(sid);
                    return NET_ERR;
                }
            }
            SocketState::SynSent => {
                rx_poll();
                if now > with_socket(sid, |s| s.start_tick).unwrap()
                    + crate::config::net_tcp_handshake_timeout() {
                    free_socket(sid);
                    return NET_ERR;
                }
            }
            SocketState::Established => {}
            SocketState::Error | SocketState::Closed => {
                free_socket(sid);
                return NET_ERR;
            }
            _ => {}
        }
        sid as i32
    }
}

/// Возвращает текущее состояние сокета (None — не найден).
pub fn tcp_state(id: SocketId) -> Result<SocketState, ()> {
    with_socket(id, |s| s.state).ok_or(())
}

pub fn tcp_send(id: SocketId, data: &[u8]) -> i32 {
    let Some(state) = with_socket(id, |s| s.state) else {
        return NET_ERR;
    };
    if state != SocketState::Established {
        return NET_ERR;
    }
    if data.len() > 1400 {
        return NET_ERR;
    }
    let ok = with_socket_mut(id, |s| {
        let ok = unsafe { tcp_seg_for(&*s, 0x18, 5, s.seq_send, s.seq_recv, data) };
        if ok {
            s.seq_send = s.seq_send.wrapping_add(data.len() as u32);
        }
        ok
    })
    .unwrap_or(false);
    if ok {
        data.len() as i32
    } else {
        NET_ERR
    }
}

pub fn tcp_recv(id: SocketId, buf: &mut [u8]) -> i32 {
    rx_poll();
    let Some(state) = with_socket(id, |s| s.state) else {
        return NET_ERR;
    };
    match state {
        SocketState::Established => {}
        SocketState::Closed => {} // читаем что осталось
        SocketState::Error => return NET_ERR,
        _ => return NET_EAGAIN,
    }

    with_socket_mut(id, |s| {
        let avail = s.rx_len.saturating_sub(s.rx_read);
        if avail > 0 {
            let n = avail.min(buf.len());
            buf[..n].copy_from_slice(&s.rx[s.rx_read..s.rx_read + n]);
            s.rx_read += n;
            // Освобождаем место в буфере: без переноса данных окно осталось бы
            // нулевым навсегда и большая загрузка встала бы после первых 96 КиБ.
            if s.rx_read == s.rx_len {
                s.rx_read = 0;
                s.rx_len = 0;
            } else if s.rx_read >= RX_CAP_PER_SOCKET / 2 {
                let rem = s.rx_len - s.rx_read;
                s.rx.copy_within(s.rx_read..s.rx_len, 0);
                s.rx_read = 0;
                s.rx_len = rem;
            }
            // ACK с обновлённым окном: пир возобновляет передачу.
            unsafe { let _ = tcp_seg_for(&*s, 0x10, 5, s.seq_send, s.seq_recv, &[]); }
            n as i32
        } else if s.fin_received {
            NET_EOF
        } else {
            NET_EAGAIN
        }
    })
    .unwrap_or(NET_ERR)
}

pub fn tcp_close(id: SocketId) -> i32 {
    let state = with_socket(id, |s| s.state);
    if let Some(SocketState::Established) = state {
        with_socket_mut(id, |s| {
            let _ = unsafe { tcp_seg_for(&*s, 0x11, 5, s.seq_send, s.seq_recv, &[]) };
            s.seq_send = s.seq_send.wrapping_add(1);
        });
    }
    free_socket(id);
    0
}

/// Закрывает все сокеты, чьим владельцем является `pid`. Вызывается при
/// reap'е задачи: сокет не должен «протекать» между сменой хозяина.
pub fn close_sockets_of(pid: usize) {
    let mut dead: [Option<Socket>; MAX_SOCKETS] = core::array::from_fn(|_| None);
    crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| {
        let sockets = SOCKETS.get(g);
        for i in 0..MAX_SOCKETS {
            if let Some(s) = sockets[i].as_ref() {
                if s.owner_pid == pid {
                    dead[i] = sockets[i].take();
                }
            }
        }
    });
    drop(dead);
}

/// Полный сброс состояния сети: обрабатывает все сокеты как отключённые.
pub fn tcp_reset() {
    let mut dead: [Option<Socket>; MAX_SOCKETS] = core::array::from_fn(|_| None);
    crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| {
        let sockets = SOCKETS.get(g);
        for i in 0..MAX_SOCKETS {
            dead[i] = sockets[i].take();
        }
    });
    drop(dead);
}

/// «a.b.c.d» -> 4 байта.
pub fn parse_ip(s: &str) -> Option<[u8; 4]> {
    let mut octets = [0u8; 4];
    let mut idx = 0usize;
    for part in s.split('.') {
        if idx >= 4 {
            return None;
        }
        let v: u16 = part.parse().ok()?;
        if v > 255 {
            return None;
        }
        octets[idx] = v as u8;
        idx += 1;
    }
    if idx == 4 {
        Some(octets)
    } else {
        None
    }
}

/// «ping <a.b.c.d>»: ARP-резолв цели, затем ICMP echo. На каждом этапе ждём
/// до 2 c (2 * TICKS_PER_SEC), между опросами кольца отдаём CPU.
pub fn ping(writer: &mut crate::vga::Writer, addr: &str) {
    let Some(ip) = parse_ip(addr) else {
        writer.write_string("ping: bad address: ");
        writer.write_string(addr);
        writer.write_string("\n");
        return;
    };
    if !init() {
        writer.write_string("ping: no network card (rtl8139 not found)\n");
        return;
    }

    writer.write_string("ping ");
    writer.write_string(addr);
    writer.write_string("\n");

    let t0 = crate::scheduler::ticks();

    // Этап 1: ARP-развязка — из кэша либо запрос и ожидание ответа. Публичные
    // адреса идут через шлюз, ARP спрашиваем у него.
    let dst_mac = match unsafe { arp_resolve(&arp_next_hop(&ip), 2 * crate::scheduler::TICKS_PER_SEC) } {
        Some(m) => m,
        None => {
            writer.write_string("ping: ARP timeout for ");
            writer.write_string(addr);
            writer.write_string("\n");
            return;
        }
    };
    let mac_msg = alloc::format!(
        "  arp: {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}\n",
        dst_mac[0], dst_mac[1], dst_mac[2], dst_mac[3], dst_mac[4], dst_mac[5]
    );
    writer.write_string(&mac_msg);

    // Этап 2: ICMP echo-request и ожидание reply.
    GOT_ICMP.store(false, Ordering::Release);
    if !icmp_echo(&dst_mac, &ip) {
        writer.write_string("ping: transmit failed\n");
        return;
    }
    let deadline = crate::scheduler::ticks() + 2 * crate::scheduler::TICKS_PER_SEC;
    while crate::scheduler::ticks() < deadline {
        rx_poll();
        if GOT_ICMP.load(Ordering::Acquire) {
            break;
        }
        crate::scheduler::sleep_until(crate::scheduler::ticks() + 1);
    }
    if !GOT_ICMP.load(Ordering::Acquire) {
        writer.write_string("ping: no ICMP reply from ");
        writer.write_string(addr);
        writer.write_string("\n");
        return;
    }
    let src = crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| *ICMP_SRC.get(g));
    // Тики переводим в миллисекунды: при TICKS_PER_SEC=1000 сырое число тиков
    // для пользователя ничего не значит.
    let dt_ms = crate::scheduler::ticks().saturating_sub(t0) * 1000
        / crate::scheduler::TICKS_PER_SEC;
    let reply_msg = alloc::format!(
        "reply from {}.{}.{}.{} ({} ms)\n",
        src[0],
        src[1],
        src[2],
        src[3],
        dt_ms
    );
    writer.write_string(&reply_msg);
}

// ─── DNS-резолвер (UDP поверх того же rtl8139) ──────────────────────────────

const DNS_PORT: u16 = 53;
/// Порт источника: фиксированный, чтобы ответ демартизировать по нему.
const DNS_SRC_PORT: u16 = 0x3E00;
/// Ответ DNS помещается в один UDP-датаграммный буфер.
const DNS_RX_CAP: usize = 1024;
/// Максимум A-записей, которые разбираем из ответа (ёмкость массива).
const DNS_MAX_ANS: usize = 8;

#[derive(Clone, Copy)]
struct DnsAnswer {
    ip: [u8; 4],
    ttl: [u8; 4],
}

struct DnsState {
    reply: [u8; DNS_RX_CAP],
    len: usize,
    query_id: u16,
}

impl DnsState {
    const fn new() -> DnsState {
        DnsState {
            reply: [0; DNS_RX_CAP],
            len: 0,
            query_id: 0x4D53, // "MS"
        }
    }
}

static DNS: Cell<DnsState, crate::sync::NetLock> = Cell::new(DnsState::new());

/// UDP-датаграмма: Ethernet + IPv4 + UDP + полезная нагрузка.
fn udp_send(
    dst_mac: &[u8; 6],
    dst_ip: &[u8; 4],
    src_port: u16,
    dst_port: u16,
    payload: &[u8],
) -> bool {
    if payload.len() > 1400 {
        return false;
    }
    let udp_len = 8 + payload.len();

    // UDP-заголовок (checksum = 0 — для IPv4 это допустимо).
    let mut udp = [0u8; 1408];
    udp[0..2].copy_from_slice(&src_port.to_be_bytes());
    udp[2..4].copy_from_slice(&dst_port.to_be_bytes());
    udp[4..6].copy_from_slice(&(udp_len as u16).to_be_bytes());
    udp[6..8].copy_from_slice(&0u16.to_be_bytes());
    udp[8..8 + payload.len()].copy_from_slice(payload);

    // IPv4 (proto = 17 UDP).
    let mut ip = [0u8; 20];
    ip[0] = 0x45;
    ip[2..4].copy_from_slice(&(20u16 + udp_len as u16).to_be_bytes());
    ip[4..6].copy_from_slice(&0x0003u16.to_be_bytes()); // id
    ip[8] = 64; // TTL
    ip[9] = 17; // UDP
    ip[12..16].copy_from_slice(&own_ip());
    ip[16..20].copy_from_slice(dst_ip);
    let ip_sum = checksum(&ip).to_be_bytes();
    ip[10..12].copy_from_slice(&ip_sum);

    let mut frame = [0u8; 1428];
    frame[..20].copy_from_slice(&ip);
    frame[20..20 + udp_len].copy_from_slice(&udp[..udp_len]);
    send_frame(dst_mac, 0x0800, &frame[..20 + udp_len])
}

/// Собирает DNS-запрос A для `name` (без точечной формы): header + QNAME +
/// QTYPE=A + QCLASS=IN.
fn dns_build_query(name: &str, id: u16) -> alloc::vec::Vec<u8> {
    let mut q = alloc::vec::Vec::with_capacity(12 + name.len() + 8);
    q.extend_from_slice(&id.to_be_bytes()); // id
    q.extend_from_slice(&0x0100u16.to_be_bytes()); // flags: recursion desired
    q.extend_from_slice(&1u16.to_be_bytes()); // qdcount
    q.extend_from_slice(&0u16.to_be_bytes()); // ancount
    q.extend_from_slice(&0u16.to_be_bytes()); // nscount
    q.extend_from_slice(&0u16.to_be_bytes()); // arcount
    for label in name.split('.').filter(|s| !s.is_empty()) {
        let len = label.len().min(63);
        q.push(len as u8);
        q.extend_from_slice(&label.as_bytes()[..len]);
    }
    q.push(0); // терминатор QNAME
    q.extend_from_slice(&1u16.to_be_bytes()); // QTYPE = A
    q.extend_from_slice(&1u16.to_be_bytes()); // QCLASS = IN
    q
}

/// Разбирает A-записи из DNS-ответа. Возвращает число найденных записей.
fn dns_parse_answer(reply: &[u8], qid: u16, out: &mut [DnsAnswer]) -> usize {
    if reply.len() < 12 {
        return 0;
    }
    let rid = u16::from_be_bytes([reply[0], reply[1]]);
    if rid != qid {
        return 0; // не наш запрос
    }
    let rcode = reply[3] & 0x0F;
    if rcode != 0 {
        return 0; // NXDOMAIN/SERVFAIL/REFUSED
    }
    let qd = u16::from_be_bytes([reply[4], reply[5]]) as usize;
    let an = u16::from_be_bytes([reply[6], reply[7]]) as usize;

    // Пропускаем вопрос, чтобы встать на секцию ответов.
    let mut p = 12usize;
    for _ in 0..qd {
        // QNAME: последовательность меток до нулевого байта.
        while p < reply.len() && reply[p] != 0 {
            let l = reply[p] as usize;
            p += 1 + l;
        }
        p += 1; // нулевой терминатор
        p += 4; // QTYPE + QCLASS
        if p > reply.len() {
            return 0;
        }
    }

    let mut n = 0usize;
    for _ in 0..an {
        if p + 12 > reply.len() {
            break;
        }
        // Имя может быть сжатым (0xC0) — для A-записи нам важен только указатель,
        // чтобы пропустить его; сами IP лежат после.
        if reply[p] & 0xC0 == 0xC0 {
            p += 2;
        } else {
            while p < reply.len() && reply[p] != 0 {
                let l = reply[p] as usize;
                p += 1 + l;
            }
            p += 1;
        }
        if p + 10 > reply.len() {
            break;
        }
        let rtype = u16::from_be_bytes([reply[p], reply[p + 1]]);
        let _rclass = u16::from_be_bytes([reply[p + 2], reply[p + 3]]);
        let ttl = [
            reply[p + 4],
            reply[p + 5],
            reply[p + 6],
            reply[p + 7],
        ];
        let rdlen = u16::from_be_bytes([reply[p + 8], reply[p + 9]]) as usize;
        p += 10;
        if p + rdlen > reply.len() {
            break;
        }
        if rtype == 1 && rdlen == 4 && n < out.len() {
            out[n].ip.copy_from_slice(&reply[p..p + 4]);
            out[n].ttl = ttl;
            n += 1;
        }
        p += rdlen;
    }
    n
}

/// Резолвит `name` в набор A-адресов, записывая их в `out`. Возвращает их
/// количество либо 0 при ошибке/таймауте. Каждый вызов делает ARP + запрос.
pub fn dns_resolve(name: &str, out: &mut [[u8; 4]]) -> usize {
    if !init() || name.is_empty() || name.len() > 240 || out.is_empty() {
        return 0;
    }
    let mut answers = [DnsAnswer {
        ip: [0; 4],
        ttl: [0; 4],
    }; DNS_MAX_ANS];
    let dns_server = crate::config::net_dns();
    let max_ans = crate::config::net_dns_max_answers().min(DNS_MAX_ANS);

    // Этап 1: ARP-развязка с DNS-сервером (берётся из общего кэша).
    let dns_mac = match arp_resolve(&dns_server, 200) {
        Some(m) => m,
        None => return 0,
    };
    // Этап 2: отправляем запрос и ждём ответа с нашим ID. UDP не имеет
    // ретрасмитов — потерянная датаграмма молча ломала весь резолв, поэтому
    // повторяем запрос с новым ID (старый ответ отфильтруется по ID).
    for _ in 0..crate::config::net_dns_attempts() {
        let id = crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| {
            let dns = DNS.get(g);
            dns.query_id = dns.query_id.wrapping_add(1);
            dns.query_id
        });
        let q = dns_build_query(name, id);
        if !udp_send(&dns_mac, &dns_server, DNS_SRC_PORT, DNS_PORT, &q) {
            return 0;
        }
        crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| DNS.get(g).len = 0);
        let deadline = crate::scheduler::ticks() + crate::config::net_dns_timeout();
        while crate::scheduler::ticks() < deadline {
            rx_poll();
            if crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| DNS.get(g).len > 0) {
                break;
            }
            crate::scheduler::sleep_until(crate::scheduler::ticks() + 1);
        }
        let n = crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| {
            let dns = DNS.get(g);
            if dns.len == 0 {
                return 0;
            }
            let n = dns_parse_answer(&dns.reply[..dns.len], id, &mut answers[..max_ans]);
            n
        });
        if n > 0 {
            for i in 0..n.min(out.len()) {
                out[i] = answers[i].ip;
            }
            return n.min(out.len());
        }
        if crate::sync::locked_with_kind::<crate::sync::NetLock, _>(|g| DNS.get(g).len) == 0 {
            continue;
        }
        // Ответ пришёл, но A-записей нет (NXDOMAIN/прокси-пустышка):
        // повтор не поможет.
        return 0;
    }
    0
}
