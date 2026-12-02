// Boot: map and link the recompiled modules (what rtld does), create the main thread and enter
// nn::init::Start(main thread handle, main module base, init, fini) like rtld's _start.
// The platform's entry point (platform_win.cpp / platform_android.cpp) calls nx::boot().
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#if defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

#include <nx/game.h>
#include <nx/runtime.h>

#include "kernel.h"
#include "platform.h"

#if NX_NCE
#include "game_image.h"
#include "nce/nce.h"
#include "nce/nso.h"
#include "nce/nro.h"
#else
extern const nx::ModuleInfo nx_module_main;
extern const nx::ModuleInfo nx_module_sdk;
#endif

namespace nx {

// The game's two modules: the recompiled ones, or (native execution) the NSOs of the player's exefs.
static const ModuleInfo* g_main = nullptr;
static const ModuleInfo* g_sdk = nullptr;

uint64_t mrs(CPU& c, uint32_t sysreg) {
    switch (sysreg) {
        case 0xDF02:  // CNTVCT_EL0
        case 0xDF01:  // CNTPCT_EL0
            return system_tick();
        case 0xDF00:  // CNTFRQ_EL0
            return 19200000;
        case 0xD807:  // DCZID_EL0: DC ZVA allowed, 64-byte blocks
            return 4;
        case 0xC000:  // MIDR_EL1 (Cortex-A57)
            return 0x411FD071;
        case 0xD801:  // CTR_EL0 (Cortex-A57: 64-byte lines, PIPT instruction cache)
            return 0x8444C004;
        default:
            log("mrs %#x at lr %s", sysreg, describe(c.x[30]).c_str());
            return 0;
    }
}

void msr(CPU& c, uint32_t sysreg, uint64_t value) {
    log("msr %#x = %llx at lr %s", sysreg, (unsigned long long)value, describe(c.x[30]).c_str());
}

// ---- module initializers --------------------------------------------------------------------------------------
// Each module's DT_INIT (at +0x30 in both main and sdk, see .dynamic) registers the module with the libc
// (__nnmusl_init_dso: TLS, unwind info) and runs its init_array, unless the registration reports 1: then the
// constructors are left to the loader and we run them. Registration only works once the program has given nn::os
// a TLS allocator (SetMemoryAllocatorForThreadLocal, in nninitStartup), so rtld's initializer callback does nothing
// and the modules are initialized right before nnMain, SDK first. Static TLS itself comes from the kernel
// (kernel.cpp: a block per thread at TLS region +0x1F0, where nn::os loads TPIDR_EL0 from).
constexpr uint64_t kDtInit = 0x30;

static void call_preserving(CPU& c, uint64_t target) {
    uint64_t saved[13];
    for (int r = 19; r <= 31; r++) saved[r - 19] = c.x[r];
    call(c, target);
    for (int r = 19; r <= 31; r++) c.x[r] = saved[r - 19];
}

// DT_INIT loads the word where it keeps __nnmusl_init_dso's result with `adrp xN, page` ... `ldr w8, [xN, #off]`
// in its first instructions (SDK 9: adjacent; SDK 16: another adrp in between). Follow the adrp targets until
// that load.
static uint64_t init_status_addr(const ModuleInfo& m) {
    uint64_t page[32] = {};
    for (uint64_t pc = m.base + kDtInit; pc < m.base + kDtInit + 0x40; pc += 4) {
        uint32_t w = ld<uint32_t>(pc);
        if ((w & 0x9F000000) == 0x90000000) {  // adrp
            int64_t imm = int64_t(((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)) << 43 >> 31;  // sign-extended << 12
            page[w & 31] = (pc & ~0xFFFull) + uint64_t(imm);
        } else if ((w & 0xFFC0001F) == 0xB9400008 && page[(w >> 5) & 31]) {  // ldr w8, [xN, #imm]
            return page[(w >> 5) & 31] + ((w >> 10) & 0xFFF) * 4;
        }
    }
    fatal("%s: DT_INIT does not load its init status as expected", m.name);
}

// DT_INIT hands __nnmusl_init_dso the module's layout: consecutive GOT slots it loads with adrp + ldr. Slots 13
// and 14 are the start and end of the module's .tdata (checked on SDK 16: Wonder's main 0x359cc18..0x359cc28,
// sdk empty). Returns false when the pattern is not there (SDK 9 modules have no .tdata to worry about).
static bool tdata_range(const ModuleInfo& m, uint64_t& start, uint64_t& end) {
    uint64_t page[32] = {}, lo = ~0ull, hi = 0;
    for (uint64_t pc = m.base + kDtInit; pc < m.base + kDtInit + 0x100; pc += 4) {
        uint32_t w = ld<uint32_t>(pc);
        if ((w & 0x9F000000) == 0x90000000) {  // adrp
            int64_t imm = int64_t(((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)) << 43 >> 31;
            page[w & 31] = (pc & ~0xFFFull) + uint64_t(imm);
        } else if ((w & 0xFFC00000) == 0xF9400000 && page[(w >> 5) & 31]) {  // ldr xT, [xN, #imm]
            uint64_t slot = page[(w >> 5) & 31] + ((w >> 10) & 0xFFF) * 8;
            lo = std::min(lo, slot), hi = std::max(hi, slot);
        }
    }
    if (hi < lo || (hi - lo) / 8 + 1 < 15) return false;
    start = ld<uint64_t>(lo + 13 * 8), end = ld<uint64_t>(lo + 14 * 8);
    return start <= end && end - start <= 0x1000 && start >= m.base && end <= m.base + 0x10000000;
}

static void init_module(CPU& c, const ModuleInfo& m) {
    call_preserving(c, m.base + kDtInit);
    uint32_t status = ld<uint32_t>(init_status_addr(m));
    if (status == 1)
        for (size_t k = 0; k < m.init_count; k++) call_preserving(c, m.base + m.init_array[k]);
    log("%s constructors: %zu", m.name, status == 1 ? m.init_count : 0);
}

static void rtld_init(CPU&) {}
static void rtld_fini(CPU&) {}
static void rtld_mark(CPU&) {}

// longjmp(buf, val): unwinds the host stack to the recompiled function that called setjmp on buf.
static void long_jmp(CPU& c) { throw LongJmp{c.x[0], uint32_t(c.x[1])}; }

static void process_return(CPU&) {
    log("nn::init::Start returned");
    plat::exit_process(0);
}

NX_HLE("longjmp", long_jmp);
NX_HLE("_longjmp", long_jmp);
NX_HLE("__rtld_init", rtld_init);
NX_HLE("__rtld_fini", rtld_fini);
NX_HLE("__rtld_mark", rtld_mark);
NX_HLE("__process_return", process_return);


#if NX_NCE
namespace {

static uint64_t g_skyline_function_hook_requests = 0;
static uint64_t g_skyline_inline_hook_requests = 0;
static uint64_t g_skyline_inline_hooks_installed = 0;

static uint64_t g_skyline_hook_target_log_count = 0;
static uint64_t g_skyline_function_hook_log_count = 0;
static uint64_t g_skyline_inline_hook_log_count = 0;
static uint64_t g_skyline_inline_callback_log_count = 0;

enum class SkylineHookMode {
    Off,
    Passthrough,
    Full
};

static SkylineHookMode g_skyline_hook_mode =
    SkylineHookMode::Full;
static bool g_skyline_hook_mode_loaded = false;
static bool g_skyline_plugin_trace_enabled = false;
static bool g_skyline_per_hit_logs_enabled = false;

static void skyline_load_debug_settings() {
    const auto directory =
        std::filesystem::u8path(plat::data_root()) / "p5r";
    const auto plugin_trace_path = directory / "skyline_plugin_trace.txt";
    const auto per_hit_path = directory / "skyline_per_hit_logs.txt";

    std::error_code ec;
    g_skyline_plugin_trace_enabled =
        std::filesystem::is_regular_file(plugin_trace_path, ec) && !ec;
    ec.clear();
    g_skyline_per_hit_logs_enabled =
        std::filesystem::is_regular_file(per_hit_path, ec) && !ec;

    for (const char* filename : {
             "skyline_inline_override.txt", "skyline_poke.txt",
             "skyline_plugin_trace.txt", "skyline_per_hit_logs.txt"}) {
        ec.clear();
        const auto path = directory / filename;
        if (std::filesystem::is_regular_file(path, ec) && !ec)
            log("WARNING: skyline debug file active: %s",
                path.string().c_str());
    }

    log("skyline: debug settings plugin-trace=%s per-hit-logs=%s",
        g_skyline_plugin_trace_enabled ? "on" : "off",
        g_skyline_per_hit_logs_enabled ? "on" : "off");
}

static bool skyline_hook_log_due(uint64_t& total) {
    ++total;
    return g_skyline_per_hit_logs_enabled &&
        (total <= 20 || total % 10000 == 0);
}

static const char* skyline_hook_mode_name() {
    switch (g_skyline_hook_mode) {
        case SkylineHookMode::Off: return "off";
        case SkylineHookMode::Passthrough: return "passthrough";
        case SkylineHookMode::Full: return "full";
    }
    return "full";
}

static void skyline_load_hook_mode() {
    if (g_skyline_hook_mode_loaded)
        return;

    g_skyline_hook_mode_loaded = true;
    const auto path =
        std::filesystem::u8path(plat::data_root()) /
        "p5r" / "skyline_hook_mode.txt";

    std::ifstream file(path);
    std::string value;
    if (file >> value) {
        if (value == "off")
            g_skyline_hook_mode = SkylineHookMode::Off;
        else if (value == "passthrough")
            g_skyline_hook_mode = SkylineHookMode::Passthrough;
        else if (value == "full")
            g_skyline_hook_mode = SkylineHookMode::Full;
    }

    log("skyline: hook mode=%s config=%s",
        skyline_hook_mode_name(), path.string().c_str());
}

static bool skyline_plugin_phase_before_ctors() {
    static bool loaded = false;
    static bool before_ctors = true;

    if (!loaded) {
        loaded = true;
        const auto path =
            std::filesystem::u8path(plat::data_root()) /
            "p5r" / "skyline_plugin_phase.txt";

        std::ifstream file(path);
        std::string value;
        if (file >> value) {
            if (value == "after_ctors")
                before_ctors = false;
            else if (value == "before_ctors")
                before_ctors = true;
        }

        log("skyline: plugin phase=%s config=%s",
            before_ctors ? "before_ctors" : "after_ctors",
            path.string().c_str());
    }

    return before_ctors;
}

template <typename T>
bool nro_read(const std::vector<uint8_t>& image, uint64_t offset, T& value) {
    if (offset > image.size() || sizeof(T) > image.size() - offset)
        return false;
    std::memcpy(&value, image.data() + offset, sizeof(T));
    return true;
}

struct NroDynamicSymbol {
    uint32_t name;
    uint8_t info;
    uint8_t other;
    uint16_t section;
    uint64_t value;
    uint64_t size;
};
static_assert(sizeof(NroDynamicSymbol) == 24);

static bool module_exports(const ModuleInfo* module, const char* name) {
    if (!module || !name || !*name)
        return false;

    for (size_t i = 0; i < module->symbol_count; ++i) {
        const Symbol& symbol = module->symbols[i];
        if (!symbol.imported && symbol.bind != 0 && symbol.name &&
            std::strcmp(symbol.name, name) == 0)
            return true;
    }
    return false;
}


struct SkylinePluginRuntime {
    std::string name;
    std::unique_ptr<nce::NroImage> nro;
    std::vector<std::string> names;
    std::vector<Symbol> symbols;
    std::vector<Reloc> relocs;
    ModuleInfo info{};
    uint64_t base = 0;
    uint64_t mapped_size = 0;

    uint64_t dt_init = 0;
    uint64_t dt_init_array = 0;
    uint64_t dt_init_array_size = 0;

    size_t imports_plugin = 0, imports_hle = 0;
    size_t imports_main = 0, imports_sdk = 0, imports_unresolved = 0;

    size_t reloc_relative = 0, reloc_glob_dat = 0;
    size_t reloc_jump_slot = 0, reloc_abs64 = 0;
    std::vector<std::string> option_diff;
};

static std::vector<std::unique_ptr<SkylinePluginRuntime>> g_skyline_plugins;

static bool guest_range_ok(
    uint64_t address, uint64_t length, uint32_t permission);

static bool skyline_plugin_text_address(uint64_t address) {
    if (!address || (address & 3))
        return false;

    for (const auto& owned : g_skyline_plugins) {
        if (!owned)
            continue;

        const SkylinePluginRuntime& plugin = *owned;
        const uint64_t begin = plugin.base + plugin.info.text;

        if (plugin.info.text_size &&
            address >= begin &&
            address - begin < plugin.info.text_size &&
            guest_range_ok(address, sizeof(uint32_t), 1))
            return true;
    }
    return false;
}

static SkylinePluginRuntime* skyline_plugin_from_address(
    uint64_t address, bool return_address = false) {
    if (return_address && address >= 4)
        address -= 4;

    for (const auto& owned : g_skyline_plugins) {
        if (!owned)
            continue;

        SkylinePluginRuntime& plugin = *owned;
        const uint64_t begin = plugin.base + plugin.info.text;
        if (plugin.info.text_size && address >= begin &&
            address - begin < plugin.info.text_size)
            return &plugin;
    }

    return nullptr;
}

static SkylinePluginRuntime* skyline_plugin_containing_address(
    uint64_t address) {
    for (const auto& owned : g_skyline_plugins) {
        if (!owned)
            continue;

        SkylinePluginRuntime& plugin = *owned;
        const struct {
            uint64_t offset;
            uint64_t size;
        } ranges[] = {
            {plugin.info.text, plugin.info.text_size},
            {plugin.info.ro, plugin.info.ro_size},
            {plugin.info.data, plugin.info.data_size},
            {plugin.info.bss, plugin.info.bss_size},
        };

        for (const auto& range : ranges) {
            if (!range.size || range.offset > UINT64_MAX - plugin.base)
                continue;
            const uint64_t begin = plugin.base + range.offset;
            if (range.size > UINT64_MAX - begin)
                continue;
            if (address >= begin && address - begin < range.size)
                return &plugin;
        }
    }
    return nullptr;
}

static bool skyline_module_contains(
    const ModuleInfo* module, uint64_t address) {
    if (!module)
        return false;

    const struct {
        uint64_t offset;
        uint64_t size;
    } ranges[] = {
        {module->text, module->text_size},
        {module->ro, module->ro_size},
        {module->data, module->data_size},
        {module->bss, module->bss_size},
    };

    for (const auto& range : ranges) {
        if (!range.size || range.offset > UINT64_MAX - module->base)
            continue;
        const uint64_t begin = module->base + range.offset;
        if (range.size > UINT64_MAX - begin)
            continue;
        if (address >= begin && address - begin < range.size)
            return true;
    }
    return false;
}

static std::string skyline_module_address(uint64_t address) {
    const char* name = nullptr;
    uint64_t base = 0;

    if (SkylinePluginRuntime* plugin =
            skyline_plugin_containing_address(address)) {
        name = plugin->name.c_str();
        base = plugin->base;
    } else if (skyline_module_contains(g_main, address)) {
        name = "main";
        base = g_main->base;
    } else if (skyline_module_contains(g_sdk, address)) {
        name = "sdk";
        base = g_sdk->base;
    }

    char result[192]{};
    if (name) {
        std::snprintf(result, sizeof(result),
            "0x%016llx (%s base=0x%016llx offset=0x%llx)",
            (unsigned long long)address, name,
            (unsigned long long)base,
            (unsigned long long)(address - base));
    } else {
        std::snprintf(result, sizeof(result), "0x%016llx",
            (unsigned long long)address);
    }
    return result;
}

static std::string skyline_plugin_address_label(
    uint64_t address, bool return_address = false) {
    SkylinePluginRuntime* plugin =
        skyline_plugin_from_address(address, return_address);
    if (!plugin)
        return "non-plugin";

    uint64_t adjusted = address;
    if (return_address && adjusted >= 4)
        adjusted -= 4;

    char offset[32]{};
    std::snprintf(offset, sizeof(offset), "+0x%llx",
        (unsigned long long)(adjusted - plugin->base));
    return plugin->name + offset;
}

static void skyline_record_option(
    uint64_t caller, bool return_address, const std::string& entry) {
    SkylinePluginRuntime* plugin =
        skyline_plugin_from_address(caller, return_address);
    if (plugin)
        plugin->option_diff.push_back(entry);
}

static void skyline_report_option_diff(
    const SkylinePluginRuntime& plugin) {
    log("skyline: option-diff begin plugin=%s plugin_base=0x%016llx "
        "main_base=0x%016llx sdk_base=0x%016llx "
        "address_format=absolute offset_base=module_load_base entries=%zu",
        plugin.name.c_str(),
        (unsigned long long)plugin.base,
        (unsigned long long)(g_main ? g_main->base : 0),
        (unsigned long long)(g_sdk ? g_sdk->base : 0),
        plugin.option_diff.size());

    for (size_t i = 0; i < plugin.option_diff.size(); ++i)
        log("skyline: option-diff plugin=%s [%zu] %s",
            plugin.name.c_str(), i + 1,
            plugin.option_diff[i].c_str());

    nce::log_hook_stats(plugin.name.c_str());

    log("skyline: option-diff end plugin=%s",
        plugin.name.c_str());
}

static bool skyline_plugin_allowed(const std::string& filename) {
    static bool loaded = false;
    static bool restricted = false;
    static std::vector<std::string> allowed;

    if (!loaded) {
        loaded = true;

        const auto path =
            std::filesystem::u8path(plat::data_root()) /
            "p5r" / "skyline_plugins.txt";

        std::ifstream file(path);
        std::string line;

        while (std::getline(file, line)) {
            const size_t first = line.find_first_not_of(" \t\r\n");
            if (first == std::string::npos)
                continue;

            const size_t last = line.find_last_not_of(" \t\r\n");
            line = line.substr(first, last - first + 1);

            if (line.empty() || line[0] == '#')
                continue;

            allowed.push_back(line);
        }

        restricted = !allowed.empty();

        if (restricted) {
            log("skyline: plugin allowlist loaded: %zu filename(s)",
                allowed.size());
        } else {
            log("skyline: plugin allowlist disabled (missing or empty)");
        }
    }

    return !restricted ||
        std::find(allowed.begin(), allowed.end(), filename) != allowed.end();
}

static uint64_t g_skyline_next_slot = 0;
static void run_skyline_plugins(CPU& c);

static constexpr uint64_t kSkylinePluginBase = 0x4030000000ull;
static constexpr uint64_t kSkylinePluginSlotSize = 0x10000000ull;
static constexpr uint64_t kSkylinePluginSlotCount = 4;

// These compatibility handlers emulate game SDK behavior, not general Skyline APIs.
static bool skyline_game_hle(const char* name) {
    if (!name)
        return false;
    return std::strncmp(name, "_ZN2nn3ngc", 10) == 0 ||
        std::strcmp(name, "_ZN2nn2fs29QueryMountSystemDataCacheSizeEPmNS_3ncm12SystemDataIdE") == 0 ||
        std::strcmp(name, "_ZN2nn2fs15MountSystemDataEPKcNS_3ncm12SystemDataIdEPvm") == 0;
}

static uint64_t skyline_module_symbol(const ModuleInfo* module,
                                      const char* name) {
    if (!module || !name || !*name)
        return 0;

    for (size_t i = 0; i < module->symbol_count; ++i) {
        const Symbol& sym = module->symbols[i];
        if (!sym.imported && sym.bind != 0 && sym.name &&
            std::strcmp(sym.name, name) == 0)
            return module->base + sym.value;
    }
    return 0;
}


static bool guest_range_ok(
    uint64_t address,
    uint64_t length,
    uint32_t permission
) {
    if (!address || !length || address > UINT64_MAX - length)
        return false;

    const uint64_t end = address + length;
    uint64_t cursor = address;

    while (cursor < end) {
        const VmInfo region = vm_query(cursor);

        if (region.state == kMemFree ||
            region.state == kMemInaccessible ||
            (region.perm & permission) != permission ||
            !region.size ||
            cursor < region.addr ||
            region.addr > UINT64_MAX - region.size) {
            return false;
        }

        const uint64_t region_end = region.addr + region.size;
        if (region_end <= cursor)
            return false;

        cursor = std::min(end, region_end);
    }

    return true;
}

static bool skyline_main_text_target(uint64_t target) {
    if (!g_main || !g_main->text_size)
        return false;

    const uint64_t begin = g_main->base + g_main->text;
    return target >= begin && target - begin < g_main->text_size;
}

static bool skyline_executable_address(uint64_t target) {
    if (!target || (target & 3))
        return false;

    if (skyline_main_text_target(target) ||
        skyline_plugin_text_address(target))
        return true;

    if (g_sdk && g_sdk->text_size) {
        const uint64_t begin = g_sdk->base + g_sdk->text;
        if (target >= begin && target - begin < g_sdk->text_size)
            return true;
    }

    return false;
}

static const char* skyline_pc_relative_kind(uint32_t insn) {
    if ((insn & 0x1F000000u) == 0x10000000u) return "ADR/ADRP";
    if ((insn & 0x7C000000u) == 0x14000000u) return "B/BL";
    if ((insn & 0x3B000000u) == 0x18000000u) return "literal-load";
    if ((insn & 0xFF000010u) == 0x54000000u) return "B.cond";
    if ((insn & 0x7E000000u) == 0x34000000u) return "CBZ/CBNZ";
    if ((insn & 0x7E000000u) == 0x36000000u) return "TBZ/TBNZ";
    return "other/non-PC-relative";
}

static void skyline_log_hook_target(const char* hook, uint64_t target) {
    if (!skyline_main_text_target(target))
        return;

    const bool emit =
        skyline_hook_log_due(g_skyline_hook_target_log_count);
    const uint64_t event = g_skyline_hook_target_log_count;

    if (!guest_range_ok(target, sizeof(uint32_t), 1)) {
        if (emit)
            log("skyline: hook-target event=%llu total=%llu %s target=%llx "
                "is in main text but unreadable",
                (unsigned long long)event,
                (unsigned long long)event,
                hook, (unsigned long long)target);
        return;
    }

    uint32_t instruction = 0;
    std::memcpy(&instruction,
        reinterpret_cast<const void*>(target), sizeof(instruction));

    if (emit)
        log("skyline: hook-target event=%llu total=%llu %s "
            "main-text target=%llx first_insn=%08x pc_relative=%s",
            (unsigned long long)event,
            (unsigned long long)event,
            hook, (unsigned long long)target, instruction,
            skyline_pc_relative_kind(instruction));
}

static void skyline_get_region(CPU& c) {
    const uint64_t requested = c.x[0];
    uint64_t result = 0;

    if (g_main) {
        switch (requested) {
            case 0: result = g_main->base + g_main->text; break;
            case 1: result = g_main->base + g_main->ro; break;
            case 2: result = g_main->base + g_main->data; break;
            case 3: result = g_main->base + g_main->bss; break;
            case 4: result = kHeapBase; break;
            default: break;
        }
    }

    c.x[0] = result;

    log("skyline: getRegionAddress region=%llu -> %llx",
        (unsigned long long)requested,
        (unsigned long long)result
    );
}


static uint64_t g_skyline_memcpy_log_count = 0;

struct SkylinePatchWatch {
    uint64_t address = 0;
    std::string label;
    std::vector<uint8_t> expected;
};

static std::mutex g_skyline_patch_watch_lock;
static std::vector<SkylinePatchWatch> g_skyline_patch_watches;
static bool g_skyline_patch_watcher_started = false;

static std::string skyline_patch_value(
    const std::vector<uint8_t>& bytes) {
    char value[32]{};

    if (bytes.size() == sizeof(uint64_t)) {
        uint64_t pointer = 0;
        std::memcpy(&pointer, bytes.data(), sizeof(pointer));
        std::snprintf(value, sizeof(value), "0x%016llx",
            (unsigned long long)pointer);
        return value;
    }

    std::string result = "[";
    const size_t count = std::min<size_t>(bytes.size(), 16);
    char byte[4]{};

    for (size_t i = 0; i < count; ++i) {
        std::snprintf(byte, sizeof(byte), "%02x%s",
            bytes[i], i + 1 < count ? " " : "");
        result += byte;
    }

    if (bytes.size() > count)
        result += " ...";

    result += "]";
    return result;
}

static void skyline_patch_watcher(void*) {
    plat::set_thread_name("skyline-patch-watch");

    for (;;) {
        plat::sleep_ns(10'000'000'000LL);

        std::lock_guard lock(g_skyline_patch_watch_lock);

        for (auto& patch : g_skyline_patch_watches) {
            if (!guest_range_ok(
                    patch.address, patch.expected.size(), 1))
                continue;

            std::vector<uint8_t> current(patch.expected.size());
            std::memcpy(current.data(),
                reinterpret_cast<const void*>(patch.address),
                current.size());

            if (current == patch.expected)
                continue;

            log("skyline: patch %s changed from %s to %s",
                patch.label.c_str(),
                skyline_patch_value(patch.expected).c_str(),
                skyline_patch_value(current).c_str());

            // Compare the next interval against the newly observed value.
            patch.expected = std::move(current);
        }
    }
}

static void skyline_watch_patch(
    uint64_t address, const std::string& label,
    const uint8_t* bytes, size_t size) {
    if (!address || !bytes || !size)
        return;

    bool start_watcher = false;

    {
        std::lock_guard lock(g_skyline_patch_watch_lock);

        auto found = std::find_if(
            g_skyline_patch_watches.begin(),
            g_skyline_patch_watches.end(),
            [address, size](const SkylinePatchWatch& patch) {
                return patch.address == address &&
                       patch.expected.size() == size;
            });

        if (found == g_skyline_patch_watches.end()) {
            SkylinePatchWatch patch;
            patch.address = address;
            patch.label = label;
            patch.expected.assign(bytes, bytes + size);
            g_skyline_patch_watches.push_back(std::move(patch));
        } else {
            found->label = label;
            found->expected.assign(bytes, bytes + size);
        }

        if (!g_skyline_patch_watcher_started) {
            g_skyline_patch_watcher_started = true;
            start_watcher = true;
        }
    }

    if (start_watcher)
        plat::start_thread(
            skyline_patch_watcher, nullptr, 1024 * 1024);
}

static void skyline_memcpy(CPU& c) {
    const uint64_t dst = c.x[0];
    const uint64_t src = c.x[1];
    const uint64_t requested_size = c.x[2];
    const uint64_t caller = c.x[30];
    const uint64_t event = ++g_skyline_memcpy_log_count;
    const bool emit = g_skyline_per_hit_logs_enabled &&
                      (event <= 200 || event % 1000 == 0);

    auto reject = [&](const char* reason) {
        c.x[0] = 1;
        if (emit)
            log("skyline: sky_memcpy #%llu rejected: %s dst=%llx src=%llx size=%llu caller=%s",
                (unsigned long long)event, reason,
                (unsigned long long)dst, (unsigned long long)src,
                (unsigned long long)requested_size,
                describe(caller).c_str());
    };

    if (!requested_size || requested_size > 0x10000 ||
        dst > UINT64_MAX - requested_size ||
        src > UINT64_MAX - requested_size) {
        reject("invalid size or address");
        return;
    }

    const size_t size = static_cast<size_t>(requested_size);
    if (!guest_range_ok(src, size, 1)) {
        reject("source is unreadable");
        return;
    }

    enum class Segment { None, Text, Ro, Data };
    Segment segment = Segment::None;
    const SkylinePluginRuntime* owner = nullptr;
    std::string owner_name;
    bool main_owner = false;
    uint64_t segment_offset = 0;

    for (const auto& owned : g_skyline_plugins) {
        if (!owned)
            continue;

        const SkylinePluginRuntime& plugin = *owned;
        if (plugin.info.data_size >
            UINT64_MAX - plugin.info.bss_size)
            continue;

        const uint64_t data_extent =
            plugin.info.data_size + plugin.info.bss_size;

        const struct {
            uint64_t offset;
            uint64_t size;
            Segment kind;
        } ranges[] = {
            {plugin.info.text, plugin.info.text_size, Segment::Text},
            {plugin.info.ro, plugin.info.ro_size, Segment::Ro},
            {plugin.info.data, data_extent, Segment::Data},
        };

        for (const auto& range : ranges) {
            if (!range.size || range.offset > UINT64_MAX - plugin.base)
                continue;

            const uint64_t begin = plugin.base + range.offset;
            if (dst >= begin && dst - begin <= range.size &&
                requested_size <= range.size - (dst - begin)) {
                owner = &plugin;
                owner_name = plugin.name;
                segment = range.kind;
                segment_offset = dst - begin;
                break;
            }
        }

        if (owner)
            break;
    }

    // Also accept validated destinations inside the main game module.
    // The loader maps main data through the page-aligned end of BSS.
    if (!owner && g_main) {
        uint64_t mapped_end = 0;

        if (g_main->bss <= UINT64_MAX - g_main->bss_size) {
            const uint64_t bss_end = g_main->bss + g_main->bss_size;

            if (bss_end <= UINT64_MAX - 0xFFF)
                mapped_end = (bss_end + 0xFFF) & ~uint64_t(0xFFF);
        }

        if (mapped_end >= g_main->data) {
            const struct {
                uint64_t offset;
                uint64_t size;
                Segment kind;
            } ranges[] = {
                {g_main->text, g_main->text_size, Segment::Text},
                {g_main->ro, g_main->ro_size, Segment::Ro},
                {g_main->data, mapped_end - g_main->data, Segment::Data},
            };

            for (const auto& range : ranges) {
                if (!range.size ||
                    range.offset > UINT64_MAX - g_main->base)
                    continue;

                const uint64_t begin = g_main->base + range.offset;

                if (dst >= begin && dst - begin <= range.size &&
                    requested_size <= range.size - (dst - begin)) {
                    main_owner = true;
                    owner_name = "main";
                    segment = range.kind;
                    segment_offset = dst - begin;
                    break;
                }
            }
        }
    }

    if (!owner && !main_owner) {
        reject("destination is not wholly inside a loaded plugin or main-module segment");
        return;
    }

    const bool is_data = segment == Segment::Data;
    if (!guest_range_ok(dst, size, is_data ? 3 : 1)) {
        reject(is_data
            ? "data destination is not writable"
            : "text/ro destination is not readable");
        return;
    }

    uint8_t before[16]{};
    uint8_t after[16]{};
    const size_t preview_size = std::min<size_t>(size, sizeof(before));
    std::memcpy(before, reinterpret_cast<const void*>(dst), preview_size);

    if (g_skyline_hook_mode != SkylineHookMode::Full) {
        c.x[0] = 1;
        if (emit)
            log("skyline: sky_memcpy #%llu mode=%s no-write module=%s segment=%s+%llx size=%llu caller=%s",
                (unsigned long long)event, skyline_hook_mode_name(),
                owner_name.c_str(),
                segment == Segment::Text ? "text" :
                    segment == Segment::Ro ? "ro" : "data",
                (unsigned long long)segment_offset,
                (unsigned long long)requested_size,
                describe(caller).c_str());
        return;
    }

    uint64_t requested_pointer = 0;
    const bool pointer_write =
        is_data && size == sizeof(uint64_t) && (dst & 7) == 0;

    if (pointer_write)
        std::memcpy(&requested_pointer,
            reinterpret_cast<const void*>(src), sizeof(requested_pointer));

    bool used_rwx = false;
    bool success = false;

    if (is_data) {
        std::memcpy(reinterpret_cast<void*>(dst),
                    reinterpret_cast<const void*>(src), size);
        success = true;
    } else {
        success = nce::write_code_checked(
            dst, reinterpret_cast<const void*>(src), size,
            segment == Segment::Text, &used_rwx);
    }

    if (!success) {
        reject("could not obtain temporary write permission");
        return;
    }

    const uint64_t module_base =
        owner ? owner->base : (main_owner ? g_main->base : 0);

    bool pointer_veneer_installed = false;
    uint64_t pointer_veneer = 0;

    if (pointer_write && skyline_executable_address(requested_pointer)) {
        char pointer_label[160]{};
        std::snprintf(pointer_label, sizeof(pointer_label), "%s+0x%llx",
            owner_name.c_str(),
            (unsigned long long)segment_offset);

        pointer_veneer = nce::counting_veneer(
            module_base, dst, requested_pointer, pointer_label);

        if (pointer_veneer) {
            std::memcpy(reinterpret_cast<void*>(dst),
                &pointer_veneer, sizeof(pointer_veneer));
            pointer_veneer_installed = true;
        } else {
            log("skyline: pointer counter unavailable for %s; original pointer retained",
                pointer_label);
        }
    }

    std::memcpy(after, reinterpret_cast<const void*>(dst), preview_size);
    c.x[0] = 0;

    uint64_t segment_module_offset = segment_offset;
    if (owner) {
        segment_module_offset += segment == Segment::Text
            ? owner->info.text
            : segment == Segment::Ro ? owner->info.ro : owner->info.data;
    } else if (g_main) {
        segment_module_offset += segment == Segment::Text
            ? g_main->text
            : segment == Segment::Ro ? g_main->ro : g_main->data;
    }
    const uint64_t segment_base =
        module_base ? module_base + segment_module_offset - segment_offset : 0;

    char patch_label[256]{};
    std::snprintf(patch_label, sizeof(patch_label),
        "%s+0x%llx(base=0x%016llx addr=0x%016llx)",
        owner_name.c_str(),
        (unsigned long long)segment_module_offset,
        (unsigned long long)module_base,
        (unsigned long long)dst);

    std::vector<uint8_t> written(size);
    std::memcpy(written.data(),
        reinterpret_cast<const void*>(dst), size);

    // Watch the value actually left in the slot (the veneer, if installed).
    skyline_watch_patch(
        dst, patch_label, written.data(), written.size());

    uint64_t hash = 1469598103934665603ull;
    for (uint8_t byte : written) {
        hash ^= byte;
        hash *= 1099511628211ull;
    }

    char option[512]{};

    if (pointer_write) {
        std::snprintf(option, sizeof(option),
            "sky_memcpy dst=0x%016llx module=%s module_base=0x%016llx "
            "segment_base=0x%016llx offset_base=module_base "
            "module_offset=0x%llx segment_offset=0x%llx size=%zu "
            "value=0x%016llx stored=0x%016llx hash=%016llx",
            (unsigned long long)dst, owner_name.c_str(),
            (unsigned long long)module_base,
            (unsigned long long)segment_base,
            (unsigned long long)segment_module_offset,
            (unsigned long long)segment_offset, size,
            (unsigned long long)requested_pointer,
            (unsigned long long)(pointer_veneer_installed
                ? pointer_veneer : requested_pointer),
            (unsigned long long)hash);
    } else {
        std::snprintf(option, sizeof(option),
            "sky_memcpy dst=0x%016llx module=%s module_base=0x%016llx "
            "segment_base=0x%016llx offset_base=module_base "
            "module_offset=0x%llx segment_offset=0x%llx size=%zu "
            "bytes=%s hash=%016llx",
            (unsigned long long)dst, owner_name.c_str(),
            (unsigned long long)module_base,
            (unsigned long long)segment_base,
            (unsigned long long)segment_module_offset,
            (unsigned long long)segment_offset, size,
            skyline_patch_value(written).c_str(),
            (unsigned long long)hash);
    }

    skyline_record_option(caller, true, option);

    if (emit) {
        char before_hex[16 * 3 + 1]{};
        char after_hex[16 * 3 + 1]{};
        for (size_t i = 0; i < preview_size; ++i) {
            std::snprintf(before_hex + i * 3,
                sizeof(before_hex) - i * 3, "%02x%s",
                before[i], i + 1 < preview_size ? " " : "");
            std::snprintf(after_hex + i * 3,
                sizeof(after_hex) - i * 3, "%02x%s",
                after[i], i + 1 < preview_size ? " " : "");
        }

        log("skyline: sky_memcpy #%llu module=%s segment=%s+%llx size=%llu "
            "write=%s before=[%s] after=[%s] caller=%s",
            (unsigned long long)event, owner_name.c_str(),
            segment == Segment::Text ? "text" :
                segment == Segment::Ro ? "ro" : "data",
            (unsigned long long)segment_offset,
            (unsigned long long)requested_size,
            is_data ? "data-memcpy" : (used_rwx ? "RWX" : "RW-fallback"),
            before_hex, after_hex, describe(caller).c_str());
    }
}


static void skyline_tcp_send_raw(CPU& c) {
    if (!g_skyline_plugin_trace_enabled)
        return;

    static uint64_t sequence = 0;
    const uint64_t address = c.x[0];
    const uint64_t requested_length = c.x[1];
    const uint64_t write_sequence = ++sequence;
    static uint64_t marker_log_count = 0;
    const uint64_t marker_event = ++marker_log_count;
    const bool emit_marker = marker_event <= 200 || marker_event % 1000 == 0;
    constexpr size_t kMaxLogBytes = 1024;

    const size_t count = static_cast<size_t>(
        std::min<uint64_t>(requested_length, kMaxLogBytes)
    );

    if (count && !guest_range_ok(address, count, 1)) {
        if (emit_marker)
            log("skyline: TCP write #%llu buffer=%llx length=%llu unreadable",
                (unsigned long long)write_sequence,
                (unsigned long long)address,
                (unsigned long long)requested_length);
        return;
    }

    char raw[kMaxLogBytes]{};
    if (count)
        std::memcpy(raw, reinterpret_cast<const void*>(address), count);

    const size_t preview_count = std::min<size_t>(count, 48);
    char hex[48 * 3 + 1]{};
    char ascii[49]{};

    for (size_t i = 0; i < preview_count; ++i) {
        const unsigned char ch = static_cast<unsigned char>(raw[i]);
        const size_t offset = i * 3;
        std::snprintf(
            hex + offset, sizeof(hex) - offset,
            "%02x%s", ch, i + 1 < preview_count ? " " : ""
        );
        ascii[i] = ch >= 0x20 && ch <= 0x7e
            ? static_cast<char>(ch) : '.';
    }

    if (emit_marker)
        log("skyline: TCP write #%llu buffer=%llx length=%llu read=%zu "
            "preview_hex=[%s] preview_ascii=\"%s\"%s",
            (unsigned long long)write_sequence,
            (unsigned long long)address,
            (unsigned long long)requested_length,
            count, hex, ascii,
            requested_length > kMaxLogBytes ? " (truncated at 1024 bytes)" : "");

    size_t printable_count = count;
    while (printable_count &&
           (raw[printable_count - 1] == '\r' ||
            raw[printable_count - 1] == '\n')) {
        --printable_count;
    }

    std::string sanitized;
    sanitized.reserve(printable_count);
    for (size_t i = 0; i < printable_count; ++i) {
        const unsigned char ch = static_cast<unsigned char>(raw[i]);
        sanitized.push_back(
            ch >= 0x20 && ch <= 0x7e ? static_cast<char>(ch) : '.'
        );
    }
    if (emit_marker)
        log("plugin: %s", sanitized.c_str());
}
static void skyline_a64_hook_function(CPU& c) {
    ++g_skyline_function_hook_requests;

    const uint64_t target = c.x[0];
    const uint64_t replacement = c.x[1];
    const uint64_t result_slot = c.x[2];
    const uint64_t caller = c.x[30];
    const std::string caller_owner = skyline_plugin_address_label(caller, true);

    skyline_record_option(caller, true,
        "A64HookFunction caller=" + skyline_module_address(caller) +
        " target=" + skyline_module_address(target) +
        " replacement=" + skyline_module_address(replacement));

    skyline_log_hook_target("A64HookFunction", target);
    if (g_skyline_per_hit_logs_enabled)
        log("skyline: hook-register api=A64HookFunction owner=%s caller=%llx "
            "target=%s replacement=%s",
            caller_owner.c_str(), (unsigned long long)caller,
            describe(target).c_str(),
            skyline_plugin_address_label(replacement).c_str());

    ++g_skyline_function_hook_log_count;
    const bool emit = g_skyline_per_hit_logs_enabled;
    const uint64_t event = g_skyline_function_hook_log_count;

    if ((result_slot & 7) != 0 ||
        !guest_range_ok(result_slot, sizeof(uint64_t), 3)) {
        if (emit)
            log("skyline: A64HookFunction event=%llu invalid result slot=%llx",
                (unsigned long long)event,
                (unsigned long long)result_slot);
        return;
    }

    uint64_t original = target;
    const char* status = "passthrough";

    if (g_skyline_hook_mode == SkylineHookMode::Off) {
        status = "disabled";
    } else if (g_skyline_hook_mode == SkylineHookMode::Full) {
        if (!skyline_plugin_text_address(replacement)) {
            status = "invalid replacement";
        } else {
            const uint64_t trampoline =
                nce::hook_guest(target, replacement);

            if (trampoline) {
                original = trampoline;
                status = "installed";
            } else {
                status = "hook rejected";
            }
        }
    }

    std::memcpy(
        reinterpret_cast<void*>(result_slot),
        &original,
        sizeof(original)
    );

    if (emit)
        log("skyline: A64HookFunction event=%llu status=%s "
            "target=%llx replacement=%llx original=%llx mode=%s",
            (unsigned long long)event,
            status,
            (unsigned long long)target,
            (unsigned long long)replacement,
            (unsigned long long)original,
            skyline_hook_mode_name());
}


struct alignas(16) SkylineInlineCtx {
    uint64_t x[31];
    uint64_t sp;
    V128 v[32];
};
static_assert(sizeof(SkylineInlineCtx) == 0x300);

static uint64_t g_skyline_bl_inline_invocations = 0;

static void skyline_log_inline_ctx_diff(
    const char* hook, uint64_t target, uint64_t invocation,
    const uint64_t* before_x, uint64_t before_sp, const V128* before_v,
    const SkylineInlineCtx& after) {
    log("skyline: inline-diff begin hook=%s target=%s invocation=%llu "
        "comparison=InlineCtx",
        hook, skyline_module_address(target).c_str(),
        (unsigned long long)invocation);

    unsigned changed = 0;
    for (unsigned i = 0; i < 31; ++i) {
        if (before_x[i] == after.x[i])
            continue;
        ++changed;
        log("skyline: inline-diff hook=%s target=0x%016llx invocation=%llu "
            "reg=x%u old=0x%016llx new=0x%016llx",
            hook, (unsigned long long)target,
            (unsigned long long)invocation, i,
            (unsigned long long)before_x[i],
            (unsigned long long)after.x[i]);
    }

    if (before_sp != after.sp) {
        ++changed;
        log("skyline: inline-diff hook=%s target=0x%016llx invocation=%llu "
            "reg=sp old=0x%016llx new=0x%016llx",
            hook, (unsigned long long)target,
            (unsigned long long)invocation,
            (unsigned long long)before_sp,
            (unsigned long long)after.sp);
    }

    for (unsigned i = 0; i < 32; ++i) {
        if (std::memcmp(&before_v[i], &after.v[i], sizeof(V128)) == 0)
            continue;
        ++changed;
        log("skyline: inline-diff hook=%s target=0x%016llx invocation=%llu "
            "reg=v%u old=0x%016llx%016llx new=0x%016llx%016llx",
            hook, (unsigned long long)target,
            (unsigned long long)invocation, i,
            (unsigned long long)before_v[i].u64[1],
            (unsigned long long)before_v[i].u64[0],
            (unsigned long long)after.v[i].u64[1],
            (unsigned long long)after.v[i].u64[0]);
    }

    log("skyline: inline-diff end hook=%s target=0x%016llx "
        "invocation=%llu changed_registers=%u",
        hook, (unsigned long long)target,
        (unsigned long long)invocation, changed);
}

static void skyline_log_inline_ctx_raw(
    const char* hook, uint64_t target, uint64_t invocation,
    const char* phase, const SkylineInlineCtx& context) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(&context);
    for (size_t offset = 0; offset < sizeof(context); offset += 32) {
        char hex[32 * 3 + 1]{};
        size_t used = 0;
        for (size_t i = 0; i < 32; ++i) {
            const int n = std::snprintf(hex + used, sizeof(hex) - used,
                "%02x%s", bytes[offset + i], i == 31 ? "" : " ");
            if (n <= 0) break;
            used += size_t(n);
        }
        log("plugin-trace inline-ctx hook=%s target=0x%llx invocation=%llu "
            "phase=%s offset=0x%03llx bytes=%s",
            hook, (unsigned long long)target,
            (unsigned long long)invocation, phase,
            (unsigned long long)offset, hex);
    }
}

static void skyline_log_inline_memory(
    const char* hook, uint64_t target, uint64_t invocation,
    const char* phase, const uint64_t addresses[3]) {
    static const char* const names[3] = {"x19", "x0", "x1"};
    for (unsigned k = 0; k < 3; ++k) {
        const uint64_t address = addresses[k];
        const size_t total_size = k == 0 ? 256 : 64;
        if (!guest_range_ok(address, total_size, 1)) {
            log("plugin-trace inline-memory hook=%s target=0x%llx "
                "invocation=%llu phase=%s reg=%s address=0x%llx "
                "size=%zu unreadable",
                hook, (unsigned long long)target,
                (unsigned long long)invocation, phase, names[k],
                (unsigned long long)address, total_size);
            continue;
        }

        for (size_t offset = 0; offset < total_size; offset += 32) {
            uint8_t bytes[32]{};
            std::memcpy(bytes,
                reinterpret_cast<const void*>(address + offset),
                sizeof(bytes));
            char hex[32 * 3 + 1]{};
            size_t used = 0;
            for (size_t i = 0; i < sizeof(bytes); ++i) {
                const int n = std::snprintf(hex + used, sizeof(hex) - used,
                    "%02x%s", bytes[i], i + 1 == sizeof(bytes) ? "" : " ");
                if (n <= 0) break;
                used += size_t(n);
            }
            log("plugin-trace inline-memory hook=%s target=0x%llx "
                "invocation=%llu phase=%s reg=%s address=0x%llx "
                "size=%zu offset=0x%zx bytes=%s",
                hook, (unsigned long long)target,
                (unsigned long long)invocation, phase, names[k],
                (unsigned long long)address, total_size, offset, hex);
        }
    }
}

static void skyline_log_bonus_config(
    uint64_t target, uint64_t invocation,
    const char* phase, uint64_t plugin_base) {
    struct ConfigByte {
        const char* name;
        uint64_t offset;
    };
    static constexpr ConfigByte bytes[] = {
        {"callback-config-ro", 0x4d3fc},
        {"callback-state-byte", 0x510d4},
    };

    for (const auto& item : bytes) {
        const uint64_t address = plugin_base + item.offset;
        if (!guest_range_ok(address, 1, 1)) {
            log("plugin-trace callback-config target=0x%llx "
                "invocation=%llu phase=%s name=%s address=0x%llx unreadable",
                (unsigned long long)target,
                (unsigned long long)invocation, phase, item.name,
                (unsigned long long)address);
            continue;
        }

        log("plugin-trace callback-config target=0x%llx "
            "invocation=%llu phase=%s name=%s address=0x%llx "
            "offset=0x%llx value=0x%02x",
            (unsigned long long)target,
            (unsigned long long)invocation, phase, item.name,
            (unsigned long long)address,
            (unsigned long long)item.offset,
            unsigned(ld<uint8_t>(address)));
    }
}

static uint64_t g_skyline_inline_replacement = 0;
static uint64_t g_skyline_inline_continuation = 0;

static void skyline_inline_hook_callback(CPU& c) {
    const uint64_t continuation = g_skyline_inline_continuation;
    const uint64_t replacement = g_skyline_inline_replacement;

    const bool emit =
        skyline_hook_log_due(g_skyline_inline_callback_log_count);
    const uint64_t event = g_skyline_inline_callback_log_count;

    if (emit)
        log("skyline: inline callback entry event=%llu total=%llu "
            "x30=%llx sp=%llx resume=%llx mode=%s",
            (unsigned long long)event,
            (unsigned long long)event,
            (unsigned long long)c.x[30],
            (unsigned long long)c.x[31],
            (unsigned long long)continuation,
            skyline_hook_mode_name());

    if (!continuation) {
        if (emit)
            log("skyline: inline callback event=%llu total=%llu "
                "missing continuation; cannot resume trampoline",
                (unsigned long long)event,
                (unsigned long long)event);
        return;
    }

    if (g_skyline_hook_mode != SkylineHookMode::Full) {
        // The trampoline's ADR instruction already set the saved x30 to the
        // relocated BL continuation before entering nce_common.
        if (emit)
            log("skyline: inline callback event=%llu total=%llu "
                "passthrough; resume relocated BL=%llx",
                (unsigned long long)event,
                (unsigned long long)event,
                (unsigned long long)continuation);
        return;
    }

    if (!replacement) {
        if (emit)
            log("skyline: inline callback event=%llu total=%llu "
                "missing replacement; passthrough resume=%llx",
                (unsigned long long)event,
                (unsigned long long)event,
                (unsigned long long)continuation);
        return;
    }

    using InlineCtx = SkylineInlineCtx;

    const uint64_t original_sp = c.x[31];
    if (original_sp < sizeof(InlineCtx)) {
        if (emit)
            log("skyline: inline callback event=%llu total=%llu "
                "invalid guest SP=%llx; passthrough",
                (unsigned long long)event,
                (unsigned long long)event,
                (unsigned long long)original_sp);
        return;
    }

    // The context occupies guest stack memory immediately below the
    // interrupted SP. The replacement's own stack grows below this block.
    // Do not use vm_query: this stack mapping is not described by that API.
    const uint64_t inline_context_address =
        (original_sp - sizeof(InlineCtx)) & ~uint64_t(0xF);
    auto* inline_context =
        reinterpret_cast<InlineCtx*>(inline_context_address);

    std::memcpy(inline_context->x, c.x, sizeof(inline_context->x));
    inline_context->sp = original_sp;
    std::memcpy(inline_context->v, c.v, sizeof(inline_context->v));

    uint64_t before_x[31]{};
    V128 before_v[32]{};
    std::memcpy(before_x, inline_context->x, sizeof(before_x));
    std::memcpy(before_v, inline_context->v, sizeof(before_v));
    const uint64_t invocation = __atomic_add_fetch(&g_skyline_bl_inline_invocations, uint64_t(1), __ATOMIC_RELAXED);

    c.x[0] = inline_context_address;
    c.x[31] = inline_context_address;

    if (emit)
        log("skyline: inline callback event=%llu total=%llu "
            "calling replacement=%llx ctx=%llx",
            (unsigned long long)event,
            (unsigned long long)event,
            (unsigned long long)replacement,
            (unsigned long long)inline_context_address);

    const uint64_t trace_target = g_main ? g_main->base + 0x8a9134 : 0;
    const uint64_t trace_addresses[3] = {
        inline_context->x[19], inline_context->x[0], inline_context->x[1]
    };
    if (g_skyline_plugin_trace_enabled && invocation <= 3) {
        PluginTraceScope trace("BL", trace_target, invocation);
        skyline_log_inline_ctx_raw("BL", trace_target, invocation,
            "before", *inline_context);
        skyline_log_inline_memory("BL", trace_target, invocation,
            "before", trace_addresses);
        call(c, replacement);
        skyline_log_inline_ctx_raw("BL", trace_target, invocation,
            "after", *inline_context);
          const uint64_t after_addresses[3] = {
              inline_context->x[19], inline_context->x[0], inline_context->x[1]
          };
          skyline_log_inline_memory("BL", trace_target, invocation,
              "after", after_addresses);
    } else {
        call(c, replacement);
    }

    if (g_skyline_plugin_trace_enabled && invocation <= 50)
        skyline_log_inline_ctx_diff(
            "BL", trace_target,
            invocation, before_x, original_sp, before_v, *inline_context);

    // InlineCtx edits to x0..x30 and v0..v31 are visible to the interrupted
    // code. Its SP field is informational: restore the original guest SP.
    std::memcpy(c.x, inline_context->x, sizeof(inline_context->x));
    std::memcpy(c.v, inline_context->v, sizeof(inline_context->v));
    c.x[31] = original_sp;

    if (emit)
        log("skyline: inline callback event=%llu total=%llu "
            "replacement returned; resume relocated BL=%llx restored_sp=%llx",
            (unsigned long long)event,
            (unsigned long long)event,
            (unsigned long long)continuation,
            (unsigned long long)original_sp);
}

struct SkylineGenericInlineHook {
    uint64_t target;
    uint64_t continuation;
    uint64_t replacement;
    uint64_t invocations = 0;
};



static SkylineGenericInlineHook g_skyline_generic_inline_hooks[64]{};
static uint32_t g_skyline_generic_inline_hook_count = 0;

struct SkylineInlineOverride {
    bool loaded = false;
    bool valid = false;
    std::string module;
    uint64_t offset = 0;
    uint32_t value = 0;
};

static SkylineInlineOverride g_skyline_inline_override;

static void skyline_load_inline_override() {
    auto& config = g_skyline_inline_override;
    if (config.loaded)
        return;
    config.loaded = true;

    const auto path =
        std::filesystem::u8path(plat::data_root()) /
        "p5r" / "skyline_inline_override.txt";

    std::ifstream file(path);
    std::string line;
    while (std::getline(file, line)) {
        const size_t first = line.find_first_not_of(" \t\r\n");
        if (first == std::string::npos || line[first] == '#')
            continue;

        std::istringstream input(line.substr(first));
        std::string module_offset;
        std::string assignment;
        std::string extra;
        if (!(input >> module_offset >> assignment) || (input >> extra)) {
            log("skyline: inline-override malformed config=%s",
                path.string().c_str());
            return;
        }

        const size_t plus = module_offset.find('+');
        if (plus == std::string::npos || plus == 0 ||
            assignment.rfind("w8=", 0) != 0) {
            log("skyline: inline-override malformed config=%s",
                path.string().c_str());
            return;
        }

        const std::string module = module_offset.substr(0, plus);
        const std::string offset_text = module_offset.substr(plus + 1);
        const std::string value_text = assignment.substr(3);
        char* offset_end = nullptr;
        char* value_end = nullptr;
        const unsigned long long offset =
            std::strtoull(offset_text.c_str(), &offset_end, 0);
        const unsigned long long value =
            std::strtoull(value_text.c_str(), &value_end, 0);

        if (!offset_end || offset_end == offset_text.c_str() ||
            *offset_end || !value_end ||
            value_end == value_text.c_str() || *value_end ||
            value > UINT32_MAX) {
            log("skyline: inline-override invalid numeric value config=%s",
                path.string().c_str());
            return;
        }

        config.module = module;
        config.offset = static_cast<uint64_t>(offset);
        config.value = static_cast<uint32_t>(value);
        config.valid = true;
        log("skyline: inline-override loaded target=%s+0x%llx w8=0x%08x "
            "config=%s",
            config.module.c_str(),
            (unsigned long long)config.offset,
            config.value, path.string().c_str());
        return;
    }

    log("skyline: inline-override disabled config=%s",
        path.string().c_str());
}

static void skyline_apply_inline_override(
    uint64_t target, SkylineInlineCtx& context, uint64_t invocation) {
    skyline_load_inline_override();
    const auto& config = g_skyline_inline_override;
    if (!config.valid)
        return;

    uint64_t base = 0;
    if (config.module == "main" && g_main)
        base = g_main->base;
    else if (config.module == "sdk" && g_sdk)
        base = g_sdk->base;
    else {
        for (const auto& owned : g_skyline_plugins) {
            if (owned && owned->name == config.module) {
                base = owned->base;
                break;
            }
        }
    }

    if (!base || config.offset > UINT64_MAX - base ||
        target != base + config.offset)
        return;

    const uint64_t previous = context.x[8];
    context.x[8] = config.value; // AArch64 W-register write zero-extends.
    log("skyline: inline-override applied target=%s invocation=%llu "
        "w8_before=0x%08x w8_after=0x%08x",
        skyline_module_address(target).c_str(),
        (unsigned long long)invocation,
        unsigned(previous & 0xffffffffu), config.value);
}

static long skyline_current_tid() {
#if defined(__linux__)
    return static_cast<long>(::syscall(SYS_gettid));
#else
    return 0;
#endif
}

struct SkylineTraceProbe {
    uint64_t target = 0;
    uint64_t module_base = 0;
    uint64_t continuation = 0;
    const char* label = nullptr;
    uint64_t hits = 0;
};

static SkylineTraceProbe g_skyline_trace_probes[32]{};
static uint32_t g_skyline_trace_probe_count = 0;

// Tracks the arithmetic immediately before the callback's byte store.
static uint64_t g_callback_multiply_x9 = 0;
static uint64_t g_callback_multiply_result = 0;
static bool g_callback_multiply_pending = false;
static bool g_callback_sampled_this_boot = false;
static thread_local uint64_t g_skyline_active_inline_ctx_address = 0;

static uint64_t skyline_callback_claim_sample() {
    namespace fs = std::filesystem;
    const fs::path directory =
        fs::u8path(plat::data_root()) / "p5r";
    const fs::path path = directory / "skyline_callback_sample_count.txt";

    std::error_code ec;
    fs::create_directories(directory, ec);
    if (ec) {
        log("plugin-trace callback-counter mkdir-failed path=%s error=%s",
            directory.string().c_str(), ec.message().c_str());
        return 0;
    }

    uint64_t count = 0;
    {
        std::ifstream input(path);
        if (input >> count) {
            std::string extra;
            if (input >> extra) {
                log("plugin-trace callback-counter invalid content path=%s",
                    path.string().c_str());
                return 0;
            }
        } else if (input.bad()) {
            log("plugin-trace callback-counter read-failed path=%s",
                path.string().c_str());
            return 0;
        }
    }

    if (count >= 5) {
        log("plugin-trace callback-counter complete count=%llu path=%s",
            (unsigned long long)count, path.string().c_str());
        return 0;
    }

    const uint64_t next = count + 1;
    {
        std::ofstream output(path, std::ios::trunc);
        if (!output || !(output << next << '\n')) {
            log("plugin-trace callback-counter write-failed path=%s",
                path.string().c_str());
            return 0;
        }
    }

    return next;
}

struct BonusCallbackWatch {
    bool active = false;
    bool before_readable = false;
    bool five_second_done = false;
    bool title_screen_done = false;
    uint64_t boot_id = 0;
    uint64_t invocation = 0;
    uint64_t address = 0;
    uint64_t deadline_ns = 0;
    uint8_t before[64]{};
};

static constexpr uint32_t kBonusCallbackWatchLimit = 20;
static BonusCallbackWatch g_bonus_callback_watches[
    kBonusCallbackWatchLimit]{};
static uint32_t g_bonus_callback_watch_count = 0;
static uint64_t g_bonus_callback_boot_id = 0;
static std::mutex g_bonus_callback_watch_mutex;
static bool g_bonus_callback_watch_started = false;

static bool g_bonus_callback_sampling_complete = false;

static uint64_t skyline_bonus_claim_sample() {
    const std::string path =
        plat::data_root() + "/bonus_callback_sample_count.txt";

    uint64_t count = 0;
    if (FILE* file = plat::fopen_utf8(path, "r")) {
        unsigned long long stored = 0;
        const int parsed = std::fscanf(file, "%llu", &stored);
        std::fclose(file);

        if (parsed != 1) {
            log("plugin-trace bonus-counter invalid file=%s", path.c_str());
            return 0;
        }
        count = static_cast<uint64_t>(stored);
    }

    if (count >= kBonusCallbackWatchLimit) {
        log("plugin-trace bonus-counter complete count=%llu file=%s",
            (unsigned long long)count, path.c_str());
        return 0;
    }

    FILE* file = plat::fopen_utf8(path, "w");
    if (!file) {
        log("plugin-trace bonus-counter open-failed file=%s", path.c_str());
        return 0;
    }

    const uint64_t next = count + 1;
    const bool written =
        std::fprintf(file, "%llu\n", (unsigned long long)next) > 0;
    std::fclose(file);

    if (!written) {
        log("plugin-trace bonus-counter write-failed file=%s", path.c_str());
        return 0;
    }

    log("plugin-trace bonus-counter ordinal=%llu file=%s",
        (unsigned long long)next, path.c_str());
    return next;
}

static void skyline_bonus_log_reread(
    const BonusCallbackWatch& watch, const char* phase) {
    uint8_t bytes[64]{};

    if (!watch.address ||
        !guest_range_ok(watch.address, sizeof(bytes), 1)) {
        log("plugin-trace bonus-reread phase=%s boot=%llu invocation=%llu "
            "address=0x%llx unreadable",
            phase,
            (unsigned long long)watch.boot_id,
            (unsigned long long)watch.invocation,
            (unsigned long long)watch.address);
        return;
    }

    std::memcpy(bytes, reinterpret_cast<const void*>(watch.address),
                sizeof(bytes));

    char hex[sizeof(bytes) * 3]{};
    size_t used = 0;
    for (size_t i = 0; i < sizeof(bytes); ++i) {
        const int n = std::snprintf(
            hex + used, sizeof(hex) - used,
            "%s%02x", i ? " " : "", unsigned(bytes[i]));
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(hex) - used)
            break;
        used += static_cast<size_t>(n);
    }

    const unsigned before_byte =
        watch.before_readable ? unsigned(watch.before[20]) : 0;
    const unsigned current_byte = unsigned(bytes[20]);
    const char* byte_changed = !watch.before_readable ? "unknown" :
        current_byte != before_byte ? "yes" : "no";
    const char* region_changed = !watch.before_readable ? "unknown" :
        std::memcmp(bytes, watch.before, sizeof(bytes)) ? "yes" : "no";

    log("plugin-trace bonus-reread phase=%s boot=%llu invocation=%llu "
        "address=0x%llx byte=0x%02x before_byte=%s%02x "
        "byte_changed=%s region_changed=%s bytes=[%s]",
        phase,
        (unsigned long long)watch.boot_id,
        (unsigned long long)watch.invocation,
        (unsigned long long)watch.address,
        current_byte,
        watch.before_readable
            ? "0x" : "unavailable/",
        watch.before_readable ? before_byte : 0,
        byte_changed, region_changed, hex);
}

static void skyline_bonus_callback_watch_thread(void*) {
    plat::set_thread_name("bonus-watch");

    for (;;) {
        const uint64_t now = plat::monotonic_ns();
        const bool title_active = game::title_screen_active();

        uint32_t count = 0;
        {
            std::lock_guard<std::mutex> lock(g_bonus_callback_watch_mutex);
            count = g_bonus_callback_watch_count;
        }

        for (uint32_t i = 0; i < count; ++i) {
            BonusCallbackWatch snapshot{};
            bool read_five_seconds = false;
            bool read_title_screen = false;

            {
                std::lock_guard<std::mutex> lock(
                    g_bonus_callback_watch_mutex);

                auto& watch = g_bonus_callback_watches[i];
                if (!watch.active)
                    continue;

                if (!watch.five_second_done &&
                    now >= watch.deadline_ns) {
                    watch.five_second_done = true;
                    read_five_seconds = true;
                }

                if (title_active && !watch.title_screen_done) {
                    watch.title_screen_done = true;
                    read_title_screen = true;
                }

                snapshot = watch;
            }

            if (read_five_seconds)
                skyline_bonus_log_reread(snapshot, "5s");

            if (read_title_screen)
                skyline_bonus_log_reread(snapshot, "title-screen");
        }

        bool complete = false;
        {
            std::lock_guard<std::mutex> lock(g_bonus_callback_watch_mutex);
            complete = g_bonus_callback_sampling_complete &&
                       g_bonus_callback_watch_count != 0;

            for (uint32_t i = 0; complete &&
                 i < g_bonus_callback_watch_count; ++i) {
                const auto& watch = g_bonus_callback_watches[i];
                if (!watch.active || !watch.five_second_done ||
                    !watch.title_screen_done)
                    complete = false;
            }
        }

        if (complete)
            return;

        plat::sleep_ns(100'000'000);
    }
}

static void skyline_trace_probe_detail(
    const SkylineTraceProbe& probe, const CPU& c, uint64_t hit) {
    const char* label = probe.label ? probe.label : "";

    const bool capture_stack =
        std::strcmp(label, "helper-B-rng-pre") == 0 ||
        std::strcmp(label, "helper-B-rng-post") == 0;

    const uint64_t stack_address =
        c.x[31] <= UINT64_MAX - 16 ? c.x[31] + 16 : 0;

    if (capture_stack && stack_address) {
        uint8_t bytes[32]{};
        std::memcpy(bytes, reinterpret_cast<const void*>(stack_address),
                    sizeof(bytes));

        char hex[sizeof(bytes) * 3]{};
        size_t used = 0;
        for (size_t i = 0; i < sizeof(bytes); ++i) {
            const int n = std::snprintf(
                hex + used, sizeof(hex) - used,
                "%s%02x", i ? " " : "", bytes[i]);
            if (n <= 0)
                break;
            used += static_cast<size_t>(n);
        }

        log("plugin-trace stack label=%s tid=%ld sp=0x%llx bytes=[%s]",
            label, skyline_current_tid(),
            (unsigned long long)stack_address, hex);
    }

    const bool capture_object =
        std::strcmp(label, "callback-loop-block") == 0 ||
        std::strcmp(label, "callback-state-write") == 0 ||
        std::strcmp(label, "callback-state-after") == 0 ||
        std::strcmp(label, "callback-after-helper-3caa0") == 0 ||
        std::strcmp(label, "callback-config-write") == 0 ||
        std::strcmp(label, "callback-config-after") == 0;

    if (capture_object && c.x[19]) {
        static constexpr uint64_t offsets[] = {
            0, 8, 272, 280, 336, 344
        };
        char fields[sizeof(offsets) / sizeof(offsets[0])][32]{};

        for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
            uint64_t value = 0;
            const uint64_t address =
                c.x[19] <= UINT64_MAX - offsets[i]
                    ? c.x[19] + offsets[i] : 0;

            if (address && guest_range_ok(address, sizeof(value), 1)) {
                std::memcpy(&value,
                    reinterpret_cast<const void*>(address), sizeof(value));
                std::snprintf(fields[i], sizeof(fields[i]),
                    "0x%016llx", (unsigned long long)value);
            } else {
                std::snprintf(fields[i], sizeof(fields[i]), "<unreadable>");
            }
        }

        log("plugin-trace object label=%s tid=%ld x19=0x%llx "
            "fields=[+0x0=%s,+0x8=%s,+0x110=%s,+0x118=%s,"
            "+0x150=%s,+0x158=%s]",
            label, skyline_current_tid(), (unsigned long long)c.x[19],
            fields[0], fields[1], fields[2],
            fields[3], fields[4], fields[5]);
    }

    if (std::strcmp(label, "callback-config-write") == 0 &&
        hit <= kBonusCallbackWatchLimit) {
        BonusCallbackWatch watch{};
        const uint64_t now = plat::monotonic_ns();

        const bool address_valid =
            c.x[21] <= UINT64_MAX - 212;
        watch.address = address_valid ? c.x[21] + 192 : 0;
        watch.deadline_ns =
            now <= UINT64_MAX - 5'000'000'000ull
                ? now + 5'000'000'000ull : UINT64_MAX;

        if (watch.address &&
            guest_range_ok(watch.address, sizeof(watch.before), 1)) {
            std::memcpy(watch.before,
                reinterpret_cast<const void*>(watch.address),
                sizeof(watch.before));
            watch.before_readable = true;
        }

        bool start_monitor = false;
        uint64_t ordinal = 0;
        {
            std::lock_guard<std::mutex> lock(
                g_bonus_callback_watch_mutex);

            ordinal = skyline_bonus_claim_sample();
            if (ordinal) {
                watch.active = true;
                watch.invocation = ordinal;

                if (!g_bonus_callback_boot_id)
                    g_bonus_callback_boot_id = now;
                watch.boot_id = g_bonus_callback_boot_id;

                const uint32_t slot = g_bonus_callback_watch_count;
                if (slot < kBonusCallbackWatchLimit) {
                    g_bonus_callback_watches[slot] = watch;
                    ++g_bonus_callback_watch_count;
                }

                if (ordinal == kBonusCallbackWatchLimit)
                    g_bonus_callback_sampling_complete = true;

                if (!g_bonus_callback_watch_started) {
                    g_bonus_callback_watch_started = true;
                    start_monitor = true;
                }
            }
        }

        if (start_monitor)
            plat::start_thread(
                skyline_bonus_callback_watch_thread, nullptr, 1ull << 20);

        if (ordinal) {
            const std::string x21_owner =
                skyline_module_address(c.x[21]);

            char before_hex[sizeof(watch.before) * 3]{};
            size_t before_used = 0;
            if (watch.before_readable) {
                for (size_t i = 0; i < sizeof(watch.before); ++i) {
                    const int n = std::snprintf(
                        before_hex + before_used,
                        sizeof(before_hex) - before_used,
                        "%s%02x", i ? " " : "",
                        unsigned(watch.before[i]));
                    if (n <= 0 ||
                        static_cast<size_t>(n) >=
                            sizeof(before_hex) - before_used)
                        break;
                    before_used += static_cast<size_t>(n);
                }
            } else {
                std::snprintf(before_hex, sizeof(before_hex),
                              "unavailable");
            }

            log("plugin-trace bonus-sample boot=%llu invocation=%llu "
                "process_hit=%llu x21=0x%016llx x21_owner=%s region=0x%llx "
                "store_address=0x%llx x22=0x%016llx "
                "add_left_x9=0x%016llx add_shifted_x9=0x%016llx "
                "operation=add-x9-x9-shift-1 stored_byte=0x%02x "
                "prior_byte=%s%02x before_bytes=[%s]",
                (unsigned long long)watch.boot_id,
                (unsigned long long)ordinal,
                (unsigned long long)hit,
                (unsigned long long)c.x[21],
                x21_owner.c_str(),
                (unsigned long long)watch.address,
                (unsigned long long)(
                    address_valid ? c.x[21] + 212 : 0),
                (unsigned long long)c.x[22],
                (unsigned long long)c.x[9],
                (unsigned long long)c.x[9],
                unsigned(c.x[8] & 0xff),
                watch.before_readable ? "0x" : "unavailable/",
                watch.before_readable
                    ? unsigned(watch.before[20]) : 0,
                before_hex);
        }
    }

    const bool capture_callback_state =
        std::strcmp(label, "callback-loop-block") == 0 ||
        std::strcmp(label, "callback-after-helper-3caa0") == 0 ||
        std::strcmp(label, "callback-config-write") == 0 ||
        std::strcmp(label, "callback-config-after") == 0;

    if (capture_callback_state) {
        auto dump_bytes = [&](const char* name, uint64_t address,
                              size_t size) {
            uint8_t bytes[64]{};
            if (size > sizeof(bytes) ||
                !guest_range_ok(address, size, 1)) {
                log("plugin-trace memory label=%s region=%s "
                    "address=0x%llx unreadable",
                    label, name, (unsigned long long)address);
                return;
            }

            std::memcpy(bytes, reinterpret_cast<const void*>(address), size);

            char hex[sizeof(bytes) * 3]{};
            size_t used = 0;
            for (size_t i = 0; i < size; ++i) {
                const int n = std::snprintf(
                    hex + used, sizeof(hex) - used,
                    "%s%02x", i ? " " : "", unsigned(bytes[i]));
                if (n <= 0 || static_cast<size_t>(n) >= sizeof(hex) - used)
                    break;
                used += static_cast<size_t>(n);
            }

            log("plugin-trace memory label=%s region=%s "
                "address=0x%llx size=%zu bytes=[%s]",
                label, name, (unsigned long long)address, size, hex);
        };

        if (c.x[19] <= UINT64_MAX - 0x118)
            dump_bytes("random-state", c.x[19] + 0x118, 32);

        if (c.x[21] <= UINT64_MAX - 192)
            dump_bytes("config-window", c.x[21] + 192, 64);
    }

    if (std::strcmp(label, "callback-config-write") == 0 ||
        std::strcmp(label, "callback-config-after") == 0) {
        uint8_t value = 0;
        const uint64_t address =
            c.x[21] <= UINT64_MAX - 212 ? c.x[21] + 212 : 0;
        if (address && guest_range_ok(address, sizeof(value), 1)) {
            std::memcpy(&value, reinterpret_cast<const void*>(address),
                        sizeof(value));
            log("plugin-trace config label=%s x21=0x%llx "
                "address=0x%llx value=0x%02x",
                label, (unsigned long long)c.x[21],
                (unsigned long long)address, unsigned(value));
        }
    }
}

static void skyline_trace_probe(CPU& c) {
    const uint64_t continuation = c.x[30];

    for (uint32_t i = 0; i < g_skyline_trace_probe_count; ++i) {
        auto& probe = g_skyline_trace_probes[i];
        if (probe.continuation != continuation)
            continue;

        const uint64_t hit = __atomic_add_fetch(
            &probe.hits, uint64_t(1), __ATOMIC_RELAXED);

        if (std::strcmp(probe.label, "callback-multiply") == 0) {
            // The instruction at 0xdc3c is ADD x22, x9, x9, LSL #1.
            // Save its operands/result for the accepted candidate reaching
            // the post-store probe at 0xdcb0.
            g_callback_multiply_x9 = c.x[9];
            g_callback_multiply_result =
                c.x[9] + (c.x[9] << 1);
            g_callback_multiply_pending = true;
        } else if (
            std::strcmp(probe.label, "callback-config-after") == 0 &&
            g_callback_multiply_pending &&
            !g_callback_sampled_this_boot) {

            const uint64_t x21 = c.x[21];
            const bool address_valid = x21 <= UINT64_MAX - 212;
            const uint64_t store_address =
                address_valid ? x21 + 212 : 0;
            uint8_t stored_byte = 0;
            const bool byte_readable =
                store_address && guest_range_ok(store_address, 1, 1);

            if (byte_readable) {
                std::memcpy(&stored_byte,
                    reinterpret_cast<const void*>(store_address), 1);
            }

            const uint64_t ordinal = byte_readable
                ? skyline_callback_claim_sample() : 0;

            if (ordinal) {
                g_callback_sampled_this_boot = true;

                std::string region = skyline_module_address(x21);
                const uint64_t inline_ctx_begin =
                    g_skyline_active_inline_ctx_address;
                if (inline_ctx_begin &&
                    x21 >= inline_ctx_begin &&
                    x21 - inline_ctx_begin < sizeof(SkylineInlineCtx)) {
                    char detail[96]{};
                    std::snprintf(detail, sizeof(detail),
                        "InlineCtx+0x%llx",
                        (unsigned long long)(x21 - inline_ctx_begin));
                    region = detail;
                } else if (SkylinePluginRuntime* owner =
                        skyline_plugin_containing_address(x21)) {
                    char detail[192]{};
                    std::snprintf(detail, sizeof(detail),
                        "plugin=%s base=0x%016llx offset=0x%llx",
                        owner->name.c_str(),
                        (unsigned long long)owner->base,
                        (unsigned long long)(x21 - owner->base));
                    region = detail;
                }

                const uint64_t shifted = g_callback_multiply_x9 << 1;
                log("plugin-trace callback-sample ordinal=%llu "
                    "probe_hit=%llu instruction=plugin+0xdc3c "
                    "operation=add-x9-x9-shift-1 "
                    "operand_x9=0x%016llx operand_x9_shifted=0x%016llx "
                    "calculated_x22=0x%016llx actual_x22=0x%016llx "
                    "x21=0x%016llx x21_region=%s "
                    "store_address=0x%016llx stored_byte=0x%02x",
                    (unsigned long long)ordinal,
                    (unsigned long long)hit,
                    (unsigned long long)g_callback_multiply_x9,
                    (unsigned long long)shifted,
                    (unsigned long long)g_callback_multiply_result,
                    (unsigned long long)c.x[22],
                    (unsigned long long)x21,
                    region.c_str(),
                    (unsigned long long)store_address,
                    unsigned(stored_byte));
            }
            g_callback_multiply_pending = false;
        }

        const bool keep_twenty =
            std::strcmp(probe.label, "callback-config-write") == 0 ||
            std::strcmp(probe.label, "callback-config-after") == 0;
        if (hit <= (keep_twenty ? 20ull : 8ull)) {
            uint64_t caller_lr = 0;
            if (c.x[31])
                std::memcpy(&caller_lr,
                    reinterpret_cast<const void*>(c.x[31]),
                    sizeof(caller_lr));

            log("plugin-trace probe label=%s target=0x%llx "
                "offset=0x%llx hit=%llu tid=%ld "
                "scope=%s scope_target=0x%llx scope_invocation=%llu "
                "caller_lr=0x%llx x0=0x%llx x1=0x%llx "
                "x8=0x%llx x9=0x%llx x10=0x%llx "
                "x19=0x%llx x20=0x%llx "
                "x21=0x%llx x22=0x%llx",
                probe.label,
                (unsigned long long)probe.target,
                (unsigned long long)(probe.target - probe.module_base),
                (unsigned long long)hit,
                skyline_current_tid(),
                plugin_trace_active() ? plugin_trace_hook() : "none",
                (unsigned long long)plugin_trace_target(),
                (unsigned long long)plugin_trace_invocation(),
                (unsigned long long)caller_lr,
                (unsigned long long)c.x[0],
                (unsigned long long)c.x[1],
                (unsigned long long)c.x[8],
                (unsigned long long)c.x[9],
                (unsigned long long)c.x[10],
                (unsigned long long)c.x[19],
                (unsigned long long)c.x[20],
                (unsigned long long)c.x[21],
                (unsigned long long)c.x[22]);

            skyline_trace_probe_detail(probe, c, hit);
        }
        return;
    }
}

static void skyline_install_bonus_trace_probes(
    const LoadedModule& module, const std::string& plugin_name) {
    if (!g_skyline_plugin_trace_enabled ||
        plugin_name != "libp5r_bdsm.nro")
        return;

    // Dump the loaded Bonus callback instructions before installing probes.
    // These are NRO load-base-relative offsets, not file offsets.
    for (uint64_t offset = 0x0dbf0; offset <= 0x0dcb0; offset += 4) {
        const uint64_t address = module.base + offset;
        uint32_t instruction = 0;

        if (!guest_range_ok(address, sizeof(instruction), 1)) {
            log("plugin-trace instruction offset=0x%llx unreadable",
                (unsigned long long)offset);
            continue;
        }

        std::memcpy(&instruction,
            reinterpret_cast<const void*>(address), sizeof(instruction));

        log("plugin-trace instruction plugin=%s offset=0x%llx "
            "address=0x%016llx word=%08x",
            plugin_name.c_str(),
            (unsigned long long)offset,
            (unsigned long long)address,
            instruction);
    }

    struct ProbeSpec {
        uint64_t offset;
        const char* label;
    };

    static constexpr ProbeSpec probes[] = {
        {0x0db58, "callback-entry"},
        {0x0dc3c, "callback-multiply"},
        {0x0dc10, "callback-after-helper-B"},
        {0x0dc2c, "callback-after-helper-A"},
        {0x0dc40, "callback-loop-block"},
        {0x0dc74, "callback-state-write"},
        {0x0dc7c, "callback-state-after"},
        {0x0dca8, "callback-after-helper-3caa0"},
        {0x0dcac, "callback-config-write"},
        {0x0dcb0, "callback-config-after"},
        {0x18264, "helper-18264"},
        {0x165b0, "helper-B"},
        {0x165e0, "helper-B-after-tls-1"},
        {0x165fc, "helper-B-after-init"},
        {0x16604, "helper-B-after-tls-2"},
        {0x16624, "helper-B-rng-pre"},
        {0x16628, "helper-B-rng-post"},
        {0x16530, "helper-A"},
        {0x1598c, "transform-1598c"},
        {0x3caa0, "helper-3caa0"},
        {0x05420, "helper-5420"},
    };

    for (const auto& spec : probes) {
        if (g_skyline_trace_probe_count >=
            sizeof(g_skyline_trace_probes) /
                sizeof(g_skyline_trace_probes[0])) {
            log("plugin-trace probe-install capacity exceeded");
            return;
        }

        // Probe offsets are NRO load-base-relative, not text-relative.
        const uint64_t target = module.base + spec.offset;
        const uint64_t continuation =
            nce::hook_inline_instruction(
                module, target, skyline_trace_probe);

        if (!continuation) {
            log("plugin-trace probe-install label=%s target=0x%llx failed",
                spec.label, (unsigned long long)target);
            continue;
        }

        auto& probe =
            g_skyline_trace_probes[g_skyline_trace_probe_count++];
        probe.target = target;
        probe.module_base = module.base;
        probe.continuation = continuation;
        probe.label = spec.label;

        log("plugin-trace probe-install label=%s target=0x%llx "
            "continuation=0x%llx",
            spec.label,
            (unsigned long long)target,
            (unsigned long long)continuation);
    }
}

static void skyline_generic_inline_hook_callback(CPU& c) {
    const uint64_t continuation = c.x[30];
    const uint64_t saved_stack_sp = c.x[31];

    uint64_t replacement = 0;
    SkylineGenericInlineHook* hook = nullptr;
    for (uint32_t i = 0; i < g_skyline_generic_inline_hook_count; ++i) {
        if (g_skyline_generic_inline_hooks[i].continuation == continuation) {
            hook = &g_skyline_generic_inline_hooks[i];
            replacement = hook->replacement;
            break;
        }
    }

    const bool emit =
        skyline_hook_log_due(g_skyline_inline_callback_log_count);
    const uint64_t event = g_skyline_inline_callback_log_count;

    if (!replacement || !continuation) {
        if (emit)
            log("skyline: generic inline callback event=%llu: missing metadata; resume=%llx",
                (unsigned long long)event,
                (unsigned long long)continuation);
        return;
    }

    if (g_skyline_hook_mode != SkylineHookMode::Full) {
        if (emit)
            log("skyline: generic inline callback event=%llu: passthrough resume=%llx",
                (unsigned long long)event,
                (unsigned long long)continuation);
        return;
    }

    if (saved_stack_sp > UINT64_MAX - 16) {
        if (emit)
            log("skyline: generic inline callback event=%llu: invalid saved SP",
                (unsigned long long)event);
        return;
    }

    // The trampoline pushed the original LR at [saved_stack_sp].
    // Read it before the InlineCtx is placed below the interrupted SP.
    uint64_t original_x30 = 0;
    std::memcpy(&original_x30,
                reinterpret_cast<const void*>(saved_stack_sp),
                sizeof(original_x30));

    const uint64_t original_sp = saved_stack_sp + 16;

    using InlineCtx = SkylineInlineCtx;

    if (original_sp < sizeof(InlineCtx)) {
        if (emit)
            log("skyline: generic inline callback event=%llu: invalid guest SP=%llx",
                (unsigned long long)event,
                (unsigned long long)original_sp);
        return;
    }

    const uint64_t context_address =
        (original_sp - sizeof(InlineCtx)) & ~uint64_t(0xF);
    auto* context = reinterpret_cast<InlineCtx*>(context_address);

    std::memcpy(context->x, c.x, sizeof(context->x));
    context->x[30] = original_x30;
    context->sp = original_sp;
    std::memcpy(context->v, c.v, sizeof(context->v));

    uint64_t before_x[31]{};
    V128 before_v[32]{};
    std::memcpy(before_x, context->x, sizeof(before_x));
    std::memcpy(before_v, context->v, sizeof(before_v));
    const uint64_t invocation = __atomic_add_fetch(&hook->invocations, uint64_t(1), __ATOMIC_RELAXED);

    c.x[0] = context_address;
    c.x[31] = context_address;

    if (emit)
        log("skyline: generic inline callback event=%llu: calling replacement=%llx ctx=%llx original_lr=%llx",
            (unsigned long long)event,
            (unsigned long long)replacement,
            (unsigned long long)context_address,
            (unsigned long long)original_x30);

    const uint64_t trace_addresses[3] = {
        context->x[19], context->x[0], context->x[1]
    };
    SkylinePluginRuntime* callback_plugin =
        skyline_plugin_from_address(replacement);
    const bool trace_bonus_callback =
        g_skyline_plugin_trace_enabled &&
        g_main &&
        hook->target == g_main->base + 0xcc2d1c &&
        callback_plugin &&
        callback_plugin->name == "libp5r_bdsm.nro";

    if (trace_bonus_callback)
        log("plugin-trace callback-enter name=%s target=0x%llx "
            "invocation=%llu tid=%ld replacement=%s "
            "w8=0x%08x x8=0x%016llx "
            "x19=0x%016llx x0=0x%016llx x1=0x%016llx",
            callback_plugin->name.c_str(),
            (unsigned long long)hook->target,
            (unsigned long long)invocation,
            skyline_current_tid(),
            skyline_plugin_address_label(replacement).c_str(),
            unsigned(context->x[8] & 0xffffffffu),
            (unsigned long long)context->x[8],
            (unsigned long long)context->x[19],
            (unsigned long long)context->x[0],
            (unsigned long long)context->x[1]);

    auto invoke_replacement = [&]() {
        if (g_skyline_plugin_trace_enabled && invocation <= 3)
            skyline_log_inline_ctx_raw("generic", hook->target, invocation,
                "before", *context);

        if (g_skyline_plugin_trace_enabled &&
            (trace_bonus_callback || invocation <= 3)) {
            skyline_log_inline_memory("generic", hook->target, invocation,
                "before", trace_addresses);
            if (trace_bonus_callback)
                skyline_log_bonus_config(hook->target, invocation,
                    "before", callback_plugin->base);
        }

        call(c, replacement);

        if (g_skyline_plugin_trace_enabled && invocation <= 3)
            skyline_log_inline_ctx_raw("generic", hook->target, invocation,
                "after", *context);

        if (g_skyline_plugin_trace_enabled &&
            (trace_bonus_callback || invocation <= 3)) {
            const uint64_t after_addresses[3] = {
                context->x[19], context->x[0], context->x[1]
            };
            skyline_log_inline_memory("generic", hook->target, invocation,
                "after", after_addresses);
            if (trace_bonus_callback)
                skyline_log_bonus_config(hook->target, invocation,
                    "after", callback_plugin->base);
        }
    };

    const uint64_t previous_inline_ctx =
        g_skyline_active_inline_ctx_address;
    g_skyline_active_inline_ctx_address = context_address;

    if (g_skyline_plugin_trace_enabled &&
        (trace_bonus_callback || invocation <= 3)) {
        PluginTraceScope trace("generic", hook->target, invocation);
        invoke_replacement();
    } else {
        invoke_replacement();
    }

    g_skyline_active_inline_ctx_address = previous_inline_ctx;

    if (trace_bonus_callback)
        log("plugin-trace callback-exit name=%s target=0x%llx "
            "invocation=%llu tid=%ld w8=0x%08x x8=0x%016llx "
            "x19=0x%016llx x0=0x%016llx x1=0x%016llx",
            callback_plugin->name.c_str(),
            (unsigned long long)hook->target,
            (unsigned long long)invocation,
            skyline_current_tid(),
            unsigned(context->x[8] & 0xffffffffu),
            (unsigned long long)context->x[8],
            (unsigned long long)context->x[19],
            (unsigned long long)context->x[0],
            (unsigned long long)context->x[1]);

    if (g_skyline_plugin_trace_enabled && invocation <= 50)
        skyline_log_inline_ctx_diff(
            "generic", hook->target, invocation,
            before_x, original_sp, before_v, *context);

    // Apply the optional test override after plugin execution and directly
    // before restoring InlineCtx into the interrupted CPU state.
    skyline_apply_inline_override(hook->target, *context, invocation);

    // Apply edits to x0-x29 and all vector registers. The replacement's
    // SP and LR edits are deliberately ignored for this trampoline type.
    std::memcpy(c.x, context->x, 30 * sizeof(uint64_t));
    std::memcpy(c.v, context->v, sizeof(context->v));

    // InlineCtx overlaps the trampoline's saved LR slot. Restore it so
    // the continuation's ldr x30, [sp], #16 gets the original value.
    std::memcpy(reinterpret_cast<void*>(saved_stack_sp),
                &original_x30, sizeof(original_x30));

    c.x[30] = continuation;
    c.x[31] = saved_stack_sp;

    if (emit)
        log("skyline: generic inline callback event=%llu: replacement returned; resume=%llx restored_sp=%llx",
            (unsigned long long)event,
            (unsigned long long)continuation,
            (unsigned long long)saved_stack_sp);
}

static bool g_skyline_cc2d1c_dumped = false;

static void skyline_dump_cc2d1c_instructions(uint64_t target) {
    if (g_skyline_cc2d1c_dumped || target < 12 * 4)
        return;
    g_skyline_cc2d1c_dumped = true;

    log("plugin-trace instruction-window begin target=%s "
        "count=24 first_offset=-0x30",
        skyline_module_address(target).c_str());

    for (int i = -12; i < 12; ++i) {
        const uint64_t address = target + int64_t(i) * 4;
        if (!guest_range_ok(address, 4, 1)) {
            log("plugin-trace instruction-window offset=%+d unreadable", i * 4);
            continue;
        }
        log("plugin-trace instruction-window offset=%+d address=0x%llx word=0x%08x",
            i * 4, (unsigned long long)address, ld<uint32_t>(address));
    }
    log("plugin-trace instruction-window end");
}

static void skyline_a64_inline_hook(CPU& c) {
    ++g_skyline_inline_hook_requests;

    const uint64_t target = c.x[0];
    const uint64_t replacement = c.x[1];
    const uint64_t caller = c.x[30];
    const std::string caller_owner = skyline_plugin_address_label(caller, true);

    if (g_skyline_plugin_trace_enabled &&
        g_main && target == g_main->base + 0xcc2d1c)
        skyline_dump_cc2d1c_instructions(target);

    skyline_record_option(caller, true,
        "A64InlineHook caller=" + skyline_module_address(caller) +
        " target=" + skyline_module_address(target) +
        " replacement=" + skyline_module_address(replacement));

    skyline_log_hook_target("A64InlineHook", target);
    if (g_skyline_per_hit_logs_enabled)
        log("skyline: hook-register api=A64InlineHook owner=%s caller=%llx "
            "target=%s replacement=%s",
            caller_owner.c_str(), (unsigned long long)caller,
            describe(target).c_str(),
            skyline_plugin_address_label(replacement).c_str());

    ++g_skyline_inline_hook_log_count;
    const bool emit = g_skyline_per_hit_logs_enabled;
    const uint64_t event = g_skyline_inline_hook_log_count;

    if (g_skyline_hook_mode == SkylineHookMode::Off) {
        if (emit)
            log("skyline: A64InlineHook event=%llu total=%llu mode=off; not installing target=%llx",
                (unsigned long long)event,
                (unsigned long long)event,
                (unsigned long long)target);
        return;
    }

    if (!replacement || !target) {
        if (emit)
            log("skyline: A64InlineHook event=%llu total=%llu refused invalid target/replacement",
                (unsigned long long)event,
                (unsigned long long)event);
        return;
    }

    if (g_main && target == g_main->base + 0x102603c) {
        if (emit)
            log("skyline: A64InlineHook event=%llu total=%llu skip known BLR site target=%llx replacement=%llx",
                (unsigned long long)event,
                (unsigned long long)event,
                (unsigned long long)target,
                (unsigned long long)replacement);
        return;
    }

    // Preserve the existing BL hook and its callback unchanged.
    if (g_main && target == g_main->base + 0x8a9134) {
        if (g_skyline_inline_continuation) {
            if (emit)
                log("skyline: A64InlineHook event=%llu total=%llu refused BL target=%llx: already installed",
                    (unsigned long long)event,
                    (unsigned long long)event,
                    (unsigned long long)target);
            return;
        }

        g_skyline_inline_replacement = replacement;
        const uint64_t continuation =
            nce::hook_inline(target, skyline_inline_hook_callback);

        if (continuation) {
            g_skyline_inline_continuation = continuation;
            ++g_skyline_inline_hooks_installed;
            if (emit)
                log("skyline: A64InlineHook event=%llu total=%llu installed BL target=%llx replacement=%llx continuation=%llx",
                    (unsigned long long)event,
                    (unsigned long long)event,
                    (unsigned long long)target,
                    (unsigned long long)replacement,
                    (unsigned long long)continuation);
        } else {
            g_skyline_inline_replacement = 0;
            if (emit)
                log("skyline: A64InlineHook event=%llu total=%llu failed to install BL target=%llx",
                    (unsigned long long)event,
                    (unsigned long long)event,
                    (unsigned long long)target);
        }
        return;
    }

    if (g_skyline_generic_inline_hook_count >=
        sizeof(g_skyline_generic_inline_hooks) /
            sizeof(g_skyline_generic_inline_hooks[0])) {
        if (emit)
            log("skyline: A64InlineHook event=%llu total=%llu generic hook metadata capacity exceeded",
                (unsigned long long)event,
                (unsigned long long)event);
        return;
    }

    for (uint32_t i = 0; i < g_skyline_generic_inline_hook_count; ++i) {
        if (g_skyline_generic_inline_hooks[i].target == target) {
            if (emit)
                log("skyline: A64InlineHook event=%llu total=%llu duplicate generic target=%llx",
                    (unsigned long long)event,
                    (unsigned long long)event,
                    (unsigned long long)target);
            return;
        }
    }

    const uint64_t continuation =
        nce::hook_inline_instruction(
            target, skyline_generic_inline_hook_callback);

    if (continuation) {
        auto& entry =
            g_skyline_generic_inline_hooks[
                g_skyline_generic_inline_hook_count++];
        entry.target = target;
        entry.continuation = continuation;
        entry.replacement = replacement;

        ++g_skyline_inline_hooks_installed;
        if (emit)
            log("skyline: A64InlineHook event=%llu total=%llu installed generic target=%llx replacement=%llx continuation=%llx",
                (unsigned long long)event,
                (unsigned long long)event,
                (unsigned long long)target,
                (unsigned long long)replacement,
                (unsigned long long)continuation);
    } else if (emit) {
        log("skyline: A64InlineHook event=%llu total=%llu generic hook rejected target=%llx replacement=%llx",
            (unsigned long long)event,
            (unsigned long long)event,
            (unsigned long long)target,
            (unsigned long long)replacement);
    }
}

NX_HLE("getRegionAddress", skyline_get_region);
NX_HLE("sky_memcpy", skyline_memcpy);
NX_HLE("skyline_tcp_send_raw", skyline_tcp_send_raw);
NX_HLE("A64HookFunction", skyline_a64_hook_function);
NX_HLE("A64InlineHook", skyline_a64_inline_hook);


struct SkylineElfRela {
    uint64_t offset;
    uint64_t info;
    int64_t addend;
};
static_assert(sizeof(SkylineElfRela) == 24);

static bool skyline_parse_dynamic(
    const std::vector<uint8_t>& image,
    uint64_t mod0,
    uint64_t& hash,
    uint64_t& strtab,
    uint64_t& symtab,
    uint64_t& strsz,
    uint64_t& rela,
    uint64_t& relasz,
    uint64_t& relaent,
    uint64_t& jmprel,
    uint64_t& pltrelsz,
    uint64_t& pltrel,
    uint64_t& dt_init,
    uint64_t& dt_init_array,
    uint64_t& dt_init_array_size) {

    int32_t relative = 0;
    if (!nro_read(image, mod0 + 4, relative))
        return false;

    const int64_t dynamic = int64_t(mod0) + relative;
    if (dynamic < 0 || uint64_t(dynamic) >= image.size())
        return false;

    constexpr int64_t DT_NULL = 0;
    constexpr int64_t DT_HASH = 4;
    constexpr int64_t DT_STRTAB = 5;
    constexpr int64_t DT_SYMTAB = 6;
    constexpr int64_t DT_RELA = 7;
    constexpr int64_t DT_RELASZ = 8;
    constexpr int64_t DT_RELAENT = 9;
    constexpr int64_t DT_STRSZ = 10;
    constexpr int64_t DT_JMPREL = 23;
    constexpr int64_t DT_PLTRELSZ = 2;
    constexpr int64_t DT_PLTREL = 20;
    constexpr int64_t DT_INIT = 12;
    constexpr int64_t DT_INIT_ARRAY = 25;
    constexpr int64_t DT_INIT_ARRAYSZ = 27;

    bool terminated = false;
    for (size_t i = 0; i < 4096; ++i) {
        const uint64_t at = uint64_t(dynamic) + uint64_t(i) * 16;
        int64_t tag = 0;
        uint64_t value = 0;
        if (!nro_read(image, at, tag) || !nro_read(image, at + 8, value))
            return false;
        if (tag == DT_NULL) {
            terminated = true;
            break;
        }

        switch (tag) {
        case DT_HASH: hash = value; break;
        case DT_STRTAB: strtab = value; break;
        case DT_SYMTAB: symtab = value; break;
        case DT_STRSZ: strsz = value; break;
        case DT_RELA: rela = value; break;
        case DT_RELASZ: relasz = value; break;
        case DT_RELAENT: relaent = value; break;
        case DT_JMPREL: jmprel = value; break;
        case DT_PLTRELSZ: pltrelsz = value; break;
        case DT_PLTREL: pltrel = value; break;
        case DT_INIT: dt_init = value; break;
        case DT_INIT_ARRAY: dt_init_array = value; break;
        case DT_INIT_ARRAYSZ: dt_init_array_size = value; break;
        default: break;
        }
    }
    return terminated && hash && strtab && symtab && strsz &&
           rela && relaent == sizeof(SkylineElfRela);
}

static bool skyline_load_rela_table(
    const std::vector<uint8_t>& image,
    uint64_t offset,
    uint64_t size,
    uint32_t symbol_count,
    std::vector<Reloc>& output) {

    if (!size)
        return true;
    if (size % sizeof(SkylineElfRela) || offset > image.size() ||
        size > image.size() - offset)
        return false;

    const size_t count = static_cast<size_t>(size / sizeof(SkylineElfRela));
    if (count > 1000000 || output.size() > 1000000 - count)
        return false;

    for (size_t i = 0; i < count; ++i) {
        SkylineElfRela r{};
        if (!nro_read(image, offset + i * sizeof(r), r))
            return false;

        const uint32_t type = uint32_t(r.info);
        const uint32_t sym = uint32_t(r.info >> 32);
        if (sym >= symbol_count)
            return false;

        output.push_back({r.offset, type, sym, r.addend});
    }
    return true;
}

static bool load_skyline_nro(const std::filesystem::path& path) {
    const std::string plugin_name = path.filename().string();

    if (!skyline_plugin_slot_available()) {
        log("skyline: %s skipped: plugin address range unavailable",
            plugin_name.c_str());
        return false;
    }

    if (g_skyline_next_slot >= kSkylinePluginSlotCount) {
        log("skyline: %s skipped: all four plugin slots are occupied",
            plugin_name.c_str());
        return false;
    }

    const uint64_t base =
        kSkylinePluginBase + g_skyline_next_slot++ * kSkylinePluginSlotSize;

    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        log("skyline: %s cannot be opened", plugin_name.c_str());
        return false;
    }

    const std::streamoff length = file.tellg();
    if (length <= 0 || uint64_t(length) > SIZE_MAX) {
        log("skyline: %s has invalid file size", plugin_name.c_str());
        return false;
    }

    std::vector<uint8_t> raw(static_cast<size_t>(length));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(raw.data()), length);
    if (!file || file.gcount() != length) {
        log("skyline: %s read was incomplete", plugin_name.c_str());
        return false;
    }

    std::string error;
    auto nro = nce::parse_nro_bytes(raw, path.string(), error);
    if (!nro) {
        log("skyline: %s rejected: %s", plugin_name.c_str(), error.c_str());
        return false;
    }

    uint64_t hash = 0, strtab = 0, symtab = 0, strsz = 0;
    uint64_t rela = 0, relasz = 0, relaent = 0;
    uint64_t jmprel = 0, pltrelsz = 0, pltrel = 0;
    uint64_t dt_init = 0, dt_init_array = 0, dt_init_array_size = 0;

    if (!skyline_parse_dynamic(nro->image, nro->mod0_offset,
            hash, strtab, symtab, strsz, rela, relasz, relaent,
            jmprel, pltrelsz, pltrel, dt_init, dt_init_array, dt_init_array_size) ||
        (pltrelsz && pltrel != 7)) {
        log("skyline: %s has invalid dynamic metadata", plugin_name.c_str());
        return false;
    }

    uint32_t buckets = 0, symbol_count = 0;
    if (!nro_read(nro->image, hash, buckets) ||
        !nro_read(nro->image, hash + 4, symbol_count) ||
        !symbol_count ||
        symbol_count > nro->image.size() / sizeof(NroDynamicSymbol) ||
        symtab > nro->image.size() ||
        uint64_t(symbol_count) >
            (nro->image.size() - symtab) / sizeof(NroDynamicSymbol) ||
        strtab > nro->image.size() ||
        strsz > nro->image.size() - strtab) {
        log("skyline: %s has invalid symbol table bounds", plugin_name.c_str());
        return false;
    }
    (void)buckets;

    auto plugin = std::make_unique<SkylinePluginRuntime>();
    plugin->name = plugin_name;
    plugin->nro = std::move(nro);
    plugin->base = base;
    plugin->dt_init = dt_init;
    plugin->dt_init_array = dt_init_array;
    plugin->dt_init_array_size = dt_init_array_size;

    const auto& image = plugin->nro->image;
    plugin->names.resize(symbol_count);
    plugin->symbols.resize(symbol_count);

    for (uint32_t i = 0; i < symbol_count; ++i) {
        NroDynamicSymbol raw_symbol{};
        if (!nro_read(image, symtab + uint64_t(i) * sizeof(raw_symbol),
                      raw_symbol)) {
            log("skyline: %s has a truncated symbol table", plugin_name.c_str());
            return false;
        }

        if (raw_symbol.name >= strsz)
            continue;

        const char* start = reinterpret_cast<const char*>(
            image.data() + strtab + raw_symbol.name);
        const size_t remaining = static_cast<size_t>(strsz - raw_symbol.name);
        const void* end = std::memchr(start, 0, remaining);
        if (!end) {
            log("skyline: %s has an unterminated symbol name",
                plugin_name.c_str());
            return false;
        }

        plugin->names[i].assign(
            start, static_cast<const char*>(end) - start);

        plugin->symbols[i] = {
            plugin->names[i].c_str(),
            raw_symbol.value,
            raw_symbol.size,
            uint8_t(raw_symbol.info & 0x0f),
            uint8_t(raw_symbol.info >> 4),
            uint8_t(raw_symbol.section == 0)
        };
    }

    if (!skyline_load_rela_table(image, rela, relasz, symbol_count,
                                 plugin->relocs) ||
        !skyline_load_rela_table(image, jmprel, pltrelsz, symbol_count,
                                 plugin->relocs)) {
        log("skyline: %s has invalid relocation tables", plugin_name.c_str());
        return false;
    }

    const uint64_t bss = plugin->nro->data + plugin->nro->data_size;
    if (plugin->nro->image.size() > kSkylinePluginSlotSize ||
        bss > kSkylinePluginSlotSize ||
        plugin->nro->bss_size > kSkylinePluginSlotSize - bss) {
        log("skyline: %s exceeds its 256 MiB slot", plugin_name.c_str());
        return false;
    }

    const uint64_t raw_size = std::max<uint64_t>(
        plugin->nro->image.size(), bss + plugin->nro->bss_size);
    const uint64_t mapped_size = (raw_size + 0xffff) & ~uint64_t(0xffff);
    if (!mapped_size || mapped_size > kSkylinePluginSlotSize ||
        !commit(base, mapped_size)) {
        log("skyline: %s mapping allocation failed at %llx",
            plugin_name.c_str(), (unsigned long long)base);
        return false;
    }

    plugin->mapped_size = mapped_size;
    std::memset(reinterpret_cast<void*>(base), 0, mapped_size);
    std::memcpy(reinterpret_cast<void*>(base), image.data(), image.size());

    plugin->info.name = plugin->name.c_str();
    plugin->info.base = base;
    plugin->info.text = plugin->nro->text;
    plugin->info.text_size = plugin->nro->text_size;
    plugin->info.ro = plugin->nro->ro;
    plugin->info.ro_size = plugin->nro->ro_size;
    plugin->info.data = plugin->nro->data;
    plugin->info.data_size = plugin->nro->data_size;
    plugin->info.bss = bss;
    plugin->info.bss_size = plugin->nro->bss_size;
    plugin->info.funcs = nullptr;
    plugin->info.func_count = 0;
    plugin->info.relocs = plugin->relocs.data();
    plugin->info.reloc_count = plugin->relocs.size();
    plugin->info.symbols = plugin->symbols.data();
    plugin->info.symbol_count = plugin->symbols.size();

    // Resolve imports after main and SDK have been linked.
    // Priority: plugin definitions, HLE, main, SDK.
    enum : uint8_t {
        kImportUnresolved = 0,
        kImportPlugin = 1,
        kImportHle = 2,
        kImportMain = 3,
        kImportSdk = 4
    };

    std::vector<uint64_t> resolved_symbols(symbol_count, 0);

    size_t imports_plugin = 0;
    size_t imports_hle = 0;
    size_t imports_main = 0;
    size_t imports_sdk = 0;
    size_t imports_unresolved = 0;

    for (uint32_t i = 0; i < symbol_count; ++i) {
        const Symbol& sym = plugin->symbols[i];
        if (i == 0 || !sym.imported)
            continue;

        const char* name = plugin->names[i].c_str();
        uint64_t target = 0;
        uint8_t source = kImportUnresolved;

        // First: a definition inside this plugin.
        if (name[0]) {
            for (uint32_t j = 1; j < symbol_count; ++j) {
                const Symbol& local = plugin->symbols[j];
                if (!local.imported && local.bind != 0 &&
                    plugin->names[j] == name) {
                    target = base + local.value;
                    source = kImportPlugin;
                    break;
                }
            }
        }

        // __nro_header_start denotes the beginning of this NRO.
        if (!target && name[0] &&
            std::strcmp(name, "__nro_header_start") == 0) {
            target = base;
            source = kImportPlugin;
            log("skyline: %s __nro_header_start -> plugin base %llx",
                plugin->name.c_str(), (unsigned long long)base);
        }

        // Then registered HLE handlers.
        if (!target && name[0] && hle_lookup(name) && !skyline_game_hle(name)) {
            target = hle_address(name);
            source = kImportHle;
        }

        // Then main, followed by SDK exports.
        if (!target && name[0]) {
            target = skyline_module_symbol(g_main, name);
            if (target)
                source = kImportMain;
        }

        if (!target && name[0]) {
            target = skyline_module_symbol(g_sdk, name);
            if (target)
                source = kImportSdk;
        }

        // An unresolved weak symbol is valid and resolves to zero.
        // For unresolved strong symbols, use the loader's missing-import
        // HLE stub so a later call is logged instead of jumping to zero.
        if (!target && name[0] && sym.bind != 2) {
            target = hle_address(name);
            source = kImportUnresolved;
        }

        resolved_symbols[i] = target;

        if (std::strstr(name, "Random") ||
            std::strstr(name, "random") ||
            std::strstr(name, "csrng") ||
            std::strstr(name, "time")) {
            const char* source_name =
                source == kImportPlugin ? "plugin" :
                source == kImportHle ? "HLE" :
                source == kImportMain ? "main" :
                source == kImportSdk ? "SDK" : "unresolved";

            log("skyline: import-resolution plugin=%s symbol=%s "
                "source=%s target=0x%016llx description=%s",
                plugin->name.c_str(), name, source_name,
                (unsigned long long)target,
                describe(target).c_str());
        }

        switch (source) {
        case kImportPlugin: ++imports_plugin; break;
        case kImportHle: ++imports_hle; break;
        case kImportMain: ++imports_main; break;
        case kImportSdk: ++imports_sdk; break;
        default:
            ++imports_unresolved;
            log("skyline: %s unresolved import[%u] %s%s",
                plugin->name.c_str(), i, name,
                sym.bind == 2 ? " (weak; resolved to zero)" : "");
            break;
        }
    }

    size_t applied_relative = 0;
    size_t applied_glob_dat = 0;
    size_t applied_jump_slot = 0;
    size_t applied_abs64 = 0;
    size_t targets_text = 0;
    size_t targets_ro = 0;
    size_t targets_data = 0;
    size_t targets_bss = 0;
    size_t targets_outside = 0;

    bool relocation_ok = true;

    for (const Reloc& r : plugin->relocs) {
        if (r.type == 0)
            continue;

        if (r.offset > mapped_size ||
            sizeof(uint64_t) > mapped_size - r.offset) {
            ++targets_outside;
            log("skyline: %s relocation target outside mapped image: %llx",
                plugin->name.c_str(), (unsigned long long)r.offset);
            relocation_ok = false;
            break;
        }

        // Classify the complete 8-byte relocation write.
        enum class TargetSegment { Text, Ro, Data, Bss, Outside };
        auto contains_write = [&](uint64_t begin, uint64_t size) {
            return size && r.offset >= begin &&
                r.offset - begin <= size &&
                sizeof(uint64_t) <= size - (r.offset - begin);
        };

        TargetSegment segment = TargetSegment::Outside;
        if (contains_write(plugin->nro->text, plugin->nro->text_size))
            segment = TargetSegment::Text;
        else if (contains_write(plugin->nro->ro, plugin->nro->ro_size))
            segment = TargetSegment::Ro;
        else if (contains_write(plugin->nro->data, plugin->nro->data_size))
            segment = TargetSegment::Data;
        else if (contains_write(
                     plugin->nro->data + plugin->nro->data_size,
                     plugin->nro->bss_size))
            segment = TargetSegment::Bss;

        switch (segment) {
        case TargetSegment::Text: ++targets_text; break;
        case TargetSegment::Ro: ++targets_ro; break;
        case TargetSegment::Data: ++targets_data; break;
        case TargetSegment::Bss: ++targets_bss; break;
        default: ++targets_outside; break;
        }

        // Text is executable and must not receive relocation writes.
        // RO remains host-writable until the plugin's mapping is finalized.
        if (segment == TargetSegment::Text ||
            segment == TargetSegment::Outside) {
            log("skyline: %s rejected relocation target %llx "
                "(segment=%s)",
                plugin->name.c_str(),
                (unsigned long long)r.offset,
                segment == TargetSegment::Text ? "text" : "outside");
            relocation_ok = false;
            break;
        }

        uint64_t target = 0;
        if (r.type == R_AARCH64_RELATIVE) {
            target = base;
        } else if (r.type == R_AARCH64_ABS64 ||
                   r.type == R_AARCH64_GLOB_DAT ||
                   r.type == R_AARCH64_JUMP_SLOT) {
            if (r.sym >= symbol_count) {
                log("skyline: %s relocation has invalid symbol index %u",
                    plugin->name.c_str(), r.sym);
                relocation_ok = false;
                break;
            }

            const Symbol& sym = plugin->symbols[r.sym];
            target = sym.imported
                ? resolved_symbols[r.sym]
                : base + sym.value;

            // Zero is valid for an unresolved weak import.
            if (!target && !(sym.imported && sym.bind == 2)) {
                log("skyline: %s relocation has unresolved symbol %s",
                    plugin->name.c_str(),
                    plugin->names[r.sym].c_str());
                relocation_ok = false;
                break;
            }
        } else {
            log("skyline: %s unsupported relocation type %u",
                plugin->name.c_str(), r.type);
            relocation_ok = false;
            break;
        }

        const uint64_t value = target + uint64_t(r.addend);
        std::memcpy(reinterpret_cast<void*>(base + r.offset),
                    &value, sizeof(value));

        switch (r.type) {
        case R_AARCH64_RELATIVE: ++applied_relative; break;
        case R_AARCH64_GLOB_DAT: ++applied_glob_dat; break;
        case R_AARCH64_JUMP_SLOT: ++applied_jump_slot; break;
        case R_AARCH64_ABS64: ++applied_abs64; break;
        }
    }

        log("skyline: %s imports: plugin=%zu HLE=%zu main=%zu SDK=%zu "
        "unresolved=%zu",
        plugin->name.c_str(), imports_plugin, imports_hle,
        imports_main, imports_sdk, imports_unresolved);
    plugin->imports_plugin = imports_plugin;
    plugin->imports_hle = imports_hle;
    plugin->imports_main = imports_main;
    plugin->imports_sdk = imports_sdk;
    plugin->imports_unresolved = imports_unresolved;

    log("skyline: %s relocations applied: RELATIVE=%zu GLOB_DAT=%zu "
        "JUMP_SLOT=%zu ABS64=%zu; targets text=%zu ro=%zu data=%zu "
        "bss=%zu outside=%zu",
        plugin->name.c_str(), applied_relative, applied_glob_dat,
        applied_jump_slot, applied_abs64, targets_text, targets_ro,
        targets_data, targets_bss, targets_outside);
    plugin->reloc_relative = applied_relative;
    plugin->reloc_glob_dat = applied_glob_dat;
    plugin->reloc_jump_slot = applied_jump_slot;
    plugin->reloc_abs64 = applied_abs64;

    if (!relocation_ok) {
        decommit(base, mapped_size);
        vm_set(base, mapped_size, kMemFree, 0);
        log("skyline: %s skipped: relocation failed", plugin_name.c_str());
        return false;
    }

    if (plugin->info.text_size)
        vm_set(base + plugin->info.text, plugin->info.text_size, kMemCode, 5);
    if (plugin->info.ro_size)
        vm_set(base + plugin->info.ro, plugin->info.ro_size, kMemCode, 1);
    const uint64_t data_extent =
        plugin->info.data_size + plugin->info.bss_size;
    if (data_extent)
        vm_set(base + plugin->info.data, data_extent, kMemCodeData, 3);

    LoadedModule loaded{&plugin->info, base, mapped_size, nullptr};
    if (!nce::prepare_module_optional(loaded)) {
        decommit(base, mapped_size);
        vm_set(base, mapped_size, kMemFree, 0);
        log("skyline: %s skipped: NCE preparation failed",
            plugin_name.c_str());
        return false;
    }

    log("skyline: %s mapped at %llx (+%llx), %zu symbols, %zu relocations; "
        "NCE prepared; execution deferred until nnMain",
        plugin_name.c_str(),
        (unsigned long long)base,
        (unsigned long long)mapped_size,
        plugin->symbols.size(),
        plugin->relocs.size());

    skyline_install_bonus_trace_probes(loaded, plugin_name);

    g_skyline_plugins.push_back(std::move(plugin));
    return true;
}


static bool skyline_plugin_function(
    const SkylinePluginRuntime& plugin,
    uint64_t address
) {
    const uint64_t text_begin = plugin.base + plugin.info.text;

    return plugin.info.text_size &&
           address >= text_begin &&
           address - text_begin < plugin.info.text_size &&
           (address & 3) == 0 &&
           guest_range_ok(address, sizeof(uint32_t), 1);
}

static void run_skyline_plugins(CPU& c) {
    skyline_load_hook_mode();
    for (const auto& owned : g_skyline_plugins) {
        SkylinePluginRuntime& plugin = *owned;

        if (!skyline_plugin_allowed(plugin.name)) {
            log("skyline: plugin skipped by allowlist: %s",
                plugin.name.c_str());
            continue;
        }

        log("skyline: begin controlled execution of %s",
            plugin.name.c_str());

        if (plugin.dt_init) {
            const uint64_t target = plugin.base + plugin.dt_init;

            if (plugin.dt_init < plugin.info.text_size &&
                skyline_plugin_function(plugin, target)) {
                log("skyline: %s calling DT_INIT at %llx",
                    plugin.name.c_str(),
                    (unsigned long long)target);

                call_preserving(c, target);

                log("skyline: %s DT_INIT returned",
                    plugin.name.c_str());
            } else {
                log("skyline: %s skipped invalid DT_INIT offset=%llx",
                    plugin.name.c_str(),
                    (unsigned long long)plugin.dt_init);
            }
        }

        if (plugin.dt_init_array_size) {
            const uint64_t offset = plugin.dt_init_array;
            const uint64_t size = plugin.dt_init_array_size;

            if (!offset ||
                size % sizeof(uint64_t) ||
                size / sizeof(uint64_t) > 4096 ||
                offset > plugin.nro->image.size() ||
                size > plugin.nro->image.size() - offset ||
                offset > plugin.mapped_size ||
                size > plugin.mapped_size - offset ||
                !guest_range_ok(plugin.base + offset, size, 1)) {
                log("skyline: %s rejected DT_INIT_ARRAY offset=%llx size=%llx",
                    plugin.name.c_str(),
                    (unsigned long long)offset,
                    (unsigned long long)size);
            } else {
                const size_t count =
                    static_cast<size_t>(size / sizeof(uint64_t));

                for (size_t i = 0; i < count; ++i) {
                    uint64_t target = 0;

                    std::memcpy(
                        &target,
                        reinterpret_cast<const void*>(
                            plugin.base + offset + i * sizeof(uint64_t)
                        ),
                        sizeof(target)
                    );

                    if (!target)
                        continue;

                    if (!skyline_plugin_function(plugin, target)) {
                        log("skyline: %s skipped invalid init_array[%zu]=%llx",
                            plugin.name.c_str(),
                            i,
                            (unsigned long long)target);
                        continue;
                    }

                    log("skyline: %s calling init_array[%zu] at %llx",
                        plugin.name.c_str(),
                        i,
                        (unsigned long long)target);

                    call_preserving(c, target);

                    log("skyline: %s init_array[%zu] returned",
                        plugin.name.c_str(),
                        i);
                }
            }
        }

        // Read dispatch slots after DT_INIT and init_array constructors.
        if (plugin.name == "libp5r_bdsm.nro") {
            static constexpr uint64_t kDispatchSlots[] = {
                0x51138, 0x511d0, 0x511d8
            };

            for (uint64_t offset : kDispatchSlots) {
                if (offset > plugin.mapped_size ||
                    sizeof(uint64_t) > plugin.mapped_size - offset) {
                    log("skyline: dispatch-slot offset=0x%llx outside mapped image",
                        (unsigned long long)offset);
                    continue;
                }

                uint64_t value = 0;
                std::memcpy(&value,
                    reinterpret_cast<const void*>(plugin.base + offset),
                    sizeof(value));

                const Reloc* slot_reloc = nullptr;
                for (const Reloc& r : plugin.relocs) {
                    if (r.offset == offset) {
                        slot_reloc = &r;
                        break;
                    }
                }

                const char* symbol = "<no-relocation>";
                uint32_t reloc_type = 0;
                int64_t addend = 0;

                if (slot_reloc) {
                    reloc_type = slot_reloc->type;
                    addend = slot_reloc->addend;
                    if (reloc_type != R_AARCH64_RELATIVE &&
                        slot_reloc->sym < plugin.names.size()) {
                        symbol = plugin.names[slot_reloc->sym].c_str();
                    }
                }

                const std::string target_desc = describe(value);
                const std::string module_desc = skyline_module_address(value);
                const std::string plugin_desc =
                    skyline_plugin_address_label(value);

                log("skyline: dispatch-slot plugin=%s offset=0x%llx "
                    "address=0x%llx value=0x%016llx reloc=%u "
                    "symbol=%s addend=%lld target=%s module=%s plugin_target=%s",
                    plugin.name.c_str(),
                    (unsigned long long)offset,
                    (unsigned long long)(plugin.base + offset),
                    (unsigned long long)value,
                    reloc_type, symbol, (long long)addend,
                    target_desc.c_str(), module_desc.c_str(),
                    plugin_desc.c_str());
            }
        }

        uint64_t entry = 0;

        for (size_t i = 1; i < plugin.symbols.size(); ++i) {
            const Symbol& symbol = plugin.symbols[i];

            if (!symbol.imported && plugin.names[i] == "main") {
                entry = plugin.base + symbol.value;
                break;
            }
        }

        if (!entry || !skyline_plugin_function(plugin, entry)) {
            log("skyline: %s has no valid main entry; execution stopped",
                plugin.name.c_str());
            skyline_report_option_diff(plugin);
            continue;
        }

        for (unsigned i = 0; i < 8; ++i)
            c.x[i] = 0;

        log("skyline: %s calling plugin main at %llx",
            plugin.name.c_str(),
            (unsigned long long)entry);

        const uint64_t function_hooks_before =
            g_skyline_function_hook_requests;
        const uint64_t inline_hooks_before =
            g_skyline_inline_hook_requests;
        const uint64_t inline_installed_before =
            g_skyline_inline_hooks_installed;

        call_preserving(c, entry);
        const bool main_returned_normally = true;

        log("skyline: %s plugin main returned",
            plugin.name.c_str());

        skyline_report_option_diff(plugin);

        log("skyline: %s post-main hooks: function_requests=%llu "
            "inline_requests=%llu inline_installed=%llu "
            "mode=%s main_returned=%s",
            plugin.name.c_str(),
            (unsigned long long)(
                g_skyline_function_hook_requests - function_hooks_before),
            (unsigned long long)(
                g_skyline_inline_hook_requests - inline_hooks_before),
            (unsigned long long)(
                g_skyline_inline_hooks_installed - inline_installed_before),
            skyline_hook_mode_name(),
            main_returned_normally ? "yes" : "no");

        log("skyline: %s post-main imports: plugin=%zu HLE=%zu main=%zu "
            "SDK=%zu unresolved=%zu; relocations: RELATIVE=%zu "
            "GLOB_DAT=%zu JUMP_SLOT=%zu ABS64=%zu",
            plugin.name.c_str(),
            plugin.imports_plugin,
            plugin.imports_hle,
            plugin.imports_main,
            plugin.imports_sdk,
            plugin.imports_unresolved,
            plugin.reloc_relative,
            plugin.reloc_glob_dat,
            plugin.reloc_jump_slot,
            plugin.reloc_abs64
        );
    }
}

static uint64_t g_random_bytes_original = 0;
static uint64_t g_random_bytes_calls = 0;
static bool g_bonus_random_bytes_logged = false;

static void skyline_trace_generate_random_bytes(CPU& c) {
    const uint64_t destination = c.x[0];
    const uint64_t requested_size = c.x[1];
    const uint64_t caller = c.x[30];

    const uint64_t invocation =
        __atomic_add_fetch(&g_random_bytes_calls, uint64_t(1),
                           __ATOMIC_RELAXED);

    const std::string caller_description =
        skyline_module_address(caller >= 4 ? caller - 4 : caller);

    // Execute the real SDK function through its NCE trampoline.
    call(c, g_random_bytes_original);
    const uint64_t x0_after = c.x[0];

    uint8_t bytes[32]{};
    const size_t count = static_cast<size_t>(
        std::min<uint64_t>(requested_size, sizeof(bytes)));

    // Inspect output only when the guest destination is readable.
    const bool output_readable =
        count == 0 || guest_range_ok(destination, count, 1);

    if (count && output_readable) {
        std::memcpy(bytes,
                    reinterpret_cast<const void*>(destination),
                    count);
    }

    char hex[32 * 3 + 1]{};
    size_t used = 0;

    for (size_t i = 0; i < count; ++i) {
        const int n = std::snprintf(
            hex + used, sizeof(hex) - used,
            "%s%02x", i ? " " : "", bytes[i]);

        if (n <= 0)
            break;

        used += static_cast<size_t>(n);
    }

    const SkylinePluginRuntime* caller_plugin =
        skyline_plugin_from_address(caller, true);
    if (!g_bonus_random_bytes_logged && caller_plugin &&
        caller_plugin->name == "libp5r_bdsm.nro" &&
        count >= 16 && output_readable) {
        char first16[16 * 2 + 1]{};
        for (size_t i = 0; i < 16; ++i)
            std::snprintf(first16 + i * 2, sizeof(first16) - i * 2,
                          "%02x", bytes[i]);
        log("skyline: libp5r_bdsm.nro GenerateRandomBytes first16=%s",
            first16);
        g_bonus_random_bytes_logged = true;
    }

    const bool inside_bonus_callback =
        plugin_trace_active() &&
        plugin_trace_hook() &&
        std::strcmp(plugin_trace_hook(), "generic") == 0 &&
        g_main &&
        plugin_trace_target() == g_main->base + 0xcc2d1c;

    log("skyline: random-bytes invocation=%llu tid=%ld "
        "caller=0x%016llx (%s) destination=0x%016llx "
        "size=%llu x0_after=0x%llx output_size=%zu output=[%s] "
        "callback=%s callback_invocation=%llu callback_target=0x%llx "
        "plugin_trace=%s plugin_target=0x%llx",
        (unsigned long long)invocation,
        skyline_current_tid(),
        (unsigned long long)caller,
        caller_description.c_str(),
        (unsigned long long)destination,
        (unsigned long long)requested_size,
        (unsigned long long)x0_after,
        count, output_readable ? hex : "<unreadable>",
        inside_bonus_callback ? "inside" : "outside",
        (unsigned long long)(plugin_trace_active()
            ? plugin_trace_invocation() : 0),
        (unsigned long long)(plugin_trace_active()
            ? plugin_trace_target() : 0),
        plugin_trace_active() ? plugin_trace_hook() : "none",
        (unsigned long long)plugin_trace_target());
}

static void skyline_install_random_trace() {
    if (!g_skyline_plugin_trace_enabled || g_random_bytes_original)
        return;

    static constexpr const char* kRandomSymbol =
        "_ZN2nn2os19GenerateRandomBytesEPvm";

    const uint64_t target = skyline_module_symbol(g_sdk, kRandomSymbol);

    if (!target) {
        log("skyline: random trace: SDK symbol %s not found",
            kRandomSymbol);
        return;
    }

    const uint64_t original =
        hook_function(target, skyline_trace_generate_random_bytes);

    if (!original) {
        log("skyline: random trace: hook installation failed "
            "target=0x%llx (%s)",
            (unsigned long long)target, describe(target).c_str());
        return;
    }

    g_random_bytes_original = original;

    log("skyline: random trace installed target=0x%016llx "
        "original=0x%016llx description=%s",
        (unsigned long long)target,
        (unsigned long long)original,
        describe(target).c_str());
}

static void inspect_skyline_nro(const std::filesystem::path& path) {
    (void)load_skyline_nro(path);
}

}  // namespace
#endif

// Run prepared Skyline plugins after game initialization and immediately
// before entering the real game nnMain.
static void nn_main(CPU& c) {
#if NX_NCE
    // SDK text is already mapped and NCE-prepared. Install before either
    // plugin phase, including before_ctors, and before SDK constructors.
    skyline_install_random_trace();

    const bool plugins_before_ctors =
        skyline_plugin_phase_before_ctors();
    if (plugins_before_ctors)
        run_skyline_plugins(c);
#endif

    init_module(c, *g_sdk);

    init_module(c, *g_main);
    game::after_init();

#if NX_NCE
    if (!plugins_before_ctors)
        run_skyline_plugins(c);
#endif

    log("entering nnMain");

    uint64_t real = 0;

    for (size_t k = 0; k < g_main->symbol_count; ++k) {
        const Symbol& symbol = g_main->symbols[k];

        if (!symbol.imported && symbol.name &&
            std::strcmp(symbol.name, "nnMain") == 0) {
            real = g_main->base + symbol.value;
            break;
        }
    }

    if (!real) {
        fatal("real nnMain export not found");
        return;
    }

    call(c, real);
}

NX_HLE("nnMain", nn_main);

// ---- boot -----------------------------------------------------------------------------------------------------

void boot() {
    if (const char* t = std::getenv("NX_TRACE")) g_trace = *t == '1';
    if (plat::setting("trace") == "1") g_trace = true;
    memory_init();
    kernel_init();
    init_random_entropy();

#if NX_NCE
    skyline_load_debug_settings();
    // P5R 1.0.2 test: only execute modules from the explicitly selected game image.
    // Never fall back to a separately extracted ExeFS directory.
    nce::init();
    static std::unique_ptr<nce::NsoModule> nso[3];
    const char* names[2] = {"main", "sdk"};
    const nxi::GameImage* image = game_image();
    if (!image)
        fatal("P5R 1.0.2 test requires a selected game image; refusing extracted ExeFS fallback");
    for (int i = 0; i < 2; i++) {
        std::string error;
        const uint64_t base = kModuleBase + uint64_t(i) * 0x10000000;
        auto it = image->exefs().find(names[i]);
        if (it == image->exefs().end())
            fatal("selected game image's ExeFS has no %s", names[i]);
        nso[i] = nce::load_nso_bytes(it->second, std::string("ExeFS/") + names[i], names[i], base, error);
        if (!nso[i]) fatal("%s", error.c_str());
    }
    const char* want = game::kInfo.main_build_id;
    auto build_id_hex = [](const std::vector<uint8_t>& id) {
        std::string hex;
        hex.reserve(id.size() * 2);
        for (uint8_t b : id) {
            char byte[3];
            std::snprintf(byte, sizeof byte, "%02X", b);
            hex += byte;
        }
        return hex;
    };
    const std::string main_id = build_id_hex(nso[0]->build_id);
    const bool main_matches = want &&
        main_id.compare(0, std::strlen(want), want) == 0;

    if (plat::setting("version_log") == "1") {
        const std::string sdk_id = build_id_hex(nso[1]->build_id);
        log("version: title_id=%016llX main_build_id=%s expected_main_prefix=%s main_match=%s sdk_build_id=%s",
            static_cast<unsigned long long>(image->title_id()), main_id.c_str(),
            want ? want : "(none)", main_matches ? "yes" : "no", sdk_id.c_str());
    }

    if (want && !main_matches)
        fatal("exefs/main is build %s, not %s: this port is made for one version of the game (%s)",
              main_id.c_str(), want, "use the Persona 5 Royal 1.0.2 ExeFS");
    g_main = &nso[0]->info;
    g_sdk = &nso[1]->info;

    // Read-only Skyline plugin import inspection. Plugins are not loaded or executed.
    namespace fs = std::filesystem;
    const fs::path data_root = fs::u8path(plat::data_root());
    const fs::path mods_root = data_root / "mods";
    std::vector<fs::path> plugin_paths;
    std::error_code ec;

    // The legacy mod layout remains supported during migration.
    // Atmosphere title-RomFS plugins take precedence over a legacy plugin
    // with the same filename, matching the title overlay's higher priority.
    auto collect_plugin_files = [&](const fs::path& plugins_dir,
                                    bool atmosphere_override) {
        std::error_code plugins_ec;
        if (!fs::is_directory(plugins_dir, plugins_ec) || plugins_ec)
            return;

        log("skyline: plugin directory: %s (%s)",
            plugins_dir.string().c_str(),
            atmosphere_override ? "Atmosphere title RomFS" : "legacy mod");

        for (fs::directory_iterator plugin_it(plugins_dir, plugins_ec), plugin_end;
             !plugins_ec && plugin_it != plugin_end;
             plugin_it.increment(plugins_ec)) {
            std::error_code file_ec;
            if (!plugin_it->is_regular_file(file_ec) || file_ec)
                continue;

            const fs::path plugin_path = plugin_it->path();
            if (plugin_path.extension() != ".nro")
                continue;

            if (atmosphere_override) {
                const std::string filename = plugin_path.filename().string();
                plugin_paths.erase(
                    std::remove_if(plugin_paths.begin(), plugin_paths.end(),
                        [&](const fs::path& existing) {
                            return existing.filename().string() == filename;
                        }),
                    plugin_paths.end());
            }
            plugin_paths.push_back(plugin_path);
        }
    };

    if (fs::is_directory(mods_root, ec) && !ec) {
        for (fs::directory_iterator it(mods_root, ec), finish;
             !ec && it != finish; it.increment(ec)) {
            std::error_code entry_ec;
            if (!it->is_directory(entry_ec) || entry_ec)
                continue;

            const std::string folder = it->path().filename().string();
            if (folder.empty() || folder[0] == '.' || folder[0] == '_')
                continue;

            collect_plugin_files(
                it->path() / "romfs" / "skyline" / "plugins", false);
        }
    }

    char title_id[17]{};
    std::snprintf(title_id, sizeof(title_id), "%016llX",
        static_cast<unsigned long long>(image->title_id()));
    collect_plugin_files(
        data_root / "sdmc" / "atmosphere" / "contents" /
            title_id / "romfs" / "skyline" / "plugins",
        true);

    std::sort(plugin_paths.begin(), plugin_paths.end());
    log("skyline: discovered %zu plugin NRO file(s)", plugin_paths.size());

    // This boot batch intentionally contains only the game's main and SDK modules.
    const ModuleInfo* mods[] = {g_main, g_sdk};
    const uint8_t* images[] = {
        nso[0]->image.data(), nso[1]->image.data()
    };
    load_modules(mods, 2, "", images, static_cast<size_t>(-1));

    // Main/SDK exports are linked before plugin relocation and preparation.
// Plugin constructors and entry points run later from nn_main.
    for (const fs::path& plugin_path : plugin_paths)
        inspect_skyline_nro(plugin_path);
#else
    g_main = &nx_module_main, g_sdk = &nx_module_sdk;
    const ModuleInfo* mods[] = {g_main, g_sdk};
    load_modules(mods, 2, plat::data_root() + "/analysis");
#endif

    uint64_t tdata = 0, tdata_end = 0;
    if (tdata_range(*g_main, tdata, tdata_end) && tdata_end > tdata) {
        set_tls_template(tdata, tdata_end);
        log("main .tdata: %llu bytes", (unsigned long long)(tdata_end - tdata));
    }
    uint32_t main_thread = create_main_thread(16ull << 20);
    CPU& c = current_cpu();
    c.x[0] = main_thread;
    c.x[1] = g_main->base;
    // SDK 9: Start(thread, main base, init, fini). SDK 16 adds a first callback: rtld's sets a word to 1 (rtld+0x1330
    // in Wonder), before its init and fini that walk the module list.
    uint64_t start = find_symbol("_ZN2nn4init5StartEmmPFvvES2_");
    if (start) {
        c.x[2] = hle_address("__rtld_init");
        c.x[3] = hle_address("__rtld_fini");
    } else if ((start = find_symbol("_ZN2nn4init5StartEmmPFvvES2_S2_"))) {
        c.x[2] = hle_address("__rtld_mark");
        c.x[3] = hle_address("__rtld_init");
        c.x[4] = hle_address("__rtld_fini");
    } else {
        fatal("nn::init::Start not found");
    }
    c.x[30] = hle_address("__process_return");
    log("entering nn::init::Start at %s", describe(start).c_str());
    call(c, start);
    log("returned from nn::init::Start");
}

}  // namespace nx
