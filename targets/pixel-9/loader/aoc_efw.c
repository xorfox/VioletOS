// The coprocessor's EFW transport, driven straight from the loader.
//
// The Bluetooth controller's HCI runs through the always-on coprocessor: the
// application processor's own UART and power pins are not in the path on this
// handset. The stock HAL speaks EFW over three character devices the AoC driver
// exposes - /dev/acd-chre_bt_offload_ctl, _data_tx and _data_rx - and each of
// those is a byte pipe onto one of the coprocessor's IPC services. This file
// does the same thing without the kernel: it finds the coprocessor's control
// block in the reserved DRAM, binds the three services, rings the mailbox, and
// speaks the framing.
//
// Sources:
//   google-modules/aoc_ipc/aoc_ipc_core_internal.h - the control block, the
//     service header and the memory-region layout,
//   google-modules/aoc_ipc/aoc_ipc_core.c - how a queue and a ring are written
//     and read, and how the indices advance,
//   google-modules/aoc/aoc_service_core.c and mailbox-wc.c - the service table
//     and the doorbell,
//   the stock HAL binary - the EFW framing: the 48-byte control messages, the
//     17-byte ApTxHdr, the 30-byte AocTxHdr and the payload selectors.
#include "radio_probe.h"

int probe_read32(uint64_t addr, uint32_t *out);
int probe_write32(uint64_t addr, uint32_t value);
void read_cpu_state(uint64_t out[10]);
void cache_flush(uint64_t addr, uint64_t bytes);
void cache_sync(uint64_t addr, uint64_t bytes);
uint64_t read_counter(void);
uint64_t stage_translate(uint64_t va);

// ---- the coprocessor's DRAM and its control block --------------------------
#define AOC_DRAM_BASE   0x94000000ul
#define AOC_DRAM_SIZE   0x3000000ul
// How far into the region to look for the control block. A trial's hold is
// short, and a read that faults is slow, so the first stage looks only at the
// front and a wider scan is a separate build.
#ifndef TOKAY_AOC_EFW_SCAN
#define TOKAY_AOC_EFW_SCAN (256ul << 10)
#endif
#define AOC_SCAN_BYTES  TOKAY_AOC_EFW_SCAN
#define AOC_MAGIC       0xA0C00A0Cul

#define AOC_CTRL_SERVICES        0x18u
#define AOC_CTRL_SERVICE_SIZE    0x1cu
#define AOC_CTRL_SERVICES_OFFSET 0x20u

// ---- a service header: a name, flags and two regions -----------------------
#define AOC_SVC_NAME    0x00u   // 32 bytes
#define AOC_SVC_FLAGS   0x20u
#define AOC_SVC_REGIONS 0x24u   // regions[0] is up (coprocessor -> AP), [1] is down
#define AOC_REGION_SIZE 0x1cu
#define AOC_REG_OFFSET  0x00u
#define AOC_REG_SIZE    0x04u
#define AOC_REG_SLOTS   0x08u
#define AOC_REG_TX      0x0cu
#define AOC_REG_RX      0x10u
#define AOC_REG_WP      0x14u
#define AOC_REG_RP      0x18u

#define AOC_UP   0u
#define AOC_DOWN 1u

// A service's flags say what its regions are: bits 16-18 are its type - 0 a
// queue of fixed slots, 1 a ring of bytes, 2 a buffer - and bit 24 says a
// ring's sender rings the doorbell. The kernel driver (google-modules/aoc)
// refuses a ring whose regions have more than one slot, so the data services,
// which report one slot and a size in bytes, are rings.
#define AOC_TYPE_MASK  0x00070000u
#define AOC_TYPE_QUEUE 0u
#define AOC_TYPE_RING  1u

// ---- the mailbox the coprocessor's driver rings ---------------------------
#define AOC_MBOX_BASE   0x15200000ul
#define AOC_MBOX_STRIDE 0x20000ul
#define AOC_MBOX_INTGR0 0x20u

// The coprocessor's own blocks, from the device tree's reg-names: ssmt_aoc and
// aoc_s2mpu.
#define AOC_SSMT_BASE    0x19060000ul
#define AOC_S2MPU_BASE   0x190c0000ul
#define AOC_SYSMMU_BASE  0x19090000ul

// ---- EFW ------------------------------------------------------------------
// The framing is the one the open-source Laguna EFW transport
// (drivers/bluetooth/hci_lga_aoc.c in omamobile/linux-omamobile) and the stock
// HAL both speak: a 17-byte transmit header, then a four-byte message type and
// the body, the whole message rounded up to 32 bytes.
#define EFW_CTL_MSG      48u
#define EFW_AP_HDR       17u
#define EFW_SELECTOR_HCI 8u

// The message type the payload's first word carries.
#define EFW_MSG_HCI        8u
#define EFW_MSG_FLATBUFFER 39u

// The FlatBuffer union types the coprocessor's bring-up uses.
#define EFW_FB_ENABLE_HW   2u
#define EFW_FB_SET_POWER   3u
#define EFW_FB_CONFIG_UART 5u
#define EFW_FB_QUERY_STATE 7u
// The union type the stock HAL's transport preparation sends after it has read
// the state: a subtable of six fields, three bytes, a word, a byte and a word.
#define EFW_FB_INITIALIZE  8u

// The transmit header's byte at offset 16: a normal message, or one that asks
// for a reply.
#define EFW_FLAG_NORMAL       0u
#define EFW_FLAG_EXPECT_REPLY 1u

// The coprocessor's byte at offset 28: what kind of message it is.
#define EFW_KIND_NORMAL 0u
#define EFW_KIND_REPLY  1u

static uint64_t aoc_ctrl;      // the control block, once it is found
static uint64_t aoc_svc_ctl;   // chre_bt_offload_ctl
static uint64_t aoc_svc_tx;    // chre_bt_offload_data_tx
static uint64_t aoc_svc_rx;    // chre_bt_offload_data_rx
static uint32_t efw_ap_seq;
// The receive path's scratch: one frame at a time, shared by everything that
// reads the receive service, so no stage needs buffers of its own.
static uint8_t efw_scratch[2048];

static uint32_t efw_aoc_hdr = 30;

static void aoc_delay_us(uint64_t us) {
    // read_counter counts at the reported frequency; a fixed spin is enough
    // here, and the exchange is short.
    (void)us;
    for (unsigned i = 0; i < 20000; i++) __asm__ volatile("nop");
}

// ---- the secure monitor and Trusty -----------------------------------------
// google-modules/trusty: the calls are standard calls and fast calls on entity
// 60 (the secure monitor) and entity 50 (the trusted OS). The coprocessor's
// management commands reach the GSA over Trusty's IPC, so this is the transport
// the stock driver uses to start it.
uint64_t tokay_smc(uint64_t func, uint64_t a0, uint64_t a1, uint64_t a2);
#define SMC_FC_API_VERSION   0xbc00000bul   // SMC_FASTCALL_NR(SMC_ENTITY_SECURE_MONITOR, 11)
#define SMC_SC_RESTART_LAST  0x3c000000ul   // SMC_STDCALL_NR(SMC_ENTITY_SECURE_MONITOR, 0)
#define SMC_SC_RESTART_FIQ   0x3c000002ul   // SMC_STDCALL_NR(SMC_ENTITY_SECURE_MONITOR, 2)
#define SMC_SC_NOP           0x3c000003ul   // enter Trusty to run pending work
#define SMC_SC_VIRTIO_GET_DESCR 0x32000014ul // SMC_STDCALL_NR(SMC_ENTITY_TRUSTED_OS, 20)
#define SMC_SC_VIRTIO_START  0x32000015ul   // SMC_STDCALL_NR(SMC_ENTITY_TRUSTED_OS, 21)
#define SMC_SC_VDEV_RESET    0x32000017ul   // SMC_STDCALL_NR(SMC_ENTITY_TRUSTED_OS, 23)
#define SMC_SC_VDEV_KICK_VQ  0x32000018ul   // SMC_STDCALL_NR(SMC_ENTITY_TRUSTED_OS, 24)
#define SMC_NC_VDEV_KICK_VQ  0x32000019ul   // SMC_STDCALL_NR(SMC_ENTITY_TRUSTED_OS, 25)
// The Firmware Framework calls Trusty answers with: the version, the feature
// set, the endpoint ids, the RX/TX buffers and the memory transactions
// themselves. Sharing memory the old way - an object id carrying the physical
// address - is refused at version 5, so this is the way in.
void tokay_smc8(uint64_t func, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t out[4]);
#define SMC_FC_FFA_SUCCESS     0x84000061ul
#define SMC_FC_FFA_VERSION     0x84000063ul
#define SMC_FC_FFA_FEATURES    0x84000064ul
#define SMC_FC_FFA_RXTX_MAP    0xc4000066ul   // the 64-bit form the driver uses
#define SMC_FC_FFA_ID_GET      0x84000069ul
#define SMC_FC_FFA_MEM_SHARE   0x84000073ul
#define SMC_FC_FFA_MEM_RECLAIM 0x84000077ul
#define FFA_CURRENT_VERSION    0x00010000ul
#define FFA_MEM_ATTR_NORMAL_UNCACHED 0x24u
#define FFA_MEM_ATTR_INNER_SHAREABLE 0x03u
#define FFA_MEM_PERM_RW        0x02u
#define FFA_REMOTE_ID          0x8000u

#define SM_ERR_INTERRUPTED    (-3)
#define SM_ERR_BUSY           (-5)
#define SM_ERR_FIQ_INTERRUPTED (-12)
#define SM_ERR_CPU_IDLE       (-13)
#define SMC_FC_GET_NEXT_IRQ  0xbc000003ul   // SMC_FASTCALL_NR(SMC_ENTITY_SECURE_MONITOR, 3)
#define TRUSTY_API_VERSION_CURRENT 5u
#define SMC_TRAPPED 0xffff0000ul

// One standard call, restarted the way the driver restarts it: an interrupted
// call is continued with SMC_SC_RESTART_LAST, a busy one is repeated, and a
// call cut short by a fast interrupt is re-entered first.
__attribute__((unused)) static uint64_t trusty_std_call(uint64_t func, uint64_t a0, uint64_t a1, uint64_t a2) {
    int busy = 5, restart = 0;
    uint64_t ret = 0;
    for (int guard = 0; guard < 64; guard++) {
        ret = restart ? tokay_smc(SMC_SC_RESTART_LAST, 0, 0, 0)
                      : tokay_smc(func, a0, a1, a2);
        if (ret == SMC_TRAPPED) return ret;
        int64_t code = (int64_t)ret;
        if (code == SM_ERR_FIQ_INTERRUPTED) { tokay_smc(SMC_SC_RESTART_FIQ, 0, 0, 0); continue; }
        if (code == SM_ERR_BUSY && busy > 0) { busy--; continue; }
        if (code == SM_ERR_INTERRUPTED || code == SM_ERR_CPU_IDLE) { restart = 1; continue; }
        return ret;
    }
    return ret;
}

// The object id the driver hands to Trusty when the negotiated version is below
// the memory-object one: the physical address, the page attributes in the low
// bits, and the memory attribute byte from the MAIR in the top byte. Non-
// cacheable normal memory, because this loader runs with the MMU off and sees
// no cache of its own.
// The framework's own buffers and the page the device descriptor is loaded
// into. The loader runs with an identity mapping, so these addresses are the
// physical ones; they are page aligned because the framework requires it.
static uint8_t ffa_tx[4096] __attribute__((aligned(4096)));
static uint8_t ffa_rx[4096] __attribute__((aligned(4096)));
static uint8_t trusty_descr[4096] __attribute__((aligned(4096)));
static uint16_t ffa_local_id;

// The framework's setup, in the order the driver does it. Returns 4 when the
// memory transactions can begin, and the step that failed otherwise.
__attribute__((unused)) static int trusty_ffa_setup(void) {
    uint64_t out[4];
    tokay_smc8(SMC_FC_FFA_VERSION, FFA_CURRENT_VERSION, 0, 0, out);
    out_str("ffa: the version call returned "); out_hex(out[0]); out_char('\n');
    if ((out[0] >> 16) != 1) return 0;
    tokay_smc8(SMC_FC_FFA_FEATURES, SMC_FC_FFA_MEM_SHARE, 0, 0, out);
    out_str("ffa: the features call returned "); out_hex(out[0]); out_char('\n');
    if (out[0] != SMC_FC_FFA_SUCCESS) return 1;
    tokay_smc8(SMC_FC_FFA_ID_GET, 0, 0, 0, out);
    out_str("ffa: the id call returned "); out_hex(out[0]);
    out_str(" local "); out_hex(out[2]); out_char('\n');
    if (out[0] != SMC_FC_FFA_SUCCESS) return 2;
    ffa_local_id = (uint16_t)out[2];
    tokay_smc8(SMC_FC_FFA_RXTX_MAP, (uint64_t)(uintptr_t)ffa_tx,
               (uint64_t)(uintptr_t)ffa_rx, 1, out);
    out_str("ffa: the RX/TX map returned "); out_hex(out[0]); out_char('\n');
    if (out[0] != SMC_FC_FFA_SUCCESS) return 3;
    return 4;
}

static int tipc_no_shareable;     // share the pages non-shareable instead of inner

// Share pages with Trusty and return the object handle, or 0. The memory
// transaction descriptor goes in the TX buffer the map registered: a
// transaction header, one endpoint descriptor, and the composite region.
__attribute__((unused)) static uint64_t trusty_share_pages(uint64_t phys, uint32_t pages,
                                                           uint8_t attr, uint16_t sender) {
    uint8_t *tx = ffa_tx;
    *(uint16_t *)(tx + 0) = sender;                                         // sender id
    tx[2] = tipc_no_shareable ? attr : (attr | FFA_MEM_ATTR_INNER_SHAREABLE);  // attributes
    tx[3] = 0;
    *(uint32_t *)(tx + 4) = 0;                                             // flags
    *(uint64_t *)(tx + 8) = 0;                                             // handle
    *(uint64_t *)(tx + 16) = 0;                                            // tag
    *(uint32_t *)(tx + 24) = 0;
    *(uint32_t *)(tx + 28) = 1;                                            // endpoint count
    *(uint16_t *)(tx + 32) = FFA_REMOTE_ID;                                // borrower
    tx[34] = FFA_MEM_PERM_RW;
    tx[35] = 0;
    *(uint32_t *)(tx + 36) = 48;                                           // composite offset
    *(uint64_t *)(tx + 40) = 0;
    *(uint32_t *)(tx + 48) = pages;                                        // total page count
    *(uint32_t *)(tx + 52) = 1;                                            // range count
    *(uint64_t *)(tx + 56) = 0;
    *(uint64_t *)(tx + 64) = phys;                                         // the range itself
    *(uint32_t *)(tx + 72) = pages;
    *(uint32_t *)(tx + 76) = 0;
    cache_flush((uint64_t)(uintptr_t)tx, 4096);
    uint64_t out[4];
    tokay_smc8(SMC_FC_FFA_MEM_SHARE, 80, 80, 0, out);
    out_str("ffa: the share returned "); out_hex(out[0]);
    out_str(" r1 "); out_hex(out[1]); out_str(" r2 "); out_hex(out[2]);
    out_str(" r3 "); out_hex(out[3]); out_char('\n');
    if (out[0] != SMC_FC_FFA_SUCCESS) return 0;
    return out[2] | (out[3] << 32);
}

// What the share call answered, as one value:
//   0  success
//   1  the framework wants another fragment
//   2  an error: not supported
//   3  an error: invalid parameters
//   4  an error: no memory
//   5  an error: denied
//   6  an error: something else
//   7  neither success, an error nor a fragment request
__attribute__((unused)) static int trusty_share_code(uint64_t r0, uint64_t r2) {
    if (r0 == SMC_FC_FFA_SUCCESS) return 0;
    if (r0 == 0x8400007aul) return 1;
    if (r0 != 0x84000060ul) return 7;
    int64_t code = (int64_t)(int32_t)r2;
    if (code == -1) return 2;
    if (code == -2) return 3;
    if (code == -3) return 4;
    if (code == -6) return 5;
    return 6;
}

// ---- an identity mapping for the memory Trusty shares ----------------------
// Trusty shares memory as cached, inner-shareable memory and keeps its own
// cache lines for it. This side runs with the MMU off, so a write goes straight
// to memory and a line Trusty already holds stays stale - which is what a
// device that is started, kicked and never filled looks like. This turns the
// MMU on over an identity map of the low four gigabytes - device memory below
// two gigabytes, cached write-back above - so the writes go through the cache
// Trusty shares.
static uint64_t mmu_table[512] __attribute__((aligned(4096)));
static int mmu_enabled;
static unsigned mmu_level;

// Returns 1 when the mapping is on, 0 when this image is not at a level that
// has one, and 2 when the table would not cover the image itself.
__attribute__((unused)) static int mmu_identity_on(void) {
    uint64_t state[10];
    read_cpu_state(state);
    unsigned level = (unsigned)state[0];   // read_cpu_state shifts CurrentEL into the level
    if (level != 1 && level != 2) return 0;
    mmu_level = level;
    uint64_t self = (uint64_t)(uintptr_t)&mmu_table;
    uint64_t block = self >> 30;
    if (block >= 512) return 2;
    for (unsigned i = 0; i < 512; i++) mmu_table[i] = 0;
    for (unsigned i = 0; i < 4; i++) {
        // 1 GiB blocks: attr index 1 (device) below two gigabytes, index 0
        // (normal write-back) above, both inner shareable and always valid.
        uint64_t attr = (i < 2) ? (1ul << 2) : 0ul;
        mmu_table[i] = ((uint64_t)i << 30) | attr | (3ul << 8) | (1ul << 10) | 1ul;
    }
    // The block this image itself sits in is cached whatever its number: it
    // holds the code, and executing it from device memory would abort.
    mmu_table[block] = (block << 30) | (3ul << 8) | (1ul << 10) | 1ul;
    // The table is a level-1 table - 512 entries of one gigabyte - so the
    // address space has to start at level 1: T0SZ 25 leaves 39 bits, which is
    // three levels. T0SZ 16 would make the walk start at level 0 and read this
    // table as something else entirely.
    uint64_t mair = 0xfful;              // index 0 normal write-back, index 1 device
    uint64_t tcr = (25ul << 0)           // T0SZ 25: 512 GiB, starting at level 1
                 | (1ul << 8)            // IRGN0 write-back
                 | (1ul << 10)           // ORGN0 write-back
                 | (3ul << 12);          // SH0 inner shareable
    if (level == 2) {
        // The stage-2 register layout: T0SZ in bits 5:0, the granule in 15:14,
        // the inner and outer attributes in 9:8 and 11:10, shareability in
        // 13:12 and the physical address size in 18:16.
        tcr = (25ul << 0) | (1ul << 8) | (1ul << 10) | (3ul << 12) | (2ul << 16);
        __asm__ volatile("msr mair_el2, %0" :: "r"(mair) : "memory");
        __asm__ volatile("msr tcr_el2, %0" :: "r"(tcr) : "memory");
        __asm__ volatile("msr ttbr0_el2, %0" :: "r"(self) : "memory");
        __asm__ volatile("dsb sy\n\tisb" ::: "memory");
        uint64_t sctlr = 0;
        __asm__ volatile("mrs %0, sctlr_el2" : "=r"(sctlr));
        sctlr |= (1ul << 0) | (1ul << 2) | (1ul << 12);
        __asm__ volatile("msr sctlr_el2, %0\n\tisb" :: "r"(sctlr) : "memory");
    } else {
        __asm__ volatile("msr mair_el1, %0" :: "r"(mair) : "memory");
        __asm__ volatile("msr tcr_el1, %0" :: "r"(tcr) : "memory");
        __asm__ volatile("msr ttbr0_el1, %0" :: "r"(self) : "memory");
        __asm__ volatile("dsb sy\n\tisb" ::: "memory");
        uint64_t sctlr = 0;
        __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
        sctlr |= (1ul << 0) | (1ul << 2) | (1ul << 12);
        __asm__ volatile("msr sctlr_el1, %0\n\tisb" :: "r"(sctlr) : "memory");
    }
    mmu_enabled = 1;
    return 1;
}

// Turn the mapping off again and clean this image's own memory, so the writes
// made through the cache reach memory for the code that runs with the MMU off.
__attribute__((unused)) static void mmu_identity_off(void) {
    uint64_t sctlr = 0;
    if (mmu_level == 2) {
        __asm__ volatile("mrs %0, sctlr_el2" : "=r"(sctlr));
        sctlr &= ~((1ul << 0) | (1ul << 2) | (1ul << 12));
        __asm__ volatile("msr sctlr_el2, %0" :: "r"(sctlr) : "memory");
    } else {
        __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
        sctlr &= ~((1ul << 0) | (1ul << 2) | (1ul << 12));
        __asm__ volatile("msr sctlr_el1, %0" :: "r"(sctlr) : "memory");
    }
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t self = (uint64_t)(uintptr_t)&mmu_table;
    cache_flush(self & ~(uint64_t)0xfff, 1ul << 20);
    mmu_enabled = 0;
}

// ---- Trusty's message device, as a client that has brought one up does it ---
// Scion-Project/scion-kernel, drivers/soc/trusty (MIT), which brought this link
// up on a Pixel 10 Pro, and Trusty's own headers. What differs from what this
// loader did before: the negotiated features are none, the status is written
// once as acknowledge-driver-ok after a reset and after the queues and buffers
// are bound, the receive buffers are offered with the device's own longest
// message, the transmit buffers are shared read-only, and the kick is a nop
// call whose first argument is the kick function.
// the names the older ladder in this file also uses, spelled the same way
#define TIPC_CTRL_ADDR 53u
#define TIPC_CTRL_MSGTYPE_GO_ONLINE 1u
#define TIPC_CTRL_MSGTYPE_CONN_REQ  3u
#define TIPC_CTRL_MSGTYPE_CONN_RSP  4u
#define TIPC_LOCAL_ADDR 1024u
#define RSC_VDEV 3u
#define VIRTIO_ID_TRUSTY_IPC 13u

#define TRUSTY_NC_VDEV_KICK_VQ 0x32000019ul
#define TRUSTY_SC_VIRTIO_DESCR  0x32000014ul
#define TRUSTY_VDEV_NOTIFY      4u
#define TRUSTY_VDEV_GFEATURES   12u
#define TRUSTY_VDEV_CONFIG_LEN  16u
#define TRUSTY_VDEV_STATUS      20u
#define TRUSTY_VDEV_QUEUES      21u
#define TRUSTY_VDEV_QUEUE0      24u
#define TRUSTY_VDEV_QUEUE       20u
#define TRUSTY_VDEV_SIZE        (TRUSTY_VDEV_QUEUE0 + 2u * TRUSTY_VDEV_QUEUE)
#define TRUSTY_VDEV_OK          7u      /* ACKNOWLEDGE | DRIVER | DRIVER_OK */
#define TRUSTY_FFA_V1_1         0x10001ul
#define TRUSTY_FFA_HDR_1_0      32u
#define TRUSTY_FFA_HDR_1_1      48u
#define TRUSTY_FFA_RECEIVER     16u
#define TRUSTY_FFA_COMPOSITE    16u
#define TRUSTY_FFA_RANGE        16u
#define TRUSTY_FFA_RO           1u
#define TRUSTY_MSG_MIN          512u

static uint32_t trusty_ffa_version;
static uint8_t trusty_tx_page[4096] __attribute__((aligned(4096)));
static uint8_t trusty_rx_page[4096] __attribute__((aligned(4096)));
static uint8_t trusty_descr2[4096] __attribute__((aligned(4096)));
static uint8_t trusty_vq_mem[2][16384] __attribute__((aligned(4096)));
static uint8_t trusty_rx_bufs[8][4096] __attribute__((aligned(4096)));
static uint8_t trusty_tx_bufs[2][4096] __attribute__((aligned(4096)));
static uint64_t trusty_rx_h[8], trusty_tx_h[2], trusty_descr_h, trusty_vq_h[2];
static uint8_t *trusty_vdev;
static uint32_t trusty_vdev_notify, trusty_msg_max;
static struct { uint8_t *base; uint32_t num, align, notify, used_off; uint16_t avail_idx, last_used; }
    trusty_vq[2];

// The framework's own identification, as the working client does it: ask for
// version 1.1 and remember which one comes back, because the memory
// transaction's header differs.
__attribute__((unused)) static int trusty_ffa_identify(void) {
    uint64_t out[4];
    tokay_smc8(SMC_FC_FFA_VERSION, TRUSTY_FFA_V1_1, 0, 0, out);
    if ((uint32_t)out[0] >> 16 != 1) return 0;
    trusty_ffa_version = (uint32_t)out[0] > TRUSTY_FFA_V1_1 ? TRUSTY_FFA_V1_1 : (uint32_t)out[0];
    tokay_smc8(SMC_FC_FFA_FEATURES, SMC_FC_FFA_MEM_SHARE, 0, 0, out);
    if (out[0] != SMC_FC_FFA_SUCCESS) return 0;
    tokay_smc8(SMC_FC_FFA_ID_GET, 0, 0, 0, out);
    if (out[0] != SMC_FC_FFA_SUCCESS) return 0;
    ffa_local_id = (uint16_t)out[2];
    return 1;
}

// This side's two message pages; a pair the bootloader left behind is unmapped
// first when the framework says the map is denied.
__attribute__((unused)) static int trusty_ffa_mailboxes(void) {
    for (unsigned turn = 0; turn < 2; turn++) {
        uint64_t out[4];
        tokay_smc8(SMC_FC_FFA_RXTX_MAP, (uint64_t)(uintptr_t)trusty_tx_page,
                   (uint64_t)(uintptr_t)trusty_rx_page, 1, out);
        if (out[0] == SMC_FC_FFA_SUCCESS) return 1;
        if (turn == 0 && out[0] == 0x84000060ul && (int32_t)(uint32_t)out[2] == -6) {
            uint64_t u[4];
            tokay_smc8(0x84000067ul, (uint64_t)ffa_local_id << 16, 0, 0, u);
            continue;
        }
        return 0;
    }
    return 0;
}

// Share pages and return the handle, with the transaction laid out for the
// version the framework answered with.
__attribute__((unused)) static uint64_t trusty_ffa_share(uint64_t phys, uint32_t pages, uint8_t perm) {
    const int v11 = trusty_ffa_version >= TRUSTY_FFA_V1_1;
    const uint32_t receiver = v11 ? TRUSTY_FFA_HDR_1_1 : TRUSTY_FFA_HDR_1_0;
    const uint32_t composite = receiver + TRUSTY_FFA_RECEIVER;
    const uint32_t range0 = composite + TRUSTY_FFA_COMPOSITE;
    uint8_t *m = trusty_tx_page;
    for (uint32_t i = 0; i < 4096; i++) m[i] = 0;
    *(uint16_t *)(m + 0) = ffa_local_id;
    if (v11) {
        *(uint16_t *)(m + 2) = 0x2fu;                 // normal write-back, inner shareable
        *(uint32_t *)(m + 24) = TRUSTY_FFA_RECEIVER;
        *(uint32_t *)(m + 28) = 1;
        *(uint32_t *)(m + 32) = receiver;
    } else {
        m[2] = 0x2fu;
        *(uint32_t *)(m + 28) = 1;
    }
    *(uint16_t *)(m + receiver) = FFA_REMOTE_ID;
    m[receiver + 2] = perm;
    *(uint32_t *)(m + receiver + 4) = composite;
    *(uint32_t *)(m + composite) = pages;
    *(uint32_t *)(m + composite + 4) = 1;
    *(uint64_t *)(m + range0) = phys;
    *(uint32_t *)(m + range0 + 8) = pages;
    uint32_t total = range0 + TRUSTY_FFA_RANGE;
    __asm__ volatile("dsb sy" ::: "memory");
    uint64_t out[4];
    tokay_smc8(SMC_FC_FFA_MEM_SHARE, total, total, 0, out);
    if (out[0] != SMC_FC_FFA_SUCCESS) return 0;
    return (out[2] & 0xfffffffful) | (out[3] << 32);
}

__attribute__((unused)) static void trusty_vq_add(unsigned q, uint16_t desc, uint64_t handle, uint32_t len,
                                                  uint16_t flags) {
    uint8_t *base = trusty_vq[q].base;
    uint8_t *d = base + (uint32_t)desc * 16u;
    uint8_t *avail = base + trusty_vq[q].num * 16u;
    *(uint64_t *)(d + 0) = handle;
    *(uint32_t *)(d + 8) = len;
    *(uint16_t *)(d + 12) = flags;
    *(uint16_t *)(d + 14) = 0;
    *(uint16_t *)(avail + 4 + 2 * (trusty_vq[q].avail_idx % trusty_vq[q].num)) = desc;
    __asm__ volatile("dsb sy" ::: "memory");
    trusty_vq[q].avail_idx++;
    *(uint16_t *)(avail + 2) = trusty_vq[q].avail_idx;
    __asm__ volatile("dsb sy" ::: "memory");
}

__attribute__((unused)) static int trusty_vq_pop(unsigned q, uint32_t *id, uint32_t *len) {
    uint8_t *used = trusty_vq[q].base + trusty_vq[q].used_off;
    __asm__ volatile("dsb sy" ::: "memory");
    uint16_t idx = *(uint16_t *)(used + 2);
    if (trusty_vq[q].last_used == idx) return 0;
    uint8_t *e = used + 4 + (uint32_t)(trusty_vq[q].last_used % trusty_vq[q].num) * 8u;
    *id = *(uint32_t *)(e + 0);
    *len = *(uint32_t *)(e + 4);
    trusty_vq[q].last_used++;
    return 1;
}

// The kick is a nop call whose first argument is the kick function.
__attribute__((unused)) static void trusty_kick(unsigned q) {
    trusty_std_call(SMC_SC_NOP, TRUSTY_NC_VDEV_KICK_VQ, trusty_vdev_notify, trusty_vq[q].notify);
}

// Bind one queue: read what Trusty says it is, share its memory and give the
// handle back through the descriptor.
__attribute__((unused)) static int trusty_bind_queue(unsigned q) {
    uint8_t *e = trusty_vdev + TRUSTY_VDEV_QUEUE0 + q * TRUSTY_VDEV_QUEUE;
    trusty_vq[q].align = *(uint32_t *)(e + 4);
    trusty_vq[q].num = *(uint32_t *)(e + 8);
    trusty_vq[q].notify = *(uint32_t *)(e + 12);
    uint32_t num = trusty_vq[q].num, align = trusty_vq[q].align;
    if (!num || num > 256 || (num & (num - 1)) || !align || (align & (align - 1)) || align > 65536) return 0;
    trusty_vq[q].used_off = (num * 16u + 2u * (3u + num) + align - 1u) & ~(align - 1u);
    uint32_t bytes = trusty_vq[q].used_off + 6u + 8u * num;
    if (bytes > sizeof trusty_vq_mem[q]) return 0;
    trusty_vq[q].base = trusty_vq_mem[q];
    for (uint32_t i = 0; i < sizeof trusty_vq_mem[q]; i += 4)
        *(uint32_t *)(trusty_vq_mem[q] + i) = 0;
    trusty_vq[q].avail_idx = 0;
    trusty_vq[q].last_used = 0;
    uint32_t pages = (bytes + 4095u) / 4096u;
    trusty_vq_h[q] = trusty_ffa_share((uint64_t)(uintptr_t)trusty_vq_mem[q], pages, FFA_MEM_PERM_RW);
    if (!trusty_vq_h[q]) return 0;
    *(uint32_t *)(e + 0) = (uint32_t)trusty_vq_h[q];
    *(uint32_t *)(e + 16) = (uint32_t)(trusty_vq_h[q] >> 32);
    return 1;
}

// Take whatever Trusty has finished with and look at it: the device online,
// a connect answer, or a message for a channel.
static int trusty_online, trusty_conn_answered, trusty_conn_status, trusty_conn_remote;
static uint32_t trusty_conn_max_msg;
static uint8_t trusty_box[1024];
static uint32_t trusty_box_len;
static int trusty_box_full;

__attribute__((unused)) static void trusty_poll(void) {
    uint32_t id = 0, len = 0;
    unsigned n = 0;
    while (n < 64 && trusty_vq_pop(0, &id, &len)) {
        n++;
        if (id >= 8 || len > trusty_msg_max) continue;
        const uint8_t *b = trusty_rx_bufs[id];
        if (len >= 16 && (uint32_t)(*(uint16_t *)(b + 12)) + 16u == len) {
            uint32_t to = *(uint32_t *)(b + 4);
            const uint8_t *body = b + 16;
            uint32_t blen = len - 16u;
            if (to == TIPC_CTRL_ADDR && blen >= 8) {
                uint32_t type = *(uint32_t *)(body + 0);
                if (type == TIPC_CTRL_MSGTYPE_GO_ONLINE) trusty_online = 1;
                else if (type == TIPC_CTRL_MSGTYPE_CONN_RSP && blen >= 28) {
                    trusty_conn_status = *(uint32_t *)(body + 12);
                    trusty_conn_remote = *(uint32_t *)(body + 16);
                    trusty_conn_max_msg = *(uint32_t *)(body + 20);
                    trusty_conn_answered = 1;
                }
            } else if (blen <= sizeof trusty_box) {
                for (uint32_t i = 0; i < blen; i++) trusty_box[i] = body[i];
                trusty_box_len = blen;
                trusty_box_full = 1;
            }
        }
        trusty_vq_add(0, (uint16_t)id, trusty_rx_h[id], trusty_msg_max, 2u);
    }
    if (n) trusty_kick(0);
    uint32_t tid = 0, tlen = 0;
    while (trusty_vq_pop(1, &tid, &tlen)) { }
}

__attribute__((unused)) static int trusty_wait(const int *flag, uint32_t ms) {
    uint64_t state[10];
    read_cpu_state(state);
    uint64_t hz = state[3] ? state[3] : 24576000ul;
    uint64_t end = read_counter() + ((uint64_t)ms * hz) / 1000ul;
    for (;;) {
        trusty_poll();
        if (*flag) return 1;
        if (read_counter() >= end) return 0;
        trusty_std_call(SMC_SC_NOP, 0, 0, 0);
        trusty_poll();
        if (*flag) return 1;
    }
}

__attribute__((unused)) static int trusty_put(uint32_t from, uint32_t to, const uint8_t *data, uint32_t len) {
    if (len > 0xffffu || len + 16u > trusty_msg_max) return 0;
    unsigned t = (trusty_vq[1].avail_idx) % 2u;
    uint8_t *b = trusty_tx_bufs[t];
    *(uint32_t *)(b + 0) = from;
    *(uint32_t *)(b + 4) = to;
    *(uint32_t *)(b + 8) = 0;
    *(uint16_t *)(b + 12) = (uint16_t)len;
    *(uint16_t *)(b + 14) = 0;
    for (uint32_t i = 0; i < len; i++) b[16 + i] = data[i];
    trusty_vq_add(1, (uint16_t)t, trusty_tx_h[t], len + 16u, 0);
    trusty_kick(1);
    return 1;
}

// The whole way to a connected channel. Returns the ladder:
//   0  the framework would not identify
//   1  the message pages were refused
//   2  the descriptor page could not be shared
//   3  Trusty gave no device table
//   4  the table has no message device
//   5  the device's longest message is not usable
//   6  a queue could not be bound
//   7  a buffer could not be shared
//   8  Trusty would not start its devices
//   9  the device never came online
//   10 the connect request got no answer
//   11 the service refused
//   12 connected
__attribute__((unused)) static int trusty_link_open(uint32_t *remote_out) {
    if (!trusty_ffa_identify()) return 0;
    if (!trusty_ffa_mailboxes()) return 1;
    trusty_descr_h = trusty_ffa_share((uint64_t)(uintptr_t)trusty_descr2, 1, FFA_MEM_PERM_RW);
    if (!trusty_descr_h) return 2;
    int32_t size = (int32_t)trusty_std_call(TRUSTY_SC_VIRTIO_DESCR, (uint32_t)trusty_descr_h,
                                            (uint32_t)(trusty_descr_h >> 32), 4096);
    if (size < 16 || (uint32_t)size > 4096) return 3;
    uint32_t count = *(uint32_t *)(trusty_descr2 + 4);
    uint32_t off = 0;
    for (uint32_t i = 0; i < count && i < 16; i++) {
        uint32_t o = *(uint32_t *)(trusty_descr2 + 16 + 4 * i);
        if (o > (uint32_t)size || (uint32_t)size - o < 4 + TRUSTY_VDEV_SIZE) continue;
        uint8_t *v = trusty_descr2 + o + 4;
        if (*(uint32_t *)(trusty_descr2 + o) == RSC_VDEV && *(uint32_t *)(v + 0) == VIRTIO_ID_TRUSTY_IPC &&
            v[TRUSTY_VDEV_QUEUES] == 2) { off = o + 4; break; }
    }
    if (!off) return 4;
    trusty_vdev = trusty_descr2 + off;
    trusty_vdev_notify = *(uint32_t *)(trusty_vdev + TRUSTY_VDEV_NOTIFY);
    uint32_t config = *(uint32_t *)(trusty_vdev + TRUSTY_VDEV_CONFIG_LEN);
    trusty_msg_max = config >= 4 ? *(uint32_t *)(trusty_vdev + TRUSTY_VDEV_SIZE) : 4096u;
    if (trusty_msg_max < TRUSTY_MSG_MIN || trusty_msg_max > 4096u) return 5;
    *(uint32_t *)(trusty_vdev + TRUSTY_VDEV_GFEATURES) = 0;   // no features asked for
    if (!trusty_bind_queue(0) || !trusty_bind_queue(1)) return 6;
    if (trusty_vq[0].num < 8u || trusty_vq[1].num < 2u) return 6;
    for (unsigned i = 0; i < 8; i++) {
        trusty_rx_h[i] = trusty_ffa_share((uint64_t)(uintptr_t)trusty_rx_bufs[i], 1, FFA_MEM_PERM_RW);
        if (!trusty_rx_h[i]) return 7;
        trusty_vq_add(0, (uint16_t)i, trusty_rx_h[i], trusty_msg_max, 2u);
    }
    for (unsigned i = 0; i < 2; i++) {
        trusty_tx_h[i] = trusty_ffa_share((uint64_t)(uintptr_t)trusty_tx_bufs[i], 1, TRUSTY_FFA_RO);
        if (!trusty_tx_h[i]) return 7;
    }
    trusty_std_call(SMC_SC_VDEV_RESET, trusty_vdev_notify, 0, 0);
    trusty_vdev[TRUSTY_VDEV_STATUS] = TRUSTY_VDEV_OK;
    __asm__ volatile("dsb sy" ::: "memory");
    if (trusty_std_call(SMC_SC_VIRTIO_START, (uint32_t)trusty_descr_h, (uint32_t)(trusty_descr_h >> 32),
                        (uint32_t)size) != 0) return 8;
    if (!trusty_wait(&trusty_online, 3000)) return 9;
    static uint8_t req[8 + 256];
    for (uint32_t i = 0; i < sizeof req; i++) req[i] = 0;
    *(uint32_t *)(req + 0) = TIPC_CTRL_MSGTYPE_CONN_REQ;
    *(uint32_t *)(req + 4) = 256;
    const char *name = "com.android.trusty.gsa.hwmgr.aoc";
    for (uint32_t i = 0; name[i]; i++) req[8 + i] = (uint8_t)name[i];
    if (!trusty_put(TIPC_LOCAL_ADDR, TIPC_CTRL_ADDR, req, sizeof req)) return 10;
    if (!trusty_wait(&trusty_conn_answered, 5000)) return 10;
    if (trusty_conn_status) return 11;
    *remote_out = trusty_conn_remote;
    return 12;
}

// ---- Trusty's IPC over the virtio device it offers -------------------------
// The device descriptor names a virtio device with the IPC id and two rings.
// Every buffer - the rings and the messages - is memory shared with Trusty
// through the framework, and a ring descriptor's address is that buffer's
// shared-memory id, which is what the driver's own dma mapping returns.
#define VIRTIO_ID_TRUSTY_IPC 13u
#define RSC_VDEV 3u
#define VIRTIO_CONFIG_S_ACKNOWLEDGE 1u
#define VIRTIO_CONFIG_S_DRIVER      2u
#define VIRTIO_CONFIG_S_DRIVER_OK   4u
#define VIRTIO_CONFIG_S_FEATURES_OK 8u
#define VRING_DESC_F_WRITE 2u
#define TIPC_CTRL_ADDR 53u
#define TIPC_LOCAL_ADDR 1024u
#define TIPC_CTRL_MSGTYPE_GO_ONLINE 1u
#define TIPC_CTRL_MSGTYPE_CONN_REQ  3u
#define TIPC_CTRL_MSGTYPE_CONN_RSP  4u
#define HWMGR_CMD_STATE_CMD 1u   /* the enum's second value: reserved is 0, state is 1 */
#define HWMGR_CMD_RESP (1u << 31)
#define TIPC_RX_BUFFERS 16u
#define TIPC_TX_BUFFERS 2u
#define TIPC_BUF_BYTES   4096u

#define TIPC_RING_BYTES 16384u
static uint8_t tipc_vring_mem[2][TIPC_RING_BYTES] __attribute__((aligned(4096)));
static uint8_t tipc_rx_buf[TIPC_RX_BUFFERS][TIPC_BUF_BYTES] __attribute__((aligned(4096)));
static uint8_t tipc_tx_buf[TIPC_TX_BUFFERS][TIPC_BUF_BYTES] __attribute__((aligned(4096)));
static uint64_t tipc_rx_id[TIPC_RX_BUFFERS], tipc_tx_id[TIPC_TX_BUFFERS];

typedef struct {
    uint8_t *base;
    uint32_t num, align, notifyid, last_used;
} tipc_vring;

static tipc_vring tipc_rings[2];
static uint32_t tipc_vdev_notifyid;
static uint32_t tipc_change[2];      // the kilobyte of each ring that changed
static int tipc_descr_changed;
static uint32_t tipc_descr_change_at, tipc_descr_change_val;
static uint32_t tipc_change_at[2];   // the first changed word's offset, in bytes
static uint32_t tipc_change_val[2];  // and what it now holds
static uint32_t tipc_ring_num, tipc_ring_align, tipc_ring_size, tipc_ring_notify;
static int tipc_share_uncached;   // share the rings and the buffers uncached
static int tipc_start_first;      // start the framework's device before the handshake
static int tipc_id_kind;          // 0 the framework handle, 1 an old-style id, 2 the address
static int tipc_all_features;     // negotiate every feature Trusty offers
static uint32_t tipc_ring_pages;  // 0 the computed size, else a fixed page count

// The ring's layout. Trusty writes beyond the place the plain split-virtqueue
// layout puts the used ring, which is what a layout that aligns the available
// ring to the descriptor's alignment as well would do: with a page of
// alignment and a queue of sixteen, the available ring sits at 4096 and the
// used ring at 8192.
static int vring_align_avail;

static uint32_t vring_avail_offset(uint32_t num, uint32_t align) {
    if (!vring_align_avail) return 16u * num;
    return (16u * num + align - 1u) & ~(align - 1u);
}

static uint32_t vring_used_offset(uint32_t num, uint32_t align) {
    uint32_t avail_end = vring_avail_offset(num, align) + 6u + 2u * num;
    return (avail_end + align - 1u) & ~(align - 1u);
}

static uint32_t vring_total_size(uint32_t num, uint32_t align) {
    return vring_used_offset(num, align) + 6u + 8u * num;
}

// Put one buffer into a ring: the descriptor's address is the buffer's shared
// memory id, and the ring's own memory is what Trusty reads.
static void vring_add(tipc_vring *vr, uint32_t index, uint64_t addr, uint32_t len,
                      uint16_t flags) {
    uint8_t *desc = vr->base + 16u * index;
    *(uint64_t *)(desc + 0) = addr;
    *(uint32_t *)(desc + 8) = len;
    *(uint16_t *)(desc + 12) = flags;
    *(uint16_t *)(desc + 14) = 0;
    uint8_t *avail = vr->base + vring_avail_offset(vr->num, vr->align);
    uint16_t idx = *(uint16_t *)(avail + 2);
    *(uint16_t *)(avail + 4 + 2 * (idx % vr->num)) = (uint16_t)index;
    *(uint16_t *)(avail + 2) = (uint16_t)(idx + 1u);
    cache_flush((uint64_t)(uintptr_t)vr->base, 4096);
}

// Take one buffer Trusty has finished with. Returns 0 when there is none.
static int vring_take(tipc_vring *vr, uint32_t *id, uint32_t *len) {
    uint8_t *used = vr->base + vring_used_offset(vr->num, vr->align);
    uint16_t idx = *(uint16_t *)(used + 2);
    if ((uint16_t)vr->last_used == idx) return 0;
    uint32_t slot = vr->last_used % vr->num;
    *id = *(uint32_t *)(used + 4 + 8 * slot);
    *len = *(uint32_t *)(used + 8 + 8 * slot);
    vr->last_used++;
    return 1;
}

static uint64_t tipc_kick_sc, tipc_kick_nc;
static int tipc_kick_form;   // which argument form Trusty accepted, 0 for none

// The kick, in the argument forms the driver's own code and a plain reading of
// the descriptor allow: the device's notify id with the ring's, the two swapped,
// the device's with the queue's index, and the ring's alone. Whichever Trusty
// accepts is remembered.
static uint64_t vring_kick(tipc_vring *vr, uint32_t queue) {
    // The queue's index is what the kick wants as its second argument: the
    // device's notify id and the index are the form Trusty accepted.
    const uint64_t forms[][2] = {
        { tipc_vdev_notifyid, queue },
        { tipc_vdev_notifyid, vr->notifyid },
        { vr->notifyid, tipc_vdev_notifyid },
        { tipc_vdev_notifyid, 0 },
        { tipc_vdev_notifyid, 1 },
        { 0, 0 },
    };
    tipc_kick_form = 0;
    tipc_kick_sc = SMC_TRAPPED;
    tipc_kick_nc = SMC_TRAPPED;
    for (unsigned i = 0; i < sizeof forms / sizeof forms[0]; i++) {
        uint64_t sc = trusty_std_call(SMC_SC_VDEV_KICK_VQ, forms[i][0], forms[i][1], 0);
        uint64_t nc = trusty_std_call(SMC_NC_VDEV_KICK_VQ, forms[i][0], forms[i][1], 0);
        int sc_ok = (sc != SMC_TRAPPED && (int64_t)sc >= 0);
        int nc_ok = (nc != SMC_TRAPPED && (int64_t)nc >= 0);
        out_str("tipc: kick form "); out_dec(i); out_str(" answered ");
        out_hex(sc); out_str(" and "); out_hex(nc); out_char('\n');
        if (i == 0) { tipc_kick_sc = sc; tipc_kick_nc = nc; }
        if (sc_ok || nc_ok) {
            tipc_kick_form = (int)i + 1;
            trusty_std_call(SMC_SC_NOP, 0, 0, 0);
            return sc_ok ? sc : nc;
        }
    }
    trusty_std_call(SMC_SC_NOP, 0, 0, 0);
    return tipc_kick_sc;
}

// A sum over a ring's whole memory, to tell whether Trusty wrote anything at
// all - the used ring can sit in the second page.
static uint32_t tipc_ring_sum(const uint8_t *base) {
    uint32_t sum = 0;
    for (uint32_t i = 0; i < TIPC_RING_BYTES; i += 4) sum = sum * 31u + *(const uint32_t *)(base + i);
    return sum;
}

// What a ring and a buffer advertise as their address: the framework's object
// handle, the old-style id the driver passes below the memory-object API - the
// physical address with the page attributes and the MAIR byte - or the bare
// address.
static uint64_t tipc_id_for(uint64_t phys, uint64_t handle) {
    if (tipc_id_kind == 1) return (phys | 0x703ul) | (0xfful << 48);
    if (tipc_id_kind == 2) return phys;
    return handle;
}

// The first word of a ring that differs from what it was, in units of 64 bytes.
static uint32_t tipc_first_change(const uint8_t *base, const uint8_t *was) {
    for (uint32_t i = 0; i < TIPC_RING_BYTES; i += 4)
        if (*(const uint32_t *)(base + i) != *(const uint32_t *)(was + i)) return i / 64;
    return 0xffffffffu;
}

static void tipc_fill_hdr(uint8_t *buf, uint32_t src, uint32_t dst, uint16_t len) {
    *(uint32_t *)(buf + 0) = src;
    *(uint32_t *)(buf + 4) = dst;
    *(uint16_t *)(buf + 8) = 0;    // reserved
    *(uint16_t *)(buf + 10) = 0;   // shm_cnt
    *(uint16_t *)(buf + 12) = len; // the payload after the header
    *(uint16_t *)(buf + 14) = 0;   // flags
}

// Wait for one message on the receive ring and hand back its buffer. The wait
// is bounded in real time: the report's own length is the channel, and a wait
// that outruns it says nothing.
static uint8_t *tipc_wait_rx(uint32_t *len_out) {
    uint64_t state[10];
    read_cpu_state(state);
    uint64_t hz = state[3] ? state[3] : 24576000ul;
    uint64_t deadline = read_counter() + 5 * hz;
    uint64_t next_kick = read_counter() + hz / 5;
    while (read_counter() < deadline) {
        uint32_t id = 0, len = 0;
        if (vring_take(&tipc_rings[0], &id, &len)) {
            if (id >= TIPC_RX_BUFFERS) return 0;
            *len_out = len;
            return tipc_rx_buf[id];
        }
        // Trusty does not always answer a kick, so kick five times a second.
        if (read_counter() >= next_kick) {
            vring_kick(&tipc_rings[0], 0);
            next_kick += hz / 5;
        }
    }
    return 0;
}

// The whole way to a connected channel. Returns the ladder:
//   0  the framework's setup failed
//   1  the device descriptor did not load
//   2  the descriptor table's version is not the one the driver expects
//   3  no virtio device with the IPC id
//   4  a ring could not be shared, or is larger than this image's memory
//   5  the device did not start
//   6  this side's writes into the descriptor area did not read back
//   7  the kick was refused
//   8  the device never came online and nothing in either ring changed
//   9  something in a ring changed, but not the used index where this side
//      expects it
//   10 the used index moved, but the message was not the device coming online
//   11 the device came online
//   12 the connect request got no answer
//   13 the connect answer refused
//   14 connected; *remote_out is the service's address
__attribute__((unused)) static int trusty_tipc_connect(uint32_t *remote_out) {
    if (trusty_ffa_setup() != 4) return 0;
    uint64_t descr_id = trusty_share_pages((uint64_t)(uintptr_t)trusty_descr, 1,
                                           0x2cu, ffa_local_id);
    if (!descr_id) return 1;
    uint64_t ret = trusty_std_call(SMC_SC_VIRTIO_GET_DESCR, (uint32_t)descr_id,
                                   descr_id >> 32, 4096);
    if (ret == SMC_TRAPPED || (int64_t)ret < 0 || ret == 0) return 1;
    uint32_t descr_size = (uint32_t)ret;
    uint32_t ver = *(uint32_t *)(trusty_descr + 0);
    uint32_t count = *(uint32_t *)(trusty_descr + 4);
    if (ver != 1 || descr_size > 4096) return 2;
    uint8_t *vdev = 0;
    for (uint32_t i = 0; i < count && i < 64; i++) {
        uint32_t off = *(uint32_t *)(trusty_descr + 16 + 4 * i);
        if (off + 32 > descr_size) continue;
        if (*(uint32_t *)(trusty_descr + off) != RSC_VDEV) continue;
        uint8_t *vd = trusty_descr + off + 4;
        if (*(uint32_t *)(vd + 0) == VIRTIO_ID_TRUSTY_IPC) { vdev = vd; break; }
    }
    if (!vdev) return 3;
    tipc_vdev_notifyid = *(uint32_t *)(vdev + 4);
    uint32_t dfeatures = *(uint32_t *)(vdev + 8);
    uint32_t config_len = *(uint32_t *)(vdev + 16);
    uint8_t nrings = *(uint8_t *)(vdev + 21);
    uint8_t *vring_descr = vdev + 24;
    if (nrings < 2) return 3;
    out_str("tipc: the device has "); out_dec(nrings); out_str(" rings, config ");
    out_dec(config_len); out_char('\n');

    // The framework's own driver starts the device after it has registered it,
    // and a registration can be probed late; this variant starts first.
    if (tipc_start_first) {
        ret = trusty_std_call(SMC_SC_VIRTIO_START, (uint32_t)descr_id, descr_id >> 32, descr_size);
        if (ret == SMC_TRAPPED || (int64_t)ret < 0) return 5;
    }

    // The status handshake, in the order the virtio core does it: a reset
    // first, then acknowledge and driver, then the negotiated features - without
    // the event-index feature, which this side does not maintain - then the
    // rings, then driver-ok.
    trusty_std_call(SMC_SC_VDEV_RESET, tipc_vdev_notifyid, 0, 0);
    *(uint8_t *)(vdev + 20) = 0;
    *(uint8_t *)(vdev + 20) = VIRTIO_CONFIG_S_ACKNOWLEDGE;
    *(uint8_t *)(vdev + 20) |= VIRTIO_CONFIG_S_DRIVER;
    *(uint32_t *)(vdev + 12) = tipc_all_features ? dfeatures : (dfeatures & ~(1u << 29));
    *(uint8_t *)(vdev + 20) |= VIRTIO_CONFIG_S_FEATURES_OK;
    cache_flush((uint64_t)(uintptr_t)trusty_descr, 4096);

    for (unsigned r = 0; r < 2; r++) {
        uint8_t *vr = vring_descr + r * 20;
        uint32_t vnum = *(uint32_t *)(vr + 8);
        uint32_t valign = *(uint32_t *)(vr + 4);
        uint32_t size = vring_total_size(vnum, valign);
        if (!vnum || !valign || size > sizeof tipc_vring_mem[0]) return 4;
        uint8_t *mem = tipc_vring_mem[r];
        for (uint32_t i = 0; i < size; i += 4) *(uint32_t *)(mem + i) = 0;
        uint32_t pages = tipc_ring_pages ? tipc_ring_pages : (size + 4095u) / 4096u;
        uint64_t ring_id = trusty_share_pages((uint64_t)(uintptr_t)mem, pages,
                                              tipc_share_uncached ? FFA_MEM_ATTR_NORMAL_UNCACHED : 0x2cu,
                                              ffa_local_id);
        if (!ring_id) return 4;
        uint64_t ring_addr = tipc_id_for((uint64_t)(uintptr_t)mem, ring_id);
        *(uint32_t *)(vr + 0) = (uint32_t)ring_addr;           // da
        *(uint32_t *)(vr + 16) = (uint32_t)(ring_addr >> 32);  // pa
        tipc_rings[r].base = mem;
        tipc_rings[r].num = vnum;
        tipc_rings[r].align = valign;
        if (r == 0) {
            tipc_ring_num = vnum;
            tipc_ring_align = valign;
            tipc_ring_size = size;
            tipc_ring_notify = *(uint32_t *)(vr + 12);
        }
        tipc_rings[r].notifyid = *(uint32_t *)(vr + 12);
        tipc_rings[r].last_used = 0;
        cache_flush((uint64_t)(uintptr_t)trusty_descr, 4096);
    }
    *(uint8_t *)(vdev + 20) |= VIRTIO_CONFIG_S_DRIVER_OK;
    cache_flush((uint64_t)(uintptr_t)trusty_descr, 4096);

    // Do this side's writes into the descriptor area survive? Trusty wrote the
    // table into the same page, so a write that does not read back means the
    // two are not looking at the same memory.
    for (unsigned r = 0; r < 2; r++) {
        uint8_t *vr = vring_descr + r * 20;
        uint32_t da = *(uint32_t *)(vr + 0);
        uint32_t pa = *(uint32_t *)(vr + 16);
        out_str("tipc: ring "); out_dec(r); out_str(" da "); out_hex(da);
        out_str(" pa "); out_hex(pa); out_str(" notify "); out_hex(*(uint32_t *)(vr + 12));
        out_char('\n');
        if (!da || (da == 0xffffffffu && pa == 0xffffffffu)) return 6;
    }
    if (*(uint8_t *)(vdev + 20) != (VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                                     VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK))
        return 6;

    // The receive buffers go in before the device starts, as the driver's probe
    // puts them in before the framework is told to start the device.
    uint32_t rx_count = tipc_rings[0].num < TIPC_RX_BUFFERS ? tipc_rings[0].num : TIPC_RX_BUFFERS;
    for (uint32_t i = 0; i < rx_count; i++) {
        tipc_rx_id[i] = trusty_share_pages((uint64_t)(uintptr_t)tipc_rx_buf[i], 1,
                                           tipc_share_uncached ? FFA_MEM_ATTR_NORMAL_UNCACHED : 0x2cu,
                                           ffa_local_id);
        if (!tipc_rx_id[i]) return 4;
        vring_add(&tipc_rings[0], i,
                  tipc_id_for((uint64_t)(uintptr_t)tipc_rx_buf[i], tipc_rx_id[i]),
                  TIPC_BUF_BYTES, VRING_DESC_F_WRITE);
    }

    static uint8_t snapshot[2][TIPC_RING_BYTES];
    static uint8_t descr_snapshot[4096];
    for (unsigned r = 0; r < 2; r++)
        for (uint32_t i = 0; i < TIPC_RING_BYTES; i += 4)
            *(uint32_t *)(snapshot[r] + i) = *(const uint32_t *)(tipc_rings[r].base + i);
    for (uint32_t i = 0; i < 4096; i += 4)
        *(uint32_t *)(descr_snapshot + i) = *(const uint32_t *)(trusty_descr + i);
    uint32_t before[2];
    before[0] = tipc_ring_sum(tipc_rings[0].base);
    before[1] = tipc_ring_sum(tipc_rings[1].base);

    if (!tipc_start_first) {
        ret = trusty_std_call(SMC_SC_VIRTIO_START, (uint32_t)descr_id, descr_id >> 32, descr_size);
        if (ret == SMC_TRAPPED || (int64_t)ret < 0) return 5;
    }
    uint64_t kicked = vring_kick(&tipc_rings[0], 0);
    if (kicked == SMC_TRAPPED || (int64_t)kicked < 0) {
        out_str("tipc: the kick was refused with "); out_hex(kicked); out_char('\n');
        return 7;
    }

    // Trusty says when the device is online.
    uint32_t len = 0;
    uint8_t *msg = tipc_wait_rx(&len);
    if (!msg) {
        uint8_t *used = tipc_rings[0].base + vring_used_offset(tipc_rings[0].num,
                                                               tipc_rings[0].align);
        uint16_t used_idx = *(uint16_t *)(used + 2);
        tipc_change_at[0] = tipc_first_change(tipc_rings[0].base, snapshot[0]) * 64u;
        tipc_change_at[1] = tipc_first_change(tipc_rings[1].base, snapshot[1]) * 64u;
        if (tipc_change_at[0] != 0xffffffc0u)
            tipc_change_val[0] = *(const uint32_t *)(tipc_rings[0].base + tipc_change_at[0]);
        if (tipc_change_at[1] != 0xffffffc0u)
            tipc_change_val[1] = *(const uint32_t *)(tipc_rings[1].base + tipc_change_at[1]);
        tipc_change[0] = tipc_change_at[0] / 1024u;
        tipc_change[1] = tipc_change_at[1] / 1024u;
        uint32_t at = tipc_first_change(trusty_descr, descr_snapshot);
        tipc_descr_changed = at != 0xffffffffu;
        if (tipc_descr_changed) {
            tipc_descr_change_at = at * 64u;
            tipc_descr_change_val = *(const uint32_t *)(trusty_descr + tipc_descr_change_at);
        }
        int changed = tipc_change[0] != 0xffffffffu || tipc_change[1] != 0xffffffffu ||
                      tipc_descr_changed;
        out_str("tipc: nothing came back; the used index is "); out_dec(used_idx);
        out_str(", the rings "); out_str(changed ? "changed" : "did not change");
        if (changed) {
            out_str(", first change at "); out_dec(tipc_first_change(tipc_rings[0].base, snapshot[0]));
            out_str(" and "); out_dec(tipc_first_change(tipc_rings[1].base, snapshot[1]));
        }
        out_char('\n');
        return changed ? 9 : 8;
    }
    if (len < 24 || *(uint32_t *)(msg + 16) != TIPC_CTRL_MSGTYPE_GO_ONLINE) {
        out_str("tipc: a message of "); out_dec(len); out_str(" bytes, type ");
        out_hex(len >= 20 ? *(uint32_t *)(msg + 16) : 0); out_char('\n');
        return 10;
    }

    // The connect request for the coprocessor's management service.
    for (uint32_t i = 0; i < TIPC_TX_BUFFERS; i++) {
        tipc_tx_id[i] = trusty_share_pages((uint64_t)(uintptr_t)tipc_tx_buf[i], 1,
                                           tipc_share_uncached ? FFA_MEM_ATTR_NORMAL_UNCACHED : 0x2cu,
                                           ffa_local_id);
        if (!tipc_tx_id[i]) return 4;
    }
    uint8_t *tx = tipc_tx_buf[0];
    for (uint32_t i = 0; i < TIPC_BUF_BYTES; i++) tx[i] = 0;
    tipc_fill_hdr(tx, TIPC_LOCAL_ADDR, TIPC_CTRL_ADDR, 8 + 256);
    *(uint32_t *)(tx + 16) = TIPC_CTRL_MSGTYPE_CONN_REQ;
    *(uint32_t *)(tx + 20) = 256;
    const char *name = "com.android.trusty.gsa.hwmgr.aoc";
    for (uint32_t i = 0; name[i]; i++) tx[24 + i] = (uint8_t)name[i];
    cache_flush((uint64_t)(uintptr_t)tx, TIPC_BUF_BYTES);
    vring_add(&tipc_rings[1], 0,
              tipc_id_for((uint64_t)(uintptr_t)tipc_tx_buf[0], tipc_tx_id[0]), 16 + 8 + 256, 0);
    vring_kick(&tipc_rings[1], 1);

    msg = tipc_wait_rx(&len);
    if (!msg || len < 16 + 8 + 20) return 12;
    if (*(uint32_t *)(msg + 16) != TIPC_CTRL_MSGTYPE_CONN_RSP) return 12;
    uint32_t status = *(uint32_t *)(msg + 28);
    if (status) return 13;
    *remote_out = *(uint32_t *)(msg + 32);
    out_str("tipc: connected to the coprocessor's management service at ");
    out_hex(*remote_out); out_char('\n');
    return 14;
}

// The coprocessor's start command, over the channel: the GSA's own header and
// the state command. Returns the ladder's next step, or the state.
__attribute__((unused)) static int trusty_tipc_aoc_cmd(uint32_t remote, uint32_t command) {
    uint8_t *tx = tipc_tx_buf[1];
    for (uint32_t i = 0; i < TIPC_BUF_BYTES; i++) tx[i] = 0;
    tipc_fill_hdr(tx, TIPC_LOCAL_ADDR, remote, 8);
    *(uint32_t *)(tx + 16) = HWMGR_CMD_STATE_CMD;
    *(uint32_t *)(tx + 20) = command;
    cache_flush((uint64_t)(uintptr_t)tx, TIPC_BUF_BYTES);
    vring_add(&tipc_rings[1], 1,
              tipc_id_for((uint64_t)(uintptr_t)tipc_tx_buf[1], tipc_tx_id[1]), 24, 0);
    vring_kick(&tipc_rings[1], 1);
    uint32_t len = 0;
    uint8_t *msg = tipc_wait_rx(&len);
    if (!msg || len < 16 + 12) return 10;
    uint32_t cmd = *(uint32_t *)(msg + 16);
    uint32_t err = *(uint32_t *)(msg + 20);
    uint32_t state = *(uint32_t *)(msg + 24);
    out_str("hwmgr: the answer is cmd "); out_hex(cmd);
    out_str(" err "); out_dec(err); out_str(" state "); out_dec(state); out_char('\n');
    if (cmd != (HWMGR_CMD_STATE_CMD | HWMGR_CMD_RESP)) return 15;
    if (err) return 15;
    if (state > 2) return 15;
    return (int)state;
}

__attribute__((unused)) static uint64_t trusty_compat_id(uint64_t phys) {
    return (phys | 0x707ul) | (0x44ul << 48);
}

static int rd32(uint64_t addr, uint32_t *out) { return probe_read32(addr, out); }
static int wr32(uint64_t addr, uint32_t value) { return probe_write32(addr, value); }

// ---- the GSA's non-secure mailbox -----------------------------------------
// google-modules/soc/gs/drivers/soc/google/gsa/gsa_mbox.c: sixteen shared
// registers carry the command, its argument count and its arguments; the host
// raises the request interrupt in the second interrupt set, and the GSA
// answers by raising the response interrupt in the first. The coprocessor's
// firmware is signed and the driver hands it to the GSA, which authenticates
// it, locks the memory it was loaded into and starts the coprocessor - so
// whether the coprocessor is running at all is the GSA's answer to give.
#define GSA_MBOX_BASE    0x16490000ul
#define GSA_MBOX_MCUCTLR 0x00u
#define GSA_MBOX_INTCR0  0x24u
#define GSA_MBOX_INTMR0  0x28u
#define GSA_MBOX_INTSR0  0x2cu
#define GSA_MBOX_INTMSR0 0x30u
#define GSA_MBOX_INTGR1  0x40u
#define GSA_MBOX_SR(n)   (0x80u + 4u * (n))
#define GSA_MBOX_RSP     (1u << 31)
#define GSA_CMD_AOC_CMD  91u
#define GSA_AOC_GET_STATE 0u
#define GSA_AOC_START     1u
#define GSA_AOC_SHUTDOWN  4u
#define GSA_AOC_RELEASE_RESET 5u
#define GSA_AOC_RESET     6u

// The coprocessor's own blocks: blk_aoc is its SRAM, and pcu-base inside it is
// the power control unit whose first register holds the reset release the
// driver writes when it starts the coprocessor itself.
#define AOC_SRAM_BASE 0x17000000ul
#define AOC_PCU_BASE  0x1400000ul
#define AOC_PCU_RESET_CONTROL 0x0u
#define AOC_PCU_REVISION      0xf000u

static int gsa_mbox_cmd(uint32_t cmd, const uint32_t *args, unsigned argc,
                        uint32_t *rsp, unsigned *rsp_argc, uint32_t *rsp_err, unsigned seconds);

// ---- the coprocessor's IOMMU, from the image's own table -------------------
// The image carries the mappings its IOMMU needs: in the authentication
// header's image configuration, at iommu_offset, iommu_size bytes of 64-bit
// entries - twenty bits of virtual page number, twenty-four of physical, and
// twenty of size in pages. The driver's own (non-GSA) path maps each one into
// the coprocessor's IOMMU; the GSA does it for a signed image, and this side
// can do the same, because the IOMMU's non-secure alias takes a write.
//
// The unit is a sysmmu v9: a first-level table of 65536 32-bit entries indexed
// by the address's megabyte, each either a one-megabyte section or a pointer to
// a second-level table of 256 four-kilobyte pages; the page-table base register
// holds the table's address shifted right by twelve, and the enable bit is bit
// zero of the VM's control register.
#define AOC_IOMMU_LV1_ENTRIES 65536u
#define AOC_IOMMU_SECT_FLAG    2u
#define AOC_IOMMU_LV2_FLAG     1u
#define AOC_IOMMU_SPAGE_FLAG   2u
#define AOC_IOMMU_FLPD_AP      ((1u << 4) | (1u << 5))
#define AOC_IOMMU_FLPD_SHARE   (1u << 6)
#define AOC_IOMMU_SLPD_AP      ((1u << 2) | (1u << 3))
#define AOC_IOMMU_SLPD_SHARE   (1u << 4)
#define AOC_IOMMU_SECT_MASK    ~0xffffu          /* a megabyte, shifted right by four */
#define AOC_IOMMU_SPAGE_MASK   ~0xffu            /* a page, shifted right by four */
#define AOC_IOMMU_CFG_USE_AP   (1u << 2)
#define AOC_IOMMU_CFG_PT_NC    (0x2u << 16)

#ifdef TOKAY_AOC_FW
extern const uint8_t aoc_fw_start[];
extern const unsigned aoc_fw_size;
#endif

static uint32_t aoc_iommu_lv1[AOC_IOMMU_LV1_ENTRIES] __attribute__((aligned(4096)));
static uint32_t aoc_iommu_lv2[64][256] __attribute__((aligned(4096)));
static unsigned aoc_iommu_lv2_used;

// Map one megabyte as a section, or as a second-level table of pages when the
// addresses are not megabyte aligned.
__attribute__((unused)) static int aoc_iommu_map(uint64_t vaddr, uint64_t paddr, uint64_t size) {
    for (uint64_t off = 0; off < size; ) {
        uint64_t va = vaddr + off, pa = paddr + off;
        uint32_t index = (uint32_t)(va >> 20);
        if (index >= AOC_IOMMU_LV1_ENTRIES) return 0;
        uint64_t left = size - off;
        if (((va | pa) & 0xfffffu) == 0 && left >= (1u << 20)) {
            aoc_iommu_lv1[index] = (uint32_t)((pa >> 4) & AOC_IOMMU_SECT_MASK) |
                                   AOC_IOMMU_FLPD_AP | AOC_IOMMU_FLPD_SHARE | AOC_IOMMU_SECT_FLAG;
            off += 1u << 20;
            continue;
        }
        uint32_t *lv2;
        if (aoc_iommu_lv1[index] & AOC_IOMMU_LV2_FLAG) {
            lv2 = (uint32_t *)(uintptr_t)((uint64_t)(aoc_iommu_lv1[index] & ~0x3fu) << 4);
        } else {
            if (aoc_iommu_lv2_used >= 64) return 0;
            lv2 = aoc_iommu_lv2[aoc_iommu_lv2_used++];
            for (unsigned i = 0; i < 256; i++) lv2[i] = 0;
            aoc_iommu_lv1[index] = (uint32_t)(((uint64_t)(uintptr_t)lv2 >> 4) & ~0x3fu) | AOC_IOMMU_LV2_FLAG;
        }
        uint64_t chunk = 1u << 20;
        if (chunk > left) chunk = left;
        for (uint64_t p = 0; p < chunk; p += 4096) {
            uint32_t slot = (uint32_t)(((va + p) & 0xfffffu) >> 12);
            lv2[slot] = (uint32_t)(((pa + p) >> 4) & AOC_IOMMU_SPAGE_MASK) |
                        AOC_IOMMU_SLPD_AP | AOC_IOMMU_SLPD_SHARE | AOC_IOMMU_SPAGE_FLAG;
        }
        off += chunk;
    }
    return 1;
}

// Read the image's table, build the page table, and hand it to the IOMMU.
// Returns the number of entries mapped, or -1.
#ifdef TOKAY_AOC_FW
__attribute__((unused)) static int aoc_iommu_configure(void) {
    if (!aoc_fw_size) return -1;
    // the authentication header's image configuration, at 1408 for generation 2
    uint32_t generation = 0, config = 1408u;
    __builtin_memcpy(&generation, aoc_fw_start + 1024u + 4u, 4);
    if (generation == 1) config = 1024u + 4u + 4u + 4u + 4u + 16u + 32u + 32u + 256u;
    uint16_t iommu_offset = 0, iommu_size = 0;
    __builtin_memcpy(&iommu_offset, aoc_fw_start + config + 20u, 2);
    __builtin_memcpy(&iommu_size, aoc_fw_start + config + 22u, 2);
    if (!iommu_size || iommu_size % 8u || iommu_offset + iommu_size > 256u) return -1;
    for (unsigned i = 0; i < AOC_IOMMU_LV1_ENTRIES; i++) aoc_iommu_lv1[i] = 0;
    aoc_iommu_lv2_used = 0;
    int mapped = 0;
    for (uint32_t i = 0; i < iommu_size / 8u; i++) {
        uint64_t value = 0;
        __builtin_memcpy(&value, aoc_fw_start + config + iommu_offset + i * 8u, 8);
        uint64_t vaddr = (value & 0xfffffu) << 12;
        uint64_t paddr = ((value >> 20) & 0xffffffu) << 12;
        uint64_t size = ((value >> 44) & 0xfffffu) << 12;
        if (!size) continue;
        out_str("aoc: the image maps "); out_hex(vaddr); out_str(" to ");
        out_hex(paddr); out_str(" for "); out_hex(size); out_char('\n');
        if (!aoc_iommu_map(vaddr, paddr, size)) return -1;
        mapped++;
    }
    cache_flush((uint64_t)(uintptr_t)aoc_iommu_lv1, sizeof aoc_iommu_lv1);
    cache_flush((uint64_t)(uintptr_t)aoc_iommu_lv2, sizeof aoc_iommu_lv2);
    uint32_t cfg = 0;
    rd32(AOC_SYSMMU_BASE + 0x8408u, &cfg);
    cfg &= ~(0xfu << 16);
    cfg |= AOC_IOMMU_CFG_PT_NC | AOC_IOMMU_CFG_USE_AP;
    wr32(AOC_SYSMMU_BASE + 0x8408u, cfg);
    wr32(AOC_SYSMMU_BASE + 0x8404u, (uint32_t)((uint64_t)(uintptr_t)aoc_iommu_lv1 >> 12));
    uint32_t ctrl = 0;
    rd32(AOC_SYSMMU_BASE + 0x8000u, &ctrl);
    wr32(AOC_SYSMMU_BASE + 0x8000u, ctrl | 1u);
    wr32(AOC_SYSMMU_BASE + 0x8010u, 1u);   // invalidate everything
    return mapped;
}
#endif

// ---- the coprocessor's firmware -------------------------------------------
// aoc.bin: a four-kilobyte authentication header, then the image body. The
// driver copies the body to the start of the reserved DRAM, hands the header
// and the body's address to the GSA - which authenticates the image, locks the
// memory it was loaded into and prepares it - writes the parameters the
// firmware reads at boot where its control block will be, and asks the GSA to
// take the coprocessor out of reset. On this handset the device tree says
// gsa-enabled, so the application processor writes no trampoline and touches
// no protection unit of its own.
#define AOC_AUTH_HEADER_SIZE 4096u
#define GSA_CMD_LOAD_AOC_FW_IMG 90u
#define GSA_CMD_WAKELOCK_ACQUIRE 150u
#define AOC_PARAMETER_MAGIC 0x0a0cda7au
// The coprocessor's power request block: writing one asks for power, and the
// word at +0x40 is the acknowledgement.
#define AOC_CHIPID_BASE 0x10000000ul
#define AOC_REQ_BASE   0x154b0000ul
#define AOC_REQ_STATUS 0x40u

static uint32_t aoc_ipc_offset;   // where the loaded firmware's control block is
static int aoc_load_only;         // load and parameterise, but leave the start to the channel

#ifdef TOKAY_AOC_FW
extern const uint8_t aoc_fw_start[];
extern const unsigned aoc_fw_size;

// The whole load. Returns the code a stage reports:
//   0  no firmware in this build
//   1  the coprocessor did not acknowledge the power request
//   2  the body's first word could not be written
//   3  the body did not read back
//   4  the GSA refused the wakelock
//   5  the GSA refused the image
//   6  the image loaded and the start command failed
//   7  started, and the GSA says the coprocessor is running
//   8  started, and it is still held in reset
//   9  started, and the GSA says it is inactive or something else
__attribute__((unused)) static int aoc_gsa_load_and_start(void) {
    if (!aoc_fw_size || aoc_fw_size <= AOC_AUTH_HEADER_SIZE) return 0;

    // The driver asks for power before it loads anything.
    if (wr32(AOC_REQ_BASE, 1u)) { out_str("aoc: the power request does not write\n"); return 1; }
    uint64_t state[10];
    read_cpu_state(state);
    uint64_t hz = state[3] ? state[3] : 24576000ul;
    uint64_t deadline = read_counter() + 2 * hz;
    uint32_t ack = 0;
    int acked = 0;
    while (read_counter() < deadline) {
        if (rd32(AOC_REQ_BASE + AOC_REQ_STATUS, &ack)) break;
        if (ack) { acked = 1; break; }
    }
    if (!acked) { out_str("aoc: no acknowledgement of the power request\n"); return 1; }

    // The window, and one guarded write before the bulk copy: a bad access
    // then costs one word rather than twenty-nine megabytes.
    for (unsigned n = 0; n <= 32; n++) {
        if (n == 31) continue;
        wr32(AOC_SSMT_BASE + 0x4000u + 4u * n, 0x80000000u);
        wr32(AOC_SSMT_BASE + 0x4200u + 4u * n, 0x80000000u);
    }
    const uint8_t *body = aoc_fw_start + AOC_AUTH_HEADER_SIZE;
    uint32_t body_size = aoc_fw_size - AOC_AUTH_HEADER_SIZE;
    uint32_t first = 0, last = 0, want = 0;
    __builtin_memcpy(&first, body, 4);
    if (wr32(AOC_DRAM_BASE, first)) { out_str("aoc: the body's first word does not write\n"); return 2; }
    volatile uint32_t *to = (volatile uint32_t *)(uintptr_t)AOC_DRAM_BASE;
    const uint32_t *from = (const uint32_t *)(const void *)body;
    for (uint32_t i = 0; i < body_size / 4; i++) to[i] = from[i];
    cache_flush(AOC_DRAM_BASE, body_size);
    __builtin_memcpy(&want, body + body_size - 4, 4);
    if (rd32(AOC_DRAM_BASE + body_size - 4, &last) || last != want) {
        out_str("aoc: the body did not read back\n");
        return 3;
    }

    // The header goes where the GSA can read it: a page of this image, which
    // the loader's identity mapping makes its physical address.
    static uint8_t header[AOC_AUTH_HEADER_SIZE] __attribute__((aligned(4096)));
    for (uint32_t i = 0; i < AOC_AUTH_HEADER_SIZE; i += 4) {
        uint32_t w = 0;
        __builtin_memcpy(&w, aoc_fw_start + i, 4);
        __builtin_memcpy(header + i, &w, 4);
    }
    cache_flush((uint64_t)(uintptr_t)header, AOC_AUTH_HEADER_SIZE);

    uint32_t rsp[8] = {0}, argc = 0, err = 0;
    int rc = gsa_mbox_cmd(GSA_CMD_WAKELOCK_ACQUIRE, 0, 0, rsp, &argc, &err, 5);
    if (rc != 4) { out_str("gsa: the wakelock was refused\n"); return 4; }

    uint32_t args[4] = { (uint32_t)(uint64_t)(uintptr_t)header, 0u,
                         (uint32_t)AOC_DRAM_BASE, 0u };
    rc = gsa_mbox_cmd(GSA_CMD_LOAD_AOC_FW_IMG, args, 4, rsp, &argc, &err, 15);
    out_str("gsa: the load returned "); out_dec(rc); out_str(", err "); out_dec(err); out_char('\n');
    if (rc != 4) return 5;

    // The parameters the firmware reads at boot, written where its control
    // block will be: the superbin header's image_size is that offset.
    __builtin_memcpy(&aoc_ipc_offset, aoc_fw_start + AOC_AUTH_HEADER_SIZE + 12, 4);
    // The chip identification the driver passes along. zuma's variant takes the
    // product id and the type from the first word of the block at 0x10000000
    // and the revision from its major and minor fields.
    uint32_t id0 = 0, id10 = 0;
    rd32(AOC_CHIPID_BASE, &id0);
    rd32(AOC_CHIPID_BASE + 0x10u, &id10);
    uint32_t chip_product_id = id0 & 0xfffff000u;
    uint32_t chip_type = id0 & 0xffu;
    uint32_t chip_revision = ((id0 & 0xfu) << 4) | ((id10 >> 16) & 0xfu);
    out_str("aoc: the chip is product "); out_hex(chip_product_id);
    out_str(" type "); out_dec(chip_type); out_str(" revision "); out_dec(chip_revision);
    out_char('\n');
    uint32_t fw[][2] = {
        { 0x1001, 0x40a02 },       // board id, the device tree's aoc-board-id
        { 0x1002, 0x10000 },       // board revision
        { 0x1003, 0 },             // SRAM repaired
        { 0x1005, 0x94000000 },    // carveout address
        { 0x1006, 0x3000000 },     // carveout size
        { 0x1007, 0x9ac00000 },    // sensor direct heap, in the coprocessor's address space
        { 0x1008, 0x400000 },
        { 0x1009, 0 },             // force VNOM
        { 0x100a, 0 },             // disable monitor mode
        { 0x100b, 0 },             // enable UART
        { 0x100c, 0x9abfc000 },    // playback heap
        { 0x100d, 0x4000 },
        { 0x100e, 0x9abec000 },    // capture heap
        { 0x100f, 0x10000 },
        { 0x1010, 0 },             // force speaker ultrasonic
        { 0x1011, 0x5a5a5a5a },    // random seed
        { 0x1012, 0 },             // chip revision
        { 0x1013, 0 },             // chip type
        { 0x1014, 2 },             // GNSS type, the device tree's gnss-type
        { 0x1015, 0 },             // VoLTE release MIF
        { 0x1016, 0 },             // chip product id
        { 0x1017, 0 },             // Wi-Fi chip
    };
    const unsigned count = sizeof fw / sizeof fw[0];
    fw[16][1] = chip_revision;
    fw[17][1] = chip_type;
    fw[20][1] = chip_product_id;
    uint64_t at = AOC_DRAM_BASE + aoc_ipc_offset;
    if (wr32(at, AOC_PARAMETER_MAGIC) || wr32(at + 4, count) ||
        wr32(at + 8, 12 + count * 12)) { out_str("aoc: the parameters do not write\n"); return 6; }
    for (unsigned i = 0; i < count; i++) {
        if (wr32(at + 12 + i * 12, fw[i][0]) || wr32(at + 16 + i * 12, 4) ||
            wr32(at + 20 + i * 12, fw[i][1])) { out_str("aoc: a parameter does not write\n"); return 6; }
    }
    cache_flush(at, 12 + count * 12);
    out_str("aoc: the parameters are at "); out_hex(at); out_char('\n');

    if (aoc_load_only) {
        // The coprocessor is started over Trusty's channel, not the mailbox.
        out_str("aoc: the image is loaded and the parameters are written\n");
        return 8;
    }
    uint32_t start = GSA_AOC_START;
    rc = gsa_mbox_cmd(GSA_CMD_AOC_CMD, &start, 1, rsp, &argc, &err, 15);
    out_str("gsa: the start returned "); out_dec(rc); out_str(", err "); out_dec(err);
    if (argc) { out_str(", state "); out_dec(rsp[0]); }
    out_char('\n');
    if (rc != 4) return 6;
    if (!argc) return 9;
    if (rsp[0] == 2) return 7;
    if (rsp[0] == 1) return 8;
    return 9;
}
#endif

// One mailbox exchange. Returns 0 when the mailbox cannot be reached, 1 when
// the GSA did not answer in time, 2 when the answer is for another
// command, 3 when the GSA reported an error and 4 when it answered; the
// arguments it sent back are then in rsp.
__attribute__((unused)) static int gsa_mbox_cmd(uint32_t cmd, const uint32_t *args, unsigned argc,
                                                uint32_t *rsp, unsigned *rsp_argc, uint32_t *rsp_err,
                                                unsigned seconds) {
    uint32_t mask = 0;
    // Everything masked while the request is written: whatever ran before this
    // image left the mailbox in its own state.
    if (wr32(GSA_MBOX_BASE + GSA_MBOX_INTMR0, 0xffffu)) return 0;
    if (wr32(GSA_MBOX_BASE + GSA_MBOX_SR(0), cmd)) return 0;
    if (wr32(GSA_MBOX_BASE + GSA_MBOX_SR(1), argc)) return 0;
    for (unsigned i = 0; i < argc; i++)
        if (wr32(GSA_MBOX_BASE + GSA_MBOX_SR(2 + i), args[i])) return 0;
    if (wr32(GSA_MBOX_BASE + GSA_MBOX_INTCR0, 1u)) return 0;    // drop an old response
    if (rd32(GSA_MBOX_BASE + GSA_MBOX_INTMR0, &mask)) return 0;
    if (wr32(GSA_MBOX_BASE + GSA_MBOX_INTMR0, mask & ~1u)) return 0;
    if (wr32(GSA_MBOX_BASE + GSA_MBOX_INTGR1, 1u)) return 0;    // raise the request

    uint64_t state[10];
    read_cpu_state(state);
    uint64_t hz = state[3] ? state[3] : 24576000ul;
    uint64_t deadline = read_counter() + (uint64_t)seconds * hz;
    uint32_t status = 0;
    int answered = 0;
    while (read_counter() < deadline) {
        if (rd32(GSA_MBOX_BASE + GSA_MBOX_INTMSR0, &status)) return 0;
        if (status & 1u) { answered = 1; break; }
    }
    uint32_t rcmd = 0, rerr = 0, rargc = 0;
    if (rd32(GSA_MBOX_BASE + GSA_MBOX_SR(0), &rcmd) ||
        rd32(GSA_MBOX_BASE + GSA_MBOX_SR(1), &rerr) ||
        rd32(GSA_MBOX_BASE + GSA_MBOX_SR(2), &rargc)) return 0;
    // Clear and mask the response interrupt again, as the driver does.
    wr32(GSA_MBOX_BASE + GSA_MBOX_INTCR0, 1u);
    wr32(GSA_MBOX_BASE + GSA_MBOX_INTMR0, mask | 1u);
    *rsp_err = rerr;
    *rsp_argc = rargc;
    if (!answered) return 1;
    if (rcmd != (cmd | GSA_MBOX_RSP)) return 2;
    if (rerr) return 3;
    for (unsigned i = 0; i < rargc && i < 8; i++)
        if (rd32(GSA_MBOX_BASE + GSA_MBOX_SR(3 + i), &rsp[i])) return 0;
    return 4;
}

// The service header's indices are read through a cacheable mapping, and the
// coprocessor moves them: the line has to be dropped before a read and pushed
// after a write, or this side keeps answering with what it last saw.
static int region_read(uint64_t svc, unsigned dir, unsigned field, uint32_t *out) {
    uint64_t at = svc + AOC_SVC_REGIONS + dir * AOC_REGION_SIZE + field;
    cache_sync(at, 64);
    return rd32(at, out);
}

static int region_write(uint64_t svc, unsigned dir, unsigned field, uint32_t value) {
    uint64_t at = svc + AOC_SVC_REGIONS + dir * AOC_REGION_SIZE + field;
    int rc = wr32(at, value);
    cache_flush(at, 64);
    return rc;
}

static int name_matches(uint64_t svc, const char *name) {
    for (unsigned w = 0; w < 8; w++) {
        uint32_t word = 0;
        if (rd32(svc + w * 4, &word)) return 0;
        for (unsigned b = 0; b < 4; b++) {
            char c = (char)(word >> (8 * b));
            char want = name[w * 4 + b];
            if (c != want) return 0;
            if (!want) return 1;   // the name ended here
        }
    }
    return 1;
}

// Scan the reserved DRAM for the coprocessor's control block. Returns 0 when
// the region does not read at all, 1 when it reads and the block is not there,
// and 2 when it is found.
__attribute__((unused)) static int aoc_find_control(void) {
#ifdef TOKAY_AOC_EFW_CTRL
    // The offset the block was found at before: walking the whole region costs
    // about twenty seconds and a report that outlasts its hold makes every
    // value read the same.
    aoc_ctrl = AOC_DRAM_BASE + TOKAY_AOC_EFW_CTRL;
    {
        uint32_t magic = 0, services = 0, ssize = 0, soff = 0;
        if (rd32(aoc_ctrl, &magic) || magic != AOC_MAGIC ||
            rd32(aoc_ctrl + AOC_CTRL_SERVICES, &services) ||
            rd32(aoc_ctrl + AOC_CTRL_SERVICE_SIZE, &ssize) ||
            rd32(aoc_ctrl + AOC_CTRL_SERVICES_OFFSET, &soff)) {
            out_str("aoc: the control block is not where it was said to be\n");
            return 1;
        }
        out_str("aoc: the control block at +"); out_hex(TOKAY_AOC_EFW_CTRL);
        out_str(" services "); out_dec(services); out_char('\n');
        return 2;
    }
#endif
    uint32_t first = 0;
    uint32_t best_services = 0;
    if (rd32(AOC_DRAM_BASE, &first)) { out_str("aoc: the reserved DRAM does not read\n"); return 0; }
    // The guarded read costs a barrier pair per word, which makes a scan of
    // the whole region take minutes; the first word has already been read
    // through the guard, so the scan itself reads the words directly.
#ifdef TOKAY_AOC_EFW_FAST_SCAN
    const volatile uint32_t *words = (const volatile uint32_t *)(uintptr_t)AOC_DRAM_BASE;
#endif
    for (uint64_t off = 0; off + 0x8c <= AOC_SCAN_BYTES; off += 4) {
#ifdef TOKAY_AOC_EFW_FAST_SCAN
        if (words[off / 4] != AOC_MAGIC) continue;
#else
        uint32_t magic = 0;
        if (rd32(AOC_DRAM_BASE + off, &magic) || magic != AOC_MAGIC) continue;
#endif
        uint32_t services = 0, ssize = 0, soff = 0;
        if (rd32(AOC_DRAM_BASE + off + AOC_CTRL_SERVICES, &services) ||
            rd32(AOC_DRAM_BASE + off + AOC_CTRL_SERVICE_SIZE, &ssize) ||
            rd32(AOC_DRAM_BASE + off + AOC_CTRL_SERVICES_OFFSET, &soff)) continue;
        if (!services || services > 512) continue;
        if (ssize < AOC_SVC_REGIONS + 2 * AOC_REGION_SIZE) continue;
        if (soff + (uint64_t)services * ssize > AOC_DRAM_SIZE) continue;
        // More than one block can be left in the region across boots; the live
        // one is the one that lists the most services.
        if (services > best_services) {
            best_services = services;
            aoc_ctrl = AOC_DRAM_BASE + off;
            out_str("aoc: control block at +"); out_hex(off);
            out_str(" services "); out_dec(services);
            out_str(" size "); out_dec(ssize); out_char('\n');
        }
    }
    if (!best_services) { out_str("aoc: no control block in the reserved DRAM\n"); return 1; }
    return 2;
}

__attribute__((unused)) static uint64_t aoc_find_service(const char *name) {
    uint32_t services = 0, ssize = 0, soff = 0;
    if (rd32(aoc_ctrl + AOC_CTRL_SERVICES, &services) ||
        rd32(aoc_ctrl + AOC_CTRL_SERVICE_SIZE, &ssize) ||
        rd32(aoc_ctrl + AOC_CTRL_SERVICES_OFFSET, &soff)) return 0;
    for (uint32_t i = 0; i < services; i++) {
        uint64_t svc = aoc_ctrl + soff + (uint64_t)ssize * i;
        if (name_matches(svc, name)) return svc;
    }
    return 0;
}

// The doorbell the kernel driver rings after a write: the service's interrupt
// index picks a mailbox controller (sixteen channels each) and one bit in it.
static void aoc_doorbell(uint64_t svc) {
    uint32_t flags = 0;
    if (rd32(svc + AOC_SVC_FLAGS, &flags)) return;
    uint32_t irq = (flags & 0x00f80000u) >> 19;
    uint64_t base = AOC_MBOX_BASE + AOC_MBOX_STRIDE * (irq / 16);
    wr32(base + AOC_MBOX_INTGR0, 1u << (irq % 16));
}

static uint32_t aoc_service_type(uint64_t svc) {
    uint32_t flags = 0;
    cache_sync(svc + AOC_SVC_FLAGS, 64);
    if (rd32(svc + AOC_SVC_FLAGS, &flags)) return AOC_TYPE_QUEUE;
    return (flags & AOC_TYPE_MASK) >> 16;
}

// A queue message: an eight-byte header (the length in the first halfword) and
// the payload, in the slot the write index names.
static int aoc_queue_write(uint64_t svc, const uint8_t *payload, uint32_t len) {
    uint32_t size = 0, slots = 0, tx = 0, wp = 0, offset = 0;
    if (region_read(svc, AOC_DOWN, AOC_REG_SIZE, &size) ||
        region_read(svc, AOC_DOWN, AOC_REG_SLOTS, &slots) ||
        region_read(svc, AOC_DOWN, AOC_REG_TX, &tx) ||
        region_read(svc, AOC_DOWN, AOC_REG_WP, &wp) ||
        region_read(svc, AOC_DOWN, AOC_REG_OFFSET, &offset)) return 0;
    if (!slots || len + 8 > size) return 0;
    uint64_t slot = aoc_ctrl + offset + (uint64_t)size * (tx % slots);
    if (wr32(slot, len) || wr32(slot + 4, 0)) return 0;
    for (uint32_t i = 0; i < len; i += 4) {
        uint32_t word = 0;
        for (unsigned b = 0; b < 4 && i + b < len; b++) word |= (uint32_t)payload[i + b] << (8 * b);
        if (wr32(slot + 8 + i, word)) return 0;
    }
    cache_flush(slot, size);
    region_write(svc, AOC_DOWN, AOC_REG_TX, tx + 1);
    region_write(svc, AOC_DOWN, AOC_REG_WP, (wp + 1) % size);
    aoc_doorbell(svc);
    return 1;
}

static int aoc_queue_read(uint64_t svc, uint8_t *out, uint32_t max, uint32_t *len) {
    uint32_t size = 0, slots = 0, tx = 0, rx = 0, rp = 0, offset = 0;
    if (region_read(svc, AOC_UP, AOC_REG_SIZE, &size) ||
        region_read(svc, AOC_UP, AOC_REG_SLOTS, &slots) ||
        region_read(svc, AOC_UP, AOC_REG_TX, &tx) ||
        region_read(svc, AOC_UP, AOC_REG_RX, &rx) ||
        region_read(svc, AOC_UP, AOC_REG_RP, &rp) ||
        region_read(svc, AOC_UP, AOC_REG_OFFSET, &offset)) return 0;
    if (!slots || tx == rx) return 0;
    uint64_t slot = aoc_ctrl + offset + (uint64_t)size * (rx % slots);
    cache_sync(slot, size);
    uint32_t header = 0;
    if (rd32(slot, &header)) return 0;
    uint32_t length = header & 0xffffu;
    uint32_t take = length > max ? max : length;
    for (uint32_t i = 0; i < take; i += 4) {
        uint32_t word = 0;
        if (rd32(slot + 8 + i, &word)) return 0;
        for (unsigned b = 0; b < 4 && i + b < take; b++) out[i + b] = (uint8_t)(word >> (8 * b));
    }
    *len = length;
    // The slot is consumed whatever its length: a message this side cannot
    // hold must not wedge the queue.
    region_write(svc, AOC_UP, AOC_REG_RX, rx + 1);
    region_write(svc, AOC_UP, AOC_REG_RP, (rp + 1) % size);
    return 1;
}

// A ring: a byte stream that wraps at the region's size.
__attribute__((unused)) static int aoc_ring_write(uint64_t svc, const uint8_t *data, uint32_t len) {
    uint32_t size = 0, wp = 0, tx = 0, offset = 0;
    if (region_read(svc, AOC_DOWN, AOC_REG_SIZE, &size) ||
        region_read(svc, AOC_DOWN, AOC_REG_WP, &wp) ||
        region_read(svc, AOC_DOWN, AOC_REG_TX, &tx) ||
        region_read(svc, AOC_DOWN, AOC_REG_OFFSET, &offset)) return 0;
    if (!size) return 0;
    if (len > size) len = size;          // the driver commits only the beginning
    uint64_t ring = aoc_ctrl + offset;
    uint32_t first = size - wp < len ? size - wp : len;
    for (uint32_t i = 0; i < len; i += 4) {
        uint32_t word = 0;
        for (unsigned b = 0; b < 4 && i + b < len; b++) word |= (uint32_t)data[i + b] << (8 * b);
        uint64_t at = ring + ((wp + i) % size);
        if (wr32(at, word)) return 0;
    }
    cache_flush(ring + wp, first);
    if (len > first) cache_flush(ring, len - first);
    region_write(svc, AOC_DOWN, AOC_REG_TX, tx + len);
    region_write(svc, AOC_DOWN, AOC_REG_WP, (wp + len) % size);
    aoc_doorbell(svc);
    return 1;
}

// A ring read that leaves the read pointer alone: what the ring holds from
// there, wrapped at the region's size. A message is only whole once all of it
// has arrived, so the pointer moves after the parse and not before it.
static uint32_t aoc_ring_peek(uint64_t svc, uint8_t *out, uint32_t max) {
    uint32_t size = 0, tx = 0, rx = 0, wp = 0, rp = 0, offset = 0;
    if (region_read(svc, AOC_UP, AOC_REG_SIZE, &size) ||
        region_read(svc, AOC_UP, AOC_REG_TX, &tx) ||
        region_read(svc, AOC_UP, AOC_REG_RX, &rx) ||
        region_read(svc, AOC_UP, AOC_REG_WP, &wp) ||
        region_read(svc, AOC_UP, AOC_REG_RP, &rp) ||
        region_read(svc, AOC_UP, AOC_REG_OFFSET, &offset)) return 0;
    if (!size) return 0;
    uint32_t available;
    if (wp > rp) available = wp - rp;
    else if (wp < rp) available = wp + size - rp;
    else available = (tx == rx) ? 0 : size;
    if (available > size) available = size;
    uint32_t n = available < max ? available : max;
    if (!n) return 0;
    uint64_t ring = aoc_ctrl + offset;
    cache_sync(ring, size);
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t word = 0;
        if (rd32(ring + ((rp + i) % size), &word)) break;
        for (unsigned b = 0; b < 4 && i + b < n; b++) out[i + b] = (uint8_t)(word >> (8 * b));
    }
    return n;
}

static void aoc_ring_consume(uint64_t svc, uint32_t n) {
    uint32_t size = 0, rx = 0, rp = 0;
    if (region_read(svc, AOC_UP, AOC_REG_SIZE, &size) ||
        region_read(svc, AOC_UP, AOC_REG_RX, &rx) ||
        region_read(svc, AOC_UP, AOC_REG_RP, &rp) || !size) return;
    region_write(svc, AOC_UP, AOC_REG_RX, rx + n);
    region_write(svc, AOC_UP, AOC_REG_RP, (rp + n) % size);
}

static void efw_put16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void efw_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

// The room this side has made in the receive ring and has not yet given back.
// The coprocessor writes to that ring only as far as it has credit, and it is
// given back on the control queue, one message per batch.
static uint32_t efw_rx_credit;

// One whole message from a service, whatever kind it is: a queue gives the
// body of its next slot, a ring gives its next message - the coprocessor's
// header and its payload - once all of it has arrived.
static int aoc_svc_read(uint64_t svc, uint8_t *out, uint32_t max, uint32_t *len) {
    if (aoc_service_type(svc) != AOC_TYPE_RING) return aoc_queue_read(svc, out, max, len);
    uint32_t header = efw_aoc_hdr ? efw_aoc_hdr : 30u;
    uint32_t have = aoc_ring_peek(svc, out, max);
    if (have < header) return 0;
    uint32_t size = (uint32_t)out[16] | ((uint32_t)out[17] << 8) |
                    ((uint32_t)out[18] << 16) | ((uint32_t)out[19] << 24);
    uint32_t total = (header + size + 31u) & ~31u;
    if (total > have) return 0;
    aoc_ring_consume(svc, total);
    *len = total < max ? total : max;
    if (svc == aoc_svc_rx) efw_rx_credit += total;
    return 1;
}

// Give the coprocessor back the room this side has made in the receive ring:
// a control message of type 4 with the byte count at offset 1 and the ring at
// offset 5. Without it the coprocessor's credit runs out and it sends nothing.
static void efw_credit_flush(void) {
    if (!efw_rx_credit || !aoc_svc_ctl) return;
    uint8_t msg[EFW_CTL_MSG];
    for (unsigned i = 0; i < EFW_CTL_MSG; i++) msg[i] = 0;
    msg[0] = 4;
    efw_put32(msg + 1, efw_rx_credit);
    msg[5] = 0;
    if (aoc_queue_write(aoc_svc_ctl, msg, EFW_CTL_MSG)) efw_rx_credit = 0;
}

static int aoc_svc_write(uint64_t svc, const uint8_t *data, uint32_t len) {
    return aoc_service_type(svc) == AOC_TYPE_RING ? aoc_ring_write(svc, data, len)
                                                  : aoc_queue_write(svc, data, len);
}

__attribute__((unused)) static void aoc_svc_drain(uint64_t svc) {
    uint8_t drain[512];
    uint32_t len = 0;
    for (int i = 0; i < 32 && aoc_svc_read(svc, drain, sizeof drain, &len); i++) { }
    efw_credit_flush();
}

// ---- the channel services ---------------------------------------------------
// com.google.chre is not a plain byte pipe: aoc_channel_dev gives every open
// file a channel index, tells the coprocessor about it with an open command,
// and puts the index in the first four bytes of every message. The kernel does
// both for the Context Hub service; the loader has to do it itself.
#define AOCC_CMD_OPEN_CHANNEL 0u

static void put32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

__attribute__((unused)) static int aoc_channel_open(uint64_t svc, uint32_t index) {
    uint8_t msg[12];
    put32le(msg + 0, 0);                      // a command message always carries index 0
    put32le(msg + 4, AOCC_CMD_OPEN_CHANNEL);
    put32le(msg + 8, index);
    return aoc_queue_write(svc, msg, sizeof msg);
}

__attribute__((unused)) static int aoc_channel_write(uint64_t svc, uint32_t index, const uint8_t *payload, uint32_t len) {
    uint8_t msg[1024];
    if (len + 4 > sizeof msg) return 0;
    put32le(msg, index);
    for (uint32_t i = 0; i < len; i++) msg[4 + i] = payload[i];
    return aoc_queue_write(svc, msg, len + 4);
}

// ---- the CHRE host protocol: load a nanoapp --------------------------------
// The coprocessor's Bluetooth side is a CHRE nanoapp the application processor
// loads: /vendor/etc/chre/blue.so, whose forty-byte header carries the NANO
// magic, the application id, the version and the flags. The host protocol is
// FlatBuffers (platform/shared/idl/host_messages.fbs): the root is a
// MessageContainer table whose message field is a union, and the union value 6
// is LoadNanoappRequest. A binary is sent in fragments, each with its
// fragment_id and the total size.
#ifdef TOKAY_AOC_NANOAPP
extern const uint8_t aoc_nanoapp_start[];
extern const unsigned aoc_nanoapp_size;
#endif

// The AOSP schema gives LoadNanoappRequest the union value 6, but the
// coprocessor's own messages put a ten-field table on union value 3, so the
// value is a build option until the device's enum is pinned.
#ifndef TOKAY_AOC_EFW_UNION
#define TOKAY_AOC_EFW_UNION 6u
#endif
#define CHRE_UNION_LOAD_NANOAPP TOKAY_AOC_EFW_UNION
#define CHRE_FRAGMENT_MAX 800u

struct fb_buf {
    uint8_t data[1024];
    unsigned len;
};

static void fb_u8(struct fb_buf *b, uint8_t v) { b->data[b->len++] = v; }
static void fb_align(struct fb_buf *b, unsigned n) { while (b->len % n) b->data[b->len++] = 0; }
static void fb_u16(struct fb_buf *b, uint16_t v) {
    fb_align(b, 2);
    b->data[b->len++] = (uint8_t)v;
    b->data[b->len++] = (uint8_t)(v >> 8);
}
static void fb_u32(struct fb_buf *b, uint32_t v) {
    fb_align(b, 4);
    for (unsigned i = 0; i < 4; i++) b->data[b->len++] = (uint8_t)(v >> (8 * i));
}
static void fb_u64(struct fb_buf *b, uint64_t v) {
    fb_align(b, 8);
    for (unsigned i = 0; i < 8; i++) b->data[b->len++] = (uint8_t)(v >> (8 * i));
}
static void fb_bytes(struct fb_buf *b, const uint8_t *p, unsigned n) {
    for (unsigned i = 0; i < n; i++) b->data[b->len++] = p[i];
}

// Build one MessageContainer carrying a LoadNanoappRequest for one fragment.
// The layout is fixed: the root offset, the binary vector, then each table's
// vtable immediately before its table.
__attribute__((unused)) static unsigned chre_build_load(struct fb_buf *b, const uint8_t *chunk, uint32_t chunk_len,
                                uint32_t fragment_id, uint32_t total_size, uint64_t app_id,
                                uint32_t app_version, uint32_t target_api, uint32_t flags,
                                uint16_t client_id) {
    b->len = 0;
    fb_u32(b, 0);                                    // the root offset, patched last
    fb_align(b, 4);
    unsigned vector = b->len;
    fb_u32(b, chunk_len);
    fb_bytes(b, chunk, chunk_len);
    fb_align(b, 4);

    // LoadNanoappRequest: ten fields, so a vtable of 4 + 20 bytes.
    fb_align(b, 2);
    unsigned req_vtable = b->len;
    fb_u16(b, 4 + 2 * 10);
    fb_u16(b, 44);                                   // the table's inline size
    static const uint16_t req_slots[10] = { 4, 8, 16, 20, 24, 28, 32, 0, 36, 40 };
    for (unsigned i = 0; i < 10; i++) fb_u16(b, req_slots[i]);

    fb_align(b, 4);
    unsigned req = b->len;
    fb_u32(b, (uint32_t)(req - req_vtable));         // soffset to the vtable
    fb_u32(b, 1);                                    // transaction_id
    fb_u64(b, app_id);
    fb_u32(b, app_version);
    fb_u32(b, target_api);
    fb_u32(b, (uint32_t)(vector - (req + 24)));      // app_binary
    fb_u32(b, fragment_id);
    fb_u32(b, total_size);
    fb_u32(b, flags);
    fb_u8(b, 0);                                     // respond_before_start
    fb_align(b, 4);

    // MessageContainer: the union type, the union offset and the host address.
    fb_align(b, 2);
    unsigned box_vtable = b->len;
    fb_u16(b, 4 + 2 * 3);
    fb_u16(b, 16);
    fb_u16(b, 4);                                    // message type
    fb_u16(b, 8);                                    // message
    fb_u16(b, 12);                                   // host address

    fb_align(b, 4);
    unsigned box = b->len;
    fb_u32(b, (uint32_t)(box - box_vtable));
    fb_u8(b, CHRE_UNION_LOAD_NANOAPP);
    fb_align(b, 4);
    fb_u32(b, (uint32_t)(req - (box + 8)));
    fb_u16(b, client_id);
    fb_align(b, 4);

    b->data[0] = (uint8_t)box;
    b->data[1] = (uint8_t)(box >> 8);
    b->data[2] = (uint8_t)(box >> 16);
    b->data[3] = (uint8_t)(box >> 24);
    return b->len;
}

// Load the nanoapp over the CHRE host channel and say what appeared.
//   0  the address is not mapped
//   1  no control block
//   2  no com.google.chre service
//   3  the fragments went out and no offload service appeared
//   4  chre_bt_offload_ctl appeared
//   5  chre_bt_offload_ctl and _data_tx appeared
//   6  all three appeared
__attribute__((unused)) static int chre_load_nanoapp(uint64_t app_id, uint32_t app_version, uint32_t target_api,
                             uint32_t flags) {
#ifdef TOKAY_AOC_NANOAPP
    uint64_t host = aoc_find_service("com.google.chre");
    if (!host) { out_str("aoc: no com.google.chre service\n"); return 2; }
    const uint32_t channel = 1;
    if (!aoc_channel_open(host, channel)) { out_str("aoc: the channel did not open\n"); return 2; }
    static struct fb_buf buf;
    uint32_t total = aoc_nanoapp_size;
    uint32_t fragment = 0;
    for (uint32_t off = 0; off < total; off += CHRE_FRAGMENT_MAX) {
        uint32_t n = total - off < CHRE_FRAGMENT_MAX ? total - off : CHRE_FRAGMENT_MAX;
        unsigned len = chre_build_load(&buf, aoc_nanoapp_start + off, n, ++fragment, total,
                                       app_id, app_version, target_api, flags, 0);
        if (!aoc_channel_write(host, channel, buf.data, len)) {
            out_str("aoc: a fragment did not go out\n");
            return 3;
        }
        aoc_delay_us(2000);
    }
    out_str("aoc: sent "); out_dec(fragment); out_str(" fragments\n");
    // The coprocessor answers on the same channel: a LoadNanoappResponse per
    // fragment. Reading one says whether the load was accepted at all.
    int answered = 0;
    for (int i = 0; i < 8 && !answered; i++) {
        uint8_t reply[512];
        uint32_t len = 0;
        if (!aoc_queue_read(host, reply, sizeof reply, &len)) { aoc_delay_us(5000); continue; }
        answered = 1;
        out_str("aoc: a reply of "); out_dec(len); out_str(" bytes:");
        for (uint32_t k = 0; k < len && k < 24; k++) { out_char(' '); out_hex(reply[k]); }
        out_char('\n');
    }
    // The table is rebuilt when the nanoapp starts, so look again.
    aoc_find_control();
    unsigned bits = 0;
    if (aoc_find_service("chre_bt_offload_ctl")) bits |= 1u;
    if (aoc_find_service("chre_bt_offload_data_tx")) bits |= 2u;
    if (aoc_find_service("chre_bt_offload_data_rx")) bits |= 4u;
    out_str("aoc: offload bits "); out_dec(bits); out_char('\n');
    if (bits == 7) return 6;
    if (bits & 1u) return 5;
    return answered ? 4 : 3;
#else
    (void)app_id; (void)app_version; (void)target_api; (void)flags;
    return 2;
#endif
}

// ---- finding a real host message in the coprocessor's memory ----------------
// The Context Hub service's last messages are still in the shared memory, and a
// MessageContainer is easy to spot: its vtable is ten bytes - the vtable size,
// the table size and three slots - immediately before the table it describes.
//   stage 12  the union type of the first container found (0 when there is none)
//   stage 13  the low nibble of the application id of the first
//             LoadNanoappRequest found (0 when there is none)
__attribute__((unused)) static uint64_t chre_find_container(void) {
    for (uint64_t off = 0; off + 64 <= AOC_DRAM_SIZE; off += 4) {
        uint32_t head = 0, slots = 0;
#ifdef TOKAY_AOC_EFW_FAST_SCAN
        const volatile uint32_t *words = (const volatile uint32_t *)(uintptr_t)AOC_DRAM_BASE;
        head = words[off / 4];
        slots = words[off / 4 + 1];
#else
        if (rd32(AOC_DRAM_BASE + off, &head) || rd32(AOC_DRAM_BASE + off + 4, &slots)) continue;
#endif
        // vtable size 10, table size 14 or 16, then the union type, the union
        // offset and the host address at 4, 8 and 12.
        if ((head & 0xffffu) != 10u) continue;
        if (((head >> 16) & 0xffffu) != 14u && ((head >> 16) & 0xffffu) != 16u) continue;
        if (slots != 0x00080004u) continue;
        uint64_t table = AOC_DRAM_BASE + off + 12;
        uint32_t soffset = 0;
        if (rd32(table, &soffset)) continue;
        if (soffset != 12) continue;
        return table;
    }
    return 0;
}

__attribute__((unused)) static uint32_t chre_container_union(uint64_t table) {
    uint32_t type = 0;
    if (rd32(table + 4, &type)) return 0;
    return type & 0xffu;
}

// The coprocessor's own load request: the first container whose message has a
// table of eight or more fields. The AOSP schema's union value is not the one
// this coprocessor uses, so the table is found by its size rather than by the
// union value.
__attribute__((unused)) static uint64_t chre_find_large_request(void) {
    for (uint64_t off = 0; off + 64 <= AOC_DRAM_SIZE; off += 4) {
        uint32_t head = 0, slots = 0;
#ifdef TOKAY_AOC_EFW_FAST_SCAN
        const volatile uint32_t *words = (const volatile uint32_t *)(uintptr_t)AOC_DRAM_BASE;
        head = words[off / 4];
        slots = words[off / 4 + 1];
#else
        if (rd32(AOC_DRAM_BASE + off, &head) || rd32(AOC_DRAM_BASE + off + 4, &slots)) continue;
#endif
        if ((head & 0xffffu) != 10u) continue;
        if (((head >> 16) & 0xffffu) != 14u && ((head >> 16) & 0xffffu) != 16u) continue;
        if (slots != 0x00080004u) continue;
        uint64_t table = AOC_DRAM_BASE + off + 12;
        uint32_t soffset = 0;
        if (rd32(table, &soffset) || soffset != 12) continue;
        uint32_t type = chre_container_union(table);
        if (!type || type > 64) continue;
        uint32_t delta = 0;
        if (rd32(table + 8, &delta)) continue;
        // A real message keeps its payload close: the union's table sits within
        // a few hundred bytes of the container. Anything further is a byte
        // pattern inside a nanoapp fragment that happens to look like a vtable.
        if (delta > 512 || delta < 8) continue;
        uint64_t request = table + 8 + delta;
        uint32_t request_soffset = 0, request_head = 0;
        if (rd32(request, &request_soffset)) continue;
        uint64_t vtable = request - request_soffset;
        if (rd32(vtable, &request_head)) continue;
        uint32_t vtable_size = request_head & 0xffffu, table_size = (request_head >> 16) & 0xffffu;
        if (vtable_size < 20 || vtable_size > 28 || (vtable_size & 1)) continue;
        if (table_size < 8 || table_size > 96) continue;
        // A real table's slots rise and stay inside the table; anything else is
        // a byte pattern that happens to look like a vtable.
        uint32_t count = (vtable_size - 4) / 2, previous = 0;
        int sane = 1;
        for (uint32_t i = 0; i < count && sane; i++) {
            uint32_t word = 0;
            if (rd32(vtable + 4 + (i / 2) * 4, &word)) { sane = 0; break; }
            uint32_t slot = (i & 1) ? (word >> 16) : (word & 0xffffu);
            if (slot >= table_size) sane = 0;
            else if (slot && slot < previous) sane = 0;
            else if (slot) previous = slot;
        }
        if (sane) return request;
    }
    return 0;
}

// ---- the CHRE host channel's own ring --------------------------------------
// The messages the application processor wrote are still in the channel's ring,
// and the ring's geometry gives their exact boundaries: unlike a scan of the
// whole region, nothing else can be mistaken for a message.
//   0  com.google.chre is not in the service table
//   1  its ring holds nothing
//   2  the ring holds no MessageContainer
//   3..  the union value of the first container in it
__attribute__((unused)) static uint64_t chre_ring_container(uint32_t *type_out, int wide) {
    uint64_t svc = aoc_find_service("com.google.chre");
    if (!svc) return 0;
    uint32_t offset = 0, size = 0, tx = 0, rx = 0;
    if (region_read(svc, AOC_DOWN, AOC_REG_OFFSET, &offset) ||
        region_read(svc, AOC_DOWN, AOC_REG_SIZE, &size) ||
        region_read(svc, AOC_DOWN, AOC_REG_TX, &tx) ||
        region_read(svc, AOC_DOWN, AOC_REG_RX, &rx)) return 0;
    if (!size) return 0;
    uint32_t available = tx >= rx ? tx - rx : tx + size - rx;
    if (available > size) available = size;
    if (!available) { if (type_out) *type_out = 1; return 0; }
    uint64_t ring = aoc_ctrl + offset;
    // Wide messages only when asked for: the load request is the one whose
    // table carries many fields.
#ifdef TOKAY_AOC_EFW_FAST_SCAN
    // The guarded read costs a barrier pair per word, and a walk of the whole
    // ring overran the hold: every value then read the same, because the loader
    // clamps a report that outlasts its budget. The loader runs with an identity
    // mapping and the region reads, so the walk reads the words directly.
    const volatile uint32_t *ring_words = (const volatile uint32_t *)(uintptr_t)ring;
#endif
    for (uint32_t i = 0; i + 24 <= available; i++) {
        uint64_t at = ring + ((rx + i) % size);
        uint32_t head = 0, slots = 0;
#ifdef TOKAY_AOC_EFW_FAST_SCAN
        uint32_t wi = ((rx + i) % size) / 4;
        head = ring_words[wi];
        slots = ring_words[wi + 1];
#else
        if (rd32(at, &head) || rd32(at + 4, &slots)) continue;
#endif
        if ((head & 0xffffu) != 10u) continue;
        if (((head >> 16) & 0xffffu) != 14u && ((head >> 16) & 0xffffu) != 16u) continue;
        if (slots != 0x00080004u) continue;
        uint64_t table = at + 12;
        uint32_t soffset = 0;
        if (rd32(table, &soffset) || soffset != 12) continue;
        if (wide) {
            uint32_t delta = 0, request_soffset = 0, request_head = 0;
            if (rd32(table + 8, &delta) || delta < 8 || delta > 512) continue;
            uint64_t request = table + 8 + delta;
            if (rd32(request, &request_soffset)) continue;
            if (rd32(request - request_soffset, &request_head)) continue;
            if (((request_head & 0xffffu) - 4) / 2 < 8) continue;
        }
        if (type_out) *type_out = chre_container_union(table);
        return table;
    }
    if (type_out) *type_out = 2;
    return 0;
}

// ---- EFW ------------------------------------------------------------------
static int efw_ctl_send(uint8_t type, const uint8_t *params, unsigned count) {
    uint8_t msg[EFW_CTL_MSG];
    for (unsigned i = 0; i < EFW_CTL_MSG; i++) msg[i] = 0;
    msg[0] = type;
    for (unsigned i = 0; i < count && 1 + i < EFW_CTL_MSG; i++) msg[1 + i] = params[i];
    return aoc_queue_write(aoc_svc_ctl, msg, EFW_CTL_MSG);
}

// The handshake the HAL runs: a sync message out, a paused message back, the
// data ring drained, and then the configuration. Returns 0 when nothing came
// back, 1 when only the pause did, and 2 when the transport is configured.
__attribute__((unused)) static int efw_handshake(void) {
    if (!efw_ctl_send(0, 0, 0)) return 0;
    // The coprocessor's answers are longer than the forty-eight bytes this side
    // sends: a message that does not fit must still be consumed, or the queue
    // never moves on.
    uint8_t msg[512];
    uint32_t len = 0;
    int paused = 0, answered = 0;
    // The coprocessor answers in its own time: wait for it in real time, not in
    // a dozen spins of a few microseconds.
    uint64_t state[10];
    read_cpu_state(state);
    uint64_t hz = state[3] ? state[3] : 24576000ul;
    uint64_t deadline = read_counter() + 8 * hz;
    while (read_counter() < deadline) {
        if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
        out_str("aoc: ctl type "); out_dec(msg[0]); out_char('\n');
        if (msg[0] == 1) {
            paused = 1;
            // The drain is bounded: a queue that keeps answering would take the
            // whole window with it.
            aoc_svc_drain(aoc_svc_rx);
            // The coprocessor stops at the pause and says nothing more until
            // this side answers with type 2; the synced message follows it. It
            // is sent once: the pause can arrive again, and a second answer
            // leaves the exchange where it was.
            if (!answered) { efw_ctl_send(2, 0, 0); answered = 1; }
        }
        if (msg[0] == 3) {
            // The synced message's own fields, when it is long enough to carry
            // them; a shorter one still means the transport is configured.
            if (len >= 15) {
                uint32_t hdr = (uint32_t)msg[9] | ((uint32_t)msg[10] << 8) |
                               ((uint32_t)msg[11] << 16) | ((uint32_t)msg[12] << 24);
                if (hdr >= 24 && hdr <= 64) efw_aoc_hdr = hdr;
                out_str("aoc: synced, aoc header "); out_dec(efw_aoc_hdr);
                out_str(" ap version "); out_dec(msg[13]);
                out_str(" aoc version "); out_dec(msg[14]); out_char('\n');
            } else {
                out_str("aoc: synced, a short message of "); out_dec(len);
                out_str(" bytes\n");
            }
            return 2;
        }
    }
    return paused;
}

// One HCI command: the 17-byte header and a selector-8 payload, padded to a
// multiple of 32 bytes in the ring.
// One HCI command, exactly as the HAL's SendHci builds it: a 17-byte header -
// a timestamp, the payload size, the sequence and the type byte - then a
// six-byte payload head - the selector 8, a flag and the H4 type - then the
// packet. The whole message is rounded up to a multiple of 32 bytes.
// The type byte at offset 16 of the transmit header: 0 a normal message, 1 one
// that asks for a reply.
static uint32_t efw_ap_type = EFW_FLAG_NORMAL;

// One message on the transmit service: the 17-byte header - a timestamp the
// reference driver leaves zero, the payload size, the sequence and the flags -
// then the four-byte message type, the prefix and the body. The whole message
// is rounded up to a multiple of 32 bytes.
static int efw_send_frame(uint32_t type, uint32_t flags, const uint8_t *prefix, uint32_t prefix_len,
                          const uint8_t *body, uint32_t body_len) {
    uint8_t msg[512];
    uint32_t payload = 4 + prefix_len + body_len;
    uint32_t total = EFW_AP_HDR + payload;
    uint32_t padded = (total + 31u) & ~31u;
    if (padded > sizeof msg) return 0;
    for (uint32_t i = 0; i < padded; i++) msg[i] = 0;
    efw_put32(msg + 8, payload);
    efw_put32(msg + 12, efw_ap_seq);
    msg[16] = (uint8_t)flags;
    efw_put32(msg + EFW_AP_HDR, type);
    for (uint32_t i = 0; i < prefix_len; i++) msg[EFW_AP_HDR + 4 + i] = prefix[i];
    for (uint32_t i = 0; i < body_len; i++) msg[EFW_AP_HDR + 4 + prefix_len + i] = body[i];
    efw_ap_seq++;
    return aoc_svc_write(aoc_svc_tx, msg, padded);
}

// One HCI packet: message type 8, then a two-byte prefix - 1 for a command and
// 0 for data, and the H4 type - then the packet itself.
__attribute__((unused)) static int efw_send_hci(uint8_t h4, const uint8_t *hci, uint32_t len) {
    uint8_t prefix[2];
    prefix[0] = (h4 == 0x01) ? 1 : 0;
    prefix[1] = h4;
    return efw_send_frame(EFW_MSG_HCI, EFW_FLAG_NORMAL, prefix, sizeof prefix, hci, len);
}

// The bring-up the HAL runs before any HCI, and the reference driver after it:
// a FlatBuffer message whose union table carries two bytes.
static int efw_send_fb_u8_2(uint32_t union_type, uint8_t field4, uint8_t field6) {
    uint8_t fb[40];
    for (unsigned i = 0; i < sizeof fb; i++) fb[i] = 0;
    efw_put32(fb + 0, 12);          // the root table's offset
    efw_put16(fb + 4, 8);           // the root vtable's size
    efw_put16(fb + 6, 12);          // the root table's size
    efw_put16(fb + 8, 4);           // the union type's field offset
    efw_put16(fb + 10, 8);          // the union table's field offset
    efw_put32(fb + 12, 8);          // back to the vtable
    fb[16] = (uint8_t)union_type;
    efw_put32(fb + 20, 12);         // the subtable, at 32
    efw_put16(fb + 24, 8);          // the subtable vtable's size
    efw_put16(fb + 26, 8);          // the subtable's size
    efw_put16(fb + 28, 4);          // the first field
    efw_put16(fb + 30, 6);          // the second field
    efw_put32(fb + 32, 8);          // back to the vtable
    fb[36] = field4;
    fb[38] = field6;
    return efw_send_frame(EFW_MSG_FLATBUFFER, EFW_FLAG_NORMAL, 0, 0, fb, sizeof fb);
}

// A FlatBuffer message whose union table is empty.
static int efw_send_fb_empty(uint32_t union_type, uint32_t flags) {
    uint8_t fb[32];
    for (unsigned i = 0; i < sizeof fb; i++) fb[i] = 0;
    efw_put32(fb + 0, 12);
    efw_put16(fb + 4, 8);
    efw_put16(fb + 6, 12);
    efw_put16(fb + 8, 4);
    efw_put16(fb + 10, 8);
    efw_put32(fb + 12, 8);
    fb[16] = (uint8_t)union_type;
    efw_put32(fb + 20, 8);          // the subtable, at 28
    efw_put16(fb + 24, 4);          // its empty vtable, at 24
    efw_put16(fb + 26, 4);
    efw_put32(fb + 28, 4);          // back to the vtable
    return efw_send_frame(EFW_MSG_FLATBUFFER, flags, 0, 0, fb, sizeof fb);
}

// A FlatBuffer message that configures the coprocessor's serial port: the baud
// rate as a word and the stop bits as a byte.
static int efw_send_fb_uart(uint32_t baud, uint8_t stop_bits) {
    uint8_t fb[44];
    for (unsigned i = 0; i < sizeof fb; i++) fb[i] = 0;
    efw_put32(fb + 0, 12);
    efw_put16(fb + 4, 8);
    efw_put16(fb + 6, 12);
    efw_put16(fb + 8, 4);
    efw_put16(fb + 10, 8);
    efw_put32(fb + 12, 8);
    fb[16] = EFW_FB_CONFIG_UART;
    efw_put32(fb + 20, 12);
    efw_put16(fb + 24, 8);
    efw_put16(fb + 26, 12);
    efw_put16(fb + 28, 4);
    efw_put16(fb + 30, 8);
    efw_put32(fb + 32, 8);
    efw_put32(fb + 36, baud);
    fb[40] = stop_bits;
    return efw_send_frame(EFW_MSG_FLATBUFFER, EFW_FLAG_NORMAL, 0, 0, fb, sizeof fb);
}

// The stock HAL's configuration notification: union type 8 with a subtable of
// six fields, each read out of one of the HAL's six strings as a pointer and a
// length. The values are the handset's own, from
// /vendor/etc/bluetooth/hal_config.json and bt_vendor_overlay.conf.
__attribute__((unused)) static int efw_send_fb_notify(const char *const *strs) {
    uint8_t fb[512];
    for (unsigned i = 0; i < sizeof fb; i++) fb[i] = 0;
    efw_put32(fb + 0, 12);          // the root table, at 12
    efw_put16(fb + 4, 8);           // the root vtable's size
    efw_put16(fb + 6, 12);          // the root table's size
    efw_put16(fb + 8, 4);           // the union type's field offset
    efw_put16(fb + 10, 8);          // the union table's field offset
    efw_put32(fb + 12, 8);          // back to the vtable at 4
    fb[16] = EFW_FB_INITIALIZE;
    efw_put32(fb + 20, 20);         // the subtable, at 40
    efw_put16(fb + 24, 16);         // the subtable vtable's size: 4 + 2 * 6
    efw_put16(fb + 26, 28);         // the subtable's size: 4 + 6 * 4
    for (unsigned i = 0; i < 6; i++) efw_put16(fb + 28 + 2 * i, 4 + 4 * i);
    efw_put32(fb + 40, 16);         // back to the vtable at 24
    uint32_t at = 68;
    for (unsigned i = 0; i < 6; i++) {
        const char *str = strs[i] ? strs[i] : "";
        uint32_t n = 0;
        while (str[n]) n++;
        if (at + 4 + n + 1 + 4 > sizeof fb) return 0;
        uint32_t field = 40 + 4 + 4 * i;
        efw_put32(fb + at, n);
        for (uint32_t k = 0; k < n; k++) fb[at + 4 + k] = (uint8_t)str[k];
        fb[at + 4 + n] = 0;
        efw_put32(fb + field, at - field);     // relative to the field itself
        at += 4 + n + 1;
        while (at & 3) at++;
    }
    return efw_send_frame(EFW_MSG_FLATBUFFER, EFW_FLAG_NORMAL, 0, 0, fb, at);
}

// The message the stock HAL's transport preparation sends once it has read the
// offload's state: union type 8 with a subtable of six fields. The values are
// not known yet - the HAL builds them out of the reply and its own
// configuration - so every field is left zero and the vtable points every slot
// into the zeroed table, which any reader takes as a zero whatever its width.
__attribute__((unused)) static int efw_send_fb_init(void) {
    uint8_t fb[64];
    for (unsigned i = 0; i < sizeof fb; i++) fb[i] = 0;
    efw_put32(fb + 0, 12);          // the root table, at 12
    efw_put16(fb + 4, 8);           // the root vtable's size
    efw_put16(fb + 6, 12);          // the root table's size
    efw_put16(fb + 8, 4);           // the union type's field offset
    efw_put16(fb + 10, 8);          // the union table's field offset
    efw_put32(fb + 12, 8);          // back to the vtable at 4
    fb[16] = EFW_FB_INITIALIZE;
    efw_put32(fb + 20, 12);         // the subtable, at 32... 40 below
    efw_put16(fb + 24, 16);         // the subtable vtable's size: 4 + 2 * 6
    efw_put16(fb + 26, 24);         // the subtable's size
    efw_put16(fb + 28, 4);          // field 0
    efw_put16(fb + 30, 6);          // field 1
    efw_put16(fb + 32, 8);          // field 2
    efw_put16(fb + 34, 10);         // field 3
    efw_put16(fb + 36, 12);         // field 4
    efw_put16(fb + 38, 14);         // field 5
    efw_put32(fb + 40, 16);         // back to the vtable at 24
    return efw_send_frame(EFW_MSG_FLATBUFFER, EFW_FLAG_EXPECT_REPLY, 0, 0, fb, sizeof fb);
}


// The sequence the coprocessor needs before it will carry HCI: enable its
// hardware interface, cycle the controller's power so the regulator gets a
// clean edge, set the serial port to the rate it starts at, and ask what state
// the offload is in.
__attribute__((unused)) static int efw_bringup(int with_uart) {
    if (!efw_send_fb_u8_2(EFW_FB_ENABLE_HW, 1, 0)) return 0;
    if (!efw_send_fb_u8_2(EFW_FB_SET_POWER, 0, 1)) return 0;
    aoc_delay_us(30000);
    if (!efw_send_fb_u8_2(EFW_FB_SET_POWER, 1, 1)) return 0;
    aoc_delay_us(150000);
    // The reference transport leaves the serial port alone unless it is asked
    // to set it, and this side is not: the coprocessor's own default stands.
    if (with_uart && !efw_send_fb_uart(115200, 1)) return 0;
    return efw_send_fb_empty(EFW_FB_QUERY_STATE, EFW_FLAG_EXPECT_REPLY);
}

// Read whatever the coprocessor has queued and pull the HCI event out of it.
// The header is efw_aoc_hdr bytes; some builds put a four-byte channel index in
// front of it, so both layouts are tried and the one whose size fits wins.
static uint32_t efw_le16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t efw_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// A reply frame's payload is a FlatBuffer: the root table's offset, its vtable,
// the union type it carries and, for union type 1, the state of the coprocessor's
// offload - 0 uninitialized, 1 recoverable, 2 unrecoverable. Returns 0 when the
// payload is not one.
__attribute__((unused)) static int efw_decode_reply(const uint8_t *fb, uint32_t len,
                                                    uint32_t *utype, uint32_t *state) {
    *utype = 0;
    *state = 0;
    if (len < 12) return 0;
    uint32_t root_off = efw_le32(fb);
    if (root_off > len - 4) return 0;
    int32_t root_voff = (int32_t)efw_le32(fb + root_off);
    if (root_voff <= 0 || (uint32_t)root_voff > root_off) return 0;
    root_voff = (int32_t)root_off - root_voff;
    if ((uint32_t)root_voff + 8 > len) return 0;
    uint32_t rv_sz = efw_le16(fb + root_voff);
    if (rv_sz < 8 || (uint32_t)root_voff + rv_sz > len) return 0;
    uint32_t type_off = efw_le16(fb + root_voff + 4);
    uint32_t tbl_off = efw_le16(fb + root_voff + 6);
    if (!type_off || !tbl_off || root_off + type_off >= len || root_off + tbl_off + 4 > len) return 0;
    *utype = fb[root_off + type_off];
    uint32_t tbl_rel = efw_le32(fb + root_off + tbl_off);
    if (tbl_rel > len - (root_off + tbl_off)) return 1;
    uint32_t sub_off = root_off + tbl_off + tbl_rel;
    if (sub_off > len - 4) return 1;
    int32_t sub_voff = (int32_t)efw_le32(fb + sub_off);
    if (sub_voff <= 0 || (uint32_t)sub_voff > sub_off) return 1;
    sub_voff = (int32_t)sub_off - sub_voff;
    if ((uint32_t)sub_voff + 4 > len) return 1;
    uint32_t sv_sz = efw_le16(fb + sub_voff);
    if (sv_sz >= 6 && (uint32_t)sub_voff + sv_sz <= len) {
        uint32_t state_off = efw_le16(fb + sub_voff + 4);
        if (state_off && sub_off + state_off < len) *state = fb[sub_off + state_off];
    }
    return 1;
}

// The state the coprocessor's offload is in, out of the next reply that carries
// one: 0 uninitialized, 1 recoverable, 2 unrecoverable. Returns -1 when no such
// reply comes within the wait.
__attribute__((unused)) static int efw_offload_state(uint64_t hz, uint32_t wait_ms) {
    uint8_t *buf = efw_scratch;
    uint32_t header = efw_aoc_hdr ? efw_aoc_hdr : 30u;
    uint64_t deadline = read_counter() + (hz / 1000) * wait_ms;
    while (read_counter() < deadline) {
        uint32_t got = 0;
        if (!aoc_svc_read(aoc_svc_rx, buf, sizeof efw_scratch, &got)) {
            efw_credit_flush();
            aoc_delay_us(2000);
            continue;
        }
        efw_credit_flush();
        if (got < header || buf[28] != EFW_KIND_REPLY) continue;
        uint32_t size = efw_le32(buf + 16);
        if (size < 12 || header + size > got) continue;
        uint32_t u = 0, st = 0;
        if (!efw_decode_reply(buf + header, size, &u, &st)) continue;
        if (u == 1) return (int)st;
    }
    return -1;
}

static int efw_recv_hci(uint8_t *out, uint32_t max, uint32_t *len) {
    // The coprocessor's header is thirty bytes for versions one to six: its
    // payload size is at offset 16, its sequence at 20, the sequence it replies
    // to at 24 and its kind at 28 - 0 a normal message, 1 a reply, 2 an echo,
    // 3 statistics. A normal message's payload starts with its message type.
    uint8_t *buf = efw_scratch;
    uint32_t header = efw_aoc_hdr ? efw_aoc_hdr : 30u;
    for (int attempt = 0; attempt < 8; attempt++) {
        uint32_t got = 0;
        if (!aoc_svc_read(aoc_svc_rx, buf, sizeof efw_scratch, &got)) { efw_credit_flush(); return 0; }
        efw_credit_flush();
        if (got < header) return 0;
        uint32_t size = (uint32_t)buf[16] | ((uint32_t)buf[17] << 8) |
                        ((uint32_t)buf[18] << 16) | ((uint32_t)buf[19] << 24);
        if (buf[28] != EFW_KIND_NORMAL) continue;          // a reply, an echo, statistics
        if (size < 4 || header + size > got) continue;
        const uint8_t *payload = buf + header;
        uint32_t type = (uint32_t)payload[0] | ((uint32_t)payload[1] << 8) |
                        ((uint32_t)payload[2] << 16) | ((uint32_t)payload[3] << 24);
        if (type != EFW_MSG_HCI) continue;
        uint32_t take = size - 4;
        if (take > max) take = max;
        for (uint32_t i = 0; i < take; i++) out[i] = payload[4 + i];
        *len = take;
        return 1;
    }
    return 0;
}

// Wait for a Command Complete for `opcode`; returns the status, -1 when nothing
// answered, and -2 when bytes came back that were not the reply.
__attribute__((unused)) static int efw_call(uint16_t opcode, uint8_t *params, uint32_t max, uint32_t *plen) {
    uint8_t event[256];
    for (int attempt = 0; attempt < 40; attempt++) {
        uint32_t n = 0;
        if (!efw_recv_hci(event, sizeof event, &n)) { aoc_delay_us(5000); continue; }
        // The H4 type byte is not part of what the selector-8 payload carries:
        // the event starts with its code, then the length, the number of
        // commands the controller can take, the opcode and its parameters.
        if (n < 6 || event[0] != 0x0e) return -2;
        uint16_t echoed = (uint16_t)event[3] | ((uint16_t)event[4] << 8);
        if (echoed != opcode) continue;
        uint32_t returned = n - 5;
        if (returned > max) returned = max;
        for (uint32_t i = 0; i < returned; i++) params[i] = event[5 + i];
        if (plen) *plen = returned;
        return event[5];
    }
    return -1;
}

// The ladder a trial reports:
//   0  the reserved DRAM does not read
//   1  no control block in it
//   2  the control block is there, but not the three offload services
//   3  MsgSync went out and nothing came back
//   4  MsgPaused came back, but no configuration followed
//   5  the transport is configured
//   6  HCI Reset went out and nothing came back
//   7  bytes came back that were not a Command Complete
//   8  HCI Reset answered
//   9  Read Local Version answered
//  10  the vendor chip-id command answered
#ifndef TOKAY_AOC_EFW_STAGE
#define TOKAY_AOC_EFW_STAGE 4
#endif

// One step at a time, because a read of a region the loader's tables do not
// cover is not always recoverable: the handset went off the bus when a scan
// touched the reserved DRAM before anything had asked whether it was mapped.
// The codes stay inside one byte of the hold, because a hold beyond about
// twenty-eight seconds comes back as Android instead of Fastboot and the
// length of the trial stops meaning anything.
//   0  the address is not mapped
//   1  it is mapped, and the read faulted
//   2  it read, and there is no control block
//   3  the control block is there, but not the three offload services
//   4  the three offload services are in the table
//   5  MsgSync went out and nothing came back
//   6  MsgPaused came back, and no configuration followed
//   7  the transport is configured
//   8  HCI Reset was answered through the coprocessor
int tokay_aoc_efw(void) {
#if TOKAY_AOC_EFW_STAGE == 100
    {
        // What the GSA says the coprocessor's state is: 0 inactive (no
        // firmware, held in reset), 1 loaded (firmware in place, still in
        // reset), 2 running. The driver asks over the trusted channel; the
        // non-secure mailbox carries the same command id, so this asks there.
        //   0  the mailbox cannot be reached
        //   1  the GSA did not answer
        //   2  the answer is for another command
        //   3  the GSA reported an error
        //   4  the coprocessor is inactive
        //   5  its firmware is loaded and it is still in reset
        //   6  it is running
        //   7  the GSA answered with no state
        //   8  a state this driver does not know
        uint32_t arg = GSA_AOC_GET_STATE, rsp[8] = {0}, err = 0, argc = 0;
        int rc = gsa_mbox_cmd(GSA_CMD_AOC_CMD, &arg, 1, rsp, &argc, &err, 2);
        out_str("gsa: the exchange returned "); out_dec(rc);
        out_str(", err "); out_dec(err); out_str(", argc "); out_dec(argc);
        if (argc) { out_str(", first argument "); out_hex(rsp[0]); }
        out_char('\n');
        if (rc != 4) return rc;
        if (!argc) return 7;
        if (rsp[0] > 2) return 8;
        return (int)(4 + rsp[0]);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 101
    {
        // The mailbox's own registers, so that "cannot be reached" and "did not
        // answer" can be told apart, and so a mailbox left in a strange state
        // is visible.
        //   0  a read faulted
        //   1  every register reads as all ones: the mailbox is not there
        //   2  the mailbox reads and nothing is pending
        //   3  a response is pending
        //   4  the control register is not zero
        uint32_t v[5] = {0, 0, 0, 0, 0};
        if (rd32(GSA_MBOX_BASE + GSA_MBOX_MCUCTLR, &v[0]) ||
            rd32(GSA_MBOX_BASE + GSA_MBOX_INTSR0, &v[1]) ||
            rd32(GSA_MBOX_BASE + GSA_MBOX_INTMSR0, &v[2]) ||
            rd32(GSA_MBOX_BASE + GSA_MBOX_INTMR0, &v[3]) ||
            rd32(GSA_MBOX_BASE + GSA_MBOX_SR(0), &v[4])) {
            out_str("gsa: the mailbox does not read\n");
            return 0;
        }
        out_str("gsa: control "); out_hex(v[0]); out_str(" status "); out_hex(v[1]);
        out_str(" masked "); out_hex(v[2]); out_str(" mask "); out_hex(v[3]);
        out_str(" sr0 "); out_hex(v[4]); out_char('\n');
        if (v[0] == 0xffffffffu && v[1] == 0xffffffffu && v[3] == 0xffffffffu) return 1;
        if (v[1] & 1u) return 3;
        if (v[0]) return 4;
        return 2;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 102
    {
        // The coprocessor's own reset control, read from the application
        // processor: bit 0 is the release the driver writes when it starts the
        // coprocessor itself. The window needs the same bypass as the reserved
        // DRAM.
        //   0  the read faulted
        //   1  the register reads as all ones
        //   2  the coprocessor is out of reset
        //   3  it is held in reset
        for (unsigned n = 0; n <= 32; n++) {
            if (n == 31) continue;
            wr32(AOC_SSMT_BASE + 0x4000u + 4u * n, 0x80000000u);
            wr32(AOC_SSMT_BASE + 0x4200u + 4u * n, 0x80000000u);
        }
        uint32_t reset = 0, revision = 0;
        if (rd32(AOC_SRAM_BASE + AOC_PCU_BASE + AOC_PCU_RESET_CONTROL, &reset) ||
            rd32(AOC_SRAM_BASE + AOC_PCU_BASE + AOC_PCU_REVISION, &revision)) {
            out_str("aoc: the power control unit does not read\n");
            return 0;
        }
        out_str("aoc: the reset control is "); out_hex(reset);
        out_str(" revision "); out_hex(revision); out_char('\n');
        if (reset == 0xffffffffu) return 1;
        return (reset & 1u) ? 2 : 3;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 126
    {
        // The coprocessor's own SRAM, with its power asked for first: stage 102
        // read it cold and the access faulted, and an unpowered block would do
        // that. The power control unit's reset control says whether the
        // coprocessor is out of reset.
        //   0  the power request was not acknowledged
        //   1  the power control unit does not read
        //   2  it reads as all ones
        //   3  the coprocessor is out of reset
        //   4  it is held in reset
        if (wr32(AOC_REQ_BASE, 1u)) return 0;
        uint64_t state[10];
        read_cpu_state(state);
        uint64_t hz = state[3] ? state[3] : 24576000ul;
        uint64_t deadline = read_counter() + 2 * hz;
        uint32_t ack = 0;
        int acked = 0;
        while (read_counter() < deadline) {
            if (rd32(AOC_REQ_BASE + AOC_REQ_STATUS, &ack)) break;
            if (ack) { acked = 1; break; }
        }
        if (!acked) { out_str("aoc: no acknowledgement of the power request\n"); return 0; }
        for (unsigned n = 0; n <= 32; n++) {
            if (n == 31) continue;
            wr32(AOC_SSMT_BASE + 0x4000u + 4u * n, 0x80000000u);
            wr32(AOC_SSMT_BASE + 0x4200u + 4u * n, 0x80000000u);
        }
        uint32_t reset = 0, revision = 0;
        if (rd32(AOC_SRAM_BASE + AOC_PCU_BASE + AOC_PCU_RESET_CONTROL, &reset) ||
            rd32(AOC_SRAM_BASE + AOC_PCU_BASE + AOC_PCU_REVISION, &revision)) {
            out_str("aoc: the power control unit does not read even with power\n");
            return 1;
        }
        out_str("aoc: with power the reset control is "); out_hex(reset);
        out_str(" revision "); out_hex(revision); out_char('\n');
        if (reset == 0xffffffffu) return 2;
        return (reset & 1u) ? 3 : 4;
    }
#endif
#ifdef TOKAY_AOC_FW
#if TOKAY_AOC_EFW_STAGE == 110
    // The whole load, and where it stopped. See aoc_gsa_load_and_start().
    return aoc_gsa_load_and_start();
#endif
#if TOKAY_AOC_EFW_STAGE == 111
    {
        // The load, and then what the coprocessor's table holds: the proof that
        // the firmware came up. The coprocessor needs a moment to boot, so this
        // waits two seconds first, and then reads the control block where the
        // image says it will be - a walk of the whole region would outrun the
        // hold.
        //   0  the load failed (stage 110 says where)
        //   1  no control block where the image put it
        //   2  a control block, but no CHRE host service
        //   3  the CHRE host service is there
        //   4  and one of the three Bluetooth offload services
        //   5  and two of them
        //   6  and all three
        int loaded = aoc_gsa_load_and_start();
        if (loaded < 7) { out_str("aoc: the load did not start the coprocessor\n"); return 0; }
        uint64_t state[10];
        read_cpu_state(state);
        uint64_t hz = state[3] ? state[3] : 24576000ul;
        uint64_t until = read_counter() + 2 * hz;
        while (read_counter() < until) { }
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        if (rd32(aoc_ctrl, &magic) || magic != AOC_MAGIC) {
            out_str("aoc: no control block after the start\n");
            return 1;
        }
        unsigned bits = 0;
        if (aoc_find_service("com.google.chre")) bits |= 1u;
        if (aoc_find_service("chre_bt_offload_ctl")) bits |= 2u;
        if (aoc_find_service("chre_bt_offload_data_tx")) bits |= 4u;
        if (aoc_find_service("chre_bt_offload_data_rx")) bits |= 8u;
        out_str("aoc: the services after the start are "); out_dec(bits); out_char('\n');
        if (!(bits & 1u)) return 2;
        unsigned offload = (bits >> 1) & 7u;
        return (int)(3 + (offload > 3 ? 3 : offload));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 112
    {
        // The load, and then the GSA's own answer once the coprocessor has had
        // two seconds to boot: whether the start took effect at all, or whether
        // the state the start returned was simply the state before it.
        //   0-6  the load failed, as in stage 110
        //   7  the GSA says the coprocessor is running
        //   8  it says the firmware is loaded and the coprocessor is in reset
        //   9  it says the coprocessor is inactive
        //   10 it says something else, or does not answer
        int loaded = aoc_gsa_load_and_start();
        if (loaded < 7) return loaded;
        uint64_t state[10];
        read_cpu_state(state);
        uint64_t hz = state[3] ? state[3] : 24576000ul;
        uint64_t until = read_counter() + 2 * hz;
        while (read_counter() < until) { }
        uint32_t arg = GSA_AOC_GET_STATE, rsp[8] = {0}, argc = 0, err = 0;
        int rc = gsa_mbox_cmd(GSA_CMD_AOC_CMD, &arg, 1, rsp, &argc, &err, 5);
        out_str("gsa: after the start the state is "); out_dec(rsp[0]);
        out_str(" (exchange "); out_dec(rc); out_str(", err "); out_dec(err);
        out_str(", argc "); out_dec(argc); out_str(")\n");
        if (rc != 4 || !argc) return 10;
        if (rsp[0] == 2) return 7;
        if (rsp[0] == 1) return 8;
        if (rsp[0] == 0) return 9;
        return 10;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 113
    {
        // The load, and then the coprocessor's own reset control from the
        // application processor: bit 0 is the release, so this says whether the
        // coprocessor is out of reset whatever the GSA believes.
        //   0-6  the load failed, as in stage 110
        //   7  the coprocessor is out of reset
        //   8  it is held in reset
        //   9  the register does not read
        int loaded = aoc_gsa_load_and_start();
        if (loaded < 7) return loaded;
        uint32_t reset = 0;
        if (rd32(AOC_SRAM_BASE + AOC_PCU_BASE + AOC_PCU_RESET_CONTROL, &reset)) {
            out_str("aoc: the power control unit does not read\n");
            return 9;
        }
        out_str("aoc: the reset control after the start is "); out_hex(reset); out_char('\n');
        if (reset == 0xffffffffu) return 9;
        return (reset & 1u) ? 7 : 8;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 114
    {
        // The load, and then everything the second exchange can say, in one
        // value: stage 112 reported 10, which is either "did not answer" or a
        // state the driver does not know.
        //   0-6  the load failed, as in stage 110
        //   7  the exchange could not be made
        //   8  the GSA did not answer
        //   9  the answer is for another command
        //   10 the GSA reported an error
        //   11 it answered with no state
        //   12 the state is 2, running
        //   13 the state is 1, loaded and in reset
        //   14 the state is 0, inactive
        //   15 another state
        int loaded = aoc_gsa_load_and_start();
        if (loaded < 7) return loaded;
        uint64_t state[10];
        read_cpu_state(state);
        uint64_t hz = state[3] ? state[3] : 24576000ul;
        uint64_t until = read_counter() + 2 * hz;
        while (read_counter() < until) { }
        uint32_t arg = GSA_AOC_GET_STATE, rsp[8] = {0}, argc = 0, err = 0;
        int rc = gsa_mbox_cmd(GSA_CMD_AOC_CMD, &arg, 1, rsp, &argc, &err, 5);
        out_str("gsa: the second exchange returned "); out_dec(rc);
        out_str(", err "); out_dec(err); out_str(", argc "); out_dec(argc);
        if (argc) { out_str(", state "); out_dec(rsp[0]); }
        out_char('\n');
        if (rc == 0) return 7;
        if (rc == 1) return 8;
        if (rc == 2) return 9;
        if (rc == 3) return 10;
        if (!argc) return 11;
        if (rsp[0] == 2) return 12;
        if (rsp[0] == 1) return 13;
        if (rsp[0] == 0) return 14;
        return 15;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 115 || TOKAY_AOC_EFW_STAGE == 116
    {
        // The load, and then the GSA's state as a number: stage 114 said it is
        // neither 0, 1 nor 2, so the value itself is what is missing. Two
        // trials carry it, three bits each, because a hold longer than about
        // thirty seconds brings the handset back as Android.
        int loaded = aoc_gsa_load_and_start();
        if (loaded < 7) return loaded;
        uint64_t state[10];
        read_cpu_state(state);
        uint64_t hz = state[3] ? state[3] : 24576000ul;
        uint64_t until = read_counter() + 2 * hz;
        while (read_counter() < until) { }
        uint32_t arg = GSA_AOC_GET_STATE, rsp[8] = {0}, argc = 0, err = 0;
        int rc = gsa_mbox_cmd(GSA_CMD_AOC_CMD, &arg, 1, rsp, &argc, &err, 5);
        out_str("gsa: the state after the start is "); out_hex(rsp[0]);
        out_str(" (exchange "); out_dec(rc); out_str(", argc "); out_dec(argc);
        out_str(")\n");
        if (rc != 4 || !argc) return 0;
#if TOKAY_AOC_EFW_STAGE == 115
        return (int)(rsp[0] & 7u);
#else
        return (int)((rsp[0] >> 3) & 7u);
#endif
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 117
    {
        // The load, and then how long the coprocessor takes to put its control
        // block where the image says it will be. The load itself takes about
        // seven seconds, so this waits ten more.
        //   0    the load failed, as in stage 110
        //   1-9  the control block appeared in that many seconds
        //   10   it did not appear within ten seconds
        int loaded = aoc_gsa_load_and_start();
        if (loaded < 7) return loaded;
        uint64_t state[10];
        read_cpu_state(state);
        uint64_t hz = state[3] ? state[3] : 24576000ul;
        uint64_t began = read_counter();
        for (unsigned second = 1; second <= 10; second++) {
            uint64_t until = began + (uint64_t)second * hz;
            while (read_counter() < until) { }
            uint32_t magic = 0;
            if (!rd32(AOC_DRAM_BASE + aoc_ipc_offset, &magic) && magic == AOC_MAGIC) {
                out_str("aoc: the control block appeared after "); out_dec(second);
                out_str(" s\n");
                return (int)second;
            }
        }
        out_str("aoc: no control block within ten seconds\n");
        return 10;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 118
    {
        // The load, and then what the application processor can still read: the
        // GSA locks the memory the image was loaded into, and whether that lock
        // reaches the control block decides what a "no control block" means.
        //   0  the load failed, as in stage 110
        //   1  the body's first word does not read
        //   2  the body reads, the control block's address does not
        //   3  both read, and there is no control block
        //   4  both read, and the control block is there
        int loaded = aoc_gsa_load_and_start();
        if (loaded < 7) return loaded;
        uint32_t word = 0, magic = 0;
        int body_reads = !rd32(AOC_DRAM_BASE, &word);
        int ipc_reads = !rd32(AOC_DRAM_BASE + aoc_ipc_offset, &magic);
        out_str("aoc: after the load the body "); out_str(body_reads ? "reads " : "does not read ");
        out_str("and the control block's address "); out_str(ipc_reads ? "reads" : "does not read");
        out_char('\n');
        if (!body_reads) return 1;
        if (!ipc_reads) return 2;
        return (magic == AOC_MAGIC) ? 4 : 3;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 119
    {
        // The load, and then what the reserved DRAM holds afterwards: whether
        // the parameters the loader wrote are really there - the GSA locks the
        // memory it loaded the image into - and whether the GSA rewrote the
        // image body itself.
        //   0  the load failed, as in stage 110
        //   1  the parameter block is not where it was written
        //   2  the parameter block's magic is there but its header is not
        //   3  the parameters are there and the body's first word is unchanged
        //   4  the parameters are there and the GSA changed the body's first word
        //   5  the parameters are there and the body does not read
        int loaded = aoc_gsa_load_and_start();
        if (loaded < 7) return loaded;
        uint32_t magic = 0, count = 0, size = 0, word = 0, want = 0;
        uint64_t at = AOC_DRAM_BASE + aoc_ipc_offset;
        if (rd32(at, &magic) || rd32(at + 4, &count) || rd32(at + 8, &size)) return 1;
        out_str("aoc: the parameter block reads "); out_hex(magic);
        out_str(" count "); out_dec(count); out_str(" size "); out_dec(size); out_char('\n');
        if (magic != AOC_PARAMETER_MAGIC) return 1;
        if (count != 22 || size != 12 + 22 * 12) return 2;
        __builtin_memcpy(&want, aoc_fw_start + AOC_AUTH_HEADER_SIZE, 4);
        if (rd32(AOC_DRAM_BASE, &word)) return 5;
        out_str("aoc: the body's first word is "); out_hex(word);
        out_str(", the image's is "); out_hex(want); out_char('\n');
        return (word == want) ? 3 : 4;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 120
    {
        // The load, and then whether the coprocessor has said anything to the
        // application processor: the three mailbox controllers that carry its
        // interrupts have a status register each, and a bit set there is the
        // coprocessor talking.
        //   0  the load failed, as in stage 110
        //   1  nothing pending in any of the three
        //   2  pending in the first
        //   3  pending in the second
        //   4  pending in the third
        //   5  pending in more than one
        //   6  a controller does not read
        int loaded = aoc_gsa_load_and_start();
        if (loaded < 7) return loaded;
        uint64_t state[10];
        read_cpu_state(state);
        uint64_t hz = state[3] ? state[3] : 24576000ul;
        uint64_t until = read_counter() + 2 * hz;
        while (read_counter() < until) { }
        unsigned pending = 0;
        for (unsigned c = 0; c < 3; c++) {
            uint32_t status = 0;
            if (rd32(AOC_MBOX_BASE + AOC_MBOX_STRIDE * c + 0x2cu, &status)) return 6;
            out_str("aoc: mailbox "); out_dec(c); out_str(" status "); out_hex(status);
            out_char('\n');
            if (status && status != 0xffffffffu) pending |= 1u << c;
        }
        if (!pending) return 1;
        if (pending & (pending - 1)) return 5;
        return (int)(1 + (pending == 1 ? 1 : pending == 2 ? 2 : 3));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 122 || TOKAY_AOC_EFW_STAGE == 123
    {
        // The load, and then a different way of asking the GSA to take the
        // coprocessor out of reset: stage 110's start command is answered but
        // leaves the coprocessor silent, and the driver's own command list has
        // a separate "release reset" alongside "start". Stage 122 sends only
        // the release; stage 123 sends the start and then the release.
        //   0  the load failed, as in stage 110
        //   1  no control block, and the GSA says the coprocessor is inactive
        //   2  no control block, and it says the firmware is loaded
        //   3  no control block, and it says the coprocessor is running
        //   4  no control block, and it says something else
        //   5  a control block is there
        //   6  a control block, and the CHRE host service is in its table
        int loaded = aoc_gsa_load_and_start();
        if (loaded < 7) return loaded;
        uint32_t rsp[8] = {0}, argc = 0, err = 0;
#if TOKAY_AOC_EFW_STAGE == 123
        {
            uint32_t start = GSA_AOC_START;
            int rc = gsa_mbox_cmd(GSA_CMD_AOC_CMD, &start, 1, rsp, &argc, &err, 10);
            out_str("gsa: a second start returned "); out_dec(rc);
            out_str(", state "); out_dec(rsp[0]); out_char('\n');
        }
#endif
        {
            uint32_t release = GSA_AOC_RELEASE_RESET;
            rsp[0] = 0; argc = 0; err = 0;
            int rc = gsa_mbox_cmd(GSA_CMD_AOC_CMD, &release, 1, rsp, &argc, &err, 10);
            out_str("gsa: the release returned "); out_dec(rc);
            out_str(", state "); out_dec(rsp[0]); out_char('\n');
        }
        uint64_t state[10];
        read_cpu_state(state);
        uint64_t hz = state[3] ? state[3] : 24576000ul;
        uint64_t until = read_counter() + 3 * hz;
        while (read_counter() < until) { }
        uint32_t arg = GSA_AOC_GET_STATE, magic = 0;
        rsp[0] = 0; argc = 0; err = 0;
        int rc = gsa_mbox_cmd(GSA_CMD_AOC_CMD, &arg, 1, rsp, &argc, &err, 5);
        uint32_t now = (rc == 4 && argc) ? rsp[0] : 0xffu;
        out_str("gsa: the state afterwards is "); out_dec(now); out_char('\n');
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int block = !rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC;
        if (block) {
            out_str("aoc: the control block is there\n");
            return aoc_find_service("com.google.chre") ? 6 : 5;
        }
        if (now == 0) return 1;
        if (now == 1) return 2;
        if (now == 2) return 3;
        return 4;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 124
    {
        // The load, the release, and then how long the coprocessor takes to put
        // its control block where the image says it will be - the GSA says it is
        // running by then, so this is the coprocessor's own boot.
        //   0    the load failed, as in stage 110
        //   1-8  the control block appeared in that many seconds
        //   9    it did not appear, and the coprocessor has raised an interrupt
        //   10   it did not appear, and nothing is pending
        int loaded = aoc_gsa_load_and_start();
        if (loaded < 7) return loaded;
        uint32_t rsp[8] = {0}, argc = 0, err = 0, release = GSA_AOC_RELEASE_RESET;
        int rc = gsa_mbox_cmd(GSA_CMD_AOC_CMD, &release, 1, rsp, &argc, &err, 10);
        out_str("gsa: the release returned "); out_dec(rc);
        out_str(", state "); out_dec(rsp[0]); out_char('\n');
        uint64_t state[10];
        read_cpu_state(state);
        uint64_t hz = state[3] ? state[3] : 24576000ul;
        uint64_t began = read_counter();
        for (unsigned second = 1; second <= 8; second++) {
            uint64_t until = began + (uint64_t)second * hz;
            while (read_counter() < until) { }
            uint32_t magic = 0;
            if (!rd32(AOC_DRAM_BASE + aoc_ipc_offset, &magic) && magic == AOC_MAGIC) {
                out_str("aoc: the control block appeared after "); out_dec(second);
                out_str(" s\n");
                return (int)second;
            }
        }
        unsigned pending = 0;
        for (unsigned c = 0; c < 3; c++) {
            uint32_t status = 0;
            if (!rd32(AOC_MBOX_BASE + AOC_MBOX_STRIDE * c + 0x2cu, &status) &&
                status && status != 0xffffffffu) pending++;
        }
        out_str("aoc: no control block within eight seconds, interrupts pending ");
        out_dec(pending); out_char('\n');
        return pending ? 9 : 10;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 125
    {
        // The load, the release, and then whether the coprocessor is executing
        // at all: a sparse checksum of the whole reserved DRAM, twice, two
        // seconds apart. A coprocessor that is running writes somewhere - its
        // stacks, its heaps, its log - and one that is not writes nowhere.
        //   0  the load failed, as in stage 110
        //   1  nothing changed anywhere
        //   2  something changed below 8 MiB
        //   3  between 8 and 16 MiB
        //   4  between 16 and 24 MiB
        //   5  between 24 and 32 MiB, which holds the control block
        //   6  above 32 MiB
        //   7  more than one of those bands changed
        int loaded = aoc_gsa_load_and_start();
        if (loaded < 7) return loaded;
        uint32_t rsp[8] = {0}, argc = 0, err = 0, release = GSA_AOC_RELEASE_RESET;
        int rc = gsa_mbox_cmd(GSA_CMD_AOC_CMD, &release, 1, rsp, &argc, &err, 10);
        out_str("gsa: the release returned "); out_dec(rc);
        out_str(", state "); out_dec(rsp[0]); out_char('\n');
        uint64_t state[10];
        read_cpu_state(state);
        uint64_t hz = state[3] ? state[3] : 24576000ul;
        const volatile uint32_t *words = (const volatile uint32_t *)(uintptr_t)AOC_DRAM_BASE;
        static uint32_t sums[48];
        uint64_t until = read_counter() + 2 * hz;
        while (read_counter() < until) { }
        cache_sync(AOC_DRAM_BASE, AOC_DRAM_SIZE);
        for (unsigned m = 0; m < 48; m++) {
            uint32_t sum = 0;
            for (unsigned i = 0; i < (1u << 18); i += 16) sum += words[m * (1u << 18) + i];
            sums[m] = sum;
        }
        until = read_counter() + 2 * hz;
        while (read_counter() < until) { }
        cache_sync(AOC_DRAM_BASE, AOC_DRAM_SIZE);
        unsigned band = 0, bands = 0;
        for (unsigned m = 0; m < 48; m++) {
            uint32_t sum = 0;
            for (unsigned i = 0; i < (1u << 18); i += 16) sum += words[m * (1u << 18) + i];
            if (sum == sums[m]) continue;
            unsigned b = m / 8;
            if (!(band & (1u << b))) { band |= 1u << b; bands++; }
        }
        out_str("aoc: the bands that changed are "); out_hex(band); out_char('\n');
        if (!band) return 1;
        if (bands > 1) return 7;
        for (unsigned b = 0; b < 6; b++) if (band & (1u << b)) return (int)(2 + b);
        return 7;
    }
#endif
#else
#if TOKAY_AOC_EFW_STAGE >= 110 && TOKAY_AOC_EFW_STAGE <= 125
    // Built without --aoc-fw: there is no image to load.
    return 0;
#endif
#endif
#if TOKAY_AOC_EFW_STAGE == 132
    {
        // Whether Trusty will load a virtio device descriptor into memory this
        // image shares with it the old way - the object id carrying the
        // physical address and its attributes - or whether the Firmware
        // Framework is required.
        //   0  the API version call failed
        //   1  the descriptor call trapped
        //   2  the monitor does not know the call
        //   3  the call returned a negative error
        //   4  the call returned zero
        //   5  the call returned a size: Trusty wrote a descriptor table
        uint64_t version = tokay_smc(SMC_FC_API_VERSION, 4, 0, 0);
        out_str("trusty: the version for a request of 4 is "); out_hex(version); out_char('\n');
        if (version == SMC_TRAPPED || (int64_t)version < 0) return 0;
        static uint8_t descr[4096] __attribute__((aligned(4096)));
        uint64_t id = trusty_compat_id((uint64_t)(uintptr_t)descr);
        uint64_t ret = trusty_std_call(SMC_SC_VIRTIO_GET_DESCR, (uint32_t)id, id >> 32, 4096);
        out_str("trusty: the descriptor call returned "); out_hex(ret); out_char('\n');
        if (ret == SMC_TRAPPED) return 1;
        if (ret == 0xfffffffful) return 2;
        if ((int64_t)ret < 0) return 3;
        if (ret == 0) return 4;
        return 5;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 133 || TOKAY_AOC_EFW_STAGE == 134
    {
        // The error the descriptor call returned, as a number: stage 132 said it
        // is negative, and which error says whether the object id is refused
        // (the Firmware Framework is then required) or something else is wrong.
        // Stage 133 uses the non-cacheable attributes, stage 134 the cacheable
        // ones the kernel's own page attributes carry.
        //   0    no error
        //   1-15 the error's magnitude, capped
        uint64_t version = tokay_smc(SMC_FC_API_VERSION, 4, 0, 0);
        if (version == SMC_TRAPPED || (int64_t)version < 0) return 0;
        static uint8_t descr[4096] __attribute__((aligned(4096)));
        uint64_t phys = (uint64_t)(uintptr_t)descr;
#if TOKAY_AOC_EFW_STAGE == 133
        uint64_t id = (phys | 0x707ul) | (0x44ul << 48);
#else
        uint64_t id = (phys | 0x703ul) | (0xfful << 48);
#endif
        uint64_t ret = trusty_std_call(SMC_SC_VIRTIO_GET_DESCR, (uint32_t)id, id >> 32, 4096);
        out_str("trusty: the descriptor call returned "); out_hex(ret); out_char('\n');
        if ((int64_t)ret >= 0) return 0;
        int64_t code = -(int64_t)ret;
        return (int)(code > 15 ? 15 : code);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 135
    {
        // The whole way to a virtio device descriptor: the framework's setup,
        // one page shared with Trusty, and the call that fills it.
        //   0  the framework's version is not 1.x
        //   1  it does not implement memory sharing
        //   2  the endpoint ids were refused
        //   3  the RX/TX buffers were refused
        //   4  the page was not shared
        //   5  the descriptor call failed
        //   6  Trusty wrote a descriptor table
        int ready = trusty_ffa_setup();
        if (ready != 4) return ready;
        uint64_t handle = trusty_share_pages((uint64_t)(uintptr_t)trusty_descr, 1,
                                             FFA_MEM_ATTR_NORMAL_UNCACHED, ffa_local_id);
        if (!handle) return 4;
        uint64_t ret = trusty_std_call(SMC_SC_VIRTIO_GET_DESCR, (uint32_t)handle, handle >> 32, 4096);
        out_str("trusty: the descriptor call returned "); out_hex(ret); out_char('\n');
        if (ret == SMC_TRAPPED || (int64_t)ret < 0 || ret == 0) return 5;
        return 6;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 136 || TOKAY_AOC_EFW_STAGE == 137
    {
        // What the memory share itself answered: stage 135 said it is not
        // success, and which answer says why. Stage 136 asks with uncached
        // memory attributes, stage 137 with the cacheable ones the kernel's
        // own pages carry. The codes are trusty_share_code()'s.
        int ready = trusty_ffa_setup();
        if (ready != 4) return ready;
        uint8_t attr = (TOKAY_AOC_EFW_STAGE == 136) ? FFA_MEM_ATTR_NORMAL_UNCACHED
                                                    : 0x2cu;   // cached write-back
        uint64_t out[4];
        trusty_share_pages((uint64_t)(uintptr_t)trusty_descr, 1, attr, ffa_local_id);
        // the helper printed the registers; read them again from the call it made
        tokay_smc8(SMC_FC_FFA_MEM_SHARE, 80, 80, 0, out);
        out_str("ffa: a second share returned "); out_hex(out[0]);
        out_str(" r2 "); out_hex(out[2]); out_char('\n');
        return trusty_share_code(out[0], out[2]);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 138
    {
        // The two facts the share call's "invalid parameters" could be about:
        // the sender's endpoint id, and where the page being shared sits.
        //   0  the endpoint id is zero
        //   1  the id is set and the page is below four gigabytes
        //   2  the id is set and the page is above four gigabytes
        int ready = trusty_ffa_setup();
        if (ready != 4) return ready;
        uint64_t phys = (uint64_t)(uintptr_t)trusty_descr;
        out_str("ffa: the sender id is "); out_hex(ffa_local_id);
        out_str(" and the page is at "); out_hex(phys); out_char('\n');
        if (!ffa_local_id) return 0;
        return (phys >> 32) ? 2 : 1;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 139
    {
        // The same share, with the page that the framework's own RX buffer is
        // in: Trusty certainly maps that one, so if the share still fails the
        // descriptor is at fault and not the address.
        //   0-7  trusty_share_code()'s codes
        int ready = trusty_ffa_setup();
        if (ready != 4) return ready;
        uint64_t out[4];
        trusty_share_pages((uint64_t)(uintptr_t)ffa_rx, 1, 0x2cu, ffa_local_id);
        tokay_smc8(SMC_FC_FFA_MEM_SHARE, 80, 80, 0, out);
        out_str("ffa: sharing the RX buffer returned "); out_hex(out[0]);
        out_str(" r2 "); out_hex(out[2]); out_char('\n');
        return trusty_share_code(out[0], out[2]);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 140
    {
        // The sender id the framework will accept: the id call answers zero for
        // this image, and a share with a zero sender is refused. The kernel
        // takes the id from the same call, so whatever it is, it is a small
        // number - this tries the first fifteen and reports the one that works.
        //   0    none of them worked
        //   1-15 the sender id the share accepted
        int ready = trusty_ffa_setup();
        if (ready != 4) return ready;
        uint64_t phys = (uint64_t)(uintptr_t)trusty_descr;
        for (unsigned id = 1; id <= 15; id++) {
            uint64_t handle = trusty_share_pages(phys, 1, 0x2cu, (uint16_t)id);
            if (handle) {
                out_str("ffa: the share accepted sender "); out_dec(id);
                out_str(" and gave handle "); out_hex(handle); out_char('\n');
                return (int)id;
            }
        }
        out_str("ffa: no sender id from one to fifteen was accepted\n");
        return 0;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 141
    {
        // The load and the release, with the coprocessor's own stage-2
        // protection unit opened: the device tree marks it deny-all, and the
        // driver's headers name a register that clears the per-VID protection
        // for every VID. A coprocessor that is running and writes nothing is
        // what a protection unit that denies everything looks like.
        //   0  the load failed, as in stage 110
        //   1  no control block where the image put it
        //   2  a control block, but no CHRE host service
        //   3  the CHRE host service is there
        //   4  and one of the three Bluetooth offload services
        //   5  and two of them
        //   6  and all three
        wr32(AOC_S2MPU_BASE + 0x54u, 0xffu);
        int loaded = aoc_gsa_load_and_start();
        if (loaded < 7) return 0;
        uint32_t rsp[8] = {0}, argc = 0, err = 0, release = GSA_AOC_RELEASE_RESET;
        int rc = gsa_mbox_cmd(GSA_CMD_AOC_CMD, &release, 1, rsp, &argc, &err, 10);
        out_str("gsa: the release returned "); out_dec(rc);
        out_str(", state "); out_dec(rsp[0]); out_char('\n');
        wr32(AOC_S2MPU_BASE + 0x54u, 0xffu);
        uint64_t state[10];
        read_cpu_state(state);
        uint64_t hz = state[3] ? state[3] : 24576000ul;
        uint64_t until = read_counter() + 3 * hz;
        while (read_counter() < until) { }
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        if (rd32(aoc_ctrl, &magic) || magic != AOC_MAGIC) {
            out_str("aoc: no control block after the start\n");
            return 1;
        }
        unsigned bits = 0;
        if (aoc_find_service("com.google.chre")) bits |= 1u;
        if (aoc_find_service("chre_bt_offload_ctl")) bits |= 2u;
        if (aoc_find_service("chre_bt_offload_data_tx")) bits |= 4u;
        if (aoc_find_service("chre_bt_offload_data_rx")) bits |= 8u;
        out_str("aoc: the services after the start are "); out_dec(bits); out_char('\n');
        if (!(bits & 1u)) return 2;
        unsigned offload = (bits >> 1) & 7u;
        return (int)(3 + (offload > 3 ? 3 : offload));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 142
    {
        // Which exception level this image runs at, and what the coprocessor's
        // stage-2 protection unit says: a hypervisor owns that unit and the
        // framework's endpoint ids, and this says whether there is one.
        //   0  EL1, and the unit's control register is zero
        //   1  EL1, and it is not zero
        //   2  EL2, and it is zero
        //   3  EL2, and it is not zero
        //   8  the unit does not read
        uint64_t state[10];
        read_cpu_state(state);
        uint32_t ctrl0 = 0, clear = 0;
        int reads = !rd32(AOC_S2MPU_BASE + 0x0u, &ctrl0);
        out_str("aoc: this image runs at EL"); out_dec(state[0]);
        out_str(" and the protection unit's control is "); out_hex(ctrl0);
        out_char('\n');
        if (!reads) return 8;
        wr32(AOC_S2MPU_BASE + 0x54u, 0xffu);
        if (rd32(AOC_S2MPU_BASE + 0x54u, &clear)) return 8;
        out_str("aoc: the per-VID clear register reads "); out_hex(clear); out_char('\n');
        int el2 = (state[0] == 2);
        return (el2 ? 2 : 0) + (ctrl0 ? 1 : 0);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 145
    {
        // The share works now, so this is the descriptor call itself: what it
        // answered, as a number.
        //   0    no error, and a size came back
        //   1-15 the error's magnitude, capped
        //   16   the call trapped
        int ready = trusty_ffa_setup();
        if (ready != 4) return ready;
        uint64_t handle = trusty_share_pages((uint64_t)(uintptr_t)trusty_descr, 1,
                                             FFA_MEM_ATTR_NORMAL_UNCACHED, ffa_local_id);
        if (!handle) return 0;
        uint64_t ret = trusty_std_call(SMC_SC_VIRTIO_GET_DESCR, (uint32_t)handle, handle >> 32, 4096);
        out_str("trusty: the descriptor call with handle "); out_hex(handle);
        out_str(" returned "); out_hex(ret); out_char('\n');
        if (ret == SMC_TRAPPED) return 16;
        if ((int64_t)ret >= 0) return 0;
        int64_t code = -(int64_t)ret;
        return (int)(code > 15 ? 15 : code);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 146 || TOKAY_AOC_EFW_STAGE == 147
    {
        // The descriptor call again, with the two things that could differ from
        // what the kernel does: the memory attributes (stage 146 uses the
        // cacheable ones the kernel's own pages carry) and the size of the
        // buffer (stage 147 shares four pages and asks for sixteen kilobytes).
        //   0    a size came back
        //   1-15 the error's magnitude, capped
        //   16   the call trapped
        //   17   the page was not shared
        int ready = trusty_ffa_setup();
        if (ready != 4) return ready;
#if TOKAY_AOC_EFW_STAGE == 146
        uint64_t handle = trusty_share_pages((uint64_t)(uintptr_t)trusty_descr, 1,
                                             0x2cu, ffa_local_id);
        uint32_t size = 4096;
#else
        uint64_t handle = trusty_share_pages((uint64_t)(uintptr_t)trusty_descr, 4,
                                             FFA_MEM_ATTR_NORMAL_UNCACHED, ffa_local_id);
        uint32_t size = 16384;
#endif
        if (!handle) return 17;
        uint64_t ret = trusty_std_call(SMC_SC_VIRTIO_GET_DESCR, (uint32_t)handle, handle >> 32, size);
        out_str("trusty: the descriptor call for "); out_dec(size);
        out_str(" bytes returned "); out_hex(ret); out_char('\n');
        if (ret == SMC_TRAPPED) return 16;
        if ((int64_t)ret >= 0) return 0;
        int64_t code = -(int64_t)ret;
        return (int)(code > 15 ? 15 : code);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 150 || TOKAY_AOC_EFW_STAGE == 151
    {
        // The whole way to the coprocessor's management service: the framework,
        // the device descriptor, the two rings, the device coming online and
        // the connect. Stage 151 then sends the start command and reports the
        // state the GSA answers with.
        //   0-14 trusty_tipc_connect()'s ladder
        //   15   no answer to the command, or an answer for another command
        uint32_t remote = 0;
        int step = trusty_tipc_connect(&remote);
        if (step != 14 || TOKAY_AOC_EFW_STAGE == 150) return step;
        return trusty_tipc_aoc_cmd(remote, GSA_AOC_START);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 155
    {
        // Which kick Trusty accepts, and what the other one answered: the ladder
        // said the plain call was refused.
        //   0    the plain call was accepted
        //   1-15 the plain call's error magnitude, capped
        //   16   the plain call was refused and the nop form was accepted
        //   17   both were refused
        uint32_t remote = 0;
        int step = trusty_tipc_connect(&remote);
        (void)step;
        if (tipc_kick_sc != SMC_TRAPPED && (int64_t)tipc_kick_sc >= 0) return 0;
        if (tipc_kick_nc != SMC_TRAPPED && (int64_t)tipc_kick_nc >= 0) return 16;
        if (tipc_kick_sc == SMC_TRAPPED) return 17;
        int64_t code = -(int64_t)tipc_kick_sc;
        if (code > 0 && code <= 15) return (int)code;
        return 17;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 160
    {
        // Which argument form of the kick Trusty accepts: the driver's own
        // (device id, ring id), the two swapped, the device id with the queue's
        // index, the ring id alone, or two zeros.
        //   0    none of them was accepted
        //   1-6  the form that was
        uint32_t remote = 0;
        int step = trusty_tipc_connect(&remote);
        (void)step;
        return tipc_kick_form;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 161 || TOKAY_AOC_EFW_STAGE == 162
    {
        // The shape of the ring Trusty asked for, which decides where its used
        // ring sits: stage 161 reports the queue's size, stage 162 the alignment
        // in pages.
        //   0-15 the value, capped; 16 when the ladder never reached the rings
        uint32_t remote = 0;
        int step = trusty_tipc_connect(&remote);
        if (step < 8) return 16;
#if TOKAY_AOC_EFW_STAGE == 161
        return (int)(tipc_ring_num > 15 ? 15 : tipc_ring_num);
#else
        return (int)((tipc_ring_align >> 12) > 15 ? 15 : (tipc_ring_align >> 12));
#endif
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 163
    {
        // The same ladder with the rings and the message buffers shared
        // uncached: this side runs with the MMU off and reads memory directly,
        // so a cacheable object on Trusty's side could hide its writes - and
        // its cached copy could hide this side's.
        uint32_t remote = 0;
        tipc_share_uncached = 1;
        return trusty_tipc_connect(&remote);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 164
    {
        // The same ladder with the framework's device started before the status
        // handshake and the rings, the order a late-probed registration would
        // give.
        uint32_t remote = 0;
        tipc_start_first = 1;
        return trusty_tipc_connect(&remote);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 165 || TOKAY_AOC_EFW_STAGE == 166
    {
        // The same ladder with the rings and the buffers advertising an
        // old-style id (stage 165) or their bare address (stage 166) instead of
        // the framework's handle: the descriptor page loads through a handle,
        // and the rings are not read through theirs.
        uint32_t remote = 0;
        tipc_id_kind = (TOKAY_AOC_EFW_STAGE == 165) ? 1 : 2;
        return trusty_tipc_connect(&remote);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 167 || TOKAY_AOC_EFW_STAGE == 168
    {
        // Two things the ring's silence could still hide: that Trusty writes
        // beyond the two pages this side sums (stage 167 sums sixteen kilobytes
        // per ring and the descriptor page as well), and that Trusty refuses
        // the features this side negotiated (stage 168 accepts every feature it
        // offers).
        uint32_t remote = 0;
        if (TOKAY_AOC_EFW_STAGE == 168) tipc_all_features = 1;
        return trusty_tipc_connect(&remote);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 169
    {
        // The layout that aligns the available ring as well as the used one:
        // Trusty wrote beyond the place the plain layout puts the used ring, and
        // this is where a page-aligned queue of sixteen would put it.
        uint32_t remote = 0;
        vring_align_avail = 1;
        return trusty_tipc_connect(&remote);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 170
    {
        // Where Trusty wrote, when it wrote anything at all.
        //   0   nothing changed anywhere
        //   1   only the descriptor page changed
        //   2-5 ring 0 changed in its first, second, third or fourth 4 KiB
        //   6-9 ring 1 changed in the same four
        //   10  both rings changed
        //   11  the descriptor and a ring changed
        uint32_t remote = 0;
        int step = trusty_tipc_connect(&remote);
        if (step != 8 && step != 9 && step != 10) return step;
        int r0 = tipc_change[0] != 0xffffffffu, r1 = tipc_change[1] != 0xffffffffu;
        if (!r0 && !r1 && !tipc_descr_changed) return 0;
        if (!r0 && !r1) return 1;
        if (r0 && r1) return 10;
        if (tipc_descr_changed) return 11;
        uint32_t kb = r0 ? tipc_change[0] : tipc_change[1];
        uint32_t quarter = kb / 4u;
        return (int)((r0 ? 2 : 6) + (quarter > 3 ? 3 : quarter));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 171 || TOKAY_AOC_EFW_STAGE == 172
    {
        // The kilobyte of the ring where Trusty's first write landed: stage 171
        // for the receive ring, stage 172 for the transmit ring.
        //   0-15 the kilobyte
        //   16   that ring did not change
        uint32_t remote = 0;
        int step = trusty_tipc_connect(&remote);
        if (step != 8 && step != 9 && step != 10) return step;
        uint32_t kb = tipc_change[TOKAY_AOC_EFW_STAGE == 171 ? 0 : 1];
        if (kb == 0xffffffffu) return 16;
        return (int)(kb > 15 ? 15 : kb);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 173 || TOKAY_AOC_EFW_STAGE == 174
    {
        // The two numbers that decide where the used ring is: the queue size
        // this side read from the descriptor (stage 173, in units of 64, capped)
        // and the offset Trusty's first write landed at, in 64-byte units beyond
        // fifteen kilobytes (stage 174, capped).
        uint32_t remote = 0;
        int step = trusty_tipc_connect(&remote);
        if (step != 8 && step != 9 && step != 10) return step;
#if TOKAY_AOC_EFW_STAGE == 173
        return (int)((tipc_ring_num / 64u) > 15 ? 15 : (tipc_ring_num / 64u));
#else
        uint32_t at = tipc_change_at[0];
        if (at == 0xffffffffu * 64u || at < 15360u) return 0;
        uint32_t units = (at - 15360u) / 64u;
        return (int)(units > 15 ? 15 : units);
#endif
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 175 || TOKAY_AOC_EFW_STAGE == 176 || TOKAY_AOC_EFW_STAGE == 177
    {
        // The vring descriptor's own words and the exact place Trusty wrote:
        // stage 175 the word this side reads as the queue size, in units of
        // four; stage 176 the word after it, capped; stage 177 the first
        // changed word's offset beyond fifteen kilobytes, in 64-byte units.
        uint32_t remote = 0;
        int step = trusty_tipc_connect(&remote);
        if (step != 8 && step != 9 && step != 10) return step;
#if TOKAY_AOC_EFW_STAGE == 175
        return (int)((tipc_ring_num / 4u) > 15 ? 15 : (tipc_ring_num / 4u));
#elif TOKAY_AOC_EFW_STAGE == 176
        uint8_t *vdev = 0;
        (void)vdev;
        return (int)(tipc_ring_notify > 15 ? 15 : tipc_ring_notify);
#else
        uint32_t at = tipc_change_at[0];
        if (at == 0xffffffc0u || at < 15360u) return 0;
        uint32_t units = (at - 15360u) / 64u;
        return (int)(units > 15 ? 15 : units);
#endif
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 178 || TOKAY_AOC_EFW_STAGE == 179
    {
        // What Trusty wrote and how big the queue really is, with the ladder's
        // own answers kept out of the way: 12 when the ladder failed before the
        // ring, 13 when the rings never changed.
        //   0-11 the measurement (stage 178: the changed word's low four bits;
        //        stage 179: the queue size in units of sixteen)
        //   12   the ladder failed before the ring
        //   13   the rings never changed
        uint32_t remote = 0;
        int step = trusty_tipc_connect(&remote);
        if (step != 8 && step != 9 && step != 10) return 12;
#if TOKAY_AOC_EFW_STAGE == 178
        if (tipc_change_at[0] == 0xffffffc0u) return 13;
        return (int)(tipc_change_val[0] & 0xfu);
#else
        if (tipc_change_at[0] == 0xffffffc0u && tipc_change_at[1] == 0xffffffc0u) return 13;
        return (int)((tipc_ring_num / 16u) > 11 ? 11 : (tipc_ring_num / 16u));
#endif
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 180 || TOKAY_AOC_EFW_STAGE == 181
    {
        // The same ladder with the ring's shared object covering four pages
        // (stage 180) or the two the computed size needs (stage 181), kicking
        // five times a second, and reporting where the first change landed.
        //   0-7  the ladder's own early steps
        //   8    nothing in either ring changed
        //   9-13 the first change was in kilobyte 0-3, 4-7, 8-11, 12-15 or
        //        beyond, of the receive ring
        //   14   the device came online, or something later
        uint32_t remote = 0;
        tipc_ring_pages = (TOKAY_AOC_EFW_STAGE == 180) ? 4u : 2u;
        int step = trusty_tipc_connect(&remote);
        if (step < 8) return step;
        if (step >= 11) return 14;
        if (tipc_change_at[0] == 0xffffffc0u) return 8;
        uint32_t kb = tipc_change_at[0] / 1024u;
        if (kb < 4) return 9;
        if (kb < 8) return 10;
        if (kb < 12) return 11;
        if (kb < 16) return 12;
        return 13;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 182
    {
        // The same ladder with every page shared as cached, write-back memory
        // that is *not* shareable: this side runs with the MMU off and writes
        // straight to memory, and a page Trusty caches as inner-shareable would
        // hide those writes from it. A page that is not shareable, Trusty has to
        // invalidate before it reads.
        uint32_t remote = 0;
        tipc_no_shareable = 1;
        return trusty_tipc_connect(&remote);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 183
    {
        // The same ladder with an identity mapping on, so this side's writes to
        // the descriptor and the rings go through the cache Trusty shares
        // instead of straight to memory.
        //   0-14 the ladder's own steps
        //   15   this image is not at the level the mapping needs
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_tipc_connect(&remote);
        return step;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 184
    {
        // Which gigabyte this image was loaded into, before any mapping is
        // turned on: the block has to be cached, and the blocks below two
        // gigabytes are device memory otherwise.
        //   0-15 the block's number, capped
        uint64_t self = (uint64_t)(uintptr_t)&mmu_table;
        return (int)((self >> 30) > 15 ? 15 : (self >> 30));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 185
    {
        // The mapping on its own, with nothing else at stake: turn it on, write
        // a word of this image's own memory and read it back, then turn it off
        // and clean the cache. A table that is wrong would abort here rather
        // than in the middle of the exchange.
        //   0  this level has no mapping
        //   1  the mapping is on and the word came back
        //   2  the mapping is on and the word did not come back
        static uint32_t probe_word;
        probe_word = 0x5a5a5a5a;
        int on = mmu_identity_on();
        if (on != 1) return 0;
        probe_word = 0xa5a5a5a5;
        uint32_t read_back = probe_word;
        mmu_identity_off();
        return (read_back == 0xa5a5a5a5) ? 1 : 2;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 186 || TOKAY_AOC_EFW_STAGE == 187
    {
        // The ladder with the mapping on, reporting where Trusty's first write
        // in the receive ring landed (stage 186: its kilobyte) and what it wrote
        // (stage 187: the word's low four bits).
        //   0-15 the measurement
        //   16   nothing changed in the receive ring
        //   17   the ladder got past the ring
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 16;
        int step = trusty_tipc_connect(&remote);
        if (step != 8 && step != 9 && step != 10) return 17;
        if (tipc_change_at[0] == 0xffffffc0u) return 16;
#if TOKAY_AOC_EFW_STAGE == 186
        return (int)(tipc_change_at[0] / 1024u > 15 ? 15 : tipc_change_at[0] / 1024u);
#else
        return (int)(tipc_change_val[0] & 0xfu);
#endif
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 188
    {
        // The ladder with the mapping on, reporting which of the three shared
        // regions Trusty wrote into.
        //   0   nothing changed anywhere
        //   1   only the descriptor page changed
        //   2-5 the receive ring changed in its first, second, third or fourth 4 KiB
        //   6-9 the transmit ring changed in the same four
        //   10  both rings changed
        //   11  the descriptor and a ring changed
        //   12  the ladder failed before the ring
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 12;
        int step = trusty_tipc_connect(&remote);
        if (step != 8 && step != 9 && step != 10) return 12;
        int r0 = tipc_change_at[0] != 0xffffffc0u, r1 = tipc_change_at[1] != 0xffffffc0u;
        if (!r0 && !r1 && !tipc_descr_changed) return 0;
        if (!r0 && !r1) return 1;
        if (r0 && r1) return 10;
        if (tipc_descr_changed) return 11;
        uint32_t kb = (r0 ? tipc_change_at[0] : tipc_change_at[1]) / 1024u;
        uint32_t quarter = kb / 4u;
        return (int)((r0 ? 2 : 6) + (quarter > 3 ? 3 : quarter));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 189 || TOKAY_AOC_EFW_STAGE == 190
    {
        // What Trusty wrote back into the descriptor page once this side's
        // writes could be seen: stage 189 the word's offset in the page, stage
        // 190 the word's low four bits.
        //   0-15 the measurement
        //   16   the descriptor page did not change
        //   17   the ladder failed before the ring
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 17;
        int step = trusty_tipc_connect(&remote);
        if (step != 8 && step != 9 && step != 10) return 17;
        if (!tipc_descr_changed) return 16;
#if TOKAY_AOC_EFW_STAGE == 189
        return (int)((tipc_descr_change_at / 4u) > 15 ? 15 : (tipc_descr_change_at / 4u));
#else
        return (int)(tipc_descr_change_val & 0xfu);
#endif
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 191 || TOKAY_AOC_EFW_STAGE == 192
    {
        // Trusty answers the handshake once this side's writes can be seen, and
        // what it wrote back looks like a status of acknowledge-and-driver: it
        // dropped the features-ok and driver-ok bits, which is what a device
        // does when it refuses the negotiated features. Stage 191 therefore
        // accepts every feature Trusty offers; stage 192 is the same with the
        // event-index feature cleared, to compare.
        //   0-14 the ladder's own steps
        //   15   this level has no mapping
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        if (TOKAY_AOC_EFW_STAGE == 191) tipc_all_features = 1;
        return trusty_tipc_connect(&remote);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 200 || TOKAY_AOC_EFW_STAGE == 201
    {
        // The whole way to the coprocessor's management service, in the order a
        // client that has brought this link up on a phone does it. Stage 201
        // then sends the coprocessor's start command over the channel.
        //   0-12 trusty_link_open()'s ladder
        //   13   no answer to the command
        //   14   the coprocessor is inactive
        //   15   its firmware is loaded and it is in reset
        //   16   it is running
        //   17   this level has no mapping
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 17;
        int step = trusty_link_open(&remote);
        if (step != 12 || TOKAY_AOC_EFW_STAGE == 200) return step;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 13;
        if (!trusty_wait(&trusty_box_full, 5000)) return 13;
        if (trusty_box_len < 12) return 13;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        out_str("hwmgr: the answer is err "); out_dec(err);
        out_str(" state "); out_dec(state); out_char('\n');
        if (err || state > 2) return 13;
        return (int)(14 + state);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 202 || TOKAY_AOC_EFW_STAGE == 203
    {
        // The whole way: Trusty's link up, the coprocessor's management service
        // connected, the signed image loaded through the GSA's mailbox and the
        // firmware parameters written - and, in stage 203, the coprocessor
        // started over the channel.
        //   0-12 trusty_link_open()'s ladder
        //   13   the image did not load, or the parameters did not write
        //   14   no answer to the start command
        //   15   the coprocessor is inactive
        //   16   its firmware is loaded and it is in reset
        //   17   it is running
        //   18   this level has no mapping
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 18;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        if (TOKAY_AOC_EFW_STAGE == 202) return 14;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        out_str("hwmgr: an answer of "); out_dec(trusty_box_len); out_str(" bytes\n");
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        out_str("hwmgr: err "); out_dec(err); out_str(" state "); out_dec(state); out_char('\n');
        if (err || state > 2) return 14;
        return (int)(15 + state);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 204
    {
        // The whole way and what the coprocessor's own table holds afterwards:
        // the control block where the image said it would be, and the services
        // in it.
        //   0-14 the ladder of stages 202 and 203
        //   15   running, and no control block
        //   16   a control block, but no CHRE host service
        //   17   the CHRE host service is in the table
        //   18   and so are the three Bluetooth offload services
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t until = read_counter() + 3 * hz;
        while (read_counter() < until) { }
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        if (rd32(aoc_ctrl, &magic) || magic != AOC_MAGIC) {
            out_str("aoc: no control block after the start\n");
            return 15;
        }
        unsigned bits = 0;
        if (aoc_find_service("com.google.chre")) bits |= 1u;
        if (aoc_find_service("chre_bt_offload_ctl")) bits |= 2u;
        if (aoc_find_service("chre_bt_offload_data_tx")) bits |= 4u;
        if (aoc_find_service("chre_bt_offload_data_rx")) bits |= 8u;
        out_str("aoc: the services after the start are "); out_dec(bits); out_char('\n');
        if (!(bits & 1u)) return 16;
        return (bits == 15u) ? 18 : 17;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 205
    {
        // The same, but watching for the control block for six seconds instead
        // of looking once after three: the coprocessor's own boot takes a while.
        //   0-14 the ladder of stages 202 and 203
        //   15   running, and no control block within six seconds
        //   16   a control block, but no CHRE host service
        //   17   the CHRE host service is in the table
        //   18   and so are the three Bluetooth offload services
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) {
            out_str("aoc: no control block within six seconds\n");
            return 15;
        }
        unsigned bits = 0;
        if (aoc_find_service("com.google.chre")) bits |= 1u;
        if (aoc_find_service("chre_bt_offload_ctl")) bits |= 2u;
        if (aoc_find_service("chre_bt_offload_data_tx")) bits |= 4u;
        if (aoc_find_service("chre_bt_offload_data_rx")) bits |= 8u;
        out_str("aoc: the services after the start are "); out_dec(bits); out_char('\n');
        if (!(bits & 1u)) return 16;
        return (bits == 15u) ? 18 : 17;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 210
    {
        // The coprocessor's memory path once it is running: the IOMMU at
        // 0x19090000 (a sysmmu v9: the per-VM control at 0x8000 and the
        // page-table base at 0x8404, one gigabyte... one page apart per VM) and
        // the stage-2 protection unit at 0x190c0000.
        //   0-14 the ladder of stages 202 and 203
        //   15   neither unit reads
        //   otherwise a bit field: 1 the IOMMU's first VM is enabled, 2 its
        //   page-table base is set, 4 the protection unit's control is not
        //   zero, 8 the IOMMU's global control is not zero
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint32_t ctrl = 0, base = 0, global = 0, s2 = 0;
        if (rd32(AOC_SYSMMU_BASE + 0x8000u, &ctrl) || rd32(AOC_SYSMMU_BASE + 0x8404u, &base) ||
            rd32(AOC_SYSMMU_BASE + 0x0000u, &global) || rd32(AOC_S2MPU_BASE + 0x0u, &s2)) return 15;
        out_str("aoc: the IOMMU's VM0 control is "); out_hex(ctrl);
        out_str(", its page-table base "); out_hex(base);
        out_str(", the global control "); out_hex(global);
        out_str(" and the protection unit's control "); out_hex(s2); out_char('\n');
        unsigned bits = 0;
        if (ctrl & 1u) bits |= 1u;
        if (base) bits |= 2u;
        if (s2) bits |= 4u;
        if (global) bits |= 8u;
        return (int)bits;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 211
    {
        // More of the coprocessor's memory path, once it is running: whether the
        // IOMMU and the protection unit answer at all, and whether this side can
        // write to the IOMMU's page-table base.
        //   0-14 the ladder of stages 202 and 203
        //   15   a unit does not read
        //   otherwise a bit field: 1 the IOMMU's version reads, 2 its global
        //   control is not zero, 4 its first VM's control is not zero, 8 the
        //   protection unit's control is not zero
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint32_t version = 0, global = 0, vm0 = 0, s2 = 0;
        if (rd32(AOC_SYSMMU_BASE + 0x34u, &version) || rd32(AOC_SYSMMU_BASE + 0x0000u, &global) ||
            rd32(AOC_SYSMMU_BASE + 0x8000u, &vm0) || rd32(AOC_S2MPU_BASE + 0x0u, &s2)) return 15;
        out_str("aoc: the IOMMU's version is "); out_hex(version);
        out_str(", global control "); out_hex(global);
        out_str(", VM0 control "); out_hex(vm0);
        out_str(" and the protection unit's control "); out_hex(s2); out_char('\n');
        unsigned bits = 0;
        if (version) bits |= 1u;
        if (global) bits |= 2u;
        if (vm0) bits |= 4u;
        if (s2) bits |= 8u;
        return (int)bits;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 212
    {
        // Whether the running coprocessor has put a control block anywhere in
        // its memory: the whole region after the image body, searched.
        //   0-14 the ladder of stages 202 and 203
        //   15   no control block anywhere after the image
        //   16   one at the offset the image names
        //   17   one somewhere else
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t until = read_counter() + 3 * hz;
        while (read_counter() < until) { }
        uint32_t body = aoc_fw_size ? aoc_fw_size - AOC_AUTH_HEADER_SIZE : 0;
        uint64_t start = AOC_DRAM_BASE + (body + 4095u) & ~(uint64_t)4095u;
        const volatile uint32_t *words = (const volatile uint32_t *)(uintptr_t)start;
        uint64_t count = (AOC_DRAM_BASE + AOC_DRAM_SIZE - start) / 4u;
        uint64_t found = 0;
        for (uint64_t i = 0; i < count; i++) {
            if (words[i] != AOC_MAGIC) continue;
            uint64_t at = start + i * 4u;
            uint32_t services = 0, ssize = 0, soff = 0;
            if (rd32(at + AOC_CTRL_SERVICES, &services) || rd32(at + AOC_CTRL_SERVICE_SIZE, &ssize) ||
                rd32(at + AOC_CTRL_SERVICES_OFFSET, &soff)) continue;
            if (!services || services > 512 || ssize < AOC_SVC_REGIONS + 2 * AOC_REGION_SIZE) continue;
            if (soff + (uint64_t)services * ssize > AOC_DRAM_SIZE) continue;
            found = at;
            break;
        }
        if (!found) { out_str("aoc: no control block anywhere after the image\n"); return 15; }
        out_str("aoc: a control block at "); out_hex(found); out_char('\n');
        return (found == AOC_DRAM_BASE + aoc_ipc_offset) ? 16 : 17;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 213
    {
        // Whether this side may configure the coprocessor's memory path at all:
        // write a value into the IOMMU's first-VM page-table base and into the
        // protection unit's control, read both back, and put back what was
        // there. A unit the secure side owns will not keep the write.
        //   0-14 the ladder of stages 202 and 203
        //   15   a unit does not read
        //   otherwise a bit field: 1 the IOMMU's page-table base kept a write,
        //   2 the protection unit's control kept a write
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint32_t base = 0, back = 0, s2 = 0, s2back = 0;
        if (rd32(AOC_SYSMMU_BASE + 0x8404u, &base) || rd32(AOC_S2MPU_BASE + 0x0u, &s2)) return 15;
        unsigned bits = 0;
        if (!wr32(AOC_SYSMMU_BASE + 0x8404u, base ^ 0x5a5a5u) && !rd32(AOC_SYSMMU_BASE + 0x8404u, &back)) {
            if (back == (base ^ 0x5a5a5u)) bits |= 1u;
            wr32(AOC_SYSMMU_BASE + 0x8404u, base);
        }
        if (!wr32(AOC_S2MPU_BASE + 0x0u, s2 ^ 0x5a5a5u) && !rd32(AOC_S2MPU_BASE + 0x0u, &s2back)) {
            if (s2back == (s2 ^ 0x5a5a5u)) bits |= 2u;
            wr32(AOC_S2MPU_BASE + 0x0u, s2);
        }
        out_str("aoc: the IOMMU's page-table base was "); out_hex(base);
        out_str(" and read back "); out_hex(back);
        out_str("; the protection unit's control was "); out_hex(s2);
        out_str(" and read back "); out_hex(s2back); out_char('\n');
        return (int)bits;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 214
    {
        // The whole way, and then the coprocessor's IOMMU given the mappings its
        // own image carries - which is what the driver's other path does, and
        // what the GSA does for a signed image.
        //   0-14 the ladder of stages 202 and 203
        //   15   the image's table could not be read or built
        //   16   the IOMMU is configured, and no control block within six seconds
        //   17   a control block, but no CHRE host service
        //   18   the CHRE host service is in the table
        //   19   and so are the three Bluetooth offload services
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        if (aoc_iommu_configure() < 0) return 15;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 16;
        unsigned bits = 0;
        if (aoc_find_service("com.google.chre")) bits |= 1u;
        if (aoc_find_service("chre_bt_offload_ctl")) bits |= 2u;
        if (aoc_find_service("chre_bt_offload_data_tx")) bits |= 4u;
        if (aoc_find_service("chre_bt_offload_data_rx")) bits |= 8u;
        if (!(bits & 1u)) return 17;
        return (bits == 15u) ? 19 : 18;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 215
    {
        // The coprocessor's own power control unit, read once it is running:
        // its SRAM never read from this side before, and the window is open now.
        //   0-14 the ladder of stages 202 and 203
        //   15   the unit does not read
        //   otherwise a bit field: 1 its reset control is not zero, 2 the reset
        //   release bit is set, 4 its revision is not zero, 8 its watchdog
        //   control is not zero
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint32_t reset = 0, revision = 0, watchdog = 0;
        if (rd32(AOC_SRAM_BASE + AOC_PCU_BASE + AOC_PCU_RESET_CONTROL, &reset) ||
            rd32(AOC_SRAM_BASE + AOC_PCU_BASE + AOC_PCU_REVISION, &revision) ||
            rd32(AOC_SRAM_BASE + AOC_PCU_BASE + 0x3000u, &watchdog)) return 15;
        out_str("aoc: the reset control is "); out_hex(reset);
        out_str(", the revision "); out_hex(revision);
        out_str(" and the watchdog control "); out_hex(watchdog); out_char('\n');
        unsigned bits = 0;
        if (reset) bits |= 1u;
        if (reset & 1u) bits |= 2u;
        if (revision) bits |= 4u;
        if (watchdog) bits |= 8u;
        return (int)bits;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 216
    {
        // The same wait for the control block, but with the cache line dropped
        // before every read: this side now reads the coprocessor's memory
        // through a cacheable mapping, and a line read before the coprocessor
        // wrote would hide its write for good.
        //   0-14 the ladder of stages 202 and 203
        //   15   no control block within six seconds
        //   16   a control block, but no CHRE host service
        //   17   the CHRE host service is in the table
        //   18   and so are the three Bluetooth offload services
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        unsigned bits = 0;
        if (aoc_find_service("com.google.chre")) bits |= 1u;
        if (aoc_find_service("chre_bt_offload_ctl")) bits |= 2u;
        if (aoc_find_service("chre_bt_offload_data_tx")) bits |= 4u;
        if (aoc_find_service("chre_bt_offload_data_rx")) bits |= 8u;
        out_str("aoc: the services after the start are "); out_dec(bits); out_char('\n');
        if (!(bits & 1u)) return 16;
        return (bits == 15u) ? 18 : 17;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 217
    {
        // The whole way and then the Bluetooth nanoapp loaded over the CHRE
        // host channel, which is what makes the three offload services appear.
        //   0-14 the ladder of stages 202 and 203
        //   15   no control block within six seconds
        //   16   a control block, but no CHRE host service
        //   17   the CHRE host service is there and the load got no answer
        //   18   the load was answered, but no offload service appeared
        //   19   one offload service
        //   20   two
        //   21   all three
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        int answered = chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        unsigned bits = 0;
        if (aoc_find_service("chre_bt_offload_ctl")) bits |= 1u;
        if (aoc_find_service("chre_bt_offload_data_tx")) bits |= 2u;
        if (aoc_find_service("chre_bt_offload_data_rx")) bits |= 4u;
        out_str("aoc: after the load the offload services are "); out_dec(bits);
        out_str(" and the load answered "); out_dec(answered); out_char('\n');
        if (!bits) return answered ? 18 : 17;
        return (int)(18 + (bits > 3 ? 3 : bits));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 218
    {
        // The whole way, and then the EFW handshake and an HCI Reset through the
        // three offload services.
        //   0-14 the ladder of stages 202 and 203
        //   15   no control block within six seconds
        //   16   a control block, but no CHRE host service
        //   17   the three offload services are not all in the table
        //   18   MsgSync went out and nothing came back
        //   19   MsgPaused came back, but no configuration followed
        //   20   the transport is configured, and HCI Reset went unanswered
        //   21   HCI Reset was answered through the coprocessor
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        int ready = efw_handshake();
        if (ready != 2) return ready ? 19 : 18;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        if (!efw_send_hci(0x01, reset, sizeof reset)) return 20;
        uint8_t params[32];
        uint32_t plen = 0;
        int status = efw_call(0x0c03, params, sizeof params, &plen);
        out_str("aoc: HCI Reset answered with status "); out_dec(status);
        out_str(" and "); out_dec(plen); out_str(" bytes\n");
        return (status == 0) ? 21 : 20;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 219
    {
        // The handshake's first message, and then what the control service's two
        // regions look like: whether they are queues at all, whether the write
        // moved the coprocessor's index, and whether anything came back.
        //   0-17 the ladder of stage 218
        //   18   bit 0 the down region is a queue, bit 1 the up region is a
        //        queue, bit 2 the write moved the down index, bit 3 something
        //        is queued for this side
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        uint32_t down_slots = 0, up_slots = 0, down_tx = 0, up_tx = 0, up_rx = 0;
        region_read(aoc_svc_ctl, AOC_DOWN, AOC_REG_SLOTS, &down_slots);
        region_read(aoc_svc_ctl, AOC_UP, AOC_REG_SLOTS, &up_slots);
        region_read(aoc_svc_ctl, AOC_DOWN, AOC_REG_TX, &down_tx);
        region_read(aoc_svc_ctl, AOC_UP, AOC_REG_TX, &up_tx);
        region_read(aoc_svc_ctl, AOC_UP, AOC_REG_RX, &up_rx);
        uint32_t before = down_tx;
        efw_ctl_send(0, 0, 0);
        uint32_t after = 0;
        region_read(aoc_svc_ctl, AOC_DOWN, AOC_REG_TX, &after);
        uint64_t until = read_counter() + hz;
        while (read_counter() < until) { }
        region_read(aoc_svc_ctl, AOC_UP, AOC_REG_TX, &up_tx);
        region_read(aoc_svc_ctl, AOC_UP, AOC_REG_RX, &up_rx);
        out_str("aoc: the control service has "); out_dec(down_slots);
        out_str(" down slots and "); out_dec(up_slots);
        out_str(" up slots; the down index went "); out_dec(before);
        out_str(" to "); out_dec(after);
        out_str("; the up index is "); out_dec(up_tx);
        out_str(" and the read index "); out_dec(up_rx); out_char('\n');
        unsigned bits = 0;
        if (down_slots) bits |= 1u;
        if (up_slots) bits |= 2u;
        if (after != before) bits |= 4u;
        if (up_tx != up_rx) bits |= 8u;
        return (int)(18 + bits);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 220
    {
        // The handshake's first message, read with a buffer big enough for
        // whatever the coprocessor sends: stage 218 saw nothing, and stage 219
        // showed something queued, so the message was longer than the
        // forty-eight bytes the handshake allowed.
        //   0-17 the ladder of stage 218
        //   18   nothing came back
        //   19-33 the first message's type, from 19
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        uint64_t until = read_counter() + 2 * hz;
        int got = 0;
        while (read_counter() < until) {
            if (aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) { got = 1; break; }
        }
        if (!got) return 18;
        out_str("aoc: the first message is type "); out_dec(msg[0]);
        out_str(" and "); out_dec(len); out_str(" bytes\n");
        return (int)(19 + (msg[0] > 14 ? 14 : msg[0]));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 221
    {
        // What the coprocessor says after the sync, read for four seconds: the
        // handshake stops at the pause, and this says whether anything else
        // follows it and what.
        //   0-17 the ladder of stage 218
        //   18   nothing came back at all
        //   19-34 a bit field from 19: type 0, 1, 2, 3, and any type from four
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        unsigned bits = 0;
        int seen = 0;
        deadline = read_counter() + 4 * hz;
        while (read_counter() < deadline) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            seen++;
            out_str("aoc: a message of type "); out_dec(msg[0]);
            out_str(" and "); out_dec(len); out_str(" bytes\n");
            if (msg[0] < 4) bits |= 1u << msg[0];
            else bits |= 16u;
            if (msg[0] == 1) {
                aoc_svc_drain(aoc_svc_rx);
            }
        }
        if (!seen) return 18;
        return (int)(19 + (bits > 15 ? 15 : bits));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 222
    {
        // The handshake, with the one message this side has never sent: type 2,
        // after the pause and the drain. The coprocessor stops at the pause and
        // says nothing more, so it may be waiting for this.
        //   0-17 the ladder of stage 218
        //   18   nothing came back at all
        //   19-34 a bit field from 19: types 0, 1, 2, 3 and any from four, seen
        //        over the whole exchange
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        unsigned bits = 0;
        int seen = 0, sent2 = 0;
        deadline = read_counter() + 5 * hz;
        while (read_counter() < deadline) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            seen++;
            out_str("aoc: a message of type "); out_dec(msg[0]);
            out_str(" and "); out_dec(len); out_str(" bytes\n");
            if (msg[0] < 4) bits |= 1u << msg[0];
            else bits |= 16u;
            if (msg[0] == 1) {
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) { efw_ctl_send(2, 0, 0); sent2 = 1; }
            }
        }
        if (!seen) return 18;
        return (int)(19 + (bits > 15 ? 15 : bits));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 223
    {
        // The same handshake written out here rather than called, and then the
        // HCI Reset: the called one stops at the pause while this loop has seen
        // the synced message, and this says whether the difference is in the
        // function or in what follows it.
        //   0-17 the ladder of stage 218
        //   18   nothing came back
        //   19   the pause came back and nothing followed
        //   20   the transport is configured and HCI Reset went unanswered
        //   21   HCI Reset was answered through the coprocessor
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            out_str("aoc: a message of type "); out_dec(msg[0]);
            out_str(" and "); out_dec(len); out_str(" bytes\n");
            if (msg[0] == 1) {
                paused = 1;
                uint8_t drain[512];
                for (int d = 0; d < 32 && aoc_ring_read(aoc_svc_rx, drain, sizeof drain); d++) { }
                if (!sent2) { efw_ctl_send(2, 0, 0); sent2 = 1; }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        if (!efw_send_hci(0x01, reset, sizeof reset)) return 20;
        uint8_t params[32];
        uint32_t plen = 0;
        int status = efw_call(0x0c03, params, sizeof params, &plen);
        out_str("aoc: HCI Reset answered with status "); out_dec(status);
        out_str(" and "); out_dec(plen); out_str(" bytes\n");
        return (status == 0) ? 21 : 20;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 224
    {
        // Stage 222's loop exactly - five seconds, the ring drained without a
        // bound, no early exit - and then the HCI Reset if the synced message
        // was seen.
        //   0-17 the ladder of stage 218
        //   18   nothing came back
        //   19   the exchange ran without a synced message
        //   20   the transport is configured and HCI Reset went unanswered
        //   21   HCI Reset was answered through the coprocessor
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        unsigned bits = 0;
        int seen = 0, sent2 = 0;
        deadline = read_counter() + 5 * hz;
        while (read_counter() < deadline) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            seen++;
            out_str("aoc: a message of type "); out_dec(msg[0]);
            out_str(" and "); out_dec(len); out_str(" bytes\n");
            if (msg[0] < 4) bits |= 1u << msg[0];
            else bits |= 16u;
            if (msg[0] == 1) {
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) { efw_ctl_send(2, 0, 0); sent2 = 1; }
            }
        }
        if (!seen) return 18;
        if (!(bits & 8u)) return 19;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        if (!efw_send_hci(0x01, reset, sizeof reset)) return 20;
        uint8_t params[32];
        uint32_t plen = 0;
        int status = efw_call(0x0c03, params, sizeof params, &plen);
        out_str("aoc: HCI Reset answered with status "); out_dec(status);
        out_str(" and "); out_dec(plen); out_str(" bytes\n");
        return (status == 0) ? 21 : 20;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 225
    {
        // The answer to the pause carrying what the synced message answers with:
        // this side's transmit-header size at offset 9 and the two versions at
        // 13 and 14, the places the coprocessor's own message puts them.
        //   0-17 the ladder of stage 218
        //   18   nothing came back
        //   19   the pause came back and nothing followed
        //   20   the synced message came, and HCI Reset went unanswered
        //   21   HCI Reset was answered through the coprocessor
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            out_str("aoc: a message of type "); out_dec(msg[0]);
            out_str(" and "); out_dec(len); out_str(" bytes\n");
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t answer[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) answer[i] = 0;
                    answer[0] = 2;
                    answer[9] = EFW_AP_HDR; answer[10] = 0; answer[11] = 0; answer[12] = 0;
                    answer[13] = 1;      // this side's transmit-header version
                    answer[14] = 1;      // the version it speaks to
                    aoc_queue_write(aoc_svc_ctl, answer, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        if (!efw_send_hci(0x01, reset, sizeof reset)) return 20;
        uint8_t params[32];
        uint32_t plen = 0;
        int status = efw_call(0x0c03, params, sizeof params, &plen);
        out_str("aoc: HCI Reset answered with status "); out_dec(status);
        out_str(" and "); out_dec(plen); out_str(" bytes\n");
        return (status == 0) ? 21 : 20;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 226
    {
        // The sync request as the HAL builds it: type 2, this side's
        // transmit-header size as a word at offset 1, two version bytes at 5 and
        // 6 (1 and 3), a flag at 7 and the rest zero.
        //   0-17 the ladder of stage 218
        //   18   nothing came back
        //   19   the pause came back and nothing followed
        //   20   the synced message came, and HCI Reset went unanswered
        //   21   HCI Reset was answered through the coprocessor
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            out_str("aoc: a message of type "); out_dec(msg[0]);
            out_str(" and "); out_dec(len); out_str(" bytes\n");
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1;      // this side's transmit-header version
                    request[6] = 3;      // the version it speaks to
                    request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        if (!efw_send_hci(0x01, reset, sizeof reset)) return 20;
        uint8_t params[32];
        uint32_t plen = 0;
        int status = efw_call(0x0c03, params, sizeof params, &plen);
        out_str("aoc: HCI Reset answered with status "); out_dec(status);
        out_str(" and "); out_dec(plen); out_str(" bytes\n");
        return (status == 0) ? 21 : 20;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 227
    {
        // The configured transport, an HCI Reset, and then what the coprocessor
        // puts on the data ring: nothing, or a message whose header says what
        // kind it is. The receive header is thirty bytes for versions one to six
        // and twenty-four for version none; its payload size is at offset 16, its
        // sequence at 20 and its kind at 28.
        //   0-19 the ladder of stage 226
        //   20   nothing arrived on the data ring
        //   21   a message of kind 1
        //   22   a message of another kind
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        uint32_t aoc_hdr = 30, aoc_version = 1;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) {
                synced = 1;
                if (len >= 15) {
                    aoc_hdr = (uint32_t)msg[9] | ((uint32_t)msg[10] << 8) |
                              ((uint32_t)msg[11] << 16) | ((uint32_t)msg[12] << 24);
                    aoc_version = msg[14];
                }
            }
        }
        if (!paused) return 18;
        if (!synced) return 19;
        if (aoc_version == 0) aoc_hdr = 24;
        out_str("aoc: the AOC header is "); out_dec(aoc_hdr);
        out_str(" bytes, version "); out_dec(aoc_version); out_char('\n');
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        if (!efw_send_hci(0x01, reset, sizeof reset)) return 20;
        static uint8_t ring[2048];
        uint32_t got = 0;
        deadline = read_counter() + 3 * hz;
        while (read_counter() < deadline) {
            got = aoc_ring_read(aoc_svc_rx, ring, sizeof ring);
            if (got) break;
        }
        if (!got) return 20;
        out_str("aoc: the data ring gave "); out_dec(got); out_str(" bytes\n");
        if (got < 29) return 22;
        return (ring[28] == 1) ? 21 : 22;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 228
    {
        // The two data services' regions, once the transport is configured: a
        // queue has slots, a ring does not, and the synced message says how
        // large the transmit ring is.
        //   0-19 the ladder of stage 226
        //   20   a bit field: 1 the transmit service's down region has slots,
        //        2 the receive service's up region has slots, 4 the transmit
        //        region's size is the one the synced message reported
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        uint32_t ring_size = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) {
                synced = 1;
                if (len >= 5) {
                    ring_size = (uint32_t)msg[1] | ((uint32_t)msg[2] << 8) |
                                ((uint32_t)msg[3] << 16) | ((uint32_t)msg[4] << 24);
                }
            }
        }
        if (!paused) return 18;
        if (!synced) return 19;
        uint32_t tx_slots = 0, rx_slots = 0, tx_size = 0, rx_size = 0;
        region_read(aoc_svc_tx, AOC_DOWN, AOC_REG_SLOTS, &tx_slots);
        region_read(aoc_svc_rx, AOC_UP, AOC_REG_SLOTS, &rx_slots);
        region_read(aoc_svc_tx, AOC_DOWN, AOC_REG_SIZE, &tx_size);
        region_read(aoc_svc_rx, AOC_UP, AOC_REG_SIZE, &rx_size);
        out_str("aoc: the transmit region has "); out_dec(tx_slots);
        out_str(" slots and is "); out_dec(tx_size);
        out_str(" bytes; the receive region has "); out_dec(rx_slots);
        out_str(" slots and is "); out_dec(rx_size);
        out_str(" bytes; the synced message said "); out_dec(ring_size); out_char('\n');
        unsigned bits = 0;
        if (tx_slots) bits |= 1u;
        if (rx_slots) bits |= 2u;
        if (tx_size == ring_size) bits |= 4u;
        return (int)(20 + (bits > 7 ? 7 : bits));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 229
    {
        // Whether the coprocessor takes the HCI Reset off the transmit queue at
        // all, and where an answer appears if it does: the transmit queue's read
        // index, the receive queue, or the control queue.
        //   0-19 the ladder of stage 226
        //   20   a bit field: 1 the coprocessor consumed the message, 2 something
        //        is queued on the receive service, 4 something is queued on the
        //        control service, 8 the transmit index moved
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        uint32_t tx_before = 0, rx_before = 0;
        region_read(aoc_svc_tx, AOC_DOWN, AOC_REG_TX, &tx_before);
        region_read(aoc_svc_tx, AOC_DOWN, AOC_REG_RX, &rx_before);
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        efw_send_hci(0x01, reset, sizeof reset);
        uint32_t tx_after = 0, rx_after = 0;
        uint64_t until = read_counter() + 2 * hz;
        while (read_counter() < until) { }
        region_read(aoc_svc_tx, AOC_DOWN, AOC_REG_TX, &tx_after);
        region_read(aoc_svc_tx, AOC_DOWN, AOC_REG_RX, &rx_after);
        uint32_t up_tx = 0, up_rx = 0, ctl_tx = 0, ctl_rx = 0;
        region_read(aoc_svc_rx, AOC_UP, AOC_REG_TX, &up_tx);
        region_read(aoc_svc_rx, AOC_UP, AOC_REG_RX, &up_rx);
        region_read(aoc_svc_ctl, AOC_UP, AOC_REG_TX, &ctl_tx);
        region_read(aoc_svc_ctl, AOC_UP, AOC_REG_RX, &ctl_rx);
        out_str("aoc: the transmit queue went "); out_dec(tx_before); out_str(" to ");
        out_dec(tx_after); out_str(", its read index "); out_dec(rx_before);
        out_str(" to "); out_dec(rx_after);
        out_str("; the receive queue holds "); out_dec(up_tx - up_rx);
        out_str(" and the control queue "); out_dec(ctl_tx - ctl_rx); out_char('\n');
        unsigned bits = 0;
        if (rx_after != rx_before) bits |= 1u;
        if (up_tx != up_rx) bits |= 2u;
        if (ctl_tx != ctl_rx) bits |= 4u;
        if (tx_after != tx_before) bits |= 8u;
        return (int)(20 + (bits > 7 ? 7 : bits));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 230
    {
        // What the coprocessor puts on the receive queue after the HCI Reset:
        // stage 229 showed it answers, so the size its header carries at offset
        // 16 is what says whether this side's parse can read it.
        //   0-19 the ladder of stage 226
        //   20   nothing arrived
        //   21-35 the payload size the header reports, capped at fifteen
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        efw_send_hci(0x01, reset, sizeof reset);
        static uint8_t buf[2048];
        uint32_t got = 0;
        deadline = read_counter() + 3 * hz;
        while (read_counter() < deadline) {
            if (aoc_svc_read(aoc_svc_rx, buf, sizeof buf, &got)) break;
        }
        if (!got) return 20;
        out_str("aoc: a data message of "); out_dec(got); out_str(" bytes\n");
        if (got < 20) return 21;
        uint32_t size = (uint32_t)buf[16] | ((uint32_t)buf[17] << 8) |
                        ((uint32_t)buf[18] << 16) | ((uint32_t)buf[19] << 24);
        out_str("aoc: its header says a payload of "); out_dec(size);
        out_str(" and a kind of "); out_dec(buf[28]); out_char('\n');
        return (int)(21 + (size > 15 ? 15 : size));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 231
    {
        // What the coprocessor sends back after the HCI Reset, with the drain
        // no longer moving the receive queue's read index: which queue holds it,
        // and what kind the receive header says it is.
        //   0-19 the ladder of stage 226
        //   20   nothing on either queue
        //   21   only the control queue has something
        //   22   the receive queue holds a message whose kind is 1
        //   23   the receive queue holds a message of another kind
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        efw_send_hci(0x01, reset, sizeof reset);
        static uint8_t buf[2048];
        uint32_t got = 0, ctl_len = 0;
        int have_data = 0, have_ctl = 0;
        deadline = read_counter() + 3 * hz;
        while (read_counter() < deadline && !(have_data && have_ctl)) {
            if (!have_data && aoc_svc_read(aoc_svc_rx, buf, sizeof buf, &got)) have_data = 1;
            if (!have_ctl && aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &ctl_len)) have_ctl = 1;
        }
        out_str("aoc: the receive queue gave "); out_dec(have_data ? got : 0);
        out_str(" bytes and the control queue "); out_dec(have_ctl ? ctl_len : 0);
        out_str(" bytes\n");
        if (!have_data && !have_ctl) return 20;
        if (!have_data) {
            out_str("aoc: the control message is type "); out_dec(msg[0]); out_char('\n');
            return 21;
        }
        if (got < 29) return 23;
        out_str("aoc: the data message's kind is "); out_dec(buf[28]);
        out_str(" and its payload size "); out_dec((uint32_t)buf[16] | ((uint32_t)buf[17] << 8) |
                                                    ((uint32_t)buf[18] << 16) | ((uint32_t)buf[19] << 24));
        out_char('\n');
        return (buf[28] == 1) ? 22 : 23;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 232
    {
        // The control message the coprocessor sends after the HCI Reset: stage
        // 231 showed the answer comes on the control queue, not the data one.
        //   0-20 the ladder of stage 231
        //   21-35 the control message's type, from 21
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        efw_send_hci(0x01, reset, sizeof reset);
        uint32_t ctl_len = 0;
        int have_ctl = 0;
        deadline = read_counter() + 3 * hz;
        while (read_counter() < deadline && !have_ctl) {
            if (aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &ctl_len)) have_ctl = 1;
        }
        if (!have_ctl) return 20;
        out_str("aoc: the control message after the Reset is type "); out_dec(msg[0]);
        out_str(" and "); out_dec(ctl_len); out_str(" bytes\n");
        return (int)(21 + (msg[0] > 14 ? 14 : msg[0]));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 233
    {
        // The fatal error the coprocessor reports after the HCI Reset: the HAL
        // logs a type 5 control message as "fatal error (%hhu) notification
        // from AOC side", with the code in the message's second byte.
        //   0-20 the ladder of stage 231
        //   21   no control message came
        //   22   a control message of another type
        //   23-37 the fatal error's code, from 23
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        efw_send_hci(0x01, reset, sizeof reset);
        uint32_t ctl_len = 0;
        int have_ctl = 0;
        deadline = read_counter() + 3 * hz;
        while (read_counter() < deadline && !have_ctl) {
            if (aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &ctl_len)) have_ctl = 1;
        }
        if (!have_ctl) return 21;
        if (msg[0] != 5) return 22;
        out_str("aoc: the coprocessor reports a fatal error "); out_dec(msg[1]);
        out_str(" in a message of "); out_dec(ctl_len); out_str(" bytes\n");
        return (int)(23 + (msg[1] > 14 ? 14 : msg[1]));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 234
    {
        // The same HCI Reset with the payload carrying no selector: the H4 type
        // and the packet, which is what the coprocessor's own receive header
        // seems to say its kind byte stands for.
        //   0-19 the ladder of stage 226
        //   20   nothing came back on either queue
        //   21   a fatal error again
        //   22   a control message of another type
        //   23   something on the data queue: the answer
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        // The Reset with no selector: the header's size covers the H4 type and
        // the packet, and the payload is exactly that.
        static uint8_t out[256];
        for (unsigned i = 0; i < sizeof out; i++) out[i] = 0;
        uint32_t payload = 1 + 3;
        out[8] = (uint8_t)payload; out[9] = (uint8_t)(payload >> 8);
        out[10] = (uint8_t)(payload >> 16); out[11] = (uint8_t)(payload >> 24);
        out[12] = (uint8_t)efw_ap_seq; out[13] = (uint8_t)(efw_ap_seq >> 8);
        out[14] = (uint8_t)(efw_ap_seq >> 16); out[15] = (uint8_t)(efw_ap_seq >> 24);
        out[16] = 0;
        out[17] = 0x01;                     // the H4 command type
        out[18] = 0x03; out[19] = 0x0c; out[20] = 0x00;
        efw_ap_seq++;
        uint32_t total = EFW_AP_HDR + payload;
        uint32_t padded = (total + 31u) & ~31u;
        aoc_queue_write(aoc_svc_tx, out, padded);
        static uint8_t buf[2048];
        uint32_t got = 0, ctl_len = 0;
        int have_data = 0, have_ctl = 0;
        deadline = read_counter() + 3 * hz;
        while (read_counter() < deadline && !have_data && !have_ctl) {
            if (aoc_svc_read(aoc_svc_rx, buf, sizeof buf, &got)) have_data = 1;
            if (aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &ctl_len)) have_ctl = 1;
        }
        if (have_data) return 23;
        if (!have_ctl) return 20;
        return (msg[0] == 5) ? 21 : 22;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 235
    {
        // HCI Reset over the data service written the way its own flags say it
        // must be - a ring of bytes or a queue of slots - with the 17-byte
        // header the HAL's SendHci builds and its type byte.
        //   0-19 the ladder of stage 226
        //   20   nothing came back, and the transmit service is a queue
        //   21   nothing came back, and the transmit service is a ring
        //   22   a fatal error came back on the control queue
        //   23   a data message came back that is not the Command Complete
        //   24   HCI Reset was answered
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        out_str("aoc: ctl type "); out_dec(aoc_service_type(aoc_svc_ctl));
        out_str(", tx type "); out_dec(aoc_service_type(aoc_svc_tx));
        out_str(", rx type "); out_dec(aoc_service_type(aoc_svc_rx)); out_char('\n');
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        efw_ap_type = 1;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        if (!efw_send_hci(0x01, reset, sizeof reset)) return 20;
        static uint8_t event[256];
        uint32_t got = 0, ctl_len = 0;
        int have_data = 0, have_ctl = 0;
        deadline = read_counter() + 3 * hz;
        while (read_counter() < deadline && !have_data && !have_ctl) {
            if (aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &ctl_len) && msg[0] == 5) have_ctl = 1;
            if (efw_recv_hci(event, sizeof event, &got)) have_data = 1;
        }
        if (have_ctl) {
            out_str("aoc: the coprocessor reports a fatal error ");
            out_dec(ctl_len > 1 ? msg[1] : 0); out_char('\n');
            return 22;
        }
        if (have_data) {
            out_str("aoc: a data message of "); out_dec(got); out_str(" bytes\n");
            if (got >= 5 && event[0] == 0x0e && event[3] == 0x03 && event[4] == 0x0c) {
                out_str("aoc: HCI Reset answered with status "); out_dec(event[5]);
                out_char('\n');
                return 24;
            }
            return 23;
        }
        return aoc_service_type(aoc_svc_tx) == AOC_TYPE_RING ? 21 : 20;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 236
    {
        // Whether the coprocessor takes the HCI Reset off the transmit ring now
        // that it is written as a ring, and what comes back if it does.
        //   0-19 the ladder of stage 226
        //   20-27 a bit field: 1 the coprocessor consumed the message, 2 the
        //        receive ring holds something, 4 the control queue holds
        //        something, 8 the transmit ring's write index moved
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        uint32_t size = 0, slots = 0, flags = 0;
        region_read(aoc_svc_tx, AOC_DOWN, AOC_REG_SIZE, &size);
        region_read(aoc_svc_tx, AOC_DOWN, AOC_REG_SLOTS, &slots);
        cache_sync(aoc_svc_tx + AOC_SVC_FLAGS, 64);
        rd32(aoc_svc_tx + AOC_SVC_FLAGS, &flags);
        out_str("aoc: the transmit ring is "); out_dec(size);
        out_str(" bytes with "); out_dec(slots); out_str(" slot and flags ");
        out_hex(flags); out_char('\n');
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        uint32_t rx_before = 0, rp_before = 0, wp_before = 0;
        region_read(aoc_svc_tx, AOC_DOWN, AOC_REG_RX, &rx_before);
        region_read(aoc_svc_tx, AOC_DOWN, AOC_REG_RP, &rp_before);
        region_read(aoc_svc_tx, AOC_DOWN, AOC_REG_WP, &wp_before);
        efw_ap_type = 1;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        efw_send_hci(0x01, reset, sizeof reset);
        uint64_t until = read_counter() + 2 * hz;
        while (read_counter() < until) { }
        uint32_t rx_after = 0, rp_after = 0, wp_after = 0;
        region_read(aoc_svc_tx, AOC_DOWN, AOC_REG_RX, &rx_after);
        region_read(aoc_svc_tx, AOC_DOWN, AOC_REG_RP, &rp_after);
        region_read(aoc_svc_tx, AOC_DOWN, AOC_REG_WP, &wp_after);
        out_str("aoc: the transmit ring went rx "); out_dec(rx_before);
        out_str(" to "); out_dec(rx_after); out_str(", rp "); out_dec(rp_before);
        out_str(" to "); out_dec(rp_after); out_str(", wp "); out_dec(wp_before);
        out_str(" to "); out_dec(wp_after); out_char('\n');
        uint32_t up_tx = 0, up_rx = 0, ctl_tx = 0, ctl_rx = 0;
        region_read(aoc_svc_rx, AOC_UP, AOC_REG_TX, &up_tx);
        region_read(aoc_svc_rx, AOC_UP, AOC_REG_RX, &up_rx);
        region_read(aoc_svc_ctl, AOC_UP, AOC_REG_TX, &ctl_tx);
        region_read(aoc_svc_ctl, AOC_UP, AOC_REG_RX, &ctl_rx);
        out_str("aoc: the receive ring holds "); out_dec(up_tx - up_rx);
        out_str(" bytes and the control queue "); out_dec(ctl_tx - ctl_rx);
        out_str(" messages\n");
        unsigned bits = 0;
        if (rx_after != rx_before || rp_after != rp_before) bits |= 1u;
        if (up_tx != up_rx) bits |= 2u;
        if (ctl_tx != ctl_rx) bits |= 4u;
        if (wp_after != wp_before) bits |= 8u;
        return (int)(20 + (bits > 7 ? 7 : bits));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 237
    {
        // What the coprocessor puts on the receive ring after the HCI Reset:
        // stage 236 showed the ring holds something and this side's parse reads
        // nothing out of it.
        //   0-19 the ladder of stage 226
        //   20   nothing on the ring
        //   21   fewer bytes than the header is long
        //   22   the header's payload size is zero
        //   23   the message is not all there yet
        //   24   a whole message whose kind is 1 and whose id is not 8
        //   25   a whole message whose kind is 1 and whose id is 8
        //   26   a whole message of another kind
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        efw_ap_type = 1;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        efw_send_hci(0x01, reset, sizeof reset);
        static uint8_t buf[2048];
        uint32_t have = 0;
        deadline = read_counter() + 3 * hz;
        while (read_counter() < deadline) {
            have = aoc_ring_peek(aoc_svc_rx, buf, sizeof buf);
            if (have) break;
        }
        if (!have) return 20;
        uint32_t header = efw_aoc_hdr ? efw_aoc_hdr : 30u;
        if (have < header) return 21;
        uint32_t size = (uint32_t)buf[16] | ((uint32_t)buf[17] << 8) |
                        ((uint32_t)buf[18] << 16) | ((uint32_t)buf[19] << 24);
        uint32_t seq = (uint32_t)buf[20] | ((uint32_t)buf[21] << 8) |
                       ((uint32_t)buf[22] << 16) | ((uint32_t)buf[23] << 24);
        uint32_t id = (uint32_t)buf[24] | ((uint32_t)buf[25] << 8) |
                      ((uint32_t)buf[26] << 16) | ((uint32_t)buf[27] << 24);
        uint32_t kind = buf[28];
        out_str("aoc: the receive ring holds "); out_dec(have);
        out_str(" bytes: size "); out_dec(size); out_str(" seq "); out_dec(seq);
        out_str(" id "); out_dec(id); out_str(" kind "); out_dec(kind);
        out_str(" header "); out_dec(header); out_char('\n');
        if (!size) return 22;
        uint32_t total = (header + size + 31u) & ~31u;
        if (total > have) return 23;
        if (kind != 1) return 26;
        return (id == EFW_SELECTOR_HCI) ? 25 : 24;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 238
    {
        // The message on the receive ring after the HCI Reset, and whether it
        // arrived because of the Reset: stage 237 found its size field at
        // offset 16 empty, which is what a four-byte channel index in front of
        // the header would look like.
        //   0-19 the ladder of stage 226
        //   20   nothing on the ring
        //   21-27 a bit field: 1 the ring was empty before the Reset, 2 the
        //        size at offset 16 is not zero, 4 the size at offset 20 is
        //        not zero
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        static uint8_t buf[2048];
        uint32_t before = aoc_ring_peek(aoc_svc_rx, buf, sizeof buf);
        efw_ap_type = 1;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        efw_send_hci(0x01, reset, sizeof reset);
        uint32_t have = 0;
        deadline = read_counter() + 3 * hz;
        while (read_counter() < deadline) {
            have = aoc_ring_peek(aoc_svc_rx, buf, sizeof buf);
            if (have) break;
        }
        if (!have) return 20;
        uint32_t size16 = (uint32_t)buf[16] | ((uint32_t)buf[17] << 8) |
                          ((uint32_t)buf[18] << 16) | ((uint32_t)buf[19] << 24);
        uint32_t size20 = (uint32_t)buf[20] | ((uint32_t)buf[21] << 8) |
                          ((uint32_t)buf[22] << 16) | ((uint32_t)buf[23] << 24);
        out_str("aoc: the ring held "); out_dec(before); out_str(" bytes before and ");
        out_dec(have); out_str(" after; size at 16 is "); out_dec(size16);
        out_str(" and at 20 "); out_dec(size20); out_char('\n');
        unsigned bits = 0;
        if (!before) bits |= 1u;
        if (size16) bits |= 2u;
        if (size20) bits |= 4u;
        return (int)(20 + (bits > 7 ? 7 : bits));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 239
    {
        // Where the Command Complete for HCI Reset sits in what the coprocessor
        // put on the receive ring: the ring holds a message whose size fields
        // this side reads as zero, so the event is looked for in the bytes.
        //   0-19 the ladder of stage 226
        //   20   nothing on the ring
        //   21   the Command Complete is not in the ring
        //   22   it starts at offset 30
        //   23   at 34
        //   24   at 36
        //   25   at 40
        //   26   at another offset up to 48
        //   27   at an offset beyond 48
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        out_str("aoc: the receive service is type "); out_dec(aoc_service_type(aoc_svc_rx));
        out_char('\n');
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        efw_ap_type = 1;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        efw_send_hci(0x01, reset, sizeof reset);
        static uint8_t buf[2048];
        uint32_t have = 0;
        deadline = read_counter() + 3 * hz;
        while (read_counter() < deadline) {
            have = aoc_ring_peek(aoc_svc_rx, buf, sizeof buf);
            if (have) break;
        }
        if (!have) return 20;
        out_str("aoc: the receive ring holds "); out_dec(have); out_str(" bytes\n");
        // The Command Complete for HCI Reset: 0e 04 01 03 0c.
        static const uint8_t want[5] = { 0x0e, 0x04, 0x01, 0x03, 0x0c };
        for (uint32_t i = 0; i + 5 <= have && i < 512; i++) {
            unsigned k = 0;
            while (k < 5 && buf[i + k] == want[k]) k++;
            if (k != 5) continue;
            out_str("aoc: the Command Complete starts at offset "); out_dec(i);
            out_char('\n');
            if (i == 30) return 22;
            if (i == 34) return 23;
            if (i == 36) return 24;
            if (i == 40) return 25;
            return (i <= 48) ? 26 : 27;
        }
        return 21;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 240
    {
        // What the coprocessor puts on the control queue after the HCI Reset:
        // stage 236 showed the queue holds a message this side never reads, and
        // the HAL answers several types - 4 an acknowledgement, 7 a resume.
        //   0-19 the ladder of stage 226
        //   20   nothing on the control queue
        //   21-27 the first message's type, from 21
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        efw_ap_type = 1;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        efw_send_hci(0x01, reset, sizeof reset);
        uint32_t ctl_len = 0;
        int have = 0;
        deadline = read_counter() + 3 * hz;
        while (read_counter() < deadline && !have) {
            if (aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &ctl_len)) have = 1;
        }
        if (!have) return 20;
        out_str("aoc: the control message after the Reset is type ");
        out_dec(msg[0]); out_str(" and "); out_dec(ctl_len); out_str(" bytes\n");
        for (uint32_t i = 0; i < ctl_len && i < 16; i++) {
            out_hex(msg[i]); out_char(' ');
        }
        out_char('\n');
        return (int)(21 + (msg[0] > 6 ? 6 : msg[0]));
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 241
    {
        // What kind of message the coprocessor puts on the receive ring after
        // the HCI Reset: its payload size is zero, so it is either an
        // acknowledgement or a message this side does not recognise.
        //   0-19 the ladder of stage 226
        //   20   nothing on the ring
        //   21   kind 1, id 0
        //   22   kind 1, id 8
        //   23   kind 1, another id
        //   24   another kind, id 0
        //   25   another kind, id 8
        //   26   another kind, another id
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        efw_ap_type = 1;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        efw_send_hci(0x01, reset, sizeof reset);
        static uint8_t buf[2048];
        uint32_t have = 0;
        deadline = read_counter() + 3 * hz;
        while (read_counter() < deadline) {
            have = aoc_ring_peek(aoc_svc_rx, buf, sizeof buf);
            if (have) break;
        }
        if (!have) return 20;
        uint32_t id = (uint32_t)buf[24] | ((uint32_t)buf[25] << 8) |
                      ((uint32_t)buf[26] << 16) | ((uint32_t)buf[27] << 24);
        uint32_t kind = buf[28];
        out_str("aoc: the ring holds "); out_dec(have); out_str(" bytes, id ");
        out_dec(id); out_str(" kind "); out_dec(kind); out_char('\n');
        for (uint32_t i = 0; i < have && i < 32; i++) { out_hex(buf[i]); out_char(' '); }
        out_char('\n');
        if (kind == 1) return (id == 0) ? 21 : (id == EFW_SELECTOR_HCI ? 22 : 23);
        return (id == 0) ? 24 : (id == EFW_SELECTOR_HCI ? 25 : 26);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 242
    {
        // The whole sequence the HAL and the open-source Laguna transport run:
        // the control handshake, the FlatBuffer bring-up that enables the
        // coprocessor's hardware interface and cycles the controller's power,
        // then HCI Reset with the two prefix bytes its message type 8 carries.
        //   0-19 the ladder of stage 226
        //   20   nothing came back at all
        //   21   a reply came back and no HCI event did
        //   22   an HCI event came back that is not the Command Complete
        //   23   the Command Complete came back with a nonzero status
        //   24   HCI Reset was answered with status 0
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        if (!efw_bringup(1)) { out_str("aoc: the bring-up did not go out\n"); return 20; }
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        if (!efw_send_hci(0x01, reset, sizeof reset)) return 20;
        static uint8_t event[256];
        uint32_t got = 0;
        int have = 0;
        deadline = read_counter() + 3 * hz;
        while (read_counter() < deadline && !have) {
            if (efw_recv_hci(event, sizeof event, &got)) have = 1;
            else aoc_delay_us(2000);
        }
        if (!have) return 21;
        out_str("aoc: an HCI event of "); out_dec(got); out_str(" bytes\n");
        if (got >= 6 && event[0] == 0x0e && event[3] == 0x03 && event[4] == 0x0c) {
            out_str("aoc: HCI Reset answered with status "); out_dec(event[5]);
            out_char('\n');
            return event[5] ? 23 : 24;
        }
        return 22;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 243
    {
        // The same sequence with a longer wait, and a look at whether anything
        // at all comes back on the receive ring: the controller needs time to
        // come up after its power is cycled.
        //   0-19 the ladder of stage 226
        //   20   nothing came back on the ring at all
        //   21   only replies came back
        //   22   an HCI event came back that is not the Command Complete
        //   23   the Command Complete came back with a nonzero status
        //   24   HCI Reset was answered with status 0
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        if (!efw_bringup(1)) return 20;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        if (!efw_send_hci(0x01, reset, sizeof reset)) return 20;
        static uint8_t buf[2048];
        static uint8_t event[256];
        uint32_t got = 0;
        int saw_any = 0, have = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !have) {
            uint32_t peeked = aoc_ring_peek(aoc_svc_rx, buf, sizeof buf);
            if (peeked) saw_any = 1;
            if (efw_recv_hci(event, sizeof event, &got)) have = 1;
            else aoc_delay_us(2000);
        }
        if (!have) return saw_any ? 21 : 20;
        out_str("aoc: an HCI event of "); out_dec(got); out_str(" bytes\n");
        if (got >= 6 && event[0] == 0x0e && event[3] == 0x03 && event[4] == 0x0c) {
            out_str("aoc: HCI Reset answered with status "); out_dec(event[5]);
            out_char('\n');
            return event[5] ? 23 : 24;
        }
        return 22;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 244
    {
        // The state the coprocessor's offload is in, out of the reply to the
        // QueryState the bring-up ends with: 0 uninitialized, 1 recoverable,
        // 2 unrecoverable.
        //   0-19 the ladder of stage 226
        //   20   no frame came back at all
        //   21   frames came back, and none was a reply that decodes
        //   22   a reply with union type 1 and state 0, uninitialized
        //   23   a reply with union type 1 and state 1, recoverable
        //   24   a reply with union type 1 and state 2, unrecoverable
        //   25   a reply with union type 1 and a state above 2
        //   26   a reply with another union type
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        if (!efw_bringup(1)) return 20;
        uint32_t header = efw_aoc_hdr ? efw_aoc_hdr : 30u;
        static uint8_t buf[2048];
        int saw_any = 0, saw_decode = 0, saw_other = 0;
        uint32_t utype = 0, offload = 0;
        deadline = read_counter() + 5 * hz;
        while (read_counter() < deadline) {
            uint32_t got = 0;
            if (!aoc_svc_read(aoc_svc_rx, buf, sizeof buf, &got)) { aoc_delay_us(2000); continue; }
            saw_any = 1;
            if (got < header) continue;
            uint32_t size = efw_le32(buf + 16);
            uint32_t reply_to = efw_le32(buf + 24);
            uint32_t kind = buf[28];
            out_str("aoc: a frame of kind "); out_dec(kind);
            out_str(" replying to "); out_dec(reply_to);
            out_str(" with a payload of "); out_dec(size); out_str(" bytes\n");
            if (kind != EFW_KIND_REPLY) continue;
            if (size < 12 || header + size > got) continue;
            uint32_t u = 0, st = 0;
            if (!efw_decode_reply(buf + header, size, &u, &st)) continue;
            saw_decode = 1;
            out_str("aoc: a reply of union type "); out_dec(u);
            out_str(" and state "); out_dec(st); out_char('\n');
            if (u == 1) { utype = u; offload = st; }
            else saw_other = 1;
        }
        if (!saw_any) return 20;
        if (!saw_decode) return 21;
        if (utype != 1) return saw_other ? 26 : 21;
        if (offload == 0) return 22;
        if (offload == 1) return 23;
        if (offload == 2) return 24;
        return 25;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 245
    {
        // The reference transport's own default: the bring-up without touching
        // the serial port, and the receive ring's credit given back.
        //   0-19 the ladder of stage 226
        //   20   nothing came back on the ring at all
        //   21   frames came back, and no HCI event among them
        //   22   an HCI event came back that is not the Command Complete
        //   23   the Command Complete came back with a nonzero status
        //   24   HCI Reset was answered with status 0
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        if (!efw_bringup(0)) return 20;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        if (!efw_send_hci(0x01, reset, sizeof reset)) return 20;
        static uint8_t buf[2048];
        static uint8_t event[256];
        uint32_t got = 0;
        int saw_any = 0, have = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !have) {
            if (aoc_ring_peek(aoc_svc_rx, buf, sizeof buf)) saw_any = 1;
            if (efw_recv_hci(event, sizeof event, &got)) have = 1;
            else aoc_delay_us(2000);
        }
        if (!have) return saw_any ? 21 : 20;
        out_str("aoc: an HCI event of "); out_dec(got); out_str(" bytes\n");
        if (got >= 6 && event[0] == 0x0e && event[3] == 0x03 && event[4] == 0x0c) {
            out_str("aoc: HCI Reset answered with status "); out_dec(event[5]);
            out_char('\n');
            return event[5] ? 23 : 24;
        }
        return 22;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 246
    {
        // The stock HAL's order: read the offload's state, send the union-type-8
        // message its preparation builds next, then enable the hardware
        // interface and cycle the power, then HCI Reset.
        //   0-19 the ladder of stage 226
        //   20   nothing came back at all
        //   21   the state stayed 0 and no HCI event came
        //   22   the state left 0 after the initialize message, no HCI event
        //   23   an HCI event came back that is not the Command Complete
        //   24   HCI Reset was answered with status 0
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        // the HAL's order: read the state, then initialize
        if (!efw_send_fb_empty(EFW_FB_QUERY_STATE, EFW_FLAG_EXPECT_REPLY)) return 20;
        int before = efw_offload_state(hz, 2000);
        out_str("aoc: the offload state before the initialize message is ");
        out_dec(before < 0 ? 99 : (uint32_t)before); out_char('\n');
        if (!efw_send_fb_init()) return 20;
        int after = efw_offload_state(hz, 2000);
        out_str("aoc: the offload state after it is ");
        out_dec(after < 0 ? 99 : (uint32_t)after); out_char('\n');
        if (!efw_bringup(0)) return 20;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        if (!efw_send_hci(0x01, reset, sizeof reset)) return 20;
        static uint8_t event[256];
        uint32_t got = 0;
        int have = 0, saw_any = 0;
        deadline = read_counter() + 5 * hz;
        while (read_counter() < deadline && !have) {
            static uint8_t peek[2048];
            if (aoc_ring_peek(aoc_svc_rx, peek, sizeof peek)) saw_any = 1;
            if (efw_recv_hci(event, sizeof event, &got)) have = 1;
            else aoc_delay_us(2000);
        }
        if (!have) {
            if (!saw_any) return 20;
            return (after > 0) ? 22 : 21;
        }
        out_str("aoc: an HCI event of "); out_dec(got); out_str(" bytes\n");
        if (got >= 6 && event[0] == 0x0e && event[3] == 0x03 && event[4] == 0x0c) {
            out_str("aoc: HCI Reset answered with status "); out_dec(event[5]);
            out_char('\n');
            return event[5] ? 23 : 24;
        }
        return 23;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 247
    {
        // The stock HAL builds its second preparation message out of the reply
        // to the first: its builder takes the reply's buffer and length. Until
        // the six values are known, the reply's own FlatBuffer is sent back with
        // its union type changed to 8, which is what that builder produces.
        //   0-19 the ladder of stage 226
        //   20   no frame came back at all
        //   25   frames came back, and none was a reply to build the message from
        //   21   the state stayed 0 and no HCI event came
        //   22   the state left 0 after the message, and no HCI event came
        //   23   an HCI event came back that is not the Command Complete
        //   24   HCI Reset was answered with status 0
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        if (!efw_send_fb_empty(EFW_FB_QUERY_STATE, EFW_FLAG_EXPECT_REPLY)) return 20;
        uint32_t header = efw_aoc_hdr ? efw_aoc_hdr : 30u;
        static uint8_t buf[2048];
        static uint8_t reply[512];
        uint32_t reply_len = 0;
        int have_reply = 0;
        deadline = read_counter() + 2 * hz;
        while (read_counter() < deadline && !have_reply) {
            uint32_t got = 0;
            if (!aoc_svc_read(aoc_svc_rx, buf, sizeof buf, &got)) {
                efw_credit_flush();
                aoc_delay_us(2000);
                continue;
            }
            efw_credit_flush();
            if (got < header || buf[28] != EFW_KIND_REPLY) continue;
            uint32_t size = efw_le32(buf + 16);
            if (size < 12 || header + size > got || size > sizeof reply) continue;
            for (uint32_t i = 0; i < size; i++) reply[i] = buf[header + i];
            reply_len = size;
            have_reply = 1;
        }
        if (!have_reply) return 20;
        // the reply's union type, changed to the one the request carries
        uint32_t root_off = efw_le32(reply);
        if (root_off > reply_len - 4) return 20;
        int32_t voff = (int32_t)efw_le32(reply + root_off);
        if (voff <= 0 || (uint32_t)voff > root_off) return 20;
        voff = (int32_t)root_off - voff;
        if ((uint32_t)voff + 8 > reply_len) return 20;
        uint32_t type_off = efw_le16(reply + voff + 4);
        if (!type_off || root_off + type_off >= reply_len) return 20;
        out_str("aoc: the reply is "); out_dec(reply_len);
        out_str(" bytes with union type "); out_dec(reply[root_off + type_off]);
        out_char('\n');
        reply[root_off + type_off] = EFW_FB_INITIALIZE;
        if (!efw_send_frame(EFW_MSG_FLATBUFFER, EFW_FLAG_EXPECT_REPLY, 0, 0, reply, reply_len)) return 20;
        int after = efw_offload_state(hz, 2000);
        out_str("aoc: the offload state after the message is ");
        out_dec(after < 0 ? 99 : (uint32_t)after); out_char('\n');
        if (!efw_bringup(0)) return 20;
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        if (!efw_send_hci(0x01, reset, sizeof reset)) return 20;
        static uint8_t event[256];
        uint32_t got = 0;
        int have = 0, saw_any = 0;
        deadline = read_counter() + 5 * hz;
        while (read_counter() < deadline && !have) {
            if (aoc_ring_peek(aoc_svc_rx, buf, sizeof buf)) saw_any = 1;
            if (efw_recv_hci(event, sizeof event, &got)) have = 1;
            else aoc_delay_us(2000);
        }
        if (!have) {
            if (!saw_any) return 20;
            return (after > 0) ? 22 : 21;
        }
        out_str("aoc: an HCI event of "); out_dec(got); out_str(" bytes\n");
        if (got >= 6 && event[0] == 0x0e && event[3] == 0x03 && event[4] == 0x0c) {
            out_str("aoc: HCI Reset answered with status "); out_dec(event[5]);
            out_char('\n');
            return event[5] ? 23 : 24;
        }
        return 23;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 248
    {
        // The bring-up first - the coprocessor answers the state query only once
        // its hardware interface is enabled and its power is set - and then the
        // stock HAL's second preparation message, built out of that reply: the
        // same FlatBuffer sent back under union type 8.
        //   0-19 the ladder of stage 226
        //   20   no reply came back to build the message from
        //   21   the state stayed 0 and no HCI event came
        //   22   the state left 0 after the message, and no HCI event came
        //   23   an HCI event came back that is not the Command Complete
        //   24   HCI Reset was answered with status 0
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        if (!efw_bringup(0)) return 20;
        uint32_t header = efw_aoc_hdr ? efw_aoc_hdr : 30u;
        uint8_t *buf = efw_scratch;
        uint32_t reply_len = 0;
        int have_reply = 0, saw_frame = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !have_reply) {
            uint32_t got = 0;
            if (!aoc_svc_read(aoc_svc_rx, buf, sizeof efw_scratch, &got)) {
                efw_credit_flush();
                aoc_delay_us(2000);
                continue;
            }
            efw_credit_flush();
            saw_frame = 1;
            if (got < header) continue;
            uint32_t size = efw_le32(buf + 16);
            out_str("aoc: a frame of kind "); out_dec(buf[28]);
            out_str(" with a payload of "); out_dec(size); out_str(" bytes\n");
            if (buf[28] != EFW_KIND_REPLY) continue;
            if (size < 12 || header + size > got) continue;
            reply_len = size;
            have_reply = 1;
        }
        if (!have_reply) return saw_frame ? 25 : 20;
        uint8_t *reply = buf + header;      // the reply's own FlatBuffer
        uint32_t root_off = efw_le32(reply);
        if (root_off > reply_len - 4) return 20;
        int32_t voff = (int32_t)efw_le32(reply + root_off);
        if (voff <= 0 || (uint32_t)voff > root_off) return 20;
        voff = (int32_t)root_off - voff;
        if ((uint32_t)voff + 8 > reply_len) return 20;
        uint32_t type_off = efw_le16(reply + voff + 4);
        if (!type_off || root_off + type_off >= reply_len) return 20;
        out_str("aoc: the reply is "); out_dec(reply_len);
        out_str(" bytes with union type "); out_dec(reply[root_off + type_off]);
        out_char('\n');
        reply[root_off + type_off] = EFW_FB_INITIALIZE;
        if (!efw_send_frame(EFW_MSG_FLATBUFFER, EFW_FLAG_EXPECT_REPLY, 0, 0, reply, reply_len)) return 20;
        int after = efw_offload_state(hz, 3000);
        out_str("aoc: the offload state after the message is ");
        out_dec(after < 0 ? 99 : (uint32_t)after); out_char('\n');
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        if (!efw_send_hci(0x01, reset, sizeof reset)) return 20;
        static uint8_t event[256];
        uint32_t got = 0;
        int have = 0;
        deadline = read_counter() + 5 * hz;
        while (read_counter() < deadline && !have) {
            if (efw_recv_hci(event, sizeof event, &got)) have = 1;
            else aoc_delay_us(2000);
        }
        if (!have) return (after > 0) ? 22 : 21;
        out_str("aoc: an HCI event of "); out_dec(got); out_str(" bytes\n");
        if (got >= 6 && event[0] == 0x0e && event[3] == 0x03 && event[4] == 0x0c) {
            out_str("aoc: HCI Reset answered with status "); out_dec(event[5]);
            out_char('\n');
            return event[5] ? 23 : 24;
        }
        return 23;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 249
    {
        // The bring-up, then the stock HAL's configuration notification with
        // this handset's own values, then HCI Reset.
        //   0-19 the ladder of stage 226
        //   20   nothing came back at all
        //   21   the state stayed 0 and no HCI event came
        //   22   the state left 0 after the notification, and no HCI event came
        //   23   an HCI event came back that is not the Command Complete
        //   24   HCI Reset was answered with status 0
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        if (!efw_bringup(0)) return 20;
        // this handset's own configuration, in the schema's string order
        static const char *const cfg[6] = {
            "/dev/ttySAC18",               // uart_device_port
            "",                            // bqr_event_mask
            "",                            // ldac_quality_mode
            "",                            // lpm_enable_proc_node
            "",                            // lpm_waking_proc_node
            "",                            // lpm_wakelock_ctrl_proc_node
        };
        if (!efw_send_fb_notify(cfg)) return 20;
        int after = efw_offload_state(hz, 3000);
        out_str("aoc: the offload state after the notification is ");
        out_dec(after < 0 ? 99 : (uint32_t)after); out_char('\n');
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        if (!efw_send_hci(0x01, reset, sizeof reset)) return 20;
        static uint8_t event[256];
        uint32_t got = 0;
        int have = 0;
        deadline = read_counter() + 5 * hz;
        while (read_counter() < deadline && !have) {
            if (efw_recv_hci(event, sizeof event, &got)) have = 1;
            else aoc_delay_us(2000);
        }
        if (!have) return (after > 0) ? 22 : 21;
        out_str("aoc: an HCI event of "); out_dec(got); out_str(" bytes\n");
        if (got >= 6 && event[0] == 0x0e && event[3] == 0x03 && event[4] == 0x0c) {
            out_str("aoc: HCI Reset answered with status "); out_dec(event[5]);
            out_char('\n');
            return event[5] ? 23 : 24;
        }
        return 23;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 250
    {
        // Stage 249 moved the offload's state off 0 with the configuration
        // notification. Which state it reached, and whether the serial port can
        // be configured now that the offload is up, then HCI Reset.
        //   0-19 the ladder of stage 226
        //   20   nothing came back at all
        //   21   the state stayed 0 and no HCI event came
        //   22   the state is 1, recoverable, and no HCI event came
        //   23   the state is 2, unrecoverable, and no HCI event came
        //   24   an HCI event came back that is not the Command Complete
        //   25   HCI Reset was answered with status 0
        uint32_t remote = 0;
        int on = mmu_identity_on();
        if (on != 1) return 15;
        int step = trusty_link_open(&remote);
        if (step != 12) return step;
        aoc_load_only = 1;
        int loaded = aoc_gsa_load_and_start();
        if (loaded != 8) return 13;
        static uint8_t cmd[8];
        *(uint32_t *)(cmd + 0) = HWMGR_CMD_STATE_CMD;
        *(uint32_t *)(cmd + 4) = GSA_AOC_START;
        trusty_box_full = 0;
        if (!trusty_put(TIPC_LOCAL_ADDR, remote, cmd, sizeof cmd)) return 14;
        if (!trusty_wait(&trusty_box_full, 5000)) return 14;
        if (trusty_box_len < 12) return 14;
        uint32_t err = *(uint32_t *)(trusty_box + 4);
        uint32_t state = *(uint32_t *)(trusty_box + 8);
        if (err || state != 2) return 14;
        uint64_t cpu[10];
        read_cpu_state(cpu);
        uint64_t hz = cpu[3] ? cpu[3] : 24576000ul;
        uint64_t deadline = read_counter() + 6 * hz;
        uint32_t magic = 0;
        aoc_ctrl = AOC_DRAM_BASE + aoc_ipc_offset;
        int found = 0;
        while (read_counter() < deadline) {
            cache_sync(aoc_ctrl, 64);
            if (!rd32(aoc_ctrl, &magic) && magic == AOC_MAGIC) { found = 1; break; }
        }
        if (!found) return 15;
        cache_sync(aoc_ctrl, 4096);
        if (!aoc_find_service("com.google.chre")) return 16;
        chre_load_nanoapp(0x4761726d, 1, 0x10000, 0);
        cache_sync(aoc_ctrl, 4096);
        aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
        aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
        aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
        if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) return 17;
        efw_ctl_send(0, 0, 0);
        static uint8_t msg[512];
        uint32_t len = 0;
        int paused = 0, synced = 0, sent2 = 0;
        deadline = read_counter() + 8 * hz;
        while (read_counter() < deadline && !synced) {
            if (!aoc_queue_read(aoc_svc_ctl, msg, sizeof msg, &len)) continue;
            if (msg[0] == 1) {
                paused = 1;
                aoc_svc_drain(aoc_svc_rx);
                if (!sent2) {
                    static uint8_t request[EFW_CTL_MSG];
                    for (unsigned i = 0; i < EFW_CTL_MSG; i++) request[i] = 0;
                    request[0] = 2;
                    request[1] = EFW_AP_HDR; request[2] = 0; request[3] = 0; request[4] = 0;
                    request[5] = 1; request[6] = 3; request[7] = 0;
                    aoc_queue_write(aoc_svc_ctl, request, EFW_CTL_MSG);
                    sent2 = 1;
                }
            }
            if (msg[0] == 3) synced = 1;
        }
        if (!paused) return 18;
        if (!synced) return 19;
        if (!efw_bringup(0)) return 20;
        static const char *const cfg[6] = {
            "/dev/ttySAC18", "", "", "", "", ""
        };
        if (!efw_send_fb_notify(cfg)) return 20;
        int after = efw_offload_state(hz, 3000);
        out_str("aoc: the offload state after the notification is ");
        out_dec(after < 0 ? 99 : (uint32_t)after); out_char('\n');
        // ConfigUART silences the coprocessor, before and after the offload is
        // up, so it is left out: stage 243 and this stage both saw nothing come
        // back with it.
        static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
        if (!efw_send_hci(0x01, reset, sizeof reset)) return 20;
        static uint8_t event[256];
        uint32_t got = 0;
        int have = 0;
        deadline = read_counter() + 6 * hz;
        while (read_counter() < deadline && !have) {
            if (efw_recv_hci(event, sizeof event, &got)) have = 1;
            else aoc_delay_us(2000);
        }
        if (have) {
            out_str("aoc: an HCI event of "); out_dec(got); out_str(" bytes\n");
            if (got >= 6 && event[0] == 0x0e && event[3] == 0x03 && event[4] == 0x0c) {
                out_str("aoc: HCI Reset answered with status "); out_dec(event[5]);
                out_char('\n');
                return event[5] ? 24 : 25;
            }
            return 24;
        }
        if (after == 1) return 22;
        if (after == 2) return 23;
        return 21;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 131
    {
        // The same call asking for version 4 instead: with a version below
        // TRUSTY_API_VERSION_MEM_OBJ the driver shares memory with Trusty by
        // encoding the physical address and its attributes in the object id,
        // and no Firmware Framework calls are needed.
        //   0-5  the version Trusty supports
        //   6    the call trapped at this exception level
        //   7    the monitor does not know the call
        //   8    a negative error
        //   9    something else
        uint64_t ret = tokay_smc(SMC_FC_API_VERSION, 4, 0, 0);
        out_str("trusty: asking for version 4 returned "); out_hex(ret); out_char('\n');
        if (ret == SMC_TRAPPED) return 6;
        if (ret == 0xfffffffful) return 7;
        if ((int64_t)ret < 0) return 8;
        if (ret > 5) return 9;
        return (int)ret;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 130
    {
        // Whether the secure monitor answers Trusty's calls at all: the API
        // version call takes the largest version the caller supports and
        // returns the one Trusty supports.
        //   0-5  the version Trusty supports
        //   6    the call trapped at this exception level
        //   7    the monitor does not know the call
        //   8    a negative error
        //   9    something else
        uint64_t ret = tokay_smc(SMC_FC_API_VERSION, TRUSTY_API_VERSION_CURRENT, 0, 0);
        out_str("trusty: the API version call returned "); out_hex(ret); out_char('\n');
        if (ret == SMC_TRAPPED) return 6;
        if (ret == 0xfffffffful) return 7;
        if ((int64_t)ret < 0) return 8;
        if (ret > 5) return 9;
        return (int)ret;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 9
    // The control: the same call path, returning a known value and touching
    // nothing at all.
    return 7;
#endif
#ifdef TOKAY_AOC_EFW_NO_TRANSLATE
    // The control: the same stage without asking the translation unit.
    return 1;
#else
    uint64_t par = stage_translate(AOC_DRAM_BASE);
    out_str("aoc: the reserved DRAM translates to PAR "); out_hex(par); out_char('\n');
    if (par & 1ul) { out_str("aoc: the reserved DRAM is not mapped\n"); return 0; }
    if (TOKAY_AOC_EFW_STAGE < 1) return 4;
#endif

    // The driver opens the coprocessor's memory window before it touches it:
    // aoc_configure_ssmt() writes the bypass value into the non-secure read
    // and write PID registers of every stream id in the ssmt_aoc block. Without
    // it the address translates and the access still faults.
#ifndef TOKAY_AOC_EFW_NO_SSMT
    for (unsigned n = 0; n <= 32; n++) {
        if (n == 31) continue;
        wr32(AOC_SSMT_BASE + 0x4000u + 4u * n, 0x80000000u);
        wr32(AOC_SSMT_BASE + 0x4200u + 4u * n, 0x80000000u);
    }
#endif
#ifdef TOKAY_AOC_EFW_S2MPU
    // The protection unit in front of the window, cleared the way the Wi-Fi
    // probe clears the one in front of its port.
    wr32(AOC_S2MPU_BASE + 0x54u, 0xffu);
#endif
    uint32_t word = 0;
    if (rd32(AOC_DRAM_BASE, &word)) { out_str("aoc: the read faulted\n"); return 1; }
    out_str("aoc: the first word is "); out_hex(word); out_char('\n');
    if (TOKAY_AOC_EFW_STAGE < 2) return 4;

    int found = aoc_find_control();
    if (found != 2) { out_str("aoc: no control block\n"); return found; }
#if TOKAY_AOC_EFW_STAGE == 6
    uint32_t count = 0;
    rd32(aoc_ctrl + AOC_CTRL_SERVICES, &count);
    out_str("aoc: the control block lists "); out_dec(count); out_str(" services\n");
    return (int)(count > 10 ? 10 : count);
#endif
#if TOKAY_AOC_EFW_STAGE == 7
    {
        unsigned bits = 0;
        if (aoc_find_service("control")) bits |= 1u;
        if (aoc_find_service("com.google.chre")) bits |= 2u;
        if (aoc_find_service("chre_bt_offload_ctl")) bits |= 4u;
        if (aoc_find_service("chre_bt_offload_data_tx")) bits |= 8u;
        out_str("aoc: name bits "); out_dec(bits); out_char('\n');
        return (int)bits;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 8
    // The rest of the CHRE side: the host channels the loader could use to ask
    // the coprocessor for the Bluetooth offload.
    {
        unsigned bits = 0;
        if (aoc_find_service("chre_ctl")) bits |= 1u;
        if (aoc_find_service("chre_data_tx")) bits |= 2u;
        if (aoc_find_service("chre_data_rx")) bits |= 4u;
        if (aoc_find_service("com.google.chre.non_wake_up")) bits |= 8u;
        out_str("aoc: chre bits "); out_dec(bits); out_char('\n');
        return (int)bits;
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 12
    {
        uint64_t table = chre_find_container();
        if (!table) { out_str("aoc: no host message in the coprocessor's memory\n"); return 0; }
        uint32_t type = chre_container_union(table);
        out_str("aoc: a container with union type "); out_dec(type); out_char('\n');
        return (int)(type > 10 ? 10 : type);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 13
    {
        uint64_t table = chre_find_container();
        if (!table) return 0;
        if (chre_container_union(table) != CHRE_UNION_LOAD_NANOAPP) return 0;
        uint32_t delta = 0;
        if (rd32(table + 8, &delta)) return 0;
        uint64_t request = table + 8 + delta;
        uint32_t id_low = 0;
        if (rd32(request + 8, &id_low)) return 0;
        out_str("aoc: a load request for "); out_hex(id_low); out_char('\n');
        return (int)(id_low & 0xfu);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 14
    {
        // The vtable of a real request, as a nibble: the slots weighted by their
        // position. The loader's own message has to produce the same nibble.
        uint64_t table = chre_find_container();
        if (!table) return 0;
        if (chre_container_union(table) != CHRE_UNION_LOAD_NANOAPP) return 0;
        uint32_t delta = 0;
        if (rd32(table + 8, &delta)) return 0;
        uint64_t request = table + 8 + delta;
        uint32_t soffset = 0;
        if (rd32(request, &soffset)) return 0;
        uint64_t vtable = request - soffset;
        uint32_t sum = 0;
        for (unsigned i = 0; i < 10; i++) {
            uint32_t slot = 0;
            if (rd32(vtable + 4 + (i / 2) * 4, &slot)) return 0;
            uint32_t half = (i & 1) ? (slot >> 16) : (slot & 0xffffu);
            sum += half * (i + 1);
        }
        out_str("aoc: a request vtable hash "); out_dec(sum & 0xfu); out_char('\n');
        return (int)(sum & 0xfu);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 15
    {
        // The same for the loader's own message, built the way stage 11 builds
        // it: the two nibbles have to agree.
        static struct fb_buf mine;
        static const uint8_t chunk[4] = { 1, 2, 3, 4 };
        chre_build_load(&mine, chunk, sizeof chunk, 1, 4, 0x476f6f676c001013ull,
                        0x0007000eu, 0x00070d01u, 1u, 0);
        // The request table is the union's target.
        uint32_t box = (uint32_t)mine.data[0] | ((uint32_t)mine.data[1] << 8) |
                       ((uint32_t)mine.data[2] << 16) | ((uint32_t)mine.data[3] << 24);
        uint32_t delta = 0;
        for (unsigned i = 0; i < 4; i++) delta |= (uint32_t)mine.data[box + 8 + i] << (8 * i);
        uint32_t req = box + 8 + delta;
        uint32_t soffset = 0;
        for (unsigned i = 0; i < 4; i++) soffset |= (uint32_t)mine.data[req + i] << (8 * i);
        uint32_t vt = req - soffset;
        uint32_t sum = 0;
        for (unsigned i = 0; i < 10; i++) {
            uint32_t slot = (uint32_t)mine.data[vt + 4 + i * 2] |
                            ((uint32_t)mine.data[vt + 5 + i * 2] << 8);
            sum += slot * (i + 1);
        }
        out_str("aoc: my vtable hash "); out_dec(sum & 0xfu); out_char('\n');
        return (int)(sum & 0xfu);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 16
    {
        // A hash of a real request's four scalar fields, as a nibble.
        uint64_t table = chre_find_container();
        if (!table) return 0;
        if (chre_container_union(table) != CHRE_UNION_LOAD_NANOAPP) return 0;
        uint32_t delta = 0;
        if (rd32(table + 8, &delta)) return 0;
        uint64_t request = table + 8 + delta;
        uint32_t id_lo = 0, id_hi = 0, version = 0, api = 0, flags = 0;
        if (rd32(request + 8, &id_lo) || rd32(request + 12, &id_hi) ||
            rd32(request + 16, &version) || rd32(request + 20, &api) ||
            rd32(request + 36, &flags)) return 0;
        uint32_t sum = id_lo + id_hi + version + api + flags;
        out_str("aoc: a real request's fields hash "); out_dec(sum & 0xfu);
        out_str(" id "); out_hex(((uint64_t)id_hi << 32) | id_lo);
        out_str(" version "); out_hex(version);
        out_str(" api "); out_hex(api);
        out_str(" flags "); out_hex(flags); out_char('\n');
        return (int)(sum & 0xfu);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 17
    {
        // The same hash over the values the loader sends.
        uint32_t id_lo = 0x6c001013u, id_hi = 0x476f6f67u, version = 0x0007000eu,
                 api = 0x00070d01u, flags = 1u;
        uint32_t sum = id_lo + id_hi + version + api + flags;
        out_str("aoc: my fields hash "); out_dec(sum & 0xfu); out_char('\n');
        return (int)(sum & 0xfu);
    }
#endif
#if TOKAY_AOC_EFW_STAGE >= 18 && TOKAY_AOC_EFW_STAGE <= 20
    {
        // One nibble of a real request's version, target API or flags.
        uint64_t table = chre_find_container();
        if (!table) return 0;
        if (chre_container_union(table) != CHRE_UNION_LOAD_NANOAPP) return 0;
        uint32_t delta = 0;
        if (rd32(table + 8, &delta)) return 0;
        uint64_t request = table + 8 + delta;
        uint32_t value = 0;
        unsigned shift = 0;
        if (TOKAY_AOC_EFW_STAGE == 18) { if (rd32(request + 16, &value)) return 0; shift = 0; }
        else if (TOKAY_AOC_EFW_STAGE == 19) { if (rd32(request + 20, &value)) return 0; shift = 0; }
        else { if (rd32(request + 36, &value)) return 0; shift = 0; }
        out_str("aoc: a real request's field "); out_dec(TOKAY_AOC_EFW_STAGE - 18);
        out_str(" is "); out_hex(value); out_char('\n');
        return (int)((value >> shift) & 0xfu);
    }
#endif
#if TOKAY_AOC_EFW_STAGE >= 21 && TOKAY_AOC_EFW_STAGE <= 23
    {
        // Which of a real request's vtable slots differ from the loader's
        // layout: four slots per trial, one bit each, lowest slot in bit 0.
        static const uint16_t mine[10] = { 4, 8, 16, 20, 24, 28, 32, 0, 36, 40 };
        uint64_t table = chre_find_container();
        if (!table) return 0;
        if (chre_container_union(table) != CHRE_UNION_LOAD_NANOAPP) return 0;
        uint32_t delta = 0;
        if (rd32(table + 8, &delta)) return 0;
        uint64_t request = table + 8 + delta;
        uint32_t soffset = 0;
        if (rd32(request, &soffset)) return 0;
        uint64_t vtable = request - soffset;
        unsigned first = (TOKAY_AOC_EFW_STAGE - 21) * 4;
        unsigned bits = 0;
        for (unsigned i = 0; i < 4 && first + i < 10; i++) {
            uint32_t word = 0;
            if (rd32(vtable + 4 + ((first + i) / 2) * 4, &word)) return 0;
            uint32_t slot = ((first + i) & 1) ? (word >> 16) : (word & 0xffffu);
            out_str(" slot "); out_dec(first + i); out_char('='); out_dec(slot);
            if (slot != mine[first + i]) bits |= 1u << i;
        }
        out_str(" differ "); out_dec(bits); out_char('\n');
        return (int)bits;
    }
#endif
#if TOKAY_AOC_EFW_STAGE >= 24 && TOKAY_AOC_EFW_STAGE <= 33
    {
        // One vtable slot of a real request, as its offset over four less one,
        // which keeps the value inside the hold a trial can carry.
        uint64_t table = chre_find_container();
        if (!table) return 0;
        if (chre_container_union(table) != CHRE_UNION_LOAD_NANOAPP) return 0;
        uint32_t delta = 0;
        if (rd32(table + 8, &delta)) return 0;
        uint64_t request = table + 8 + delta;
        uint32_t soffset = 0;
        if (rd32(request, &soffset)) return 0;
        uint64_t vtable = request - soffset;
        unsigned index = TOKAY_AOC_EFW_STAGE - 24;
        uint32_t word = 0;
        if (rd32(vtable + 4 + (index / 2) * 4, &word)) return 0;
        uint32_t slot = (index & 1) ? (word >> 16) : (word & 0xffffu);
        out_str("aoc: a real request's slot "); out_dec(index);
        out_str(" is at "); out_dec(slot); out_char('\n');
        return (int)(slot / 4 - 1);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 34
    {
        // How many slots the real request's vtable carries, and its table size,
        // as one value: the slot count.
        uint64_t table = chre_find_container();
        if (!table) return 0;
        if (chre_container_union(table) != CHRE_UNION_LOAD_NANOAPP) return 0;
        uint32_t delta = 0;
        if (rd32(table + 8, &delta)) return 0;
        uint64_t request = table + 8 + delta;
        uint32_t soffset = 0;
        if (rd32(request, &soffset)) return 0;
        uint64_t vtable = request - soffset;
        uint32_t head = 0;
        if (rd32(vtable, &head)) return 0;
        uint32_t vtable_size = head & 0xffffu, table_size = (head >> 16) & 0xffffu;
        out_str("aoc: a real vtable of "); out_dec(vtable_size);
        out_str(" bytes, table "); out_dec(table_size); out_char('\n');
        return (int)((vtable_size - 4) / 2 > 10 ? 10 : (vtable_size - 4) / 2);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 35
    {
        // The union value of the first container whose message has a large
        // table: the load request is the one with ten fields, and the union
        // value the AOSP schema gives it is not the one this coprocessor uses.
        for (uint64_t off = 0; off + 64 <= AOC_DRAM_SIZE; off += 4) {
            uint32_t head = 0, slots = 0;
#ifdef TOKAY_AOC_EFW_FAST_SCAN
            const volatile uint32_t *words = (const volatile uint32_t *)(uintptr_t)AOC_DRAM_BASE;
            head = words[off / 4];
            slots = words[off / 4 + 1];
#else
            if (rd32(AOC_DRAM_BASE + off, &head) || rd32(AOC_DRAM_BASE + off + 4, &slots)) continue;
#endif
            if ((head & 0xffffu) != 10u) continue;
            if (((head >> 16) & 0xffffu) != 14u && ((head >> 16) & 0xffffu) != 16u) continue;
            if (slots != 0x00080004u) continue;
            uint64_t table = AOC_DRAM_BASE + off + 12;
            uint32_t soffset = 0;
            if (rd32(table, &soffset) || soffset != 12) continue;
            uint32_t type = chre_container_union(table);
            uint32_t delta = 0;
            if (rd32(table + 8, &delta)) continue;
            uint64_t request = table + 8 + delta;
            uint32_t request_soffset = 0, request_head = 0;
            if (rd32(request, &request_soffset)) continue;
            if (rd32(request - request_soffset, &request_head)) continue;
            uint32_t vtable_size = request_head & 0xffffu;
            out_str("aoc: union "); out_dec(type);
            out_str(" has a table of "); out_dec((vtable_size - 4) / 2);
            out_str(" slots\n");
            if ((vtable_size - 4) / 2 >= 8) return (int)(type > 10 ? 10 : type);
        }
        return 0;
    }
#endif
#if TOKAY_AOC_EFW_STAGE >= 40 && TOKAY_AOC_EFW_STAGE <= 49
    {
        // One vtable slot of the large request, as its offset over four less
        // one, which keeps the value inside the hold a trial can carry.
        uint64_t request = chre_find_large_request();
        if (!request) return 0;
        uint32_t soffset = 0;
        if (rd32(request, &soffset)) return 0;
        uint64_t vtable = request - soffset;
        unsigned index = TOKAY_AOC_EFW_STAGE - 40;
        uint32_t word = 0;
        if (rd32(vtable + 4 + (index / 2) * 4, &word)) return 0;
        uint32_t slot = (index & 1) ? (word >> 16) : (word & 0xffffu);
        out_str("aoc: the large request's slot "); out_dec(index);
        out_str(" is at "); out_dec(slot); out_char('\n');
        return (int)(slot / 4 - 1);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 50
    {
        uint32_t type = 0;
        uint64_t table = chre_ring_container(&type, 0);
        if (!table) {
            out_str("aoc: the CHRE host ring holds no container\n");
            return (int)type;      // 0 no service, 1 empty ring, 2 no container
        }
        out_str("aoc: a container in the ring with union type "); out_dec(type); out_char('\n');
        return (int)(type > 10 ? 10 : type);
    }
#endif
#if TOKAY_AOC_EFW_STAGE >= 51 && TOKAY_AOC_EFW_STAGE <= 60
    {
        // One vtable slot of the request in the ring, as its offset over four
        // less one.
        uint32_t type = 0;
        uint64_t table = chre_ring_container(&type, 0);
        if (!table) return 0;
        uint32_t delta = 0;
        if (rd32(table + 8, &delta) || delta < 8 || delta > 512) return 0;
        uint64_t request = table + 8 + delta;
        uint32_t soffset = 0;
        if (rd32(request, &soffset)) return 0;
        uint64_t vtable = request - soffset;
        unsigned index = TOKAY_AOC_EFW_STAGE - 51;
        uint32_t word = 0;
        if (rd32(vtable + 4 + (index / 2) * 4, &word)) return 0;
        uint32_t slot = (index & 1) ? (word >> 16) : (word & 0xffffu);
        out_str("aoc: the ring request's slot "); out_dec(index);
        out_str(" is at "); out_dec(slot); out_char('\n');
        return (int)(slot / 4 - 1);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 62
    {
        // The union value of the first message in the ring whose table carries
        // eight or more fields: the load request.
        uint32_t type = 0;
        uint64_t table = chre_ring_container(&type, 1);
        if (!table) { out_str("aoc: no wide message in the CHRE host ring\n"); return 0; }
        out_str("aoc: a wide message in the ring with union type "); out_dec(type); out_char('\n');
        return (int)(type > 10 ? 10 : type);
    }
#endif
#if TOKAY_AOC_EFW_STAGE >= 63 && TOKAY_AOC_EFW_STAGE <= 72
    {
        // One vtable slot of the wide message in the ring, as its offset over
        // four less one.
        uint32_t type = 0;
        uint64_t table = chre_ring_container(&type, 1);
        if (!table) return 0;
        uint32_t delta = 0;
        if (rd32(table + 8, &delta) || delta < 8 || delta > 512) return 0;
        uint64_t request = table + 8 + delta;
        uint32_t soffset = 0;
        if (rd32(request, &soffset)) return 0;
        uint64_t vtable = request - soffset;
        unsigned index = TOKAY_AOC_EFW_STAGE - 63;
        uint32_t word = 0;
        if (rd32(vtable + 4 + (index / 2) * 4, &word)) return 0;
        uint32_t slot = (index & 1) ? (word >> 16) : (word & 0xffffu);
        out_str("aoc: the wide message's slot "); out_dec(index);
        out_str(" is at "); out_dec(slot); out_char('\n');
        return (int)(slot / 4 - 1);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 73
    {
        // The wide message's vtable size and table size, and the first word
        // after the vtable: enough to tell whether the table the loader derives
        // is the message's own.
        uint32_t type = 0;
        uint64_t table = chre_ring_container(&type, 1);
        if (!table) return 0;
        uint32_t delta = 0;
        if (rd32(table + 8, &delta) || delta < 8 || delta > 512) return 0;
        uint64_t request = table + 8 + delta;
        uint32_t soffset = 0, head = 0;
        if (rd32(request, &soffset)) return 0;
        if (rd32(request - soffset, &head)) return 0;
        out_str("aoc: the wide message's table is at "); out_hex(request);
        out_str(" soffset "); out_dec(soffset);
        out_str(" vtable size "); out_dec(head & 0xffffu);
        out_str(" table size "); out_dec((head >> 16) & 0xffffu); out_char('\n');
        return (int)(((head & 0xffffu) - 4) / 2 > 10 ? 10 : ((head & 0xffffu) - 4) / 2);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 74
    {
        // Where the wide message's vtable really is: the loader's derivation
        // (the table's own soffset) is not it. Scan back from the table for a
        // vtable header of eighteen bytes whose slots rise and stay inside the
        // table, and report how far back it sits, in words.
        uint32_t type = 0;
        uint64_t table = chre_ring_container(&type, 1);
        if (!table) return 0;
        uint32_t delta = 0;
        if (rd32(table + 8, &delta) || delta < 8 || delta > 512) return 0;
        uint64_t request = table + 8 + delta;
        for (unsigned back = 1; back <= 16; back++) {
            uint64_t vtable = request - 4 * back;
            uint32_t head = 0;
            if (rd32(vtable, &head)) continue;
            uint32_t vtable_size = head & 0xffffu, table_size = (head >> 16) & 0xffffu;
            if (vtable_size != 18 || table_size < 8 || table_size > 96) continue;
            uint32_t previous = 0;
            int sane = 1;
            for (unsigned i = 0; i < 7 && sane; i++) {
                uint32_t word = 0;
                if (rd32(vtable + 4 + (i / 2) * 4, &word)) { sane = 0; break; }
                uint32_t slot = (i & 1) ? (word >> 16) : (word & 0xffffu);
                if (slot >= table_size) sane = 0;
                else if (slot && slot < previous) sane = 0;
                else if (slot) previous = slot;
            }
            if (sane) {
                out_str("aoc: the wide message's vtable is "); out_dec(back);
                out_str(" words back\n");
                return (int)back;
            }
        }
        out_str("aoc: no vtable of seven slots behind the table\n");
        return 0;
    }
#endif
#if TOKAY_AOC_EFW_STAGE >= 80 && TOKAY_AOC_EFW_STAGE <= 83
    {
        // The wide message's container, word by word: its soffset, the union
        // type byte, the union offset and the host address. Everything the
        // loader derives from them has been wrong, so they are read directly.
        uint32_t type = 0;
        uint64_t table = chre_ring_container(&type, 1);
        if (!table) return 0;
        unsigned index = TOKAY_AOC_EFW_STAGE - 80;
        uint32_t word = 0;
        if (rd32(table + 4 * index, &word)) return 0;
        out_str("aoc: the container's word "); out_dec(index);
        out_str(" is "); out_hex(word); out_char('\n');
#ifdef TOKAY_AOC_EFW_CAL
        // The same work, reported as a known value: the difference between what
        // the trial decodes and this constant is the channel's offset for this
        // build, which a report that walks the ring adds to every reading.
        return TOKAY_AOC_EFW_CAL;
#else
        if (index == 1) return (int)(word & 0xfu);            // the union type
        return (int)(word / 4 > 15 ? 15 : word / 4);          // an offset or a small value
#endif
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 90
    {
        // Where the control block sits, in megabytes into the region, so later
        // builds can go straight to it.
        int found = aoc_find_control();
        if (found != 2) return 0;
        uint64_t mb = (aoc_ctrl - AOC_DRAM_BASE) >> 20;
        out_str("aoc: the control block is "); out_dec(mb); out_str(" MiB in\n");
        return (int)(mb > 15 ? 15 : mb);
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 91 || TOKAY_AOC_EFW_STAGE == 92
    {
        // Find the control block with a report that fits its hold: one chunk of
        // the region per trial, eight megabytes at a time. Stage 91 says whether
        // the chunk holds it; stage 92 says where in the chunk, in units of
        // 512 KiB.
        const uint64_t chunk = 8ul << 20;
#ifdef TOKAY_AOC_EFW_CHUNK
        const uint64_t start = (uint64_t)TOKAY_AOC_EFW_CHUNK * chunk;
#else
        const uint64_t start = 0;
#endif
        const volatile uint32_t *words = (const volatile uint32_t *)(uintptr_t)(AOC_DRAM_BASE + start);
        uint64_t found = 0;
        for (uint64_t off = 0; off + 0x8c <= chunk; off += 4) {
            if (words[off / 4] != AOC_MAGIC) continue;
            uint32_t services = 0, ssize = 0, soff = 0;
            if (rd32(AOC_DRAM_BASE + start + off + AOC_CTRL_SERVICES, &services) ||
                rd32(AOC_DRAM_BASE + start + off + AOC_CTRL_SERVICE_SIZE, &ssize) ||
                rd32(AOC_DRAM_BASE + start + off + AOC_CTRL_SERVICES_OFFSET, &soff)) continue;
            if (!services || services > 512 || ssize < AOC_SVC_REGIONS + 2 * AOC_REGION_SIZE) continue;
            if (soff + (uint64_t)services * ssize > AOC_DRAM_SIZE) continue;
            // The magic alone is common in the coprocessor's memory: a control
            // block is only one whose table names a service the coprocessor
            // always has.
            aoc_ctrl = AOC_DRAM_BASE + start + off;
            if (!aoc_find_service("control")) continue;
            found = start + off;
            break;
        }
        out_str("aoc: chunk at +"); out_hex(start);
        out_str(found ? " holds the control block\n" : " holds nothing\n");
#if TOKAY_AOC_EFW_STAGE == 91
        return found ? 1 : 0;
#else
        if (!found) return 0;
        uint64_t within = (found - start) >> 19;   // 512 KiB units
        return (int)(within > 15 ? 15 : within);
#endif
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 93 || TOKAY_AOC_EFW_STAGE == 94
    {
        // The chunk's fullest control block: whether its table holds the CHRE
        // host service, and how many services it lists. Several blocks sit in
        // the region, and only the live one has the coprocessor's services.
        const uint64_t chunk = 8ul << 20;
#ifdef TOKAY_AOC_EFW_CHUNK
        const uint64_t start = (uint64_t)TOKAY_AOC_EFW_CHUNK * chunk;
#else
        const uint64_t start = 0;
#endif
        const volatile uint32_t *words = (const volatile uint32_t *)(uintptr_t)(AOC_DRAM_BASE + start);
        uint64_t best = 0;
        uint32_t best_services = 0;
        int has_chre_any = 0;
        unsigned checked = 0;
        for (uint64_t off = 0; off + 0x8c <= chunk; off += 4) {
            if (words[off / 4] != AOC_MAGIC) continue;
            uint32_t services = 0, ssize = 0, soff = 0;
            if (rd32(AOC_DRAM_BASE + start + off + AOC_CTRL_SERVICES, &services) ||
                rd32(AOC_DRAM_BASE + start + off + AOC_CTRL_SERVICE_SIZE, &ssize) ||
                rd32(AOC_DRAM_BASE + start + off + AOC_CTRL_SERVICES_OFFSET, &soff)) continue;
            if (!services || services > 512 || ssize < AOC_SVC_REGIONS + 2 * AOC_REGION_SIZE) continue;
            if (soff + (uint64_t)services * ssize > AOC_DRAM_SIZE) continue;
            aoc_ctrl = AOC_DRAM_BASE + start + off;
            if (!aoc_find_service("control")) continue;
            if (services > best_services) { best_services = services; best = start + off; }
            // Not only the fullest: a stale block can list more services than
            // the live one, so every block in the chunk is asked for the CHRE
            // host service.
            if (aoc_find_service("com.google.chre")) has_chre_any = 1;
            if (++checked >= 16) break;
        }
        if (!best) { out_str("aoc: no control block in this chunk\n"); return 0; }
        aoc_ctrl = AOC_DRAM_BASE + best;
        int has_chre = has_chre_any;
        out_str("aoc: the fullest block lists "); out_dec(best_services);
        out_str(" services, CHRE host "); out_dec(has_chre); out_char('\n');
#if TOKAY_AOC_EFW_STAGE == 93
        return has_chre ? 2 : 1;
#else
        return (int)(best_services / 10 > 10 ? 10 : best_services / 10);
#endif
    }
#endif
#if TOKAY_AOC_EFW_STAGE == 11
    return chre_load_nanoapp(0x476f6f676c001013ull, 0x0007000eu, 0x00070d01u, 1u);
#endif
#if TOKAY_AOC_EFW_STAGE == 10
    // How many services the block lists, coarsely: 9 means ninety or more, which
    // is the table a running coprocessor has.
    {
        uint32_t count = 0;
        rd32(aoc_ctrl + AOC_CTRL_SERVICES, &count);
        out_str("aoc: the control block lists "); out_dec(count); out_str(" services\n");
        return (int)(count >= 90 ? 9 : count / 10);
    }
#endif
    aoc_svc_ctl = aoc_find_service("chre_bt_offload_ctl");
    aoc_svc_tx = aoc_find_service("chre_bt_offload_data_tx");
    aoc_svc_rx = aoc_find_service("chre_bt_offload_data_rx");
    if (!aoc_svc_ctl || !aoc_svc_tx || !aoc_svc_rx) {
        out_str("aoc: the offload services are not in the table\n");
        return 3;
    }
    out_str("aoc: the three offload services are in the table\n");
    if (TOKAY_AOC_EFW_STAGE < 3) return 4;

    int ready = efw_handshake();
    if (ready != 2) return ready ? 6 : 5;
    if (TOKAY_AOC_EFW_STAGE < 4) return 7;

    static const uint8_t reset[] = { 0x03, 0x0c, 0x00 };
    if (!efw_send_hci(0x01, reset, sizeof reset)) return 7;
    uint8_t params[32];
    uint32_t plen = 0;
    int status = efw_call(0x0c03, params, sizeof params, &plen);
    if (status != 0) return 7;
    out_str("aoc: the controller answered through the coprocessor\n");
    return 8;
}
