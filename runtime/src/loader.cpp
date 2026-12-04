// Module loader and dynamic linker (what rtld does on Horizon), indirect-call dispatch and HLE thunks.
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <nx/runtime.h>

#include "kernel.h"

#include "platform.h"
#if NX_NCE
#include "nce/nce.h"
#endif

namespace nx {

bool g_trace = false;
std::atomic<uint64_t> g_frame{0};

namespace {

std::mutex g_log_lock;
FILE* g_log_file = nullptr;
std::vector<std::string> g_early_logs;

std::vector<LoadedModule> g_modules;
std::unordered_map<std::string, uint64_t> g_exports;

struct Thunk {
    std::string name;
    HleFn fn;
};
std::vector<Thunk> g_thunks;
std::unordered_map<std::string, uint64_t> g_thunk_by_name;

std::unordered_map<std::string, HleFn>& registry() {
    static std::unordered_map<std::string, HleFn> r;
    return r;
}

static void get_default_user_exception_stack(CPU& c) {
    constexpr uint64_t kExceptionStackSize = 0x10000;
    static const uint64_t stack = kernel_alloc(kExceptionStackSize, 0x1000);

    const uint64_t out = c.x[0];
    if (out) {
        const VmInfo info = vm_query(out);
        const bool writable =
            info.state != kMemFree &&
            info.state != kMemInaccessible &&
            (info.perm & 2) != 0 &&
            out >= info.addr &&
            out - info.addr <= info.size &&
            sizeof(uint64_t) <= info.size - (out - info.addr);

        if (writable) {
            *reinterpret_cast<uint64_t*>(out) = kExceptionStackSize;
        } else {
            log("HLE exception stack: invalid or non-writable size output at %llx",
                static_cast<unsigned long long>(out));
        }
    }

    c.x[0] = stack;
}

static void set_user_exception_handler(CPU& c) {
    c.x[0] = 0;
}

static void is_virtual_address_memory_enabled(CPU& c) {
    log("HLE nn::os::IsVirtualAddressMemoryEnabled -> false");
    c.x[0] = 0;
}

static HleRegistrar hle_exception_stack(
    "nnosGetDefaultUserExceptionStackForApplication",
    get_default_user_exception_stack);

static HleRegistrar hle_set_exception_handler(
    "_ZN2nn2os23SetUserExceptionHandlerEPFvPNS0_17UserExceptionInfoEEPvmS2_",
    set_user_exception_handler);

static HleRegistrar hle_vamm_enabled(
    "_ZN2nn2os29IsVirtualAddressMemoryEnabledEv",
    is_virtual_address_memory_enabled);

thread_local const char* t_missing_name = nullptr;
thread_local const char* t_plugin_trace_hook = nullptr;
thread_local uint64_t t_plugin_trace_target = 0;
thread_local uint64_t t_plugin_trace_invocation = 0;
thread_local bool t_plugin_trace_active = false;

}  // namespace

// ---- logging --------------------------------------------------------------------------------------------------

void log(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
#if defined(__ANDROID__)
    // NX_ENABLE_LOG=0 silences logcat only. nx.log (below) is always written: the launcher's log export reads it, and
    // with logging fully off it kept exporting the previous build's file as if it were the current run.
    static const bool s_logcat = [] {
        const char* e = std::getenv("NX_ENABLE_LOG");
        if (!e) return true;
        return e[0] != '0' && std::strcmp(e, "false") != 0;
    }();
    if (s_logcat) plat::log_line(buf);
#else
    plat::log_line(buf);
#endif
    const char* path = std::getenv("NX_LOG");
    std::string default_path;
    if (!path) {
        std::string root = plat::data_root();
        if (!root.empty()) {
            default_path = root + "/nx.log";
            path = default_path.c_str();
        }
    }
    if (path) {
        std::lock_guard lk(g_log_lock);
        if (!g_log_file) {
            std::string file = path;
            // Keep the previous session's log (a problem report should survive reopening the game).
            std::remove((file + ".prev").c_str());
            std::rename(file.c_str(), (file + ".prev").c_str());
            g_log_file = std::fopen(file.c_str(), "w");
            if (g_log_file && !g_early_logs.empty()) {
                for (const auto& line : g_early_logs) {
                    std::fprintf(g_log_file, "%s\n", line.c_str());
                }
                g_early_logs.clear();
                g_early_logs.shrink_to_fit();
            }
        }
        if (g_log_file) {
            std::fprintf(g_log_file, "%s\n", buf);
            std::fflush(g_log_file);
        }
    } else {
        std::lock_guard lk(g_log_lock);
        if (!g_log_file && g_early_logs.size() < 256) {
            g_early_logs.push_back(buf);
        }
    }
}

void fatal(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log("FATAL: %s", buf);
#if defined(__ANDROID__)
    // Ensure fatal startup errors are persisted to nx.log even in release builds (where kDiagnostics is false),
    // because exit_process(1) restarts the Launcher in a new PID that cannot read the previous PID's logcat.
    if (!g_log_file) {
        std::string def = plat::data_root() + "/nx.log";
        if (FILE* f = std::fopen(def.c_str(), "a")) {
            std::fprintf(f, "FATAL: %s\n", buf);
            std::fflush(f);
            std::fclose(f);
        }
    }
#endif
    plat::exit_process(1);
}

// ---- HLE registry ---------------------------------------------------------------------------------------------

HleRegistrar::HleRegistrar(const char* name, HleFn fn) { registry()[name] = fn; }

HleFn hle_lookup(const char* name) {
    auto it = registry().find(name);
    return it == registry().end() ? nullptr : it->second;
}



static void missing_stub(CPU& c) {
    // Preserve the incoming ABI context before applying the generic zero-return fallback.
    log("missing import called: %s (lr %s) x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx x6=%llx x7=%llx sp=%llx -> 0",
        t_missing_name, describe(c.x[30]).c_str(),
        (unsigned long long)c.x[0], (unsigned long long)c.x[1],
        (unsigned long long)c.x[2], (unsigned long long)c.x[3],
        (unsigned long long)c.x[4], (unsigned long long)c.x[5],
        (unsigned long long)c.x[6], (unsigned long long)c.x[7],
        (unsigned long long)c.x[31]);
    c.x[0] = 0;
}

uint64_t hle_address_or(const char* name, HleFn fallback) {
    static std::mutex lock;  // NVN hands out procs by name at run time, from any thread
    std::lock_guard lk(lock);
    // Other threads index g_thunks while we add to it: never reallocate (one entry per 16 bytes of the region).
    if (g_thunks.capacity() < kThunkSize / 16) g_thunks.reserve(kThunkSize / 16);
    auto it = g_thunk_by_name.find(name);
    if (it != g_thunk_by_name.end()) return it->second;
    if (g_thunks.size() == kThunkSize / 16) fatal("out of HLE thunks");
    HleFn fn = hle_lookup(name);
    uint64_t addr = kThunkBase + g_thunks.size() * 16;
    g_thunks.push_back({name, fn ? fn : fallback});
    g_thunk_by_name[name] = addr;
    return addr;
}

uint64_t hle_address(const char* name) { return hle_address_or(name, missing_stub); }

const char* hle_current_name() { return t_missing_name; }

uint64_t hook_function(uint64_t addr, HleFn fn) {
#if NX_NCE
    return nce::hook(addr, fn);
#else
    const LoadedModule* m = module_at(addr);
    const uint64_t off = m ? addr - m->base : 0;
    if (!m || !m->table || off >= m->info->text_size || !m->table[off / 4]) return 0;
    const Fn original = m->table[off / 4];
    m->table[off / 4] = fn;
    char name[64];
    std::snprintf(name, sizeof name, "__original_%llx", (unsigned long long)addr);
    return hle_address_or(name, original);  // the original, as a thunk of its own
#endif
}

// ---- dispatch -------------------------------------------------------------------------------------------------

const LoadedModule* module_at(uint64_t addr) {
    for (auto& m : g_modules)
        if (addr - m.base < m.size) return &m;
    return nullptr;
}

std::string describe(uint64_t addr) {
    char buf[512];
    if (addr - kThunkBase < kThunkSize) {
        size_t i = (addr - kThunkBase) / 16;
        snprintf(buf, sizeof buf, "hle:%s", i < g_thunks.size() ? g_thunks[i].name.c_str() : "?");
        return buf;
    }
    const LoadedModule* m = module_at(addr);
    if (!m) {
        snprintf(buf, sizeof buf, "%llx", (unsigned long long)addr);
        return buf;
    }
    uint64_t off = addr - m->base;
    // Nearest preceding function symbol.
    const Symbol* best = nullptr;
    for (size_t k = 0; k < m->info->symbol_count; k++) {
        const Symbol& s = m->info->symbols[k];
        if (s.imported || s.type != 2 || s.value > off) continue;
        if (!best || s.value > best->value) best = &s;
    }
    if (best && off - best->value < 0x10000)
        snprintf(buf, sizeof buf, "%s+%llx (%s+%llx)", m->info->name, (unsigned long long)off, best->name,
                 (unsigned long long)(off - best->value));
    else
        snprintf(buf, sizeof buf, "%s+%llx", m->info->name, (unsigned long long)off);
    return buf;
}

void backtrace(CPU& c);

// Indirect calls (every blr of the game) look the target up here: the modules' text ranges in a small flat array.
struct FastModule {
    uint64_t base, text_size;
    const Fn* table;
};
FastModule g_fast[4];
size_t g_fast_count = 0;

// The HLE function of thunk `index`, on c (call() for thunk addresses; nce_dispatch for the guest's calls to them).
void hle_invoke(CPU& c, size_t index) {
    if (index >= g_thunks.size()) fatal("call to an HLE thunk never handed out (%zu), lr %s", index, describe(c.x[30]).c_str());
    const Thunk& th = g_thunks[index];
    if (g_trace) log("hle %s", th.name.c_str());
    const bool trace = plugin_trace_active();
    const uint64_t args[6] = {
        c.x[0], c.x[1], c.x[2], c.x[3], c.x[4], c.x[5]
    };
    const char* prev = t_missing_name;
    t_missing_name = th.name.c_str();
    KThread* kt = self_thread();
    if (kt) kt->hle.store(t_missing_name, std::memory_order_relaxed);
    th.fn(c);
    if (trace) {
        log("plugin-trace hle hook=%s target=0x%llx invocation=%llu "
            "name=%s args=[%llx,%llx,%llx,%llx,%llx,%llx] "
            "result=[%llx,%llx]",
            plugin_trace_hook(),
            (unsigned long long)plugin_trace_target(),
            (unsigned long long)plugin_trace_invocation(),
            th.name.c_str(),
            (unsigned long long)args[0],
            (unsigned long long)args[1],
            (unsigned long long)args[2],
            (unsigned long long)args[3],
            (unsigned long long)args[4],
            (unsigned long long)args[5],
            (unsigned long long)c.x[0],
            (unsigned long long)c.x[1]);
    }
    t_missing_name = prev;
    if (kt) kt->hle.store(prev, std::memory_order_relaxed);
}

#if NX_NCE
// Native execution: guest code runs on the host CPU (nce.cpp); only the thunks are host functions.
void call(CPU& c, uint64_t t) {
    if (t - kThunkBase < kThunkSize) return hle_invoke(c, (t - kThunkBase) / 16);
    nce::enter(c, t);
}
#else
void call(CPU& c, uint64_t t) {
    for (size_t k = 0; k < g_fast_count; k++) {
        const FastModule& m = g_fast[k];
        uint64_t off = t - m.base;
        if (off < m.text_size) [[likely]] {
            Fn fn = m.table[off >> 2];
            if (!fn) [[unlikely]] {
                for (int k = 0; k < 31; k += 4)
                    log("  x%-2d %016llx %016llx %016llx %016llx", k, (unsigned long long)c.x[k],
                        (unsigned long long)c.x[k + 1], (unsigned long long)c.x[k + 2],
                        (unsigned long long)(k + 3 < 31 ? c.x[k + 3] : c.x[31]));
                backtrace(c);
                fatal("call into the middle of a function: %s (lr %s)", describe(t).c_str(), describe(c.x[30]).c_str());
            }
            fn(c);
            return;
        }
    }
    uint64_t off = t - kThunkBase;
    if (off < kThunkSize && off / 16 < g_thunks.size()) return hle_invoke(c, off / 16);
    fatal("call to %llx (%s), lr %s", (unsigned long long)t, describe(t).c_str(), describe(c.x[30]).c_str());
}
#endif

void trace_sp(CPU& c, uint64_t pc) {
    log("sp %llx x19 %llx at %s", (unsigned long long)c.x[31], (unsigned long long)c.x[19], describe(pc).c_str());
}

[[noreturn]] void unimpl(CPU& c, uint64_t pc, const char* what) {
    for (int k = 0; k < 31; k += 4)
        log("  x%-2d %016llx %016llx %016llx %016llx", k, (unsigned long long)c.x[k], (unsigned long long)c.x[k + 1],
            (unsigned long long)c.x[k + 2], (unsigned long long)(k + 3 < 32 ? c.x[k + 3] : 0));
    backtrace(c);
    fatal("unimplemented instruction at %s: %s (lr %s)", describe(pc).c_str(), what, describe(c.x[30]).c_str());
}

// ---- loading and linking --------------------------------------------------------------------------------------

uint64_t find_symbol(const char* name) {
    auto it = g_exports.find(name);
    return it == g_exports.end() ? 0 : it->second;
}

// HLE functions that only make sense for recompiled code: natively the game's own run (longjmp unwinds the guest
// stack itself; the SDK switches fibers by switching guest stacks, which native code follows).
static bool recompiled_only(const char* name) {
#if NX_NCE
    static const char* const kNames[] = {"longjmp", "_longjmp", "_ZN2nn2os15InitializeFiberEPNS0_9FiberTypeEPFS2_PvES3_S3_mi",
                                         "_ZN2nn2os13FinalizeFiberEPNS0_9FiberTypeE", "_ZN2nn2os13SwitchToFiberEPNS0_9FiberTypeE"};
    for (const char* n : kNames)
        if (std::strcmp(n, name) == 0) return true;
#else
    (void)name;
#endif
    return false;
}

void load_modules(const ModuleInfo* const* mods, size_t count, const std::string& data_dir,
                  const uint8_t* const* images, size_t optional_index) {
    const size_t first_new_module = g_modules.size();
    const bool has_optional = optional_index < count;

#if NX_NCE
    LoadedModule optional_lm{};
    bool optional_ready = false;

    // Map and NCE-prepare the optional module before publishing its exports.
    // This lets a failed optional module disappear without affecting main/sdk.
    if (has_optional) {
        const ModuleInfo* mi = mods[optional_index];
        if (!mi) fatal("module loader: optional module descriptor at index %zu is null",
                       optional_index);

        // NCE preparation makes optional text RX before relocation.
        // Skip the optional module if any relocation would write into text.
        bool text_relocation = false;
        for (size_t k = 0; k < mi->reloc_count; k++) {
            const uint64_t offset = mi->relocs[k].offset;
            if (offset >= mi->text && offset - mi->text < mi->text_size) {
                text_relocation = true;
                break;
            }
        }

        constexpr uint64_t kOptionalSlotSize = 0x10000000;
        constexpr uint64_t kNceRegionSize = 0x40000;

        const bool arithmetic_ok =
            mi->data <= UINT64_MAX - mi->data_size &&
            mi->bss <= UINT64_MAX - mi->bss_size;

        const uint64_t image_size = arithmetic_ok ? mi->data + mi->data_size : 0;
        const uint64_t bss_end = arithmetic_ok ? mi->bss + mi->bss_size : 0;
        const bool page_alignment_ok =
            arithmetic_ok && bss_end <= UINT64_MAX - 0xFFF;
        const uint64_t size =
            page_alignment_ok ? ((bss_end + 0xFFF) & ~uint64_t(0xFFF)) : 0;
        const bool nce_alignment_ok =
            page_alignment_ok && size <= UINT64_MAX - 0xFFFF;
        const uint64_t nce_offset =
            nce_alignment_ok ? ((size + 0xFFFF) & ~uint64_t(0xFFFF)) : 0;
        const bool slot_arithmetic_ok =
            nce_alignment_ok &&
            mi->base <= UINT64_MAX - kOptionalSlotSize &&
            mi->base + nce_offset <= UINT64_MAX - kNceRegionSize;

        if (text_relocation) {
            log("exefs: optional %s skipped: relocation targets its text section", mi->name);
        } else if (!slot_arithmetic_ok ||
            image_size > size || nce_offset > kOptionalSlotSize ||
            kNceRegionSize > kOptionalSlotSize - nce_offset) {
            log("exefs: optional %s skipped: image/BSS/NCE region exceeds its 256 MiB slot",
                mi->name);
        } else if (!commit(mi->base, size)) {
            log("exefs: optional %s skipped: cannot commit module memory", mi->name);
        } else {
            bool copied = true;
            if (images) {
                std::memcpy(reinterpret_cast<void*>(mi->base), images[optional_index], image_size);
            } else {
                const std::string path = data_dir + "/" + mi->name + ".bin";
                std::ifstream f(path, std::ios::binary);
                if (!f) {
                    log("exefs: optional %s skipped: missing %s", mi->name, path.c_str());
                    copied = false;
                } else {
                    f.read(reinterpret_cast<char*>(mi->base), std::streamsize(image_size));
                    if (uint64_t(f.gcount()) != image_size) {
                        log("exefs: optional %s skipped: incomplete image", mi->name);
                        copied = false;
                    }
                }
            }

            if (copied) {
                vm_set(mi->base + mi->text, mi->text_size, kMemCode, 5);
                vm_set(mi->base + mi->ro, mi->ro_size, kMemCode, 1);
                vm_set(mi->base + mi->data, size - mi->data, kMemCodeData, 3);

                optional_lm = {
                    mi, mi->base, size,
                    mi->func_count ? new Fn[mi->text_size / 4]() : nullptr
                };

                for (size_t k = 0; k < mi->func_count; k++)
                    optional_lm.table[mi->funcs[k].offset / 4] = mi->funcs[k].fn;

                optional_ready = nce::prepare_module_optional(optional_lm);
                if (!optional_ready) {
                    vm_set(mi->base, size, kMemFree, 0);
                    plat::decommit(mi->base, size);
                    log("exefs: optional %s discarded after NCE preparation failure", mi->name);
                    delete[] optional_lm.table;
                    optional_lm = {};
                }
            } else {
                plat::decommit(mi->base, size);
            }
        }
    }
#else
    (void)has_optional;
#endif

    // Map modules in caller-specified link order. The optional module is
    // already mapped and prepared; a failed optional module is simply omitted.
    for (size_t i = 0; i < count; i++) {
#if NX_NCE
        if (has_optional && i == optional_index) {
            if (!optional_ready) continue;
            g_modules.push_back(optional_lm);
            if (g_fast_count < 4 && optional_lm.table)
                g_fast[g_fast_count++] = {optional_lm.base, optional_lm.info->text_size, optional_lm.table};
            const ModuleInfo* mi = optional_lm.info;
            for (size_t k = 0; k < mi->symbol_count; k++) {
                const Symbol& sym = mi->symbols[k];
                if (sym.imported || !sym.name[0] || sym.bind == 0) continue;
                auto it = g_exports.find(sym.name);
                if (it == g_exports.end())
                    g_exports[sym.name] = mi->base + sym.value;
            }
            log("loaded optional %s at %llx (%llu functions, %llu relocs)",
                mi->name, (unsigned long long)mi->base,
                (unsigned long long)mi->func_count,
                (unsigned long long)mi->reloc_count);
            continue;
        }
#endif
        const ModuleInfo* mi = mods[i];
        if (!mi) fatal("module loader: module descriptor at index %zu is null", i);
        const uint64_t image = mi->data + mi->data_size;
        const uint64_t size = ((mi->bss + mi->bss_size) + 0xFFF) & ~0xFFFull;
        if (!commit(mi->base, size)) fatal("cannot commit module %s", mi->name);
        if (images) {
            std::memcpy(reinterpret_cast<void*>(mi->base), images[i], image);
        } else {
            const std::string path = data_dir + "/" + mi->name + ".bin";
            std::ifstream f(path, std::ios::binary);
            if (!f) fatal("missing %s (run tools/nso2bin.py)", path.c_str());
            f.read(reinterpret_cast<char*>(mi->base), std::streamsize(image));
            if (uint64_t(f.gcount()) != image)
                fatal("%s: expected %llx bytes", path.c_str(), (unsigned long long)image);
        }
        vm_set(mi->base + mi->text, mi->text_size, kMemCode, 5);
        vm_set(mi->base + mi->ro, mi->ro_size, kMemCode, 1);
        vm_set(mi->base + mi->data, size - mi->data, kMemCodeData, 3);

        LoadedModule lm{mi, mi->base, size, mi->func_count ? new Fn[mi->text_size / 4]() : nullptr};
        for (size_t k = 0; k < mi->func_count; k++)
            lm.table[mi->funcs[k].offset / 4] = mi->funcs[k].fn;
        g_modules.push_back(lm);
        if (g_fast_count < 4 && lm.table)
            g_fast[g_fast_count++] = {lm.base, mi->text_size, lm.table};

        for (size_t k = 0; k < mi->symbol_count; k++) {
            const Symbol& sym = mi->symbols[k];
            if (sym.imported || !sym.name[0] || sym.bind == 0) continue;
            auto it = g_exports.find(sym.name);
            if (it == g_exports.end() || sym.bind == 1) {
                if (it == g_exports.end()) g_exports[sym.name] = mi->base + sym.value;
            }
        }
        log("loaded %s at %llx (%llu functions, %llu relocs)", mi->name,
            (unsigned long long)mi->base, (unsigned long long)mi->func_count,
            (unsigned long long)mi->reloc_count);
    }

    size_t hle = 0, missing = 0, linked = 0;
    for (size_t index = first_new_module; index < g_modules.size(); index++) {
        auto& lm = g_modules[index];
        const ModuleInfo* mi = lm.info;
        for (size_t k = 0; k < mi->reloc_count; k++) {
            const Reloc& r = mi->relocs[k];
            uint64_t* slot = reinterpret_cast<uint64_t*>(lm.base + r.offset);
            if (r.type == R_AARCH64_RELATIVE) {
                *slot = lm.base + uint64_t(r.addend);
                continue;
            }
            if (r.type != R_AARCH64_GLOB_DAT && r.type != R_AARCH64_JUMP_SLOT &&
                r.type != R_AARCH64_ABS64) {
                log("%s: relocation type %u at %llx not handled", mi->name, r.type,
                    (unsigned long long)r.offset);
                continue;
            }
            const Symbol& sym = mi->symbols[r.sym];
            uint64_t target = 0;
            if (sym.type == 2 || sym.imported) {
                if (hle_lookup(sym.name) && !recompiled_only(sym.name)) {
                    target = hle_address(sym.name);
                    hle++;
                }
            }
            if (!target) {
                target = find_symbol(sym.name);
                if (target) linked++;
            }
            if (!target && !sym.imported) target = lm.base + sym.value;
            if (!target) {
                if (sym.type == 2 || sym.type == 0) target = hle_address(sym.name);
                missing++;
            }
            *slot = target + uint64_t(r.addend);
        }
    }
    log("linked: %zu to HLE, %zu across modules, %zu unresolved", hle, linked, missing);

#if NX_NCE
    for (size_t index = first_new_module; index < g_modules.size(); index++) {
        auto& lm = g_modules[index];
        if (has_optional && optional_ready && lm.base == mods[optional_index]->base)
            continue; // already prepared safely before publishing exports
        nce::prepare_module(lm);
    }
#endif
}

PluginTraceScope::PluginTraceScope(
    const char* hook, uint64_t target, uint64_t invocation)
    : previous_hook_(t_plugin_trace_hook),
      previous_target_(t_plugin_trace_target),
      previous_invocation_(t_plugin_trace_invocation),
      previous_active_(t_plugin_trace_active) {
    t_plugin_trace_hook = hook;
    t_plugin_trace_target = target;
    t_plugin_trace_invocation = invocation;
    t_plugin_trace_active = true;
}
PluginTraceScope::~PluginTraceScope() {
    t_plugin_trace_hook = previous_hook_;
    t_plugin_trace_target = previous_target_;
    t_plugin_trace_invocation = previous_invocation_;
    t_plugin_trace_active = previous_active_;
}
bool plugin_trace_active() { return t_plugin_trace_active; }
const char* plugin_trace_hook() {
    return t_plugin_trace_hook ? t_plugin_trace_hook : "none";
}
uint64_t plugin_trace_target() { return t_plugin_trace_target; }
uint64_t plugin_trace_invocation() { return t_plugin_trace_invocation; }

}  // namespace nx
