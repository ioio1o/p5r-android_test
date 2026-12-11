#include <map>\n// Persona 5 Royal (01005CA01580E000, 1.0.2, BID D4B150B29A931CD3): what the shared runtime needs to know about the
// game, and what only P5R needs. The game draws through NVN (Atlus' GFD engine); its shaders live in the GFD shader
// caches BASE/GFDNXHHPRESET*.GSC of ALL_USEU.CPK (tools/gsc_shaders.py). Notes: games/p5r/PROGRESO.md.
#include <algorithm>
#include "nvn/nvn_ultrawide.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nx/game.h>
#include <nx/runtime.h>

#if NX_NCE
#include "nce/nce.h"
#endif

#include "platform.h"

namespace nx {

namespace nvn {
uint64_t presents_recorded();  // runtime nvn_state.cpp: nvnQueuePresentTexture calls so far
void linear_write_back_pause(bool paused);  // runtime nvn_draw.cpp: no copies of linear targets back to memory
}

const game::Info game::kInfo = {"p5r", "Persona 5 Royal", 0x01005CA01580E000ull, "io.github.p5rrecomp",
                                "private/p5r", 0 /* main.npdm: no system resource (SDK 13) */,
                                "D4B150B29A931CD3" /* Persona 5 Royal 1.0.2 */, "1.0.2"};

namespace {

// glslc, NVN's run-time GLSL compiler, is linked against but the game ships its shaders precompiled (the GSC
// caches). Initialize fails, so nothing is ever compiled.
void glslc_fail(CPU& c) {
    log("p5r: %s called: run-time shader compilation is not supported", hle_current_name());
    c.x[0] = 0;
}

void glslc_nop(CPU& c) { c.x[0] = 0; }

// The engine's assertion handler (main+1028d70, "needle" Rsdx and friends) formats its message and fputs it to
// stderr right before it traps; the SDK's stdio goes nowhere. Copy every fputs line into the log, then do the real
// one.
void fputs_logged(CPU& c) {
    static const uint64_t real = find_symbol("fputs");
    const char* s = reinterpret_cast<const char*>(c.x[0]);
    if (s) {
        std::string line(s, strnlen(s, 1024));
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        log("[guest fputs] %s", line.c_str());
    }
    if (real) call(c, real);
    else c.x[0] = 0;
}

// The frame rate. The game's target frame rate is [[main+0x2209f50]+0x84]: 30 on the Switch, read through main+f73730
// all over the game and set by main+f73740(fps), which also resets the engine's frame timer ([[main+0x220a9c0]]).
// Every frame the game's main thread (main+fd4140) sets the engine's frame interval to 60 / it through a virtual setter
// (main+1048ee0: vsyncs per frame, 1..4, stored at obj+0x30), which the present (main+1025c9c) hands to
// nvnWindowSetPresentInterval. The launcher's 60 fps (NX_FPS_CAP=60) raises the cap to 60 from that setter: on the PC
// the game then ran at 45-60 fps instead of 30. (The Atmosphere cheat that ships with the dump writes
// [[[[main+0x2327B60]+0x10]+0x60]+0x8]+0xF14, a chain that is empty in this port.)
//
// Most of the game steps 1 / target per frame, so under the target it runs slow: at ~10 fps the ATLUS logos took 35 s
// instead of 15 (with a target of 10, 17 s). On the Adreno 610 (~8-13 fps in the 3D title and the casino's cutscenes)
// Joker's fall to the title menu and the police corner played at 30-45 % speed while their music and voices kept real
// time: the sound "ahead". A target that follows the device's frame rate (paced_target) keeps real time, but the game
// is made for steps of 1/30 and 1/60 s: with targets of 19-21 the casino battle where Violet joins never reached its
// command menu (shadows idle, buttons dead; no thread blocked, the battle's logic waited for good), twice. (Running
// the task update more than once per frame drawn instead was worse: PROGRESO 62.) So the target follows the device
// only in scenes (scan_tasks): while the engine runs TITLE_DRAW (the 3D title: Joker's fall to the menu) or event_proc
// (the 3D cutscenes, EVT), and no battle task; the floor there is NX_P5R_SCENE_FPS (10). Everywhere else it stays
// between NX_P5R_MIN_FPS (30 by default: the Switch's own steps) and the cap, which only moves it with the launcher's
// 60 fps (30..60). The casino's scripted field scenes (D00_*_START, with EventSkip and General_* inside, no event_proc) played at
// ~52 % speed there (5.2 s of steps per 10 s at 15 fps: the music ahead, the user's "ambush"). They move Joker to points
// (covers), the kind of wait that hung the battle with targets of 19-21, so there the target only takes the Switch's
// own step and its multiples, the cap, a half and a third of it (30, 15, 10: steps of 1, 2 or 3 thirtieths), mixed
// frame by frame so they add up to real time (paced_target). NX_P5R_FIELD_SCENES=0: they stay at 30 as before.
// The present interval stays the cap's. A file named p5r_fps in the
// data folder holding a number overrides the floor everywhere while it exists (read every ~2 s; to test).
// NX_P5R_AUTO_FPS=0: the target is the cap. NX_P5R_FPS=<5..60>: a fixed target with its own interval, to study.
// NX_P5R_TRACE_INTERVAL=1: the setter's calls are logged.
uint64_t g_interval_setter = 0;  // the original setter (call(c, it))
uint64_t g_main_base = 0;

#if NX_NCE
// P5R 1.0.2: replace the 16:9 aspect constant passed to the engine's aspect setter.
void apply_native_aspect_patch(const LoadedModule& main) {
    constexpr uint64_t kOffset = 0xCE3CC8;
    constexpr uint32_t kOriginal[2] = {0x5291C728u, 0x72A7FC68u};

    if (!main.info || kOffset + sizeof(kOriginal) > main.info->text_size) {
        log("p5r: native 20:9 patch skipped: aspect instructions are outside main text");
        return;
    }

    const uint64_t address = main.base + kOffset;
    const uint32_t found[2] = {ld<uint32_t>(address), ld<uint32_t>(address + 4)};
    if (found[0] != kOriginal[0] || found[1] != kOriginal[1]) {
        log("p5r: native 20:9 patch skipped: unexpected instructions at main+%llx "
            "(%08x %08x; expected %08x %08x)",
            (unsigned long long)kOffset, found[0], found[1], kOriginal[0], kOriginal[1]);
        return;
    }

    // The aspect follows the display (NX_ULTRAWIDE: 1/auto = the screen's shape, or W:H / WxH), never a fixed 20:9.
    setenv("NX_ULTRAWIDE", "1", 0);  // the toggle implies it unless config.txt already set it
    const float k = ::nx::nvn::uw_factor();
    if (!(k > 1.0f)) {
        log("p5r: native aspect patch skipped: the display is not wider than 16:9 (NX_ULTRAWIDE off or a 16:9 screen)");
        return;
    }
    const float aspect = float(16.0 / 9.0) * k;
    uint32_t bits = 0;
    std::memcpy(&bits, &aspect, sizeof bits);
    // movz w8, #low16 ; movk w8, #high16, lsl 16: the original two instructions, for any aspect.
    const uint32_t patched[2] = {0x52800000u | ((bits & 0xFFFFu) << 5) | 8u, 0x72A00000u | ((bits >> 16) << 5) | 8u};

    bool used_rwx = false;
    if (!nce::write_code_checked(address, patched, sizeof(patched), true, &used_rwx)) {
        log("p5r: native 20:9 patch failed: could not write main+%llx",
            (unsigned long long)kOffset);
        return;
    }

    log("p5r: native aspect patch applied at main+%llx (aspect %.4f = 16:9 x %.4f, %s write)",
        (unsigned long long)kOffset, double(aspect), double(k), used_rwx ? "RWX" : "RW fallback");
}

// NX_BOOT_SKIP=1: the boot logo task (main+cb61e0, a state machine) waits out its timers with the engine's timer step
// (main+e4a020: *t += dt*step, clamped to the limit, returns t >= limit). Its nine calls become "return true", so every
// logo wait ends at once and the machine runs its states one frame each. Each site is checked to be a bl to the step.
void apply_boot_skip(const LoadedModule& main) {
    static const uint64_t kSites[] = {0xcb62b4, 0xcb6378, 0xcb651c, 0xcb6550, 0xcb6790, 0xcb6908, 0xcb6954, 0xcb6980, 0xcb69c8};
    constexpr uint64_t kStep = 0xe4a020;
    int done = 0;
    for (uint64_t off : kSites) {
        if (!main.info || off + 4 > main.info->text_size) continue;
        const uint64_t address = main.base + off;
        const uint32_t insn = ld<uint32_t>(address);
        const uint64_t target = off + (uint64_t(int64_t(int32_t(insn << 6) >> 6)) << 2);
        if ((insn & 0xFC000000u) != 0x94000000u || target != kStep) {
            log("p5r: boot skip: main+%llx is not the expected call (%08x)", (unsigned long long)off, insn);
            continue;
        }
        const uint32_t patched = 0x52800020u;  // mov w0, #1
        bool used_rwx = false;
        if (nce::write_code_checked(address, &patched, sizeof patched, true, &used_rwx)) done++;
    }
    log("p5r: boot skip: %d of %zu logo timer waits cut", done, sizeof(kSites) / sizeof(kSites[0]));
    // Logo task, state 14 (main+cb6848): waits for the three logo animations (calls to main+f64070 / main+df1b00, each followed by a
    // tbz on their result at cb6880, cb68bc, cb68e8). The three branches become nops: the state goes on at once.
    // Fade waits (main+ccbbc0 "the fade is done") in the logo task, at cb625c, cb62c0, cb62e0, cb6394, cb655c, cb69e4, cb69f4,
    // become "true". Title task, state 2 (the intro animation, main+cc1e04): its "animation finished" call (main+dfcb20 at cc1eb8)
    // becomes "true". Every site is checked against the instruction it should hold.
    {
        struct Site { uint64_t off; uint32_t want_mask, want; uint32_t patch; uint64_t target; const char* what; };
        static const Site kSites2[] = {
            {0xcb6880, 0xFFF8001Fu, 0x36000000u, 0xD503201Fu, 0, "logo animation 1"},
            {0xcb68bc, 0xFFF8001Fu, 0x36000000u, 0xD503201Fu, 0, "logo animation 2"},
            {0xcb68e8, 0xFFF8001Fu, 0x36000000u, 0xD503201Fu, 0, "logo animation 3"},
            {0xcb625c, 0xFC000000u, 0x94000000u, 0x52800020u, 0xccbbc0, "fade wait"},
            {0xcb62c0, 0xFC000000u, 0x94000000u, 0x52800020u, 0xccbbc0, "fade wait"},
            {0xcb62e0, 0xFC000000u, 0x94000000u, 0x52800020u, 0xccbbc0, "fade wait"},
            {0xcb6394, 0xFC000000u, 0x94000000u, 0x52800020u, 0xccbbc0, "fade wait"},
            {0xcb655c, 0xFC000000u, 0x94000000u, 0x52800020u, 0xccbbc0, "fade wait"},
            {0xcb69e4, 0xFC000000u, 0x94000000u, 0x52800020u, 0xccbbc0, "fade wait"},
            {0xcb69f4, 0xFC000000u, 0x94000000u, 0x52800020u, 0xccbbc0, "fade wait"},
            {0xcc1eb8, 0xFC000000u, 0x94000000u, 0x52800020u, 0xdfcb20, "title intro animation"},
        };
        int cut = 0;
        for (const Site& st : kSites2) {
            if (!main.info || st.off + 4 > main.info->text_size) continue;
            const uint64_t address = main.base + st.off;
            const uint32_t insn = ld<uint32_t>(address);
            bool match = (insn & st.want_mask) == st.want;
            if (match && st.target) {
                const uint64_t target = st.off + (uint64_t(int64_t(int32_t(insn << 6) >> 6)) << 2);
                match = target == st.target;
            }
            if (!match) {
                log("p5r: boot skip: main+%llx (%s) is not the expected instruction (%08x)", (unsigned long long)st.off, st.what, insn);
                continue;
            }
            bool used_rwx = false;
            if (nce::write_code_checked(address, &st.patch, sizeof st.patch, true, &used_rwx)) cut++;
        }
        log("p5r: boot skip: %d of %zu logo animation, fade and title intro waits cut", cut, sizeof(kSites2) / sizeof(kSites2[0]));
    }
    // The network question ("Thieves Guild ... Do you want to connect?") is the task GAME_SEQUENCE_NEWTORK, created by logo
    // state 9 with a call to main+cb4300 at main+cb6320. The call becomes a nop: no task, so state 10's wait for it
    // (main+cb5240 looks the task up by name and is true when it is missing) passes at once. The setting is left as it is.
    {
        constexpr uint64_t kCreate = 0xcb6320;
        const uint64_t address = main.base + kCreate;
        const uint32_t insn = ld<uint32_t>(address);
        const uint64_t target = kCreate + (uint64_t(int64_t(int32_t(insn << 6) >> 6)) << 2);
        if ((insn & 0xFC000000u) == 0x94000000u && target == 0xcb4300) {
            const uint32_t nop = 0xD503201Fu;
            bool used_rwx = false;
            log("p5r: boot skip: network question %s", nce::write_code_checked(address, &nop, sizeof nop, true, &used_rwx) ? "cut" : "NOT cut (write failed)");
        } else {
            log("p5r: boot skip: main+cb6320 is not the expected call (%08x)", insn);
        }
    }
}
#endif
constexpr double kTicks = 19.2e6;  // the system tick the engine times its frames with

int target_fps() {
    uint64_t p = ld<uint64_t>(g_main_base + 0x2209f50);
    return p ? int(ld<uint32_t>(p + 0x84)) : 0;
}

void set_target_fps(CPU& c, int fps) {
    CPU saved = c;
    c.x[0] = uint32_t(fps);
    call(c, g_main_base + 0xf73740);
    c = saved;
}

int env_int(const char* name, int fallback) {
    const char* e = std::getenv(name);
    return e && *e ? std::atoi(e) : fallback;
}

int forced_fps() {
    static const int fps = [] {
        const int v = env_int("NX_P5R_FPS", 0);
        return v >= 5 && v <= 60 ? v : 0;
    }();
    return fps;
}

int cap_fps() {
    static const int fps = env_int("NX_FPS_CAP", 30) >= 60 ? 60 : 30;
    return fps;
}

bool auto_fps() {
    static const bool on = env_int("NX_P5R_AUTO_FPS", 1) != 0;
    return on;
}

std::atomic<bool> g_title_screen_active{false};
bool g_scene = false;  // scan_tasks: the title or a cutscene is running, and no battle
bool g_field_scene = false;  // scan_tasks: a scripted field scene (EventSkip, no event_proc, no battle): steps only

// The lowest target: in scenes NX_P5R_SCENE_FPS (10), in field scenes a third of the cap, elsewhere NX_P5R_MIN_FPS
// (30); the number in the data folder's
// p5r_fps file overrides both (looked at every 64 calls).
int min_fps() {
    static const int base = std::clamp(env_int("NX_P5R_MIN_FPS", 30), 5, cap_fps());
    static const int scene = std::clamp(env_int("NX_P5R_SCENE_FPS", 10), 5, cap_fps());
    static int live = 0, calls = 0;
    if (calls++ % 64 == 0) {
        int v = 0;
        if (FILE* f = plat::kDiagnostics ? plat::fopen_utf8(plat::data_root() + "/p5r_fps", "rb") : nullptr) {
            if (std::fscanf(f, "%d", &v) != 1) v = 0;
            std::fclose(f);
        }
        v = v ? std::clamp(v, 5, cap_fps()) : 0;
        if (v != live) log("p5r: lowest target frame rate %s (%s)", v ? std::to_string(v).c_str() : "back to the default",
                           v ? "p5r_fps file" : "file removed");
        live = v;
    }
    return live ? live : g_scene ? scene : g_field_scene ? cap_fps() / 3 : base;
}

// The target for the frames the device makes, chosen every frame so the game's steps (1 / target each) add up to the
// real time. A debt (real time minus steps; a frame counts at most the slowest step, 1 / min_fps(), so a load's
// hitch is not made up) and the expected frame period (smoothed) give the next step: period + debt / 4, as a whole
// frame rate between min_fps() and the cap. The first version (a half-second window's mean with a dead band)
// left the target 0.5-1 fps over the device's on the tablet: the game ran at 94-97 % of real time at 15-24 fps and the
// sound still drifted ahead through a scene. `period`: the frame that just ended, in ticks; `used`: its target.
int paced_target(uint64_t period, int used) {
    const int cap = cap_fps(), lo = min_fps();
    static double debt = 0, expect = 0;
    static int slow_streak = 0;
    const double raw_s = double(period) / kTicks;
    const bool is_slow = raw_s > 1.25 / double(cap);
    slow_streak = is_slow ? (slow_streak + 1) : 0;
    // Ignore isolated 1-2 frame asset/menu load hitches during field exploration so opening Quick Travel or entering
    // a room does not falsely step the target frame rate from 30 down to 15 fps for a second.
    if (g_field_scene && !g_scene && used >= cap && slow_streak > 0 && slow_streak < 3) {
        return cap;
    }
    const double r = std::min(raw_s, 1.0 / lo);
    expect = expect > 0 ? expect + (r - expect) * 0.25 : r;
    if (used > 0) debt = std::clamp(debt + r - 1.0 / used, -0.15, 0.15);
    if (lo >= cap) debt = 0;  // pinned (outside scenes): a scene does not start by making up for it
    const double step = std::max(expect + debt * 0.25, 1.0 / cap);
    if (g_field_scene && !g_scene) {  // only the cap, a half or a third of it: the nearest step
        const int a = cap, b = cap / 2, c = cap / 3;
        const double s = step * cap;  // in steps of the cap
        return s < 1.5 ? a : s < 2.5 ? b : c;
    }
    return std::clamp(int(1.0 / step + 0.5), lo, cap);
}

// The game clock. The engine's loop (main+fe75ac) times each frame with the system tick, clamps it to the frame
// timer's [[main+0x220a9c0]+0x34] seconds (0.05, set at boot by main+ce39ac) and stores it in [[main+0x2209f50]+0x50]
// (ticks; +0x48 is the frame's start), which main+f730c0 hands to the game's update as seconds. The parts of the game
// that use it run slow under 20 fps whatever the target. With a floor under 30 (the sync experiment) the clamp goes up
// with it, 1.5 / floor (150 ms at 10); NX_P5R_MAX_FRAME_MS=<ms> sets it. The log's `p5r: game clock` says when the game
// ran under real time: by that clock, and by its steps (frames / target). NX_P5R_SLOW_MS=<ms>: every frame sleeps that
// long (a slow phone on the PC). Returns the real length of the frame that just started, in ticks, once per frame (0
// otherwise).
uint64_t last_start = 0, prev_start = 0;  // the engine's last two frame starts ([[main+0x2209f50]+0x48], ticks)

float max_frame_s() {
    static const int ms = env_int("NX_P5R_MAX_FRAME_MS", 0);
    if (ms > 0) return float(std::clamp(ms, 50, 500)) / 1000.0f;
    return std::max(0.05f, 1.5f / float(min_fps()));
}

uint64_t game_clock() {
    if (uint64_t t = ld<uint64_t>(ld<uint64_t>(g_main_base + 0x220a9c0))) {
        uint32_t bits;
        const float want = max_frame_s();
        std::memcpy(&bits, &want, 4);
        if (const uint32_t old = ld<uint32_t>(t + 0x34); old != bits) {
            float was;
            std::memcpy(&was, &old, 4);
            log("p5r: longest frame the game clock follows %.0f -> %.0f ms", double(was) * 1e3, double(want) * 1e3);
            st<uint32_t>(t + 0x34, bits);
        }
    }
    static const int slow_ms = env_int("NX_P5R_SLOW_MS", 0);
    if (slow_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(slow_ms));

    // A frame is a new start in +0x48: its real length is the step between starts, the game's is +0x50.
    const uint64_t g = ld<uint64_t>(g_main_base + 0x2209f50);
    if (!g) return 0;
    static uint64_t real = 0, game = 0, frames = 0, cut = 0, longest = 0;
    static double steps = 0;
    static int lowest = 0, highest = 0;
    const uint64_t start = ld<uint64_t>(g + 0x48);
    if (start == last_start) return 0;
    prev_start = last_start;
    uint64_t r = 0;
    if (last_start && start > last_start) {
        const uint64_t d = ld<uint64_t>(g + 0x50);
        r = start - last_start;
        real += r, game += d, frames++;
        if (const int fps = target_fps(); fps > 0) {
            steps += kTicks / fps;
            lowest = lowest ? std::min(lowest, fps) : fps, highest = std::max(highest, fps);
        }
        if (d + 19200 < r) cut++;
        longest = std::max(longest, r);
    }
    last_start = start;
    if (real < 3 * uint64_t(kTicks)) return r;
    // Logged when the game is off real time or the device under the cap (the target then moves).
    const double fps = double(frames) * kTicks / double(real);
    if (game * 100 < real * 97 || std::abs(steps / double(real) - 1.0) > 0.02 || fps < cap_fps() * 0.95)
        log("p5r: game clock %.1f s, steps %.1f s in %.1f s real, %.1f fps (target %d-%d), %llu of %llu frames cut "
            "(longest %.0f ms)", double(game) / kTicks, steps / kTicks, double(real) / kTicks, fps, lowest, highest,
            (unsigned long long)cut, (unsigned long long)frames, double(longest) * 1e3 / kTicks);
    real = game = frames = cut = longest = 0, steps = 0, lowest = highest = 0;
    return r;
}


// The engine's running tasks by name (update list [[main+0x2209f50]+0x2c40], next at +0x80; name at [task+0x18],
// its length in the low half of +0x20). Seen on the tablet (2026-10-23, a trace from the title to Violet's battle):
// TITLE_DRAW on the title, MOVIE_DRAW in films, event_proc (with EventCtrlFade, EventCtrlPostEffect, EventSkip) in the
// 3D cutscenes, General_<field>_<n> with EventSkip in the scripted field scenes, battle (and BTL_<n>_EVENT) in battles.
// Every 4 frames g_scene says whether the target may follow the device (TITLE_DRAW or event_proc, and no battle).
// While a file named trace_tasks exists in the data folder (looked at every ~2 s), every change of the list is logged
// with the wall clock: `p5r: tasks HH:MM:SS (count) +added -removed`.
bool name_is(uint64_t name, uint32_t len, const char* want) {
    const size_t n = std::strlen(want);
    if (len != n || !name) return false;
    for (size_t k = 0; k < n; k++)
        if (char(ld<uint8_t>(name + k)) != want[k]) return false;
    return true;
}

// A scenario event's task: D<nn>_..._START (D00_01_e100_102_START, D00_01_e100_305_af_START; the whole scene, where
// EventSkip and General_* come and go: the cover runs and the wire swing run without them).
bool scenario_event(uint64_t name, uint32_t len) {
    if (!name || len < 10 || len > 63) return false;
    char b[64];
    for (uint32_t k = 0; k < len; k++) b[k] = char(ld<uint8_t>(name + k));
    return b[0] == 'D' && b[1] >= '0' && b[1] <= '9' && b[2] >= '0' && b[2] <= '9' && b[3] == '_' &&
           std::memcmp(b + len - 6, "_START", 6) == 0;
}

// The scenario's own tasks between and around its events: the map's script (General_0150_003_100), which runs through a
// scene's events and the seconds between them, and the talking portraits' lip animation (bustupLipAnim00209600).
bool name_starts(uint64_t name, uint32_t len, const char* want) {
    const size_t n = std::strlen(want);
    if (len < n || !name) return false;
    for (size_t k = 0; k < n; k++)
        if (char(ld<uint8_t>(name + k)) != want[k]) return false;
    return true;
}

static std::string g_current_field_task;

void scan_tasks() {
    static int calls = 0;
    static bool trace = false;
    if (calls % 64 == 0) {
        bool now = false;
        if (const char* env = std::getenv("NX_P5R_TRACE_TASKS"); env && (env[0] == '1' || std::strcmp(env, "true") == 0))
            now = true;
        else if (FILE* f = plat::kDiagnostics ? plat::fopen_utf8(plat::data_root() + "/trace_tasks", "rb") : nullptr)
            now = true, std::fclose(f);
        if (now != trace) log("p5r: task trace %s", now ? "on" : "off");
        trace = now;
    }
    if (calls++ % 4) return;
    const uint64_t g = ld<uint64_t>(g_main_base + 0x2209f50);
    if (!g) return;
    static std::vector<std::string> last;
    std::vector<std::string> cur;
    bool title = false, event = false, battle = false, skip = false, movie = false;
    int n = 0;
    for (uint64_t t = ld<uint64_t>(g + 0x2c40); t && n < 400; t = ld<uint64_t>(t + 0x80), n++) {
        const uint64_t name = ld<uint64_t>(t + 0x18);
        const uint32_t len = ld<uint32_t>(t + 0x20);
        title = title || name_is(name, len, "TITLE_DRAW");
        event = event || name_is(name, len, "event_proc");
        battle = battle || name_is(name, len, "battle");
        skip = skip || name_is(name, len, "EventSkip") || scenario_event(name, len) || name_starts(name, len, "General_") ||
               name_starts(name, len, "bustupLipAnim");
        movie = movie || name_is(name, len, "MOVIE_DRAW");
        if (name_starts(name, len, "General_") || scenario_event(name, len)) {
            std::string s;
            if (name && len && len < 64)
                for (uint32_t k = 0; k < len; k++) s += char(ld<uint8_t>(name + k));
            if (!s.empty() && s != g_current_field_task) {
                g_current_field_task = s;
                log("p5r: active field map script: %s", g_current_field_task.c_str());
            }
        }
        if (!trace) continue;
        std::string str;
        if (name && len && len < 64)
            for (uint32_t k = 0; k < len; k++) str += char(ld<uint8_t>(name + k));
        for (char& ch : str) if (ch == ' ') ch = '_';
        cur.push_back(str.empty() ? "?" : str);
    }
    g_title_screen_active.store(title, std::memory_order_release);
    const bool scene = (title || event) && !battle;
    static const bool field_on = env_int("NX_P5R_FIELD_SCENES", 1) != 0;
    // Restrict discrete step pacing (cap, cap/2, cap/3 = 30, 15, 10) strictly to scripted field scenes (with EventSkip/General_*)
    // so free-roam palace exploration runs at full native 30 fps without artificial 15/10 fps clamping cliffs.
    const bool field = field_on && skip && !event && !title && !battle && !movie;
    if (scene != g_scene)
        log("p5r: scene %s (%s%s%s): the target %s", scene ? "starts" : "ends", title ? "title " : "", event ? "event " : "",
            battle ? "battle" : "", scene ? "follows the device" : "stays at 30 or more");
    if (field != g_field_scene)
        log("p5r: field scene %s: the target %s", field ? "starts" : "ends",
            field ? "follows the device in steps of the cap, a half or a third of it" : "stays at 30 or more");
    g_scene = scene, g_field_scene = field;
    // Films hide the 3D: the depth pyramid the culling reads need not come back to memory meanwhile (runtime).
    static bool paused = false;
    if (movie != paused) {
        paused = movie;
        nvn::linear_write_back_pause(movie);
        log("p5r: film %s: linear render target copies %s", movie ? "starts" : "ends", movie ? "paused" : "resume");
    }
    if (!trace) return;
    std::string added, removed;
    for (const std::string& x : cur) if (std::find(last.begin(), last.end(), x) == last.end()) added += " +" + x;
    for (const std::string& x : last) if (std::find(cur.begin(), cur.end(), x) == cur.end()) removed += " -" + x;
    if (added.empty() && removed.empty()) return;
    const std::time_t wall = std::time(nullptr);
    char hms[16] = "?";
    if (const std::tm* tm = std::localtime(&wall)) std::strftime(hms, sizeof hms, "%H:%M:%S", tm);
    log("p5r: tasks %s (%d)%s%s", hms, n, added.c_str(), removed.c_str());
    last = std::move(cur);
}

// A/V sync (the runtime's av_sync): the logic time of the frame this thread is about to present. The setter runs on
// the render thread right before the present (main+1025c9c); the main thread hands a frame over and starts the next
// one, so the frame being presented is usually the one before the last start. When the last start is old (over 80 % of
// a frame ago: the main thread waited for this one) it is the last.
void frame_origin() {
    if (!last_start) return;
    const uint64_t now = system_tick();
    uint64_t origin = last_start;
    if (prev_start && prev_start < last_start && now > last_start &&
        (now - last_start) * 5 < (last_start - prev_start) * 4)
        origin = prev_start;
    frame_origin_ns(origin * 10000 / 192);  // ticks (19.2 MHz) -> monotonic ns (system_tick())
}

static std::atomic<uint64_t> g_cull_eval{0}, g_cull_hidden{0};

struct MeshBoundsSlot {
    uint64_t mesh = 0;
    uint64_t node = 0;
    uint32_t stamp = 0;
    float cx = 0.0f, cy = 0.0f, cz = 0.0f, radius = 0.0f;
    bool structural = false;
    uint8_t static_streak = 0;
};

// NX_P5R_TRACE_BOOT=1: every task the game creates (main+fb8c70: x1 = name, x6 = proc) with the present count and the time,
// to see what the boot and the title wait on. 600 lines at most. Independent of the frame interval hook.
uint64_t g_task_create = 0;
uint64_t g_env_task = 0;
uint64_t g_rtask[4] = {0, 0, 0, 0};   // resrc_cache, bg env [RESRC MNG], texture read(FLD), resrc_cache_load_resident
std::atomic<int> g_task_ptr_log{0};
void task_create_hook(CPU& c) {
    static std::atomic<int> n{0};
    if (n.load() < 600) {
        std::string name;
        if (const uint64_t p = c.x[1])
            for (int k = 0; k < 40; k++) {
                const char ch = char(ld<uint8_t>(p + k));
                if (!ch) break;
                name += (ch >= 32 && ch < 127) ? ch : '?';
            }
        log("p5r: task created #%d %s proc=main+%llx from=main+%llx present=%llu t=%.2f s", n.fetch_add(1), name.c_str(),
            (unsigned long long)(c.x[6] - g_main_base), (unsigned long long)(c.x[30] - g_main_base), (unsigned long long)g_frame.load(), double(plat::monotonic_ns()) / 1e9);
    }
    const uint64_t proc_before = c.x[6];
    call(c, g_task_create);
    if (c.x[0] && proc_before - g_main_base == 0xe2bbc0 && !g_env_task) g_env_task = c.x[0];
    if (c.x[0]) {
        static const uint64_t procs[4] = {0xe1f9e0, 0xe2bbc0, 0xe1ead0, 0xe1fe00};
        for (int k = 0; k < 4; k++) if (proc_before - g_main_base == procs[k] && !g_rtask[k]) g_rtask[k] = c.x[0];
    }
    if (c.x[0] && g_task_ptr_log.fetch_add(1) < 700) log("p5r: task ptr %llx", (unsigned long long)c.x[0]);
}

// NX_P5R_TRACE_BOOT=1 also logs the state word (task data +4, data = task +0x48) of the boot tasks LOGO_DRAW (main+cb61e0),
// GAME_SEQUENCE (main+cb3c40) and TITLE_DRAW (main+cc0ef0) whenever it changes, with the present count and the time.
uint64_t g_title_data = 0;
void state_probe(CPU& c, const char* name, uint64_t orig, uint32_t& last0, uint32_t& last1) {
    const uint64_t data = ld<uint64_t>(c.x[0] + 0x48);
    if (data) {
        const uint32_t w0 = ld<uint32_t>(data), w1 = ld<uint32_t>(data + 4);
        if (w0 != last0 || w1 != last1) {
            last0 = w0, last1 = w1;
            log("p5r: %s state %u (word0 %u) present=%llu t=%.2f s", name, w1, w0, (unsigned long long)g_frame.load(),
                double(plat::monotonic_ns()) / 1e9);
        }
    }
    call(c, orig);
}
uint64_t g_logo_proc = 0, g_seq_proc = 0, g_title_proc = 0;
void logo_probe(CPU& c) { static uint32_t a = ~0u, b = ~0u; state_probe(c, "LOGO_DRAW", g_logo_proc, a, b); }
void seq_probe(CPU& c) { static uint32_t a = ~0u, b = ~0u; state_probe(c, "GAME_SEQUENCE", g_seq_proc, a, b); }
void title_probe(CPU& c) { g_title_data = ld<uint64_t>(c.x[0] + 0x48); static uint32_t a = ~0u, b = ~0u; state_probe(c, "TITLE_DRAW", g_title_proc, a, b); }

// NX_P5R_TRACE_BOOT=1: logs, about once per 30 calls, the animation channel check main+f64070 when called from TITLE_DRAW state 2
// (return main+cc1f08): channel current frame, end frame, and the result.
uint64_t g_anim_ended = 0;
void anim_end_probe(CPU& c) {
    static uint32_t n = 0;
    const uint64_t obj = c.x[0], lr = c.x[30];
    const uint32_t idx = uint32_t(c.x[1]);
    call(c, g_anim_ended);
    if (g_main_base && (lr == g_main_base + 0xcc1f08 || lr == g_main_base + 0xcc2450) && (n++ % 15) == 0) {
        const uint64_t ch = obj + uint64_t(idx) * 0x50;
        const uint16_t sel = ld<uint16_t>(ch + 0x66);
        const uint16_t k = ld<uint16_t>(ch + 0x24 + (uint64_t(sel) << 4));
        const uint64_t tab = ld<uint64_t>(obj + 8);
        float cur = ld<float>(tab + uint64_t(k) * 32 + 4), end = 0;
        const uint64_t a = ld<uint64_t>(tab + uint64_t(k) * 32 + 8);
        if (a) end = ld<float>(a + 4);
        {
            // TITLE_RES_PROC (main+cc0330) state 3 waits until each of these resource objects has bit0 of the byte at +0x10 set
            const uint64_t gp2 = ld<uint64_t>(g_main_base + 0x22c8af0);
            const uint64_t q2 = gp2 ? ld<uint64_t>(gp2 + 0x48) : 0;
            {   // res entry flip: remember the pending +0x58 entry; dump it when its ready bit flips (state leaves 3 then)
                static uint64_t w2 = 0, last_present = 0;
                const uint64_t pr = (uint64_t)g_frame.load();
                auto dump2 = [&](uint64_t ob, const char* why) {
                    log("p5r: res entry flip (%s) obj=%llx present=%llu", why, (unsigned long long)ob, (unsigned long long)pr);
                    for (uint32_t k = 0; k < 0x300; k += 32) {
                        char bb[200]; int n = 0;
                        for (uint32_t j = 0; j < 32; j += 8) n += std::snprintf(bb + n, sizeof bb - n, " %016llx", (unsigned long long)ld<uint64_t>(ob + k + j));
                        log("p5r: res flip +%03x:%s", k, bb);
                    }
                };
                // res body diff: log which qwords of the whole entry (0x7880 bytes) changed since the last probe
                static std::vector<uint64_t> snap;
                static uint64_t snap_of = 0;
                auto body_diff = [&](uint64_t ob) {
                    const uint32_t N = 0x7880 / 8;
                    if (snap_of != ob) { snap.assign(N, 0); snap_of = ob; for (uint32_t i = 0; i < N; i++) snap[i] = ld<uint64_t>(ob + 8ull * i); log("p5r: res body diff baseline obj=%llx present=%llu", (unsigned long long)ob, (unsigned long long)pr); return; }
                    uint32_t shown = 0, total = 0;
                    for (uint32_t i = 0; i < N; i++) {
                        const uint64_t v = ld<uint64_t>(ob + 8ull * i);
                        if (v == snap[i]) continue;
                        total++;
                        if (shown < 40) { shown++; log("p5r: res body diff present=%llu +%04x %llx -> %llx", (unsigned long long)pr, 8u * i, (unsigned long long)snap[i], (unsigned long long)v); }
                        snap[i] = v;
                    }
                    if (total > shown) log("p5r: res body diff present=%llu ... %u more changed", (unsigned long long)pr, total - shown);
                };
                // res kid: the type-11 entry (state 0x18) waits until every child in [entry+0xc68] and the sub-objects of its
                // type-12 children have bit0 of [obj+0x10] set; list the ones that do not
                auto kids = [&](uint64_t e) {
                    const uint64_t tab = ld<uint64_t>(e + 0xc68);
                    if (!tab) { log("p5r: res kid: no child table"); return; }
                    const int cnt = std::min<int>(int16_t(ld<uint16_t>(tab + 0x40)), 64);
                    const uint64_t items = ld<uint64_t>(tab);
                    int ready = 0, notready = 0;
                    for (int i = 0; i < cnt; i++) {
                        const uint64_t it = items + 16ull * i;
                        const uint32_t b4 = ld<uint8_t>(it + 4), b5 = ld<uint8_t>(it + 5);
                        const uint32_t idx = ((b4 << 1) & 0x1f0) + (b5 >> 3);
                        const uint64_t ch = ld<uint64_t>(e + 0x468 + 8ull * idx);
                        if (!ch) { log("p5r: res kid %d: null (slot %u)", i, idx); notready++; continue; }
                        const uint64_t f = ld<uint64_t>(ch + 0x10), h = ld<uint64_t>(ch);
                        if (f & 1) ready++; else { notready++; log("p5r: res kid %d: child=%llx type=%u f10=%llx q8=%llx NOT READY", i, (unsigned long long)ch, unsigned(h >> 58), (unsigned long long)f, (unsigned long long)ld<uint64_t>(ch + 8)); }
                        if ((h >> 58) == 0xc && !(f & 1)) {
                            static std::vector<uint64_t> csnap; static uint64_t cof = 0;
                            log("p5r: res child state=%u w2e8=%08x q2d8=%llx q2f0=%llx w370=%u h374=%d q400=%llx q440=%llx present=%llu", unsigned(ld<uint16_t>(ch + 0x2ec)), unsigned(ld<uint32_t>(ch + 0x2e8)),
                                (unsigned long long)ld<uint64_t>(ch + 0x2d8), (unsigned long long)ld<uint64_t>(ch + 0x2f0), unsigned(ld<uint32_t>(ch + 0x370)), int(int16_t(ld<uint16_t>(ch + 0x374))),
                                (unsigned long long)ld<uint64_t>(ch + 0x400), (unsigned long long)ld<uint64_t>(ch + 0x440), (unsigned long long)pr);
                            const uint32_t CN = 0x1500 / 8;
                            if (cof != ch) { csnap.assign(CN, 0); cof = ch; for (uint32_t q = 0; q < CN; q++) csnap[q] = ld<uint64_t>(ch + 8ull * q); log("p5r: res child baseline"); }
                            else { uint32_t sh = 0; for (uint32_t q = 0; q < CN; q++) { const uint64_t v = ld<uint64_t>(ch + 8ull * q); if (v == csnap[q]) continue; csnap[q] = v; if (sh++ < 30) log("p5r: res child diff +%04x -> %llx", 8u * q, (unsigned long long)v); } }
                            // the child's parent object ([+0x2d8]) status words used by its state 1
                            const uint64_t par = ld<uint64_t>(ch + 0x2d8);
                            if (par) log("p5r: res child parent=%llx type=%u w440=%u w444=%u b18=%02x", (unsigned long long)par, unsigned(ld<uint64_t>(par) >> 58), unsigned(ld<uint32_t>(par + 0x440)), unsigned(ld<uint32_t>(par + 0x444)), unsigned(ld<uint8_t>(par + 0x18)));
                        }
                        if ((h >> 58) == 0xc) {
                            const int sc = std::min<int>(int16_t(ld<uint16_t>(ch + 0x374)), 64);
                            for (int j = 0; j < sc; j++) {
                                const uint64_t d = ld<uint64_t>(ch + 0x688 + 8ull * j);
                                if (!d) continue;
                                const int n = std::min<int>(int32_t(ld<uint32_t>(d + 8)), 64);
                                const int64_t stride = int32_t(ld<uint32_t>(d + 4));
                                const uint64_t arr = ld<uint64_t>(d + 0x10);
                                for (int k = 0; k < n; k++) {
                                    const uint64_t ob = ld<uint64_t>(arr + stride * k);
                                    if (!ob) continue;
                                    const uint64_t of = ld<uint64_t>(ob + 0x10);
                                    if (!(of & 1)) log("p5r: res kid %d.%d.%d: obj=%llx type=%u f10=%llx q8=%llx NOT READY", i, j, k, (unsigned long long)ob, unsigned(ld<uint64_t>(ob) >> 58), (unsigned long long)of, (unsigned long long)ld<uint64_t>(ob + 8));
                                }
                            }
                        }
                    }
                    log("p5r: res kid summary: %d children, %d ready, %d not ready, state=%u present=%llu", cnt, ready, notready, unsigned(ld<uint16_t>(e + 0x2d8)), (unsigned long long)pr);
                };
                {   // resource task states: log every change (data[0] is the state word of these tasks)
                    static uint32_t last[4] = {0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu};
                    static const char* nm[4] = {"resrc_cache", "bg env", "texture read(FLD)", "load_resident"};
                    for (int k = 0; k < 4; k++) {
                        if (!g_rtask[k]) continue;
                        const uint64_t d = ld<uint64_t>(g_rtask[k] + 0x48);
                        const uint32_t st = d ? ld<uint32_t>(d) : 0xfffffffeu;
                        if (st != last[k]) { last[k] = st; log("p5r: rtask %s state=%u f4=%x present=%llu t=%.2f s", nm[k], st, d ? ld<uint32_t>(d + 4) : 0u, (unsigned long long)pr, double(plat::monotonic_ns()) / 1e9); }
                    }
                }
                {   // file-request timeline: every request in the loader list [[main+0x220a218]+0xf8] (next at +0xf8): log when it
                    // first appears unfinished and every state change (state at +4, 0xc = done), plus the request the title child waits on
                    static std::map<uint64_t, uint32_t> fseen;
                    static uint64_t lastw = 0; static uint32_t lastws = 0xffffffffu;
                    const uint64_t lroot = ld<uint64_t>(g_main_base + 0x220a218);
                    uint64_t n = lroot ? ld<uint64_t>(lroot + 0xf8) : 0;
                    int tot = 0;
                    for (; n && tot < 600; n = ld<uint64_t>(n + 0xf8), tot++) {
                        const uint32_t st = ld<uint32_t>(n + 4);
                        auto it = fseen.find(n);
                        if (it != fseen.end() && it->second == st) continue;
                        if (it == fseen.end() && st == 0xc) { fseen[n] = st; continue; }   // already finished when first seen
                        fseen[n] = st;
                        char nm[104]; int k = 0;
                        for (; k < 100; k++) { const char ch2 = char(ld<uint8_t>(n + 8 + k)); nm[k] = ch2; if (!ch2) break; }
                        nm[k < 100 ? k : 99] = 0;
                        log("p5r: freq %s node=%llx state=%u ref=%u h=%llx sz=%u b4=%02x present=%llu t=%.2f s path=%s", it == fseen.end() ? "new" : "chg", (unsigned long long)n, st, unsigned(ld<uint16_t>(n + 0x90)),
                            (unsigned long long)ld<uint64_t>(n + 0xb0), unsigned(ld<uint32_t>(n + 0x88)), unsigned(ld<uint8_t>(n + 0xb8)), (unsigned long long)pr, double(plat::monotonic_ns()) / 1e9, nm);
                    }
                    // the request the head job of the job queue waits on ([[child+0x268]])
                    const uint64_t jt = ld<uint64_t>(g_main_base + 0x22cbb08);
                    const uint64_t m = jt ? ld<uint64_t>(jt + 0x48) : 0;
                    if (m) {
                        const int32_t hd = ld<int32_t>(m + 0x6400), tl = ld<int32_t>(m + 0x6404);
                        if (hd != tl) {
                            const uint64_t a0 = ld<uint64_t>(m + 200ull * uint32_t(hd) + 0xa0);
                            const uint64_t rs = a0 ? ld<uint64_t>(a0 + 0x268) : 0;
                            const uint64_t rq = rs ? ld<uint64_t>(rs) : 0;
                            const uint32_t rst = rq ? ld<uint32_t>(rq + 4) : 0xfffffffeu;
                            if (rq != lastw || rst != lastws) { lastw = rq; lastws = rst; log("p5r: freq WAITED head=%d child=%llx slot268=%llx req=%llx state=%u present=%llu t=%.2f s", hd, (unsigned long long)a0, (unsigned long long)rs, (unsigned long long)rq, rst, (unsigned long long)pr, double(plat::monotonic_ns()) / 1e9); }
                        }
                    }
                }
                const uint64_t q2b = gp2 ? ld<uint64_t>(gp2 + 0x48) : 0;
                const uint64_t o58 = (q2b && ld<uint16_t>(q2b + 2) == 3) ? ld<uint64_t>(q2b + 0x58) : 0;
                if (o58 && !(ld<uint8_t>(o58 + 0x10) & 1)) {
                    if (w2 != o58) {
                        w2 = o58;
                        const uint64_t sib = ld<uint64_t>(q2b + 0xa0);
                        if (sib) dump2(sib, "sibling +a0 (already ready)");
                    }
                    body_diff(w2);
                    if (g_env_task) {   // the "bg env [RESRC MNG]" task (main+e2bbc0): state machine of the environment load
                        static uint32_t last_es = 0xffffffffu; static uint64_t last_dump = 0;
                        const uint64_t ed = ld<uint64_t>(g_env_task + 0x48);
                        const uint32_t es = ed ? ld<uint32_t>(ed) : 0xfffffffeu;
                        if (es != last_es || pr - last_dump >= 150) {
                            last_es = es; last_dump = pr;
                            const uint64_t rq = ed ? ld<uint64_t>(ed + 0x3d0) : 0;
                            log("p5r: env task data=%llx state=%u f4=%x f10=%u f14=%u f1c=%u f20=%u req=%llx present=%llu", (unsigned long long)ed, es,
                                ed ? ld<uint32_t>(ed + 4) : 0u, ed ? ld<uint32_t>(ed + 0x10) : 0u, ed ? ld<uint32_t>(ed + 0x14) : 0u,
                                ed ? ld<uint32_t>(ed + 0x1c) : 0u, ed ? ld<uint32_t>(ed + 0x20) : 0u, (unsigned long long)rq, (unsigned long long)pr);
                            if (rq) {
                                char bb[220]; int n = 0;
                                for (uint32_t j = 0; j < 0x40; j += 8) n += std::snprintf(bb + n, sizeof bb - n, " %016llx", (unsigned long long)ld<uint64_t>(rq + j));
                                log("p5r: env req state=%u b8=%u q0..:%s", ld<uint32_t>(rq + 4), unsigned(ld<uint8_t>(rq + 0xb8)), bb);
                            }
                        }
                    }
                    if (pr - last_present >= 150) {
                        last_present = pr;
                        kids(w2);
                        {
                            // job queue manager ([[main+0x22cbb08]+0x48]): ring head/tail, busy flag, 16 in-flight slots, head job
                            const uint64_t jt = ld<uint64_t>(g_main_base + 0x22cbb08);
                            const uint64_t m = jt ? ld<uint64_t>(jt + 0x48) : 0;
                            if (m) {
                                const int32_t hd = ld<int32_t>(m + 0x6400), tl = ld<int32_t>(m + 0x6404);
                                log("p5r: jobq task=%llx mgr=%llx head=%d tail=%d busy=%u present=%llu", (unsigned long long)jt, (unsigned long long)m, hd, tl, unsigned(ld<uint8_t>(m + 0x6408)), (unsigned long long)pr);
                                int used = 0;
                                for (int i = 0; i < 16; i++) {
                                    const uint64_t o = ld<uint64_t>(m + 0x6410 + 8ull * i);
                                    if (!o) continue;
                                    used++;
                                    log("p5r: jobq slot %d obj=%llx type=%u q8=%llx f10=%02x f18=%02x", i, (unsigned long long)o, unsigned(ld<uint64_t>(o) >> 58), (unsigned long long)ld<uint64_t>(o + 8), unsigned(ld<uint8_t>(o + 0x10)), unsigned(ld<uint8_t>(o + 0x18)));
                                }
                                if (hd != tl) {
                                    const uint64_t j = m + 200ull * uint32_t(hd);
                                    const uint64_t a0 = ld<uint64_t>(j + 0xa0);
                                    log("p5r: jobq head job b0=%02x cb88=%llx cb90=%llx cb98=%llx a0=%llx a8=%llx b0f=%llx b8=%llx c0=%08x used=%d", unsigned(ld<uint8_t>(j)), (unsigned long long)(ld<uint64_t>(j + 0x88) - g_main_base), (unsigned long long)(ld<uint64_t>(j + 0x90) - g_main_base), (unsigned long long)(ld<uint64_t>(j + 0x98) - g_main_base), (unsigned long long)a0, (unsigned long long)ld<uint64_t>(j + 0xa8), (unsigned long long)ld<uint64_t>(j + 0xb0), (unsigned long long)ld<uint64_t>(j + 0xb8), unsigned(ld<uint32_t>(j + 0xc0)), used);
                                    if (a0) log("p5r: jobq head obj type=%u q8=%llx f10=%02x f18=%02x", unsigned(ld<uint64_t>(a0) >> 58), (unsigned long long)ld<uint64_t>(a0 + 8), unsigned(ld<uint8_t>(a0 + 0x10)), unsigned(ld<uint8_t>(a0 + 0x18)));
                                }
                            }
                        }
                        log("p5r: res entry flags present=%llu f10=%llx f18=%llx f20=%llx +78=%llx +248=%llx +2d8=%llx +2e0=%llx", (unsigned long long)pr,
                            (unsigned long long)ld<uint64_t>(w2 + 0x10), (unsigned long long)ld<uint64_t>(w2 + 0x18), (unsigned long long)ld<uint64_t>(w2 + 0x20),
                            (unsigned long long)ld<uint64_t>(w2 + 0x78), (unsigned long long)ld<uint64_t>(w2 + 0x248), (unsigned long long)ld<uint64_t>(w2 + 0x2d8),
                            (unsigned long long)ld<uint64_t>(w2 + 0x2e0));
                    }
                } else if (w2 && (ld<uint8_t>(w2 + 0x10) & 1)) {
                    body_diff(w2);
                    dump2(w2, "ready");
                    w2 = 0;
                }
            }
            static const uint32_t offs[] = {0x58, 0xa0, 0xa8, 0xb0, 0xb8, 0xc0, 0xc8, 0xd0, 0xd8, 0xe0, 0xe8};
            if (q2 && ld<uint16_t>(q2 + 2) == 3)
                for (uint32_t o : offs) {
                    const uint64_t ob = ld<uint64_t>(q2 + o);
                    static uint64_t s_dumped = 0, s_watch = 0;
                    if (o == 0x58 && ob) {
                        auto dump_entry = [&](const char* why) {
                            log("p5r: res entry dump (%s) obj=%llx present=%llu", why, (unsigned long long)ob, (unsigned long long)g_frame.load());
                            for (uint32_t k = 0; k < 0x300; k += 32) {
                                char b[200]; int n = 0;
                                for (uint32_t j = 0; j < 32; j += 8) n += std::snprintf(b + n, sizeof b - n, " %016llx", (unsigned long long)ld<uint64_t>(ob + k + j));
                                log("p5r: res entry +%03x:%s", k, b);
                            }
                        };
                        if (!(ld<uint8_t>(ob + 0x10) & 1)) {
                            if (s_dumped != ob) { s_dumped = ob; dump_entry("first pending"); }
                            s_watch = ob;
                        } else if (s_watch == ob) { s_watch = 0; dump_entry("ready"); }
                    }
                    if (ob && !(ld<uint8_t>(ob + 0x10) & 1))
                        log("p5r: res pending +%x obj=%llx q0=%llx q8=%llx q10=%llx q18=%llx q20=%llx q28=%llx", o, (unsigned long long)ob,
                            (unsigned long long)ld<uint64_t>(ob), (unsigned long long)ld<uint64_t>(ob + 8), (unsigned long long)ld<uint64_t>(ob + 0x10),
                            (unsigned long long)ld<uint64_t>(ob + 0x18), (unsigned long long)ld<uint64_t>(ob + 0x20), (unsigned long long)ld<uint64_t>(ob + 0x28));
                }
        }
        {
            const uint64_t gp = ld<uint64_t>(g_main_base + 0x22c8af0);
            const uint64_t q = gp ? ld<uint64_t>(gp + 0x48) : 0;
            log("p5r: title gate task %llx: counter=%d flags=%04x state=%u", (unsigned long long)gp, g_title_data ? int(ld<int16_t>(g_title_data + 0x138)) : -1,
                q ? unsigned(ld<uint16_t>(q)) : 0u, q ? unsigned(ld<uint16_t>(q + 2)) : 0u);
        }
        log("p5r: title anim(%s) idx=%u sel=%u slot=%u cur=%.2f end=%.2f spd=%.3f ended=%u present=%llu t=%.2f s", lr == g_main_base + 0xcc2450 ? "242c" : "1f04", idx, sel, k, cur, end,
            a ? ld<float>(a + 0x40) : 0.f, unsigned(c.x[0] & 1), (unsigned long long)g_frame.load(), double(plat::monotonic_ns()) / 1e9);
    }
}

// ui21: logs every change of the fade-finished result (main+ccbbc0) and the anim-done result (main+dfcb20) seen by TITLE_DRAW state 2.
uint64_t g_fade_fn = 0, g_adone_fn = 0;
void fade_probe(CPU& c) {
    static int last = -1;
    {
        // pool assist: while TITLE_DRAW waits for the title resources (state 2 calls this every frame), run the jobs queued on the
        // worker-pool queue 0 (main+0x2327000+0xa0, consumer main+fc5650 = the very function the game's own main thread uses to help
        // when that queue is full) from this thread, so the model construction the title waits on does not depend on a worker waking.
        static const bool on = !(std::getenv("NX_P5R_POOL_ASSIST") && std::getenv("NX_P5R_POOL_ASSIST")[0] == '0');
        static int calls = 0; static uint64_t total = 0;
        const uint64_t qp = (on && g_main_base) ? ld<uint64_t>(g_main_base + 0x2327000 + 0xa0) : 0;
        if (qp) {
            int ran = 0;
            for (int k = 0; k < 4; k++) {
                CPU saved = c;
                c.x[0] = qp;
                c.x[31] = ((saved.x[31] - 0x400) & ~uint64_t(15));
                call(c, g_main_base + 0xfc5650);
                const bool did = (c.x[0] & 0xff) != 0;
                c = saved;
                if (!did) break;
                ran++;
            }
            total += ran;
            if (ran && calls++ < 40) log("p5r: pool assist ran %d job(s) (total %llu) present=%llu t=%.2f s", ran, (unsigned long long)total, (unsigned long long)g_frame.load(), double(plat::monotonic_ns()) / 1e9);
        }
    }
    const uint64_t lr = c.x[30];
    call(c, g_fade_fn);
    if (g_main_base && lr == g_main_base + 0xcc1e7c && int(c.x[0] & 1) != last) {
        last = int(c.x[0] & 1);
        log("p5r: title fade-finished=%d present=%llu t=%.2f s", last, (unsigned long long)g_frame.load(), double(plat::monotonic_ns()) / 1e9);
    }
}
// NX_P5R_TRACE_BOOT=1: the game's file request (main+aebaa0, x0 = path); logs the first 40 calls and every call that returns null
uint64_t g_open_req = 0;
void open_req_hook(CPU& c) {
    static std::atomic<int> n{0};
    std::string path;
    if (const uint64_t p = c.x[0])
        for (int k = 0; k < 160; k++) {
            const char ch = char(ld<uint8_t>(p + k));
            if (!ch) break;
            path += (ch >= 32 && ch < 127) ? ch : '?';
        }
    call(c, g_open_req);
    const uint64_t r = c.x[0];
    const int k = n.fetch_add(1);
    if (k < 250 && (!r || k < 40))
        log("p5r: file request #%d %s -> %s present=%llu t=%.2f s", k, path.c_str(), r ? "ok" : "NULL", (unsigned long long)g_frame.load(), double(plat::monotonic_ns()) / 1e9);
}

void interval_setter_hook(CPU& c) {
    scan_tasks();
    const uint64_t period = game_clock();
    frame_origin();
    const int now = target_fps();
    int fps = forced_fps();
    const int interval = fps ? std::clamp(60 / fps, 1, 4) : 60 / cap_fps();
    if (!fps) fps = !auto_fps() ? cap_fps() : period ? paced_target(period, now) : now;
    if (fps > 0 && now > 0 && now != fps) {
        static int last_logged_fps = 0;
        static uint64_t last_log_ns = 0;
        uint64_t now_ns = plat::monotonic_ns();
        if (fps != last_logged_fps || (now_ns - last_log_ns > 2'000'000'000ull)) {
            log("p5r: target frame rate %d -> %d%s (field=%d scene=%d frame=%.1f ms task=%s)",
                now, fps, auto_fps() && !forced_fps() ? " (paced)" : "",
                g_field_scene, g_scene, double(period) * 1e3 / kTicks,
                g_current_field_task.c_str());
            last_logged_fps = fps;
            last_log_ns = now_ns;
        }
        set_target_fps(c, fps);
    }
    c.x[1] = uint32_t(interval);
    static int traced = 0;
    if (std::getenv("NX_P5R_TRACE_INTERVAL") && traced++ < 40)
        log("p5r: frame interval set to %u on %llx from %s", uint32_t(c.x[1]), (unsigned long long)c.x[0], describe(c.x[30]).c_str());
    call(c, g_interval_setter);

    static uint64_t last_cull_eval = 0, last_cull_hidden = 0;
    static uint64_t cull_log_frame = 0;
    if (++cull_log_frame % 300 == 0) {
        uint64_t ev = g_cull_eval.load(std::memory_order_relaxed);
        uint64_t hd = g_cull_hidden.load(std::memory_order_relaxed);
        uint64_t d_ev = ev - last_cull_eval;
        uint64_t d_hd = hd - last_cull_hidden;
        last_cull_eval = ev;
        last_cull_hidden = hd;
        if (d_ev > 0) {
            static const float s_log_scale = [] {
                const char* e = std::getenv("NX_P5R_DIST_SCALE");
                return e ? std::clamp(float(std::atof(e)), 0.5f, 3.0f) : 1.0f;
            }();
            log("p5r: distance culling: %llu of %llu visible meshes culled (%.1f%%, scale %.2fx) over 300 frames",
                (unsigned long long)d_hd, (unsigned long long)d_ev, 100.0 * double(d_hd) / double(d_ev), s_log_scale);
        }
    }
}

// NX_P5R_CULL_CHECK=1 (PROGRESO 72): P5R's per-model culling job (main+ab0f50(job), job = {model, states}, run by
// the job threads through the table) re-tests each mesh every 8 frames: its bounds (mesh+0x90) are turned into an
// oriented box by main+a92c80 with the mesh's matrix (main+fa9460(mesh[8])), and main+a94870 tests the box against
// the 6 frustum planes ([main+0x22cd268], 32 bytes each: normal, then distance at +0x10); a box outside is hidden
// (bit 14 of mesh+0x20, reason 1 in the low bits of state+0x10). A box inside, for meshes with bit 6 of their state,
// then goes through occlusion (main+ab11d0, reason 2): its screen rectangle against the depth pyramid the GPU drew into
// pitch-linear R32F targets, read from guest memory (main+fdd6e0) - which the runtime never filled until the linear
// render target write-back. Hidden meshes are re-tested every frame. Here: for each mesh that this call newly hid for
// reason 1, the frustum test redone natively from the same box and planes (agreed with the guest code every time), the
// planes before and after the job (never changed during one), how often each model's job runs (every frame), and how
// long meshes stay hidden.
uint64_t g_cull_job = 0;  // the original job

uint64_t guest_fn(CPU& c, uint64_t fn, uint64_t a0, uint64_t a1 = 0, uint64_t a2 = 0) {
    CPU saved = c;
    c.x[0] = a0, c.x[1] = a1, c.x[2] = a2;
    c.x[31] = ((saved.x[31] - 0x400) & ~uint64_t(15));
    call(c, g_main_base + fn);
    const uint64_t r = c.x[0];
    c = saved;
    return r;
}

struct Planes {
    uint64_t ptr = 0;
    float p[6][4] = {};  // normal, distance
};

Planes read_planes(bool all = false) {
    Planes pl;
    pl.ptr = ld<uint64_t>(g_main_base + 0x22cd268);
    if (!pl.ptr) return pl;
    const int max_k = all ? 6 : 1;
    for (int k = 0; k < max_k; k++)
        for (int j = 0; j < 4; j++) {
            const uint32_t w = ld<uint32_t>(pl.ptr + 32 * k + (j < 3 ? 4 * j : 16));
            std::memcpy(&pl.p[k][j], &w, 4);
        }
    return pl;
}

// The plane that rejects the box (b: centre, 3 axes at 4/8/12, half sizes at 16..18), or -1.
int reject_plane(const Planes& pl, const float* b, float* dist = nullptr, float* radius = nullptr) {
    for (int k = 0; k < 6; k++) {
        const float* p = pl.p[k];
        const float r = b[16] * std::fabs(p[0] * b[4] + p[1] * b[5] + p[2] * b[6]) +
                        b[17] * std::fabs(p[0] * b[8] + p[1] * b[9] + p[2] * b[10]) +
                        b[18] * std::fabs(p[0] * b[12] + p[1] * b[13] + p[2] * b[14]);
        const float d = p[0] * b[0] + p[1] * b[1] + p[2] * b[2] - p[3];
        if (d <= -r) {
            if (dist) *dist = d, *radius = r;
            return k;
        }
    }
    return -1;
}

void cull_job_hook(CPU& c) {
    const uint64_t job = c.x[0];
    if (!job) return;
    const uint64_t model = ld<uint64_t>(job), states = ld<uint64_t>(job + 8);
    const uint64_t sp = c.x[31];
    static const bool trace_cull = std::getenv("NX_P5R_CULL_CHECK") != nullptr;
    const Planes before = trace_cull ? read_planes(true) : Planes{};
    call(c, g_cull_job);
    const Planes after = read_planes(trace_cull);
    const uint64_t list = model ? ld<uint64_t>(model + 0x38) : 0;
    if (!list || !states) return;

    static const bool dist_cull_on = [] {
        const char* e = std::getenv("NX_P5R_DIST_CULL");
        return e && e[0] == '1';
    }();
    static const float dist_cull_scale = [] {
        const char* e = std::getenv("NX_P5R_DIST_SCALE");
        if (e) return std::clamp(float(std::atof(e)), 0.5f, 3.0f);
        return 1.0f;  // Default 1.0x for lowend-r50 proven distance curve
    }();

    if (dist_cull_on && after.ptr) {
        const int n = int(ld<uint32_t>(list + 8));
        const int64_t stride = int32_t(ld<uint32_t>(list + 4)), sstride = int32_t(ld<uint32_t>(states + 4));
        const uint64_t arr = ld<uint64_t>(list + 0x10), sarr = ld<uint64_t>(states + 0x10);
        if (arr && sarr && stride > 0 && sstride > 0) {
            const float* p = after.p[0];  // Near plane normal (p[0], p[1], p[2]) and distance (p[3])
            const uint64_t box = (sp - 0x200) & ~uint64_t(15);
            thread_local MeshBoundsSlot tl_bounds_cache[4096];
            const uint64_t cur_p = nvn::presents_recorded();
            uint64_t last_node = 0;
            uint64_t last_matrix = 0;

            for (int i = 0; i < n && i < 4096; i++) {
                const uint64_t mesh = ld<uint64_t>(arr + stride * i);
                if (!mesh) continue;
                uint32_t flags = ld<uint32_t>(mesh + 0x20);
                if ((flags >> 14) & 1) continue;  // Already hidden by engine frustum/occlusion culling

                const uint64_t node = ld<uint64_t>(mesh + 8);
                const uint64_t local_bounds = mesh + 0x90;
                if (!node || !local_bounds) continue;

                MeshBoundsSlot& slot = tl_bounds_cache[((mesh >> 5) ^ (mesh >> 17)) & 4095];
                const uint32_t shift = (slot.mesh == mesh && slot.node == node && slot.static_streak >= 2) ? 9u : 5u;
                const uint32_t cur_stamp = uint32_t((cur_p + (mesh >> 6)) >> shift) + 1u;
                float b0, b1, b2, radius;
                bool structural = false;
                if (slot.mesh == mesh && slot.node == node && slot.stamp == cur_stamp) {
                    b0 = slot.cx;
                    b1 = slot.cy;
                    b2 = slot.cz;
                    radius = slot.radius;
                    structural = slot.structural;
                } else {
                    CPU scratch = c;
                    scratch.x[31] = sp;
                    uint64_t matrix = (node == last_node) ? last_matrix : guest_fn(scratch, 0xfa9460, node);
                    if (!matrix) continue;
                    last_node = node;
                    last_matrix = matrix;
                    guest_fn(scratch, 0xa92c80, box, local_bounds, matrix);

                    b0 = ld<float>(box);
                    b1 = ld<float>(box + 4);
                    b2 = ld<float>(box + 8);
                    const float r16 = std::fabs(ld<float>(box + 16 * 4));
                    const float r17 = std::fabs(ld<float>(box + 17 * 4));
                    const float r18 = std::fabs(ld<float>(box + 18 * 4));
                    if (!std::isfinite(r16) || !std::isfinite(r17) || !std::isfinite(r18)) continue;
                    radius = std::sqrt(r16 * r16 + r17 * r17 + r18 * r18);
                    const float max_e = std::max({r16, r17, r18});
                    const float min_e = std::min({r16, r17, r18});
                    structural = (max_e >= 6.5f) || (max_e >= 2.5f && max_e > 4.5f * std::max(min_e, 0.01f));
                    uint8_t streak = 0;
                    if (slot.mesh == mesh && slot.node == node &&
                        std::fabs(b0 - slot.cx) < 1e-3f && std::fabs(b1 - slot.cy) < 1e-3f &&
                        std::fabs(b2 - slot.cz) < 1e-3f && std::fabs(radius - slot.radius) < 1e-3f) {
                        streak = std::min<uint8_t>(slot.static_streak + 1, 10);
                    }
                    const uint32_t next_shift = (streak >= 2) ? 9u : 5u;
                    const uint32_t next_stamp = uint32_t((cur_p + (mesh >> 6)) >> next_shift) + 1u;
                    slot = {mesh, node, next_stamp, b0, b1, b2, radius, structural, streak};
                }

                // Signed distance of box center and closest surface point from near plane along camera view axis
                const float view_dist = p[0] * b0 + p[1] * b1 + p[2] * b2 - p[3];
                const float near_dist = view_dist - radius;
                if (!std::isfinite(view_dist) || view_dist <= 10.0f || near_dist <= 7.5f) continue;

                // Protect planar structural geometry (walls, floors, ceilings, road slabs) and massive shells
                const float struct_limit = (near_dist < 18.0f) ? 8.0f : (near_dist < 30.0f ? 14.0f : 18.0f);
                if (structural || radius >= struct_limit) continue;

                g_cull_eval.fetch_add(1, std::memory_order_relaxed);

                const float ratio = radius / view_dist;
                bool cull = false;
                if (view_dist < 20.0f) {
                    if (radius < 0.45f * dist_cull_scale || ratio < 0.025f * dist_cull_scale) cull = true;
                } else if (view_dist < 40.0f) {
                    if (radius < 0.85f * dist_cull_scale || ratio < 0.025f * dist_cull_scale) cull = true;
                } else {
                    if (radius < 2.0f * dist_cull_scale || ratio < 0.030f * dist_cull_scale) cull = true;
                }

                if (cull) {
                    g_cull_hidden.fetch_add(1, std::memory_order_relaxed);
                    flags |= (1u << 14);
                    st<uint32_t>(mesh + 0x20, flags);
                    st<uint8_t>(sarr + sstride * i + 0x10, 1);
                }
            }
        }
    }

    if (!trace_cull) return;

    static std::mutex lock;
    static std::unordered_map<uint64_t, bool> hidden_before;
    static std::unordered_map<uint64_t, uint64_t> hidden_since;  // mesh -> frame it was hidden
    struct ModelRuns {
        uint64_t last = 0, runs = 0, max_gap = 0;
    };
    static std::unordered_map<uint64_t, ModelRuns> model_runs;
    static uint64_t next_stats = 0;
    static int logged = 0;
    std::lock_guard lk(lock);
    const uint64_t frame = nvn::presents_recorded();
    ModelRuns& mr = model_runs[model];
    const uint64_t gap = mr.last ? frame - mr.last : 0;
    if (mr.last) mr.max_gap = std::max(mr.max_gap, gap);
    mr.last = frame, mr.runs++;
    if (frame >= next_stats) {  // how often each model's job runs: those that skipped frames
        next_stats = frame + 300;
        int slow = 0;
        std::string list;
        for (auto& [m, r] : model_runs)
            if (r.max_gap > 1 && slow++ < 12) {
                char b[80];
                std::snprintf(b, sizeof b, " %llx:%llu runs, max gap %llu", (unsigned long long)m,
                              (unsigned long long)r.runs, (unsigned long long)r.max_gap);
                list += b;
            }
        log("p5r cull jobs: frame %llu, %zu models, %d with gaps:%s", (unsigned long long)frame, model_runs.size(), slow,
            list.c_str());
        for (auto& [m, r] : model_runs) r.runs = r.max_gap = 0;
    }
    const int n = int(ld<uint32_t>(list + 8));
    const int64_t stride = int32_t(ld<uint32_t>(list + 4)), sstride = int32_t(ld<uint32_t>(states + 4));
    const uint64_t arr = ld<uint64_t>(list + 0x10), sarr = ld<uint64_t>(states + 0x10);
    int hides = 0;
    for (int i = 0; i < n && i < 4096; i++) {
        const uint64_t mesh = ld<uint64_t>(arr + stride * i);
        if (!mesh) continue;
        const bool hidden = ld<uint32_t>(mesh + 0x20) >> 14 & 1;
        const uint32_t reason = ld<uint8_t>(sarr + sstride * i + 0x10) & 3;
        bool& was = hidden_before[mesh];
        const bool newly = hidden && !was;
        if (!hidden && was && frame >= 600 && logged <= 6000) {  // shown again: how long it stayed hidden
            const uint64_t since = hidden_since[mesh];
            if (since && frame - since >= 4) {
                logged++;
                log("p5r cull: frame %llu model %llx mesh %llx shown after %llu frames hidden (job gap %llu)",
                    (unsigned long long)frame, (unsigned long long)model, (unsigned long long)mesh,
                    (unsigned long long)(frame - since), (unsigned long long)gap);
            }
        }
        if (newly) hidden_since[mesh] = frame;
        was = hidden;
        if (!newly || reason != 1 || frame < 600 || logged > 6000) continue;
        // The box, through the game's own code, into a scratch area below the job's stack.
        const uint64_t box = (sp - 0x200) & ~uint64_t(15);
        CPU scratch = c;
        scratch.x[31] = sp;
        const uint64_t matrix = guest_fn(scratch, 0xfa9460, ld<uint64_t>(mesh + 8));
        guest_fn(scratch, 0xa92c80, box, mesh + 0x90, matrix);
        float b[19];
        for (int k = 0; k < 19; k++) {
            const uint32_t w = ld<uint32_t>(box + 4 * k);
            std::memcpy(&b[k], &w, 4);
        }
        float d = 0, r = 0;
        const int kb = reject_plane(before, b, &d, &r), ka = reject_plane(after, b);
        logged++, hides++;
        log("p5r cull: frame %llu model %llx mesh %llx: plane %d (after the job: %d) dist %g radius %g centre %g %g %g "
            "half %g %g %g", (unsigned long long)frame, (unsigned long long)model, (unsigned long long)mesh, kb, ka,
            d, r, b[0], b[1], b[2], b[16], b[17], b[18]);
    }
    if (hides) {
        bool same = before.ptr == after.ptr;
        for (int k = 0; k < 6; k++)
            for (int j = 0; j < 4; j++) same = same && before.p[k][j] == after.p[k][j];
        const auto& p = before.p;
        log("p5r cull planes: frame %llu, %d hidden; planes at %llx%s: near %g %g %g %g far %g %g %g %g | %g %g %g %g "
            "| %g %g %g %g | %g %g %g %g | %g %g %g %g", (unsigned long long)frame, hides, (unsigned long long)before.ptr,
            same ? "" : " (CHANGED during the job)", p[0][0], p[0][1], p[0][2], p[0][3], p[1][0], p[1][1], p[1][2], p[1][3],
            p[2][0], p[2][1], p[2][2], p[2][3], p[3][0], p[3][1], p[3][2], p[3][3], p[4][0], p[4][1], p[4][2], p[4][3],
            p[5][0], p[5][1], p[5][2], p[5][3]);
    }
}

}  // namespace

bool game::title_screen_active() {
    return g_title_screen_active.load(std::memory_order_acquire);
}

NX_HLE("fputs", fputs_logged);

NX_HLE("glslcInitialize", glslc_fail);
NX_HLE("glslcCompile", glslc_fail);
NX_HLE("glslcCompilePreSpecialized", glslc_fail);
NX_HLE("glslcCompileSpecialized", glslc_fail);
NX_HLE("glslcFinalize", glslc_nop);
NX_HLE("glslcSetAllocator", glslc_nop);
NX_HLE("glslcGetDefaultOptions", glslc_nop);
NX_HLE("glslcGetVersion", glslc_nop);

void game::after_init() {
    game::renderer_start();
    // P5R never binds a storage image: colour images without STORAGE keep Adreno's framebuffer compression
    // (nvn_image.cpp). config.txt's NX_IMAGE_STORAGE=1 brings it back.
    // In handheld mode (720p) the game draws its 3D at 960x540 and its post pass, HUD and menus into a 1280x720 target
    // it copies to its 1280x720 window textures; the HUD's art is made for 1080p (vertices in 1920x1080 units), so
    // shrunk to 720p its fine lines turned to specks (PROGRESO 56). NX_HUD_1080 makes those 1280x720 targets at
    // 1920x1080 (runtime, nvn_vk.h): the HUD and menus reach the screen at their own size, the 3D keeps 960x540.
    // Off by default since PROGRESO 78: on the Adreno 610 it cost ~4.5 ms of GPU a frame (casino 17.8 against 19.5
    // fps). The launcher's "Interfaz" option (config.txt NX_HUD_1080=1) turns it on; docked (1080p) has no such
    // targets.
#if defined(_WIN32)
    if (!std::getenv("NX_IMAGE_STORAGE")) _putenv_s("NX_IMAGE_STORAGE", "0");
    if (!std::getenv("NX_HUD_1080")) _putenv_s("NX_HUD_1080", "0");
    if (!std::getenv("NX_GAME_LANGUAGES")) _putenv_s("NX_GAME_LANGUAGES", "ja en-us fr de it es ko zh-hans zh-hant");
#else
    setenv("NX_IMAGE_STORAGE", "0", 0);
    setenv("NX_HUD_1080", "0", 0);
    // The text languages P5R has (runtime language.h): a device in another language gets English, not Japanese.
    setenv("NX_GAME_LANGUAGES", "ja en-us fr de it es ko zh-hans zh-hant", 0);
    // The HUD pass that darkens partly transparent HUD pixels takes alpha >= 0.9 as opaque: the BC3 art's alphas of
    // 246..254 inside the shapes made dark specks on the battle portraits (runtime nvn_spirv_patch.cpp, PROGRESO 70).
    setenv("NX_OPAQUE_FS", "21835d19dd86fcec:0.9", 0);
    // Its plain alpha-blended HUD art (textured draws only) leaves the HUD target's alpha alone (runtime nvn_draw.cpp,
    // PROGRESO 70-71): the faces' translucent layers came out grey with the threshold alone.
    setenv("NX_HUD_KEEP_ALPHA", "1", 0);
#endif
    const LoadedModule* m = module_at(find_symbol("nnMain"));
#if NX_NCE
    const char* aspect_20_9 = std::getenv("NX_P5R_ASPECT_20_9");
    if (m && aspect_20_9 && aspect_20_9[0] == '1')
        apply_native_aspect_patch(*m);
#endif
#if NX_NCE
    if (m && std::getenv("NX_BOOT_SKIP") && std::getenv("NX_BOOT_SKIP")[0] == '1') apply_boot_skip(*m);
#endif
    if (m && std::getenv("NX_P5R_TRACE_BOOT") && std::getenv("NX_P5R_TRACE_BOOT")[0] == '1') {
        g_main_base = m->base;
        g_fade_fn = hook_function(m->base + 0xccbbc0, fade_probe);
        g_anim_ended = hook_function(m->base + 0xf64070, anim_end_probe);
        log("p5r: anim end probe %d", g_anim_ended != 0);
        g_logo_proc = hook_function(m->base + 0xcb61e0, logo_probe);
        g_seq_proc = hook_function(m->base + 0xcb3c40, seq_probe);
        g_title_proc = hook_function(m->base + 0xcc0ef0, title_probe);
        log("p5r: state probes: logo %d, sequence %d, title %d", g_logo_proc != 0, g_seq_proc != 0, g_title_proc != 0);
        if ((g_task_create = hook_function(m->base + 0xfb8c70, task_create_hook))) log("p5r: task creation trace on");
        else log("p5r: task creation trace: the hook could not be installed");
        if ((g_open_req = hook_function(m->base + 0xaebaa0, open_req_hook))) log("p5r: file request trace on");
    }
    if (m && (g_interval_setter = hook_function(m->base + 0x1048ee0, interval_setter_hook))) {
        g_main_base = m->base;
        const char* dc = std::getenv("NX_P5R_DIST_CULL");
        if ((std::getenv("NX_P5R_CULL_CHECK") || (dc && dc[0] == '1')) &&
            !(g_cull_job = hook_function(m->base + 0xab0f50, cull_job_hook)))
            log("p5r: the culling job could not be hooked");
    } else {
        log("p5r: nnMain or the frame interval setter not found: the game's own 30 fps");
    }
}
static constexpr const char* kPerfBuildTag = "universal-nvn-opt";

void game::renderer_start() {
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    log("p5r perf build: %s (65K linear-probing dedup_upload, flat g_seen_slots + 64KB page churn filter, idle condition_variable movie pump)",
        kPerfBuildTag);
#if defined(__ANDROID__)
    // Universal Android defaults:
    // - Anisotropic filtering cap defaults in nvn_sampler.cpp (1x on Mali, 2x on Adreno/others unless overridden by NX_MAX_ANISO).
    // - Enable per-image deferred clears (PROGRESO 77) so P5R's depth-only clears and dual
    //   shadow-map clears fold into VK_ATTACHMENT_LOAD_OP_CLEAR instead of 12,000+ standalone
    //   vkCmdClear*Image transfer clears.
    setenv("NX_CLEARS_V2", "1", 0);
    // - Skip redundant CPU write-backs of GPU compute skinning SSBOs (s.write_backs):
    //   Submit 2 vertex shaders read Submit 1's compute-skinned buffers directly on the GPU
    //   via g_regions (nvn_written.cpp), while CPU occlusion culling uses s.late_write_backs.
    //   Saves ~3.0 ms/frame of r.before snapshot + write-combined readback on CPU.
    setenv("NX_EXP_NO_WB", "1", 0);
    // - NOTE: Keep default NX_SUBMIT_CHUNK_DRAWS=150 and frame_plan_split active on Mali!
    //   Queuing 150-draw chunks at render-pass boundaries lets the Mali-G57 GPU execute
    //   90%+ of the frame in parallel with the 25 ms CPU replay, keeping gpu_present() at
    //   ~1.1 ms instead of stalling for ~13.7 ms waiting on an unchunked command buffer.
    // - NOTE: Do NOT enable NX_MALI_FP16 globally in P5R! P5R shaders use packed bitfields,
    //   integer-as-float encodings, and high-range lighting/skinning math in fragment shaders
    //   that overflow IEEE754 fp16 (max 65504), causing severe black/corrupted screen glitches.
    // - Do NOT force-clear color attachments on every new render pass without an explicit
    //   NVN clear command; this avoids wiping UI/compositor targets updated across passes.
    setenv("NX_LOAD_CLEAR", "0", 0);
#endif
}
void game::first_frame() {}

}  // namespace nx
