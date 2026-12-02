// Native code execution: see nce.h.
#include "nce.h"

#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <utility>

#include "platform.h"

#if !defined(__aarch64__)
#error "NX_NCE runs the game's AArch64 code natively: AArch64 hosts only"
#endif

namespace nx {
void hle_invoke(CPU& c, size_t index);  // loader.cpp: the HLE function of thunk `index`
}

namespace nx::nce {

namespace {

// The thread's block. TPIDR_EL0 points at `slots` while guest code runs; the fields the stubs use sit at fixed
// offsets from there (the asm below has them as TP_*).
struct Block {
    uint64_t below[2];   // host tp-16, tp-8: bionic's TLS slots -2 and -1
    uint64_t slots[32];  // host tp+0..: slots 0..8 copied, the rest zero
    uint64_t magic;      // tp+0x100
    uint64_t host_tp;    // tp+0x108  the host's TPIDR_EL0
    uint64_t guest_tpidr;
    uint64_t guest_tpidrro;
    CPU* ctx;            // tp+0x120  the guest registers while the runtime runs
    uint64_t host_sp;    // tp+0x128  host stack for the runtime's code (the frame of the latest nce_enter)
    uint64_t host_x18;
    uint64_t target;     // tp+0x138  where nce_enter starts
    uint64_t x16, x17;   // tp+0x140  an svc's x16/x17, for its resume stub
    uint64_t dispatch;   // tp+0x150  nce_dispatch
    uint64_t host_fpcr;
};
#define NCE_TP(f) (offsetof(Block, f) - offsetof(Block, slots))
static_assert(NCE_TP(magic) == 0x100 && NCE_TP(host_tp) == 0x108 && NCE_TP(guest_tpidr) == 0x110 &&
              NCE_TP(guest_tpidrro) == 0x118 && NCE_TP(ctx) == 0x120 && NCE_TP(host_sp) == 0x128 &&
              NCE_TP(host_x18) == 0x130 && NCE_TP(target) == 0x138 && NCE_TP(x16) == 0x140 &&
              NCE_TP(x17) == 0x148 && NCE_TP(dispatch) == 0x150 && NCE_TP(host_fpcr) == 0x158);
static_assert(offsetof(CPU, x) == 0 && offsetof(CPU, v) == 256 && offsetof(CPU, nf) == 768 &&
              offsetof(CPU, zf) == 769 && offsetof(CPU, cf) == 770 && offsetof(CPU, vf) == 771 &&
              offsetof(CPU, fpcr) == 776 && offsetof(CPU, fpsr) == 784 && offsetof(CPU, tpidr) == 792 &&
              offsetof(CPU, tpidrro) == 800);

constexpr uint64_t kMagic = 0x314B4C425F45434Eull;  // "NCE_BLK1"
constexpr uint64_t kThunkExtra = 0x10000;  // after the thunk stubs: their copy of the common code
constexpr uint64_t kRegionSize = 0x40000;  // stubs next to each module

}  // namespace

}  // namespace nx::nce

// ---- the transitions ------------------------------------------------------------------------------------------
// nce_region_start..nce_region_end is copied next to every module and after the thunk stubs (a B reaches +-128 MiB):
//   nce_common  every stub branches here with [sp] = the guest's x16, x17 (pushed), w16 = what to run (bit 31: svc
//               site index, bit 30: hook index, else thunk index) and x17 = the svc's resume stub. Saves the guest
//               registers into the thread's CPU, runs nce_dispatch on the host stack and returns into the guest: an
//               HLE function or hook returns to the x30 it was called with, an svc resumes at its stub (which reloads
//               x16/x17 from the block and branches back after the svc).
//   nce_return  the x30 of every guest call made by nce_enter: saves the guest registers and returns from nce_enter.
// nce_enter(tp) itself is ordinary host code: it saves the host's callee-saved registers on the host stack, makes
// that frame the host stack for nested runtime calls and starts the guest at TP_TARGET with the CPU's registers.
// Register use on the host side: x19 = block (tp), x20 = CPU, x21 = code, x22 = resume stub, x23 = the guest's x30
// on entry, x24 = the host stack (all callee-saved in the host ABI, so they survive nce_dispatch, even across a
// host fiber switch).
__asm__(R"(
.text
.equ TP_HOST_TP, 0x108
.equ TP_GUEST_TPIDR, 0x110
.equ TP_GUEST_TPIDRRO, 0x118
.equ TP_CTX, 0x120
.equ TP_HOST_SP, 0x128
.equ TP_HOST_X18, 0x130
.equ TP_TARGET, 0x138
.equ TP_X16, 0x140
.equ TP_DISPATCH, 0x150
.equ TP_HOST_FPCR, 0x158

// Guest x2..x15 and x18..x30 into the CPU at \b.
.macro NCE_SAVE_GPRS b
    stp x2, x3, [\b, #16]
    stp x4, x5, [\b, #32]
    stp x6, x7, [\b, #48]
    stp x8, x9, [\b, #64]
    stp x10, x11, [\b, #80]
    stp x12, x13, [\b, #96]
    stp x14, x15, [\b, #112]
    stp x18, x19, [\b, #144]
    stp x20, x21, [\b, #160]
    stp x22, x23, [\b, #176]
    stp x24, x25, [\b, #192]
    stp x26, x27, [\b, #208]
    stp x28, x29, [\b, #224]
    str x30, [\b, #240]
.endm

// x19 = block, x20 = CPU: the guest's vector registers, flags, FPCR/FPSR and TLS registers into the CPU, then the
// host's FPCR, TPIDR_EL0 and x18.
.macro NCE_SAVE_REST
    add x2, x20, #256
    stp q0, q1, [x2, #0]
    stp q2, q3, [x2, #32]
    stp q4, q5, [x2, #64]
    stp q6, q7, [x2, #96]
    stp q8, q9, [x2, #128]
    stp q10, q11, [x2, #160]
    stp q12, q13, [x2, #192]
    stp q14, q15, [x2, #224]
    stp q16, q17, [x2, #256]
    stp q18, q19, [x2, #288]
    stp q20, q21, [x2, #320]
    stp q22, q23, [x2, #352]
    stp q24, q25, [x2, #384]
    stp q26, q27, [x2, #416]
    stp q28, q29, [x2, #448]
    stp q30, q31, [x2, #480]
    mrs x3, nzcv
    ubfx w4, w3, #31, #1
    strb w4, [x20, #768]
    ubfx w4, w3, #30, #1
    strb w4, [x20, #769]
    ubfx w4, w3, #29, #1
    strb w4, [x20, #770]
    ubfx w4, w3, #28, #1
    strb w4, [x20, #771]
    mrs x4, fpsr
    str x4, [x20, #784]
    mrs x3, fpcr
    str x3, [x20, #776]
    ldr x4, [x19, #TP_GUEST_TPIDR]
    str x4, [x20, #792]
    ldr x4, [x19, #TP_GUEST_TPIDRRO]
    str x4, [x20, #800]
    ldr x4, [x19, #TP_HOST_FPCR]
    cmp x3, x4
    b.eq 1f
    msr fpcr, x4
1:
    ldr x4, [x19, #TP_HOST_TP]
    msr tpidr_el0, x4
    ldr x18, [x19, #TP_HOST_X18]
.endm

// x19 = block, x20 = CPU: back to the guest's TLS registers, FPCR/FPSR, flags, vector registers and stack.
.macro NCE_LOAD_REST
    ldr x3, [x20, #792]
    str x3, [x19, #TP_GUEST_TPIDR]
    ldr x3, [x20, #800]
    str x3, [x19, #TP_GUEST_TPIDRRO]
    mrs x3, fpcr
    ldr x4, [x20, #776]
    cmp x3, x4
    b.eq 1f
    msr fpcr, x4
1:
    ldr x4, [x20, #784]
    msr fpsr, x4
    ldrb w3, [x20, #768]
    ldrb w4, [x20, #769]
    orr w3, w4, w3, lsl #1
    ldrb w4, [x20, #770]
    orr w3, w4, w3, lsl #1
    ldrb w4, [x20, #771]
    orr w3, w4, w3, lsl #1
    lsl w3, w3, #28
    msr nzcv, x3
    add x2, x20, #256
    ldp q0, q1, [x2, #0]
    ldp q2, q3, [x2, #32]
    ldp q4, q5, [x2, #64]
    ldp q6, q7, [x2, #96]
    ldp q8, q9, [x2, #128]
    ldp q10, q11, [x2, #160]
    ldp q12, q13, [x2, #192]
    ldp q14, q15, [x2, #224]
    ldp q16, q17, [x2, #256]
    ldp q18, q19, [x2, #288]
    ldp q20, q21, [x2, #320]
    ldp q22, q23, [x2, #352]
    ldp q24, q25, [x2, #384]
    ldp q26, q27, [x2, #416]
    ldp q28, q29, [x2, #448]
    ldp q30, q31, [x2, #480]
    msr tpidr_el0, x19
    ldr x2, [x20, #248]
    mov sp, x2
.endm

// The guest's general registers from the CPU at x20 (x20 itself last); x16/x17 only with \with16.
.macro NCE_LOAD_GPRS with16
    ldp x0, x1, [x20, #0]
    ldp x2, x3, [x20, #16]
    ldp x4, x5, [x20, #32]
    ldp x6, x7, [x20, #48]
    ldp x8, x9, [x20, #64]
    ldp x10, x11, [x20, #80]
    ldp x12, x13, [x20, #96]
    ldp x14, x15, [x20, #112]
.if \with16
    ldp x16, x17, [x20, #128]
.endif
    ldr x18, [x20, #144]
    ldp x21, x22, [x20, #168]
    ldp x23, x24, [x20, #184]
    ldp x25, x26, [x20, #200]
    ldp x27, x28, [x20, #216]
    ldp x29, x30, [x20, #232]
    ldp x19, x20, [x20, #152]
.endm

.p2align 4
.globl nce_region_start
.hidden nce_region_start
nce_region_start:

.globl nce_common
.hidden nce_common
nce_common:
    stp x0, x1, [sp, #-16]!
    mrs x0, tpidr_el0
    ldr x1, [x0, #TP_CTX]
    NCE_SAVE_GPRS x1
    ldp x2, x3, [sp], #16
    stp x2, x3, [x1, #0]
    ldp x2, x3, [sp], #16
    stp x2, x3, [x1, #128]
    mov x2, sp
    str x2, [x1, #248]
    mov x19, x0
    mov x20, x1
    mov w21, w16
    mov x22, x17
    ldr x23, [x20, #240]
    NCE_SAVE_REST
    ldr x24, [x19, #TP_HOST_SP]
    mov sp, x24
    mov x0, x19
    mov w1, w21
    ldr x9, [x19, #TP_DISPATCH]
    blr x9
    str x24, [x19, #TP_HOST_SP]
    NCE_LOAD_REST
    tbnz w21, #31, 2f
    str x23, [x20, #240]
    NCE_LOAD_GPRS 1
    ret
2:
    ldp x2, x3, [x20, #128]
    stp x2, x3, [x19, #TP_X16]
    mov x17, x22
    NCE_LOAD_GPRS 0
    br x17

.p2align 4
.globl nce_return
.hidden nce_return
nce_return:
    stp x0, x1, [sp, #-16]!
    mrs x0, tpidr_el0
    ldr x1, [x0, #TP_CTX]
    NCE_SAVE_GPRS x1
    stp x16, x17, [x1, #128]
    ldp x2, x3, [sp], #16
    stp x2, x3, [x1, #0]
    mov x2, sp
    str x2, [x1, #248]
    mov x19, x0
    mov x20, x1
    NCE_SAVE_REST
    ldr x2, [x19, #TP_HOST_SP]
    mov sp, x2
    ldr x3, [sp, #0xa0]
    str x3, [x19, #TP_HOST_SP]
    ldp x19, x20, [sp, #0x00]
    ldp x21, x22, [sp, #0x10]
    ldp x23, x24, [sp, #0x20]
    ldp x25, x26, [sp, #0x30]
    ldp x27, x28, [sp, #0x40]
    ldp x29, x30, [sp, #0x50]
    ldp d8, d9, [sp, #0x60]
    ldp d10, d11, [sp, #0x70]
    ldp d12, d13, [sp, #0x80]
    ldp d14, d15, [sp, #0x90]
    add sp, sp, #0xb0
    ret

.p2align 4
.globl nce_region_end
.hidden nce_region_end
nce_region_end:

.p2align 4
.globl nce_enter
.hidden nce_enter
nce_enter:
    hint #34
    sub sp, sp, #0xb0
    stp x19, x20, [sp, #0x00]
    stp x21, x22, [sp, #0x10]
    stp x23, x24, [sp, #0x20]
    stp x25, x26, [sp, #0x30]
    stp x27, x28, [sp, #0x40]
    stp x29, x30, [sp, #0x50]
    stp d8, d9, [sp, #0x60]
    stp d10, d11, [sp, #0x70]
    stp d12, d13, [sp, #0x80]
    stp d14, d15, [sp, #0x90]
    ldr x2, [x0, #TP_HOST_SP]
    str x2, [sp, #0xa0]
    mov x2, sp
    str x2, [x0, #TP_HOST_SP]
    mrs x2, tpidr_el0
    str x2, [x0, #TP_HOST_TP]
    str x18, [x0, #TP_HOST_X18]
    mrs x2, fpcr
    str x2, [x0, #TP_HOST_FPCR]
    mov x19, x0
    ldr x20, [x19, #TP_CTX]
    NCE_LOAD_REST
    ldr x16, [x19, #TP_TARGET]
    ldr x17, [x20, #136]
    NCE_LOAD_GPRS 0
    br x16
)");

extern "C" {
extern const uint8_t nce_region_start[], nce_common[], nce_return[], nce_region_end[];
void nce_enter(uint64_t tp);
void nce_dispatch(uint64_t tp, uint32_t code);
}

namespace nx::nce {

namespace {

uint64_t page_size() {
    static const uint64_t p = uint64_t(sysconf(_SC_PAGESIZE));
    return p;
}

uint64_t tp_of(Block* b) { return reinterpret_cast<uint64_t>(&b->slots[0]); }
Block* block_of(uint64_t tp) { return reinterpret_cast<Block*>(tp - offsetof(Block, slots)); }

uint64_t host_tp() {
    uint64_t tp;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
    return tp;
}

// The host thread's TLS slots into the block (from host code only: TPIDR_EL0 is the host's).
void refresh(Block* b) {
    const uint64_t tp = host_tp();
    std::memcpy(b->below, reinterpret_cast<const void*>(tp - 16), sizeof b->below);
    std::memcpy(b->slots, reinterpret_cast<const void*>(tp), 9 * sizeof(uint64_t));
}

thread_local Block* t_block = nullptr;

Block* block() {
    if (Block* b = t_block) return b;
    auto* b = static_cast<Block*>(std::aligned_alloc(64, (sizeof(Block) + 63) & ~size_t(63)));
    std::memset(b, 0, sizeof *b);
    b->magic = kMagic;
    b->dispatch = reinterpret_cast<uint64_t>(&nce_dispatch);
    t_block = b;
    return b;
}

// ---- encodings ----

uint32_t b_to(uint64_t from, uint64_t to) {
    const int64_t d = int64_t(to - from);
    if ((d & 3) || d < -(int64_t(1) << 27) || d >= (int64_t(1) << 27))
        fatal("nce: branch from %llx to %llx out of range", (unsigned long long)from, (unsigned long long)to);
    return 0x14000000u | (uint32_t(d >> 2) & 0x3FFFFFFu);
}

uint32_t adr_to(uint64_t from, uint64_t to, uint32_t rd) {
    const int64_t d = int64_t(to - from);
    if (d < -(int64_t(1) << 20) || d >= (int64_t(1) << 20)) fatal("nce: adr out of range");
    return 0x10000000u | (uint32_t(d & 3) << 29) | ((uint32_t(d >> 2) & 0x7FFFFu) << 5) | rd;
}

uint32_t ldr_literal(uint64_t from, uint64_t to, uint32_t rt) {
    const int64_t d = int64_t(to - from);
    if ((d & 3) || d < -(int64_t(1) << 20) || d >= (int64_t(1) << 20)) fatal("nce: literal out of range");
    return 0x58000000u | ((uint32_t(d >> 2) & 0x7FFFFu) << 5) | rt;
}

constexpr uint32_t kPushX16X17 = 0xA9BF47F0;  // stp x16, x17, [sp, #-16]!
constexpr uint32_t kNop = 0xD503201F;
uint32_t movz_w16(uint32_t imm) { return 0x52800000u | (imm & 0xFFFF) << 5 | 16; }
uint32_t movk_w16_hi(uint32_t imm) { return 0x72A00000u | (imm & 0xFFFF) << 5 | 16; }
uint32_t mrs_tpidr(uint32_t rt) { return 0xD53BD040u | rt; }        // mrs xT, tpidr_el0
uint32_t mrs_cntvct(uint32_t rt) { return 0xD53BE040u | rt; }       // mrs xT, cntvct_el0
uint32_t ldr_off(uint32_t rt, uint32_t rn, uint32_t off) { return 0xF9400000u | (off / 8) << 10 | rn << 5 | rt; }
uint32_t str_off(uint32_t rt, uint32_t rn, uint32_t off) { return 0xF9000000u | (off / 8) << 10 | rn << 5 | rt; }

// Instructions whose meaning depends on where they are: not movable to a hook's trampoline as they are.
bool pc_relative(uint32_t w) {
    return (w & 0x1F000000u) == 0x10000000u     // adr, adrp
           || (w & 0x7C000000u) == 0x14000000u  // b, bl
           || (w & 0xFF000010u) == 0x54000000u  // b.cond
           || (w & 0x7E000000u) == 0x34000000u  // cbz, cbnz
           || (w & 0x7E000000u) == 0x36000000u  // tbz, tbnz
           || (w & 0x3B000000u) == 0x18000000u; // ldr (literal), prfm (literal)
}

// ---- code regions ----

struct Region {
    uint64_t base = 0, cur = 0, end = 0;
    uint64_t common = 0, ret = 0;
    bool safe = false, failed = false;
    bool optional_pool = false;
    bool owns_reservation = false;

    uint64_t emit(uint32_t w) {
        if (failed) return base;
        if (cur > end || end - cur < 4) {
            if (!safe && !optional_pool)
                fatal("nce: stub region at %llx is full", (unsigned long long)base);
            failed = true;
            cur = base;
            return base;
        }
        st<uint32_t>(cur, w);
        cur += 4;
        return cur - 4;
    }
    uint64_t emit64(uint64_t v) {
        while (!failed && (cur & 7)) emit(kNop);
        const uint64_t a = failed ? base : cur;
        emit(uint32_t(v));
        emit(uint32_t(v >> 32));
        return a;
    }
    bool copy_common() {
        if (failed) return false;
        const size_t n = size_t(nce_region_end - nce_region_start);
        const size_t aligned = (n + 15) & ~size_t(15);
        if (cur > end || aligned > end - cur) {
            if (!safe && !optional_pool) fatal("nce: stub region too small");
            failed = true;
            cur = base;
            common = ret = base;
            return false;
        }
        std::memcpy(reinterpret_cast<void*>(cur), nce_region_start, n);
        common = cur + uint64_t(nce_common - nce_region_start);
        ret = cur + uint64_t(nce_return - nce_region_start);
        cur += aligned;
        return true;
    }
};

std::map<uint64_t, std::vector<Region>> g_regions;  // module base -> nearby stub pools

// AArch64 B/BL immediate range: [-128 MiB, +128 MiB).
bool branch_fits(uint64_t from, uint64_t to) {
    if ((from & 3) || (to & 3))
        return false;
    const __int128 d = static_cast<__int128>(to) -
                       static_cast<__int128>(from);
    return d >= -(__int128(1) << 27) &&
           d <   (__int128(1) << 27);
}

// Select the closest pool with enough room and conservative branch reach.
// extra_offset/extra_target optionally constrain another branch emitted by
// the caller, such as the relocated BL in hook_inline().
Region* region_for_site(std::vector<Region>& regions, uint64_t pc,
                        uint64_t reserve_bytes = 0x100,
                        uint64_t extra_offset = UINT64_MAX,
                        uint64_t extra_target = 0) {
    Region* best = nullptr;
    uint64_t best_distance = UINT64_MAX;

    for (Region& r : regions) {
        if (r.failed || r.cur > r.end ||
            reserve_bytes > r.end - r.cur)
            continue;

        // Any stub emitted within the reserved interval must remain
        // reachable from the patch site, including aligned guest veneers.
        if (!branch_fits(pc, r.cur) ||
            !branch_fits(pc, r.cur + reserve_bytes) ||
            !branch_fits(r.cur + reserve_bytes, pc + 4))
            continue;

        if (extra_offset != UINT64_MAX) {
            if (extra_offset > r.end - r.cur ||
                !branch_fits(r.cur + extra_offset, extra_target))
                continue;
        }

        const uint64_t distance =
            pc >= r.cur ? pc - r.cur : r.cur - pc;
        if (distance < best_distance) {
            best = &r;
            best_distance = distance;
        }
    }
    return best;
}

// Pointer veneers are reached indirectly through data slots, so they do not
// need a B-range check. Choose a pool with enough aligned capacity.
Region* region_for_data(std::vector<Region>& regions, uint64_t near,
                        uint64_t bytes) {
    Region* best = nullptr;
    uint64_t best_distance = UINT64_MAX;

    for (Region& r : regions) {
        if (r.failed || r.cur > r.end || r.cur > UINT64_MAX - 7)
            continue;

        const uint64_t start = (r.cur + 7) & ~uint64_t(7);
        if (start < r.cur || start > r.end || bytes > r.end - start)
            continue;

        const uint64_t distance =
            near >= start ? near - start : start - near;
        if (distance < best_distance) {
            best = &r;
            best_distance = distance;
        }
    }
    return best;
}
std::map<uint64_t, std::pair<uint64_t, uint64_t>> g_pointer_veneers;
std::mutex g_regions_lock;
uint64_t g_return = 0;  // nce_return (the thunk region's copy)

struct SvcSite {
    uint32_t imm;
    uint64_t pc;
};
std::vector<SvcSite> g_svc_sites;  // every module's, made before any guest code runs

constexpr uint32_t kMaxHooks = 4096;
HleFn g_hooks[kMaxHooks];
std::atomic<uint32_t> g_hook_count{0};

struct HookCounter {
    alignas(8) uint64_t hits = 0;
    std::string label;
    std::string kind;
    uint64_t address = 0;
    uint64_t module_base = 0;
    uint64_t reported = 0;
    std::atomic<bool> active{false};
};

std::mutex g_hook_stats_lock;
std::vector<std::unique_ptr<HookCounter>> g_hook_stats;
std::atomic<HookCounter*> g_inline_hook_stats[kMaxHooks]{};
std::once_flag g_hook_stats_thread_once;

void hook_stats_thread(void*) {
    plat::set_thread_name("nce-hook-stats");
    for (;;) {
        plat::sleep_ns(10'000'000'000LL);
        std::lock_guard lk(g_hook_stats_lock);

        bool changed = false;
        for (const auto& item : g_hook_stats) {
            HookCounter& stat = *item;
            if (!stat.active.load(std::memory_order_acquire))
                continue;
            const uint64_t hits = __atomic_load_n(&stat.hits, __ATOMIC_RELAXED);
            if (hits != stat.reported)
                changed = true;
        }

        if (!changed)
            continue;

        for (const auto& item : g_hook_stats) {
            HookCounter& stat = *item;
            if (!stat.active.load(std::memory_order_acquire))
                continue;
            const uint64_t hits = __atomic_load_n(&stat.hits, __ATOMIC_RELAXED);
            log("hook %s kind=%s hits=%llu",
                stat.label.c_str(), stat.kind.c_str(),
                (unsigned long long)hits);
            stat.reported = hits;
        }
    }
}

HookCounter* make_hook_counter(const std::string& label, const char* kind) {
    auto item = std::make_unique<HookCounter>();
    item->label = label;
    item->kind = kind;
    HookCounter* result = item.get();
    {
        std::lock_guard lk(g_hook_stats_lock);
        g_hook_stats.push_back(std::move(item));
    }
    std::call_once(g_hook_stats_thread_once, [] {
        plat::start_thread(hook_stats_thread, nullptr, 1024 * 1024);
    });
    return result;
}

HookCounter* make_hook_counter(uint64_t addr, const char* kind) {
    HookCounter* stat = make_hook_counter(describe(addr), kind);
    stat->address = addr;
    const LoadedModule* module = module_at(addr);
    stat->module_base = module ? module->base : 0;
    return stat;
}

void activate_hook_counter(HookCounter* stat) {
    if (stat)
        stat->active.store(true, std::memory_order_release);
}

void register_inline_hook_counter(uint32_t index, uint64_t addr, const char* kind) {
    HookCounter* stat = make_hook_counter(addr, kind);
    g_inline_hook_stats[index].store(stat, std::memory_order_release);
    activate_hook_counter(stat);
}

// The counter: guest ticks = (CNTVCT * mul) >> 32, minus an offset that lines them up with plat::monotonic_ns().
uint64_t g_tick_mul = uint64_t(1) << 32, g_tick_off = 0;

uint64_t cntvct() {
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
}

uint64_t scaled(uint64_t raw) { return uint64_t((unsigned __int128)raw * g_tick_mul >> 32); }

void clear_cache(uint64_t a, uint64_t size) {
    __builtin___clear_cache(reinterpret_cast<char*>(a), reinterpret_cast<char*>(a + size));
}

// Page-aligned protection change of [a, a + size).
bool protect(uint64_t a, uint64_t size, int prot) {
    const uint64_t ps = page_size(), lo = a & ~(ps - 1), hi = (a + size + ps - 1) & ~(ps - 1);
    return mprotect(reinterpret_cast<void*>(lo), hi - lo, prot) == 0;
}

// Write code that may be running on other threads: read-write-execute while writing where the system allows it,
// else briefly read-write.
void write_code(uint64_t a, const void* src, size_t size) {
    const bool rwx = protect(a, size, PROT_READ | PROT_WRITE | PROT_EXEC);
    if (!rwx) protect(a, size, PROT_READ | PROT_WRITE);
    std::memcpy(reinterpret_cast<void*>(a), src, size);
    protect(a, size, PROT_READ | PROT_EXEC);
    clear_cache(a, size);
}

// The stub for one svc site: push x16/x17, the site's index, its resume stub, into nce_common; the resume stub reloads
// x16/x17 from the block and returns after the svc.
uint64_t svc_stub(Region& r, uint32_t index, uint64_t site) {
    const uint64_t start = r.emit(kPushX16X17);
    r.emit(movz_w16(index));
    r.emit(movk_w16_hi(0x8000));
    const uint64_t adr = r.cur;
    r.emit(0);
    r.emit(b_to(r.cur, r.common));
    const uint64_t resume = r.cur;
    st<uint32_t>(adr, adr_to(adr, resume, 17));
    r.emit(mrs_tpidr(17));
    r.emit(0xA9544630);  // ldp x16, x17, [x17, #TP_X16]
    r.emit(b_to(r.cur, site + 4));
    return start;
}

// mrs xN, CNTPCT_EL0 (or CNTVCT_EL0): the virtual counter at 19.2 MHz, as tick().
uint64_t counter_stub(Region& r, uint32_t n, uint64_t site) {
    const uint32_t a = n == 0 ? 1 : 0, b = n == 2 ? 1 : (n == 1 || a == 1 ? 2 : 1);
    const uint64_t start = r.emit(0xA9BF03E0u | b << 10 | a);  // stp xA, xB, [sp, #-16]!
    r.emit(mrs_cntvct(a));
    const uint64_t ldr_mul = r.emit(0);
    r.emit(0x9B007C00u | b << 16 | a << 5 | n);  // mul xN, xA, xB
    r.emit(0x9BC07C00u | b << 16 | a << 5 | a);  // umulh xA, xA, xB
    r.emit(0x93C08000u | n << 16 | a << 5 | n);  // extr xN, xA, xN, #32
    const uint64_t ldr_sub = r.emit(0);
    r.emit(0xCB000000u | b << 16 | n << 5 | n);  // sub xN, xN, xB
    r.emit(0xA8C103E0u | b << 10 | a);           // ldp xA, xB, [sp], #16
    r.emit(b_to(r.cur, site + 4));
    const uint64_t mul = r.emit64(g_tick_mul), off = r.emit64(g_tick_off);
    st<uint32_t>(ldr_mul, ldr_literal(ldr_mul, mul, b));
    st<uint32_t>(ldr_sub, ldr_literal(ldr_sub, off, b));
    return start;
}

}  // namespace

void init() {
    uint64_t freq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (!freq) freq = 19200000;
    g_tick_mul = uint64_t(((unsigned __int128)19200000 << 32) / freq);
    g_tick_off = scaled(cntvct()) - plat::monotonic_ns() * 192 / 10000;

    // The thunks: kThunkBase + 16 * i runs HLE function i; the common code right after them.
    if (!commit(kThunkBase, kThunkSize + kThunkExtra))
        fatal("nce: the HLE range %llx is not available on this device", (unsigned long long)kThunkBase);
    Region r;
    r.base = r.cur = kThunkBase + kThunkSize;
    r.end = r.base + kThunkExtra;
    r.copy_common();
    g_return = r.ret;
    for (uint64_t i = 0; i < kThunkSize / 16; i++) {
        const uint64_t a = kThunkBase + i * 16;
        st<uint32_t>(a, kPushX16X17);
        st<uint32_t>(a + 4, movz_w16(uint32_t(i)));
        st<uint32_t>(a + 8, b_to(a + 8, r.common));
        st<uint32_t>(a + 12, 0xD4200000);  // brk #0
    }
    if (!protect(kThunkBase, kThunkSize + kThunkExtra, PROT_READ | PROT_EXEC))
        fatal("nce: this system does not let the app run code it loaded (mprotect PROT_EXEC failed)");
    clear_cache(kThunkBase, kThunkSize + kThunkExtra);
    log("nce: native execution ready, counter frequency=%llu Hz",
        (unsigned long long)freq);
}

static bool prepare_module_impl(const LoadedModule& m, bool optional) {
    const ModuleInfo* mi = m.info;
    std::vector<Region> regions;

    auto discard_regions = [&] {
        for (Region& r : regions) {
            decommit(r.base, kRegionSize);
            if (r.owns_reservation && !plat::release(r.base, kRegionSize)) {
                log("nce: failed to release owned stub-pool reservation at %llx",
                    (unsigned long long)r.base);
            }
        }
    };

    // The end pool remains mandatory for this module.
    Region end_region;
    end_region.safe = optional;
    end_region.base = end_region.cur =
        m.base + ((m.size + 0xFFFF) & ~uint64_t(0xFFFF));
    end_region.end = end_region.base + kRegionSize;

    if (!commit(end_region.base, kRegionSize)) {
        if (!optional)
            fatal("nce: no room for %s's end stub pool at %llx",
                  mi->name, (unsigned long long)end_region.base);
        log("nce: optional %s skipped: cannot commit end stub pool at %llx",
            mi->name, (unsigned long long)end_region.base);
        return false;
    }

    if (!end_region.copy_common()) {
        decommit(end_region.base, kRegionSize);
        log("nce: optional %s skipped: end stub pool is too small",
            mi->name);
        return false;
    }
    regions.push_back(end_region);

    // The early pool is optional. Main's pool and the first plugin slot's
    // pool sit outside their existing reservations and must be reserved.
    // SDK and later plugin-slot pools are inside already-reserved arenas.
    bool near_ready = false;
    if (m.base >= kRegionSize) {
        const uint64_t near_base = m.base - kRegionSize;
        const uint64_t near_end = near_base + kRegionSize;

        bool overlaps = false;

        // Check the complete candidate interval against loaded modules.
        for (uint64_t p = near_base; p < near_end; p += 0x1000) {
            if (module_at(p)) {
                overlaps = true;
                break;
            }
        }

        // Also check every pool already installed for another module.
        {
            std::lock_guard lk(g_regions_lock);
            for (const auto& entry : g_regions) {
                for (const Region& pool : entry.second) {
                    if (near_base < pool.end && near_end > pool.base)
                        overlaps = true;
                }
            }
        }

        // Exclude the active HLE thunk reservation, including its extra region.
        const uint64_t thunk_size = kThunkSize + kThunkExtra;
        if (kThunkBase > UINT64_MAX - thunk_size ||
            (near_base < kThunkBase + thunk_size && near_end > kThunkBase)) {
            overlaps = true;
        }

        if (!overlaps) {
            constexpr uint64_t kModuleArenaSize = 0x20000000ull;
            constexpr uint64_t kPluginReservationBase = 0x4030000000ull;
            constexpr uint64_t kPluginReservationSize = 0x40000000ull;

            const bool in_module_arena =
                near_base >= kModuleBase &&
                near_end <= kModuleBase + kModuleArenaSize;
            const bool in_plugin_arena =
                near_base >= kPluginReservationBase &&
                near_end <= kPluginReservationBase + kPluginReservationSize;

            bool near_reserved = false;
            if (in_module_arena || in_plugin_arena) {
                near_ready = commit(near_base, kRegionSize);
            } else {
                near_reserved = plat::reserve(near_base, kRegionSize);
                near_ready = near_reserved && commit(near_base, kRegionSize);

                if (!near_ready && near_reserved) {
                    if (!plat::release(near_base, kRegionSize)) {
                        log("nce: failed to release unused early-pool reservation at %llx",
                            (unsigned long long)near_base);
                    }
                    near_reserved = false;
                }
            }

            if (near_ready) {
                Region near_region;
                near_region.safe = optional;
                near_region.optional_pool = true;
                near_region.owns_reservation = near_reserved;
                near_region.base = near_region.cur = near_base;
                near_region.end = near_end;

                if (near_region.copy_common()) {
                    regions.push_back(near_region);
                } else {
                    decommit(near_base, kRegionSize);
                    if (near_region.owns_reservation &&
                        !plat::release(near_base, kRegionSize)) {
                        log("nce: failed to release unusable early-pool reservation at %llx",
                            (unsigned long long)near_base);
                    }
                    near_ready = false;
                }
            }
        }
    }

    if (!near_ready)
        log("nce: %s early stub pool unavailable; using remaining pools",
            mi->name);

    const uint64_t text = m.base + mi->text;
    const uint64_t text_end = text + mi->text_size;
    const size_t svc_start = g_svc_sites.size();
    std::vector<std::pair<uint64_t, uint32_t>> patched_instructions;

    // Optional module preparation must be atomic: never leave guest branches
    // pointing into a pool that is about to be decommitted.
    auto rollback_patches = [&] {
        if (patched_instructions.empty())
            return;

        bool writable =
            protect(text, mi->text_size, PROT_READ | PROT_WRITE | PROT_EXEC);
        if (!writable)
            writable = protect(text, mi->text_size, PROT_READ | PROT_WRITE);

        if (!writable)
            fatal("nce: cannot restore patched instructions in optional %s",
                  mi->name);

        for (auto it = patched_instructions.rbegin();
             it != patched_instructions.rend(); ++it) {
            st<uint32_t>(it->first, it->second);
        }

        if (!protect(text, mi->text_size, PROT_READ | PROT_EXEC))
            fatal("nce: cannot restore executable protection for optional %s",
                  mi->name);

        clear_cache(text, mi->text_size);
        patched_instructions.clear();
    };

    size_t svc_need = 0;

    if (optional) {
        for (uint64_t pc = text; pc < text_end; pc += 4) {
            const uint32_t w = ld<uint32_t>(pc);
            if ((w & 0xFFE0001Fu) == 0xD4000001u)
                ++svc_need;
        }

        if (svc_start > 0x10000 || svc_need > 0x10000 - svc_start) {
            discard_regions();
            log("nce: optional %s skipped: SVC-site capacity exceeded",
                mi->name);
            return false;
        }
    }

    size_t svcs = 0, tls = 0, counters = 0, others = 0;
    bool selected_pool_failed = false;

    for (uint64_t pc = text; pc < text_end; pc += 4) {
        const uint32_t w = ld<uint32_t>(pc);
        const bool is_svc = (w & 0xFFE0001Fu) == 0xD4000001u;
        const bool is_sysreg = (w & 0xFFD00000u) == 0xD5100000u;

        bool needs_stub = is_svc;
        if (is_sysreg) {
            const bool read = w & (1u << 21);
            const uint32_t sysreg = ((w >> 5) & 0x7FFF) | 0x8000;
            const uint32_t n = w & 31;
            const bool read_into_xzr =
                read && n == 31 &&
                (sysreg == 0xDE82 || sysreg == 0xDE83 ||
                 sysreg == 0xDF01 || sysreg == 0xDF02);

            needs_stub = !read_into_xzr &&
                ((read && (sysreg == 0xDE83 || sysreg == 0xDE82 ||
                           sysreg == 0xDF01 || sysreg == 0xDF02 ||
                           sysreg == 0xDF00)) ||
                 (!read && sysreg == 0xDE82));
        }

        Region* r = needs_stub ? region_for_site(regions, pc) : nullptr;
        if (needs_stub && !r) {
            if (!optional)
                fatal("nce: no in-range stub pool for %s site at %llx",
                      mi->name, (unsigned long long)pc);
            log("nce: optional %s skipped: no in-range stub pool at %llx",
                mi->name, (unsigned long long)pc);
            rollback_patches();
            g_svc_sites.resize(svc_start);
            discard_regions();
            return false;
        }

        uint64_t stub = 0;

        if (is_svc) {
            if (g_svc_sites.size() >= 0x10000) {
                if (!optional)
                    fatal("nce: too many svc sites");
                rollback_patches();
                g_svc_sites.resize(svc_start);
                discard_regions();
                log("nce: optional %s skipped: too many SVC sites",
                    mi->name);
                return false;
            }

            g_svc_sites.push_back({(w >> 5) & 0xFFFF, pc});
            stub = svc_stub(*r, uint32_t(g_svc_sites.size() - 1), pc);
            ++svcs;
        } else if (is_sysreg) {
            const bool read = w & (1u << 21);
            const uint32_t sysreg = ((w >> 5) & 0x7FFF) | 0x8000;
            const uint32_t n = w & 31;

            if (n == 31 && read &&
                (sysreg == 0xDE82 || sysreg == 0xDE83 ||
                 sysreg == 0xDF01 || sysreg == 0xDF02)) {
                patched_instructions.emplace_back(pc, w);
                st<uint32_t>(pc, kNop);
                continue;
            }

            if (read && (sysreg == 0xDE83 || sysreg == 0xDE82)) {
                stub = r->emit(mrs_tpidr(n));
                r->emit(ldr_off(n, n,
                    sysreg == 0xDE83 ? 0x118 : 0x110));
                r->emit(b_to(r->cur, pc + 4));
                ++tls;
            } else if (!read && sysreg == 0xDE82) {
                const uint32_t reg = n == 0 ? 1 : 0;
                stub = r->emit(0xF81F0FE0u | reg);
                r->emit(mrs_tpidr(reg));
                r->emit(str_off(n, reg, 0x110));
                r->emit(0xF84107E0u | reg);
                r->emit(b_to(r->cur, pc + 4));
                ++tls;
            } else if (read && (sysreg == 0xDF01 || sysreg == 0xDF02)) {
                stub = counter_stub(*r, n, pc);
                ++counters;
            } else if (read && sysreg == 0xDF00) {
                stub = r->cur;
                const uint64_t ldr = r->emit(0);
                r->emit(b_to(r->cur, pc + 4));
                st<uint32_t>(ldr,
                    ldr_literal(ldr, r->emit64(19200000), n));
                ++counters;
            } else if (sysreg != 0xDA20 && sysreg != 0xDA21 &&
                       sysreg != 0xDA10 && sysreg != 0xD801 &&
                       sysreg != 0xD807) {
                if (others++ < 16)
                    log("nce: %s %#x at %llx left as is",
                        read ? "mrs" : "msr", sysreg,
                        (unsigned long long)pc);
            }
        }

        if (r && r->failed) {
            selected_pool_failed = true;
            break;
        }

        if (stub) {
            patched_instructions.emplace_back(pc, w);
            st<uint32_t>(pc, b_to(pc, stub));
        }
    }

    if (selected_pool_failed) {
        if (!optional)
            fatal("nce: mandatory stub pool exhausted while preparing %s",
                  mi->name);

        rollback_patches();
        g_svc_sites.resize(svc_start);
        discard_regions();
        log("nce: optional %s skipped: stub pool capacity exceeded",
            mi->name);
        return false;
    }

    bool executable =
        protect(text, mi->text_size, PROT_READ | PROT_EXEC);

    for (Region& r : regions) {
        if (!protect(r.base, kRegionSize, PROT_READ | PROT_EXEC))
            executable = false;
    }

    if (!executable) {
        if (!optional)
            fatal("nce: this system does not let the app run code it loaded (mprotect PROT_EXEC failed)");

        rollback_patches();
        g_svc_sites.resize(svc_start);
        discard_regions();
        log("nce: optional %s skipped: executable-memory protection failed",
            mi->name);
        return false;
    }

    clear_cache(text, mi->text_size);

    uint64_t total_stub_bytes = 0;
    for (Region& r : regions) {
        clear_cache(r.base, r.cur - r.base);
        total_stub_bytes += r.cur - r.base;
    }

    log("nce: %s ready: %zu svc, %zu TLS and %zu counter sites patched, "
        "stubs %llu bytes in %zu pools",
        mi->name, svcs, tls, counters,
        (unsigned long long)total_stub_bytes, regions.size());

    std::lock_guard lk(g_regions_lock);
    g_regions[m.base] = std::move(regions);
    return true;
}

void prepare_module(const LoadedModule& m) {
    (void)prepare_module_impl(m, false);
}

bool prepare_module_optional(const LoadedModule& m) {
    return prepare_module_impl(m, true);
}

void enter(CPU& c, uint64_t target) {
    Block* b = block();
    CPU* prev = b->ctx;
    b->ctx = &c;
    const uint64_t lr = c.x[30];
    c.x[30] = g_return;
    b->target = target;
    refresh(b);
    nce_enter(tp_of(b));
    c.x[30] = lr;
    b->ctx = prev;
}


bool write_code_checked(uint64_t addr, const void* src, size_t size,
                        bool executable, bool* used_rwx) {
    if (used_rwx)
        *used_rwx = false;

    if (!addr || !src || !size || addr > UINT64_MAX - size)
        return false;

    const bool rwx = protect(
        addr, size, PROT_READ | PROT_WRITE | PROT_EXEC);

    if (!rwx &&
        !protect(addr, size, PROT_READ | PROT_WRITE))
        return false;

    if (used_rwx)
        *used_rwx = rwx;

    std::memcpy(reinterpret_cast<void*>(addr), src, size);

    const int restore_prot = executable
        ? (PROT_READ | PROT_EXEC)
        : (PROT_READ | PROT_WRITE);

    if (!protect(addr, size, restore_prot)) {
        log("nce: checked write at %llx completed, but restoring %s protection failed",
            (unsigned long long)addr,
            executable ? "RX" : "RW");
    }

    clear_cache(addr, size);
    return true;
}


uint64_t hook(uint64_t addr, HleFn fn) {
    std::lock_guard lk(g_regions_lock);
    const LoadedModule* m = module_at(addr);
    auto it = m ? g_regions.find(m->base) : g_regions.end();
    if (it == g_regions.end() ||
        addr - (m->base + m->info->text) >= m->info->text_size) {
        log("nce: hook at %llx: not in a module's code",
            (unsigned long long)addr);
        return 0;
    }

    const uint32_t first = ld<uint32_t>(addr);
    const bool is_adrp = (first & 0x9F000000u) == 0x90000000u;
    if (pc_relative(first) && !is_adrp) {
        log("nce: hook at %s: its first instruction %08x depends on its address", describe(addr).c_str(), first);
        return 0;
    }

    Region* selected = region_for_site(it->second, addr);
    if (!selected) {
        log("nce: hook at %llx: no in-range stub pool",
            (unsigned long long)addr);
        return 0;
    }

    const uint32_t index = g_hook_count.load();
    if (index >= kMaxHooks) return 0;
    g_hooks[index] = fn;
    g_hook_count.store(index + 1);

    Region& r = *selected;
    const uint64_t from = r.cur;
    if (!protect(r.base, kRegionSize, PROT_READ | PROT_WRITE | PROT_EXEC))
        protect(r.base, kRegionSize, PROT_READ | PROT_WRITE);
    uint32_t relocated_first = first;
    if (is_adrp) {
        const int64_t immlo = (first >> 29) & 3;
        const int64_t immhi = int64_t(int32_t(first << 8)) >> 13;
        const uint64_t target_page = (addr & ~0xFFFull) + (( (immhi << 2) | immlo ) << 12);
        const int64_t new_pages = int64_t(target_page - (r.cur & ~0xFFFull)) >> 12;
        if (new_pages < -(1 << 20) || new_pages >= (1 << 20)) {
            log("nce: hook at %s: adrp out of range from stub", describe(addr).c_str());
            return 0;
        }
        const uint32_t new_lo = uint32_t(new_pages & 3) << 29;
        const uint32_t new_hi = uint32_t((new_pages >> 2) & 0x7FFFF) << 5;
        relocated_first = (first & 0x9F00001Fu) | new_lo | new_hi;
    }
    const uint64_t original = r.emit(relocated_first);
    r.emit(b_to(r.cur, addr + 4));
    const uint64_t stub = r.emit(kPushX16X17);
    r.emit(movz_w16(index));
    r.emit(movk_w16_hi(0x4000));
    r.emit(b_to(r.cur, r.common));

    protect(r.base, kRegionSize, PROT_READ | PROT_EXEC);
    clear_cache(from, r.cur - from);

    const uint32_t branch = b_to(addr, stub);
    write_code(addr, &branch, 4);
    register_inline_hook_counter(index, addr, "inline");
    return original;
}

uint64_t hook_guest(uint64_t addr, uint64_t replacement) {
    std::lock_guard lk(g_regions_lock);

    const LoadedModule* m = module_at(addr);
    if (!m) {
        log("nce: guest hook at %llx: target is not in a loaded module",
            (unsigned long long)addr);
        return 0;
    }

    const uint64_t text_begin = m->base + m->info->text;
    if ((addr & 3) || addr < text_begin ||
        addr - text_begin >= m->info->text_size ||
        addr > UINT64_MAX - 4 || !replacement || (replacement & 3)) {
        log("nce: guest hook at %llx: invalid target or replacement",
            (unsigned long long)addr);
        return 0;
    }

    auto it = g_regions.find(m->base);
    if (it == g_regions.end()) {
        log("nce: guest hook at %llx: target module has no stub region",
            (unsigned long long)addr);
        return 0;
    }

    const uint32_t first = ld<uint32_t>(addr);
    if (pc_relative(first)) {
        log("nce: guest hook at %llx: first instruction %08x is PC-relative",
            (unsigned long long)addr, first);
        return 0;
    }

    Region* selected = region_for_site(it->second, addr);
    if (!selected) {
        log("nce: guest hook at %llx: no in-range stub pool",
            (unsigned long long)addr);
        return 0;
    }

    Region& r = *selected;
    const uint64_t start = r.cur;

    if (start > UINT64_MAX - 64 || start > r.end)
        return 0;
    const uint64_t veneer = (start + 8 + 7) & ~uint64_t(7);
    if (veneer > UINT64_MAX - 40)
        return 0;
    const uint64_t end = veneer + 40;
    if (end > r.end || end < start)
        return 0;

    // Both B instructions must be in range before b_to() is called.
    const auto branch_fits = [](uint64_t from, uint64_t to) {
        if ((from & 3) || (to & 3))
            return false;
        if (to >= from)
            return to - from < (uint64_t(1) << 27);
        return from - to <= (uint64_t(1) << 27);
    };
    if (!branch_fits(addr, veneer) ||
        !branch_fits(start + 4, addr + 4)) {
        log("nce: guest hook at %llx: branch out of range",
            (unsigned long long)addr);
        return 0;
    }

    HookCounter* counter = make_hook_counter(addr, "func");
    const size_t word_count = static_cast<size_t>((end - start) / 4);
    if (!word_count)
        return 0;
    std::vector<uint32_t> code(word_count, kNop);

    // Trampoline: execute the displaced instruction, then resume at target+4.
    code[0] = first;
    code[1] = b_to(start + 4, addr + 4);

    // Count this function hook before branching to its replacement.
    const size_t veneer_index = static_cast<size_t>((veneer - start) / 4);
    code[veneer_index + 0] = 0x580000D0u; // ldr x16, counter literal (+24)
    code[veneer_index + 1] = 0xF9400211u; // ldr x17, [x16]
    code[veneer_index + 2] = 0x91000631u; // add x17, x17, #1 (no flags)
    code[veneer_index + 3] = 0xF9000211u; // str x17, [x16]
    code[veneer_index + 4] = 0x58000090u; // ldr x16, replacement literal (+16)
    code[veneer_index + 5] = 0xD61F0200u; // br x16
    const uint64_t counter_address =
        reinterpret_cast<uintptr_t>(&counter->hits);
    code[veneer_index + 6] = static_cast<uint32_t>(counter_address);
    code[veneer_index + 7] = static_cast<uint32_t>(counter_address >> 32);
    code[veneer_index + 8] = static_cast<uint32_t>(replacement);
    code[veneer_index + 9] = static_cast<uint32_t>(replacement >> 32);

    const uint32_t target_branch = b_to(addr, veneer);

    // Make the target writable before emitting or installing anything.
    bool target_writable =
        protect(addr, 4, PROT_READ | PROT_WRITE | PROT_EXEC);
    if (!target_writable)
        target_writable = protect(addr, 4, PROT_READ | PROT_WRITE);

    if (!target_writable) {
        log("nce: guest hook at %llx: target page is not writable; unchanged",
            (unsigned long long)addr);
        return 0;
    }

    // The target is writable, but do not patch it unless the stub region
    // can also be safely written and restored to executable permissions.
    bool region_writable =
        protect(r.base, kRegionSize,
                PROT_READ | PROT_WRITE | PROT_EXEC);
    if (!region_writable)
        region_writable =
            protect(r.base, kRegionSize, PROT_READ | PROT_WRITE);

    if (!region_writable) {
        (void)protect(addr, 4, PROT_READ | PROT_EXEC);
        log("nce: guest hook at %llx: stub region is not writable",
            (unsigned long long)addr);
        return 0;
    }

    std::memcpy(
        reinterpret_cast<void*>(start),
        code.data(),
        word_count * sizeof(uint32_t)
    );
    clear_cache(start, word_count * sizeof(uint32_t));

    if (!protect(r.base, kRegionSize, PROT_READ | PROT_EXEC)) {
        (void)protect(addr, 4, PROT_READ | PROT_EXEC);
        log("nce: guest hook at %llx: could not restore stub RX permissions",
            (unsigned long long)addr);
        return 0;
    }

    // Only now modify the target function.
    std::memcpy(
        reinterpret_cast<void*>(addr),
        &target_branch,
        sizeof(target_branch)
    );
    clear_cache(addr, sizeof(target_branch));

    if (!protect(addr, 4, PROT_READ | PROT_EXEC)) {
        // Roll back while the target page is still writable.
        std::memcpy(
            reinterpret_cast<void*>(addr),
            &first,
            sizeof(first)
        );
        clear_cache(addr, sizeof(first));
        (void)protect(addr, 4, PROT_READ | PROT_EXEC);

        log("nce: guest hook at %llx: RX restore failed; original instruction restored",
            (unsigned long long)addr);
        return 0;
    }

    r.cur = end;
    activate_hook_counter(counter);

    log("nce: guest hook installed at %llx -> %llx; trampoline=%llx veneer=%llx",
        (unsigned long long)addr,
        (unsigned long long)replacement,
        (unsigned long long)start,
        (unsigned long long)veneer);

    return start;
}

// A data-slot pointer veneer. It preserves the original function's ABI:
// only caller-saved x16/x17 are used, and NZCV is not modified.
uint64_t counting_veneer(uint64_t module_base, uint64_t slot,
                         uint64_t target, const char* label) {
    std::lock_guard lk(g_regions_lock);

    auto region_it = g_regions.find(module_base);
    if (!module_base || !slot || !target ||
        region_it == g_regions.end()) {
        log("nce: pointer veneer at %llx: module region or target unavailable",
            (unsigned long long)slot);
        return 0;
    }

    auto existing = g_pointer_veneers.find(slot);
    if (existing != g_pointer_veneers.end() &&
        existing->second.first == target)
        return existing->second.second;

    Region* selected = region_for_data(region_it->second, slot, 48);
    if (!selected) {
        log("nce: pointer veneer at %llx: no pool has enough space",
            (unsigned long long)slot);
        return 0;
    }

    Region& r = *selected;
    const uint64_t start = r.cur;
    const uint64_t veneer = (start + 7) & ~uint64_t(7);

    if (r.failed || veneer < start || veneer > r.end ||
        r.end - veneer < 40) {
        log("nce: pointer veneer at %llx: stub region exhausted",
            (unsigned long long)slot);
        return 0;
    }

    HookCounter* counter = make_hook_counter(
        label && *label ? label : describe(slot), "ptr");
    counter->address = slot;
    counter->module_base = module_base;

    const size_t word_count =
        static_cast<size_t>((veneer - start) / 4) + 10;
    std::vector<uint32_t> code(word_count, kNop);
    const size_t index =
        static_cast<size_t>((veneer - start) / 4);

    // ldr x16, counter_literal
    // ldr x17, [x16]
    // add x17, x17, #1
    // str x17, [x16]
    // ldr x16, target_literal
    // br x16
    code[index + 0] = 0x580000D0u;
    code[index + 1] = 0xF9400211u;
    code[index + 2] = 0x91000631u;
    code[index + 3] = 0xF9000211u;
    code[index + 4] = 0x58000090u;
    code[index + 5] = 0xD61F0200u;

    const uint64_t counter_address =
        reinterpret_cast<uintptr_t>(&counter->hits);

    code[index + 6] = static_cast<uint32_t>(counter_address);
    code[index + 7] = static_cast<uint32_t>(counter_address >> 32);
    code[index + 8] = static_cast<uint32_t>(target);
    code[index + 9] = static_cast<uint32_t>(target >> 32);

    bool region_writable =
        protect(r.base, kRegionSize,
                PROT_READ | PROT_WRITE | PROT_EXEC);
    if (!region_writable)
        region_writable =
            protect(r.base, kRegionSize, PROT_READ | PROT_WRITE);

    if (!region_writable) {
        log("nce: pointer veneer at %llx: stub region is not writable",
            (unsigned long long)slot);
        return 0;
    }

    const size_t code_size = code.size() * sizeof(uint32_t);
    std::memcpy(reinterpret_cast<void*>(start),
                code.data(), code_size);

    if (!protect(r.base, kRegionSize, PROT_READ | PROT_EXEC)) {
        log("nce: pointer veneer at %llx: could not restore stub RX permissions",
            (unsigned long long)slot);
        return 0;
    }

    clear_cache(start, code_size);
    r.cur = veneer + 40;

    activate_hook_counter(counter);
    g_pointer_veneers[slot] = {target, veneer};

    log("hook %s kind=ptr hits=0 address=0x%016llx "
        "module_base=0x%016llx offset_base=module_base offset=0x%llx",
        label && *label ? label : describe(slot).c_str(),
        (unsigned long long)slot,
        (unsigned long long)module_base,
        (unsigned long long)(module_base ? slot - module_base : 0));
    log("nce: pointer veneer installed slot=0x%016llx "
        "module_base=0x%016llx offset=0x%llx target=0x%016llx veneer=0x%016llx",
        (unsigned long long)slot,
        (unsigned long long)module_base,
        (unsigned long long)(module_base ? slot - module_base : 0),
        (unsigned long long)target,
        (unsigned long long)veneer);

    return veneer;
}

uint64_t hook_inline(uint64_t addr, HleFn fn) {
    std::lock_guard lk(g_regions_lock);
    const LoadedModule* m = module_at(addr);
    auto it = m ? g_regions.find(m->base) : g_regions.end();

    if (!fn || it == g_regions.end() ||
        addr < m->base + m->info->text ||
        addr - (m->base + m->info->text) >= m->info->text_size) {
        log("nce: inline hook at %llx: not in a module's code",
            (unsigned long long)addr);
        return 0;
    }

    const uint32_t first = ld<uint32_t>(addr);
    if ((first & 0xFC000000u) != 0x94000000u) {
        log("nce: inline hook at %llx: expected BL immediate, found %08x",
            (unsigned long long)addr, first);
        return 0;
    }

    int64_t imm26 = static_cast<int64_t>(first & 0x03FFFFFFu);
    if (imm26 & (int64_t(1) << 25))
        imm26 -= int64_t(1) << 26;
    const uint64_t destination = static_cast<uint64_t>(
        static_cast<int64_t>(addr) + imm26 * 4
    );

    const uint32_t index = g_hook_count.load();
    if (index >= kMaxHooks) {
        log("nce: inline hook at %llx: hook table full",
            (unsigned long long)addr);
        return 0;
    }

    Region* selected =
        region_for_site(it->second, addr, 0x100, 20, destination);
    if (!selected) {
        log("nce: inline hook at %llx: no pool satisfies branch reach",
            (unsigned long long)addr);
        return 0;
    }

    Region& r = *selected;
    const uint64_t from = r.cur;
    constexpr uint64_t kInlineTrampolineBytes = 7 * sizeof(uint32_t);
    if (r.failed || r.cur > r.end ||
        r.end - r.cur < kInlineTrampolineBytes) {
        log("nce: inline hook at %llx: insufficient stub region space",
            (unsigned long long)addr);
        return 0;
    }
if (!protect(r.base, kRegionSize, PROT_READ | PROT_WRITE | PROT_EXEC))
        protect(r.base, kRegionSize, PROT_READ | PROT_WRITE);

    // Set x30 in the stub itself: nce_common restores x30 from its entry
    // context after nce_dispatch, so callback edits to x30 cannot survive.
    const uint64_t stub = r.emit(kPushX16X17);
    r.emit(movz_w16(index));
    r.emit(movk_w16_hi(0x4000));
    r.emit(0x1000005Eu);  // adr x30, continuation (S+12 -> S+20)
    r.emit(b_to(r.cur, r.common));

    const uint64_t continuation = r.cur;
    const int64_t displacement =
        static_cast<int64_t>(destination) - static_cast<int64_t>(continuation);

    if ((displacement & 3) ||
        displacement < -(int64_t(1) << 27) ||
        displacement >= (int64_t(1) << 27)) {
        r.cur = from;
        protect(r.base, kRegionSize, PROT_READ | PROT_EXEC);
        log("nce: inline hook at %llx: relocated BL destination %llx is out of range",
            (unsigned long long)addr,
            (unsigned long long)destination);
        return 0;
    }

    const uint32_t relocated_bl =
        0x94000000u |
        (static_cast<uint32_t>(displacement >> 2) & 0x03FFFFFFu);

    r.emit(relocated_bl);
    r.emit(b_to(r.cur, addr + 4));

    const uint32_t words[7] = {
        ld<uint32_t>(stub + 0),  ld<uint32_t>(stub + 4),
        ld<uint32_t>(stub + 8),  ld<uint32_t>(stub + 12),
        ld<uint32_t>(stub + 16), ld<uint32_t>(stub + 20),
        ld<uint32_t>(stub + 24)
    };
    auto branch_target = [](uint64_t pc, uint32_t insn) -> uint64_t {
        int64_t imm = insn & 0x03FFFFFFu;
        if (imm & (int64_t(1) << 25)) imm -= int64_t(1) << 26;
        return uint64_t(int64_t(pc) + imm * 4);
    };
    log("nce: inline stub %llx words=%08x %08x %08x %08x %08x %08x %08x; "
        "adr-x30->%llx b->%llx bl->%llx b->%llx",
        (unsigned long long)stub,
        words[0], words[1], words[2], words[3], words[4], words[5], words[6],
        (unsigned long long)(stub + 20),
        (unsigned long long)branch_target(stub + 16, words[4]),
        (unsigned long long)branch_target(stub + 20, words[5]),
        (unsigned long long)branch_target(stub + 24, words[6]));

    g_hooks[index] = fn;
    g_hook_count.store(index + 1);

    protect(r.base, kRegionSize, PROT_READ | PROT_EXEC);
    clear_cache(from, r.cur - from);

    const uint32_t branch = b_to(addr, stub);
    write_code(addr, &branch, 4);
    register_inline_hook_counter(index, addr, "bl");

    log("nce: inline BL hook at %llx -> stub %llx, relocated BL %llx -> %llx, return %llx",
        (unsigned long long)addr,
        (unsigned long long)stub,
        (unsigned long long)continuation,
        (unsigned long long)destination,
        (unsigned long long)(addr + 4));

    return continuation;
}

static uint64_t hook_inline_instruction_for_module(
    const LoadedModule* explicit_module, uint64_t addr, HleFn fn) {
    std::lock_guard lk(g_regions_lock);

    const LoadedModule* m =
        explicit_module ? explicit_module : module_at(addr);
    auto it = m ? g_regions.find(m->base) : g_regions.end();

    if (!fn || it == g_regions.end() ||
        addr < m->base + m->info->text ||
        addr - (m->base + m->info->text) >= m->info->text_size) {
        log("nce: generic inline hook at %llx: not in a module's code",
            (unsigned long long)addr);
        return 0;
    }

    if (addr & 3) {
        log("nce: generic inline hook at %llx: unaligned target",
            (unsigned long long)addr);
        return 0;
    }

    const uint32_t displaced = ld<uint32_t>(addr);
    if (pc_relative(displaced)) {
        log("nce: generic inline hook at %llx: PC-relative instruction %08x rejected",
            (unsigned long long)addr, displaced);
        return 0;
    }

    const uint32_t index = g_hook_count.load();
    if (index >= kMaxHooks) {
        log("nce: generic inline hook at %llx: hook capacity exceeded",
            (unsigned long long)addr);
        return 0;
    }

    Region* selected = region_for_site(it->second, addr);
    if (!selected) {
        log("nce: generic inline hook at %llx: no in-range stub pool",
            (unsigned long long)addr);
        return 0;
    }

    Region& r = *selected;
    const uint64_t from = r.cur;

    // Six stub instructions and three continuation instructions.
    constexpr uint64_t kGenericInlineBytes = 9 * sizeof(uint32_t);

    if (r.failed || r.cur > r.end ||
        r.end - r.cur < kGenericInlineBytes) {
        log("nce: generic inline hook at %llx: trampoline region exhausted",
            (unsigned long long)addr);
        return 0;
    }

    const uint64_t stub = r.cur;
    const uint64_t continuation = stub + 6 * sizeof(uint32_t);

    auto branch_fits = [](uint64_t from, uint64_t to) {
        if ((from & 3) || (to & 3))
            return false;
        const __int128 d = (__int128)to - (__int128)from;
        return d >= -((__int128)1 << 27) &&
               d <  ((__int128)1 << 27);
    };

    auto adr_fits = [](uint64_t from, uint64_t to) {
        const __int128 d = (__int128)to - (__int128)from;
        return d >= -((__int128)1 << 20) &&
               d <  ((__int128)1 << 20);
    };

    if (!branch_fits(addr, stub) ||
        !branch_fits(stub + 20, r.common) ||
        !branch_fits(continuation + 8, addr + 4) ||
        !adr_fits(stub + 16, continuation)) {
        log("nce: generic inline hook at %llx: branch or ADR out of range",
            (unsigned long long)addr);
        return 0;
    }

    const bool rwx = protect(r.base, kRegionSize,
                             PROT_READ | PROT_WRITE | PROT_EXEC);
    if (!rwx && !protect(r.base, kRegionSize,
                         PROT_READ | PROT_WRITE)) {
        log("nce: generic inline hook at %llx: cannot make trampoline writable",
            (unsigned long long)addr);
        return 0;
    }

    // Preserve the original LR on the guest stack, then save x16/x17.
    r.emit(0xF81F0FFEu);                 // str x30, [sp, #-16]!
    r.emit(kPushX16X17);
    r.emit(movz_w16(index));
    r.emit(movk_w16_hi(0x4000));
    r.emit(adr_to(r.cur, continuation, 30));
    r.emit(b_to(r.cur, r.common));

    // Restore original LR and SP, execute the displaced instruction,
    // then return to the instruction immediately following the hook.
    r.emit(0xF84107FEu);                 // ldr x30, [sp], #16
    r.emit(displaced);
    r.emit(b_to(r.cur, addr + 4));

    if (r.failed) {
        r.cur = from;
        protect(r.base, kRegionSize, PROT_READ | PROT_EXEC);
        log("nce: generic inline hook at %llx: trampoline emission failed",
            (unsigned long long)addr);
        return 0;
    }

    if (!protect(r.base, kRegionSize, PROT_READ | PROT_EXEC)) {
        r.cur = from;
        log("nce: generic inline hook at %llx: cannot restore trampoline RX protection",
            (unsigned long long)addr);
        return 0;
    }

    clear_cache(from, r.cur - from);

    const uint32_t branch = b_to(addr, stub);
    if (!write_code_checked(addr, &branch, sizeof(branch), true, nullptr)) {
        r.cur = from;
        log("nce: generic inline hook at %llx: target patch failed",
            (unsigned long long)addr);
        return 0;
    }
    register_inline_hook_counter(index, addr, "inline");

    g_hooks[index] = fn;
    g_hook_count.store(index + 1);

    log("nce: generic inline hook installed at %llx: instruction=%08x stub=%llx continuation=%llx",
        (unsigned long long)addr, displaced,
        (unsigned long long)stub,
        (unsigned long long)continuation);

    return continuation;
}

uint64_t hook_inline_instruction(uint64_t addr, HleFn fn) {
    return hook_inline_instruction_for_module(nullptr, addr, fn);
}

uint64_t hook_inline_instruction(
    const LoadedModule& module, uint64_t addr, HleFn fn) {
    return hook_inline_instruction_for_module(&module, addr, fn);
}

void log_hook_stats(const char* owner) {
    std::lock_guard lk(g_hook_stats_lock);
    log("skyline: hook-table begin report=%s kinds=func,ptr "
        "address_format=absolute offset_base=module_load_base",
        owner ? owner : "all");

    for (const auto& item : g_hook_stats) {
        const HookCounter& stat = *item;
        if (!stat.active.load(std::memory_order_acquire) ||
            (stat.kind != "func" && stat.kind != "ptr"))
            continue;

        const uint64_t hits =
            __atomic_load_n(&stat.hits, __ATOMIC_RELAXED);
        log("skyline: hook-table report=%s kind=%s label=%s "
            "address=0x%016llx module_base=0x%016llx "
            "offset_base=module_base offset=0x%llx hits=%llu",
            owner ? owner : "all", stat.kind.c_str(), stat.label.c_str(),
            (unsigned long long)stat.address,
            (unsigned long long)stat.module_base,
            (unsigned long long)(stat.module_base
                ? stat.address - stat.module_base : 0),
            (unsigned long long)hits);
    }

    log("skyline: hook-table end report=%s", owner ? owner : "all");
}

uint64_t tick() { return scaled(cntvct()) - g_tick_off; }

bool guest_fault_context(void* ucontext, CPU& c, uint64_t& pc) {
    const auto* uc = static_cast<const ucontext_t*>(ucontext);
    pc = uc->uc_mcontext.pc;
    bool guest = module_at(pc) != nullptr || pc - kThunkBase < kThunkSize + kThunkExtra;
    for (const auto& entry : g_regions) {
        for (const Region& r : entry.second)
            guest = guest || (pc >= r.base && pc < r.end);
    }
    if (!guest) return false;
    for (int k = 0; k < 31; k++) c.x[k] = uc->uc_mcontext.regs[k];
    c.x[31] = uc->uc_mcontext.sp;
    return true;
}

}  // namespace nx::nce

// Every stub ends up here, on the host stack with the host's TLS: an svc, a hook or an HLE function on the thread's
// guest registers.
extern "C" void nce_dispatch(uint64_t tp, uint32_t code) {
    using namespace nx;
    using namespace nx::nce;
    Block* b = block_of(tp);
    CPU& c = *b->ctx;
    if (code & 0x80000000u) {
        const SvcSite& s = g_svc_sites[code & 0xFFFF];
        svc(c, s.imm, s.pc);
    } else if (code & 0x40000000u) {
        const uint32_t index = code & 0xFFFF;
        HookCounter* stat =
            g_inline_hook_stats[index].load(std::memory_order_acquire);
        if (stat)
            __atomic_add_fetch(&stat->hits, uint64_t(1), __ATOMIC_RELAXED);
        g_hooks[index](c);
    } else {
        hle_invoke(c, code);
    }
    refresh(b);
}
