// VC2 at a high frame rate (2026-11-08): VC3_TICK_HZ=<rate> (30..1000) runs
// the game's frame loop at <rate> frames a second, real frames only (PortableKit's
// frame interpolation is kept off). Every release (Japan since 2026-11-15). Report: [vc3-tick]
// every 10 seconds.
//
// Pacing. The PSP's vblank stays at 59.94 Hz: the game hooks several callbacks
// and helper threads onto it (counters, blinking), its vblank interrupt handler
// counts on it, and all of those keep their speed. Only the frame loop is
// paced by our clock: Kurofune's frame start (EU 0x08BB8CDC) waits for the next
// vblank with sceDisplayWaitVblankStartCB (called at 0x08BB8CE8); that one call
// instead waits, in real time, for the next tick of <rate>. Its other wait,
// for the frame interval's further vblanks (0x08BEBBE0, on KfVSyncSema), waits
// for none: the interval is 1. (The first experiment ran the kernel's vblank
// at <rate>, PortableKit patch 0018: per-vblank systems then ran fast too.)
//
// The interval. Menus, story and the battle map ask for a frame every vblank,
// 3D combat every 2 (0x08BD31F4, the frame-rate module's setter, also writes
// the vsync block's interval, EU 0x08D61E40 + 12). It is replaced: it records
// what the game asked for and sets 1.
//
// The step (found with the frame census). VC2 is mostly delta-timed already,
// in 59.94 Hz vblanks: its frame-rate module (EU 0x08D43F98: +0 display rate,
// 59.94; +4 interval; +8 the same as a float) feeds a step = 59.94 / display
// rate x interval (0x08844B04), stored with a scale in its time block (EU
// 0x08D5B918: +28 step = +32 base x +36 scale; setter 0x08844AD4) and handed to
// Kurofune (EU 0x08D61DF8). At least 213 places read it. Other places work it
// out themselves from the module: animated objects advance by speed x interval
// x display rate / a constant of the animation (0x0895AEB0, 0x08A928A4 ...),
// timings divide by the display rate (0x08B6B57C ...). So at <rate> the
// display rate stays 59.94 and the interval becomes the share of a PSP frame
// one of our frames lasts, 59.94 / rate (0.363 at 165): every one of those
// formulas, and the step, then gives the right amount per frame. (Telling the
// module the display ran at <rate> with an interval of 1, the first version,
// made animations 2.75x fast.) Rewritten every vblank; the int interval (+4)
// is 1. VC3_TICK_NO_STEP=1 leaves it all alone.
//
// Whole steps. 26 places truncate a value made from the step to a whole number
// (frame counters add (int)(step + 0.05), others (int)(step x 4) and the like):
// at a fractional step they would add 0 or too little (the Morale meter stalled
// the start of a battle). cmake/vc3_step_sites.cmake turns each into a call to
// vc3_step_trunc(), which keeps a running remainder per site.
//
// Frame-locked additions. Places that add a fixed amount every frame whatever
// the step (the animation player's speed, a unit timer; found with the frame
// census at 165 Hz) become calls to vc3_frame_scale(), which scales the amount
// by step / the interval the game asked for: what the game meant per frame of
// its own rate, spread over ours.

#include "vc3_tick.hpp"
#include "vc3_region.hpp"
#include "vc3_settings.hpp"

#include "profile.hpp"
#include "kernel/kernel.hpp"
#include "psprecomp/corpus_abi.hpp"
#include "settings/settings.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <string>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <optional>
#include <unordered_map>
#include <utility>

namespace portablekit::vc3 {
namespace {

constexpr std::uint32_t kEuVsyncBlock = 0x08D61E40u;
constexpr std::uint32_t kIntervalOffset = 12u;
// The vsync block's interval field. at() knows the block (VC2 0x08D61E40, VC3
// 0x08D61FB0), not each field in it, so the offset is added after.
std::uint32_t vsync_interval() {
    const std::uint32_t block = at(kEuVsyncBlock);
    return block != 0u ? block + kIntervalOffset : 0u;
}

constexpr std::uint32_t kEuRateModule = 0x08D43F98u;  // +0 rate (f), +4 interval, +8 interval (f)
constexpr std::uint32_t kEuTimeBlock = 0x08D5B918u;   // +28 step, +32 base, +36 scale (f)
constexpr std::uint32_t kEuEngineStep = 0x08D61DF8u;  // Kurofune's copy of the step (f)
constexpr float kPspRefresh = 59.94f;                 // the game's own constant, 0x426FC28F
constexpr std::uint32_t kEuSetInterval = 0x08BD31F4u;   // frame-rate module: set the frame interval
constexpr std::uint32_t kEuFrameWaitReturn = 0x08BB8CF0u;  // after Kurofune's per-frame vblank wait
constexpr std::uint32_t kWaitVblankStartCbNid = 0x46F186C3u;
// The loading screen ("VlLoading", constructor EU 0x0880EBCC, destructor
// 0x0880ED54): its one instance, 0 while there is none. The game loads a piece
// per frame, so loading took longer at lower frame rates; while this is up the
// frame loop is not paced at all (owner, 2026-11-11: loading as fast as
// possible at every setting). Off unless VC3_LOADING_UNPACED=1: the instance
// is made once and kept (seen in every log since: "up over 60 s"), so it never
// marks a load, and the first minute of every session ran unpaced, at the
// display's rate: 90 FPS on a 165 Hz monitor ran the game 1.8x fast
// (2026-11-14). It needs a signal that is set only while loading.
constexpr std::uint32_t kEuLoadingScreen = 0x08CE9A38u;
// Longer than any load: if the instance stays this long it is not a load (it
// would mean the screen is kept), and frames are paced again.
constexpr double kLongestLoadSeconds = 60.0;

struct TickState {
    // Installed (Europe, US): the interval setter is ours and the frame wait
    // hooked at every rate, so the rate can change while the game runs
    // (in-game Settings > Frame Rate). Active: running at `rate` (or
    // uncapped); inactive: the game's own rate, exactly as without us.
    bool installed = false, active = false;
    bool starting = false;  // install_tick: the game's memory is not set up yet
    settings::FrameRate saved_frame_rate{};  // PortableKit's frame rate at the game's own rate
    double rate = 0.0;
    std::uint32_t interval_address = 0u;
    // The step correction; 0 when off.
    std::uint32_t rate_module = 0u, time_block = 0u, engine_step = 0u;
    float step_base = 1.0f;
    // VC3_TICK_HZ=uncapped: no pacing of our own; the step is measured each
    // frame from the real time since the last one (kept to 1/1000..1/30 s).
    bool uncapped = false;
    double last_frame_us = -1.0;  // emulated time of the last frame start
    // Real (host) time between frame starts, averaged over about 8 frames. When
    // frames come slower than asked (VSync below the asked rate, a heavy scene,
    // or uncapped), the step follows this instead, so the game keeps its speed.
    std::chrono::steady_clock::time_point last_frame_real{};
    double frame_seconds = 0.0;
    std::uint64_t adapted = 0u;  // frames whose step followed the measured time
    float last_game_step = -1.0f;  // the step the game itself last set, for the log
    std::uint64_t step_resets = 0u;
    std::uint64_t vblanks = 0u;
    std::uint64_t held = 0u;        // vblanks at which the game's interval was above 1
    std::uint32_t last_interval = 0u;
    std::chrono::steady_clock::time_point window_start{};
    std::uint64_t window_vblanks = 0u;
    // Pacing.
    std::uint32_t frame_wait_return = 0u;  // 0: not pacing
    double period_us = 0.0;
    double next_frame_us = -1.0;
    float last_written_step = 0.0f;
    std::uint64_t caught_up = 0u;  // frames that waited for emulated time to catch up  // emulated time of the next tick; < 0 before the first
    std::uint64_t frames = 0u, window_frames = 0u, late = 0u;
    // The interval the game asked for (1, or 2 in combat).
    std::uint32_t game_interval = 1u;
};

TickState &tick() {
    static TickState state;
    return state;
}

// Whether the loading screen is up (Europe), with a log line as it comes and
// goes: how long it was up and how many frames ran.
struct LoadingState {
    bool enabled = false;
    std::uint32_t address = 0u;
    bool up = false;
    bool too_long = false;
    std::chrono::steady_clock::time_point since{};
    std::uint64_t frames = 0u;
};
LoadingState &loading_state() {
    static LoadingState state = [] {
        LoadingState s;
        s.enabled = env("LOADING_UNPACED") != nullptr;
        s.address = s.enabled ? at(kEuLoadingScreen) : 0u;
        s.enabled = s.address != 0u;
        return s;
    }();
    return state;
}

// Called once a frame, at the frame start.
bool loading_now() {
    LoadingState &l = loading_state();
    if (!l.enabled) return false;
    const bool screen = kernel().runtime().memory().load32(l.address) != 0u;
    const auto now = std::chrono::steady_clock::now();
    if (screen && !l.up) {
        l.up = true;
        l.too_long = false;
        l.since = now;
        l.frames = 0u;
    } else if (!screen && l.up) {
        l.up = false;
        std::cerr << "[vc3-tick] loading screen: " << std::fixed << std::setprecision(2)
                  << std::chrono::duration<double>(now - l.since).count() << " s, " << l.frames
                  << " frames, unpaced" << (l.too_long ? " (paced again after 60 s)" : "") << "\n";
    }
    if (!l.up) return false;
    ++l.frames;
    if (!l.too_long && std::chrono::duration<double>(now - l.since).count() > kLongestLoadSeconds) {
        l.too_long = true;
        std::cerr << "[vc3-tick] the loading screen has been up over 60 s: frames paced again\n";
    }
    return !l.too_long;
}

// vc3_step_trunc's state: on while the step is corrected.
bool g_step_sites_active = false;
// While a frame census runs: the step alternates frame by frame (x1, x1.5), so
// what follows it changes by alternating amounts and only what ignores it
// changes steadily (set_step_wobble).
bool g_step_wobble = false;
struct StepSite {
    std::uint32_t pc;
    double bias;        // a constant the game adds so 1.0 does not truncate to 0.9999's 0
    double remainder = 0.0;
    std::uint64_t calls = 0u;
};
// The sites cmake/vc3_sites.cmake patches, at VC3's own addresses (measured
// in VC3, not translated: the generated code passes its own pc). The two
// frame counters that truncate (step + 0.05) leave the 0.05 out of the running
// total.
std::array<StepSite, 31> g_step_sites{{
    {0x08813ECCu, 0.05}, {0x08887B98u, 0.0}, {0x0888D1C8u, 0.0}, {0x088915C0u, 0.0}, {0x088A1630u, 0.0},
    {0x088B4E5Cu, 0.05}, {0x088B6B80u, 0.0}, {0x088C6954u, 0.0}, {0x088EE924u, 0.0}, {0x0892182Cu, 0.0},
    {0x08991A38u, 0.0},  {0x08991A58u, 0.0}, {0x0899F6A4u, 0.0}, {0x089A0768u, 0.0}, {0x089A1F58u, 0.0},
    {0x089A22C8u, 0.0},  {0x089AD73Cu, 0.0}, {0x089D1630u, 0.0}, {0x089D185Cu, 0.0}, {0x089D1898u, 0.0},
    {0x089D7D88u, 0.0},  {0x089D7FB4u, 0.0}, {0x089D7FF0u, 0.0}, {0x08A8E248u, 0.0}, {0x08AE596Cu, 0.0},
    {0x08AE5A70u, 0.0},  {0x08B6B128u, 0.0},
    // VC2's turn rate and part spin sites (cmake/vc3_sites.cmake).
    {0x08931B40u, 0.0},  {0x0894899Cu, 0.0}, {0x0895A0C4u, 0.0}, {0x0895C8A0u, 0.0},
}};

// The frame-locked sites (cmake/vc3_sites.cmake, VC3's addresses): calls, for
// the report, and the integer counters' running remainders.
struct FrameSite {
    std::uint32_t pc;
    const char *what;
    double remainder = 0.0;
    std::uint64_t calls = 0u;
    bool skipped = false;  // VC3_TICK_SKIP_SITES: left as the game wrote it
};
std::array<FrameSite, 9> g_frame_sites{{
    // The animation player's three sites are counted but not scaled: its
    // controller speed is already per step (VC2: scaling it again hid the
    // academy map's water, user-confirmed 2026-11-08).
    {0x08C4CFC0u, "animation player (track)", 0.0, 0u, true},
    {0x08C4CFD4u, "animation player (track)", 0.0, 0u, true},
    {0x08C4D008u, "animation player", 0.0, 0u, true},
    {0x08BC3B74u, "main loop counter"},
    // VC2's unit timer and unit counter (+2096), found in VC3 by hand
    // (2026-11-16; at high frame rates a thrown grenade vanished at the top of
    // its arc): the timer adds 1.0 to unit+0x8C4 (VC2 +0x8A4), the counter 1
    // to unit+0x850 (VC2 +0x830), once a frame. VC2's academy map cursor has
    // no VC3 equivalent (VC3 has no academy map).
    {0x08895DD4u, "unit timer"},
    {0x088C9114u, "unit counter +0x850"},
    // Interception fire (cmake/vc3_sites.cmake, 2026-11-23; VC2 0x088FDAB0):
    // the move state's per-frame rate added to each enemy's fire timer; the
    // two marks say whether the game made the rate per frame or (a versus
    // mode) already times the step.
    {0x0890EA38u, "interception fire"},
    {0x0890E718u, "interception rate (per frame)"},
    {0x0890E748u, "interception rate (times the step)"},
}};
// VC3_TICK_SKIP_SITES=<pc>,<pc>,...: more frame-locked sites to leave
// unscaled, to test whether one is still needed.
void read_skipped_sites() {
    static bool done = false;
    if (done) return;
    done = true;
    const char *text = env("TICK_SKIP_SITES");
    if (text == nullptr) return;
    for (const char *p = text; *p != '\0';) {
        char *end = nullptr;
        const unsigned long pc = std::strtoul(p, &end, 16);
        if (end == p) {
            ++p;
            continue;
        }
        for (FrameSite &site : g_frame_sites)
            if (site.pc == pc) {
                site.skipped = true;
                std::cerr << "[vc3-tick] frame-locked site 0x" << std::hex << site.pc << std::dec << " (" << site.what
                          << ") left unscaled\n";
            }
        p = end;
    }
}

FrameSite *frame_site(std::uint32_t pc) {
    read_skipped_sites();
    for (FrameSite &site : g_frame_sites)
        if (site.pc == pc) {
            if (site.calls == 0u)
                std::cerr << "[vc3-tick] frame-locked site 0x" << std::hex << site.pc << std::dec << " (" << site.what
                          << ") first reached\n";
            return &site;
        }
    return nullptr;
}

// trunc.w.s as the PSP does it (and fpu_float_to_word_ct<1u>).
std::uint32_t psp_trunc(double value) {
    if (std::isnan(value)) return 0x7FFFFFFFu;
    if (value <= -2147483648.0) return 0x80000000u;
    if (value >= 2147483647.0) return 0x7FFFFFFFu;
    return static_cast<std::uint32_t>(static_cast<std::int32_t>(value));
}

// The frame-rate module and the step, from step_base (x wobble for the census):
// display rate 59.94, interval = the share of a PSP frame one of our frames
// lasts, step = that x the time block's scale.
void write_step(float wobble) {
    TickState &t = tick();
    auto &memory = kernel().runtime().memory();
    const auto loadf = [&](std::uint32_t a) { return std::bit_cast<float>(memory.load32(a)); };
    const auto storef = [&](std::uint32_t a, float v) { memory.store32(a, std::bit_cast<std::uint32_t>(v)); };
    const float scale = loadf(t.time_block + 36u);
    const float base = t.step_base * wobble;
    const float step = base * scale;
    const float current = loadf(t.time_block + 28u);
    // The game sets its step when the mode changes (1 in menus, 2 in combat).
    if (wobble == 1.0f && current != step && current != t.last_written_step) {
        if (current != t.last_game_step)
            std::cerr << "[vc3-tick] the game set its step to " << current << " (interval "
                      << memory.load32(t.rate_module + 4u) << ", scale " << scale << "); now " << step << "\n";
        t.last_game_step = current;
        ++t.step_resets;
    }
    storef(t.rate_module + 0u, kPspRefresh);
    memory.store32(t.rate_module + 4u, 1u);
    storef(t.rate_module + 8u, base);
    storef(t.time_block + 32u, base);
    storef(t.time_block + 28u, step);
    storef(t.engine_step, step);
    t.last_written_step = step;
}

void on_tick() {
    TickState &t = tick();
    if (!t.active) return;
    ++t.vblanks;
    ++t.window_vblanks;
    if (t.interval_address != 0u) {
        auto &memory = kernel().runtime().memory();
        const std::uint32_t interval = memory.load32(t.interval_address);
        if (interval != t.last_interval) {
            std::cerr << "[vc3-tick] the game asks for a frame every " << interval << " vblank(s)"
                      << (interval > 1u && interval < 16u ? "; held at 1" : "") << "\n";
            t.last_interval = interval;
        }
        if (interval > 1u && interval < 16u) {
            memory.store32(t.interval_address, 1u);
            t.last_interval = 1u;
            ++t.held;
        }
    }
    // The step is kept by the frame start when it changes frame by frame
    // (uncapped, or the census's wobble).
    if (t.time_block != 0u && !g_step_wobble) write_step(1.0f);
    const auto now = std::chrono::steady_clock::now();
    if (t.window_start == std::chrono::steady_clock::time_point{}) t.window_start = now;
    const double seconds = std::chrono::duration<double>(now - t.window_start).count();
    if (seconds >= 10.0) {
        std::cerr << "[vc3-tick] " << std::fixed << std::setprecision(1) << t.window_frames / seconds
                  << " frames a second (asked " << (t.uncapped ? std::string("uncapped") : std::to_string(t.rate)) << ", "
                  << t.late << " late, " << t.adapted << " with a measured step, " << t.caught_up
                  << " waited for emulated time so far), "
                  << t.window_vblanks / seconds << " vblanks; game interval " << t.game_interval
                  << "; interval held at 1 " << t.held
                  << " times so far; step " << t.step_base << (t.time_block != 0u ? "" : " (not corrected)")
                  << ", reset by the game " << t.step_resets << " times";
        if (g_step_sites_active) {
            int used = 0;
            for (const auto &site : g_step_sites) used += site.calls != 0u ? 1 : 0;
            std::cerr << "; " << used << " of " << g_step_sites.size() << " whole-step sites reached; frame-locked sites:";
            for (const FrameSite &site : g_frame_sites) std::cerr << " " << site.what << " " << site.calls;
        }
        std::cerr << "\n";
        t.window_start = now;
        t.window_vblanks = 0u;
        t.window_frames = 0u;
    }
}

// The frame-rate module's interval setter (EU 0x08BD31F4, a0 = vblanks per
// frame): as the game's, with 1 for whatever it asks; what it asked for is kept
// for vc3_frame_scale.
void set_interval(psprecomp::CorpusRuntime &corpus, AllegrexContext &ctx) {
    TickState &t = tick();
    auto &memory = static_cast<Runtime &>(corpus).memory();
    const std::uint32_t asked = ctx.gpr[4];
    if (!t.active) {
        // The game's own rate: what the game's function does (EU 0x08BD31F4):
        // the vsync block's interval (0x08BEBC9C), then the module's interval
        // as an int (+4) and a float (+8).
        t.game_interval = asked >= 1u && asked <= 8u ? asked : 1u;
        memory.store32(vsync_interval(), asked);
        const std::uint32_t module = at(kEuRateModule);
        memory.store32(module + 4u, asked);
        memory.store32(module + 8u, std::bit_cast<std::uint32_t>(static_cast<float>(static_cast<std::int32_t>(asked))));
        ctx.pc = ctx.gpr[31];
        return;
    }
    if (asked != t.game_interval)
        std::cerr << "[vc3-tick] the game asks for a frame every " << asked << " vblank(s); 1 at " << t.rate << " Hz\n";
    t.game_interval = asked >= 1u && asked <= 8u ? asked : 1u;
    memory.store32(vsync_interval(), 1u);
    if (t.rate_module != 0u) {
        memory.store32(t.rate_module + 4u, 1u);
        memory.store32(t.rate_module + 8u, std::bit_cast<std::uint32_t>(t.step_base));
    }
    ctx.pc = ctx.gpr[31];
}

// Kurofune's per-frame vblank wait, from the frame start: the next tick of our
// clock instead, as an ordinary timed delay in emulated time, which the kernel
// holds to real time. (A host wait polled in real time stalled the emulated
// clock: everything ran at 2%.) A frame that comes more than a tick late starts
// the clock again from now rather than hurrying the ones after it.
void measure_frame() {
    TickState &t = tick();
    using Clock = std::chrono::steady_clock;
    const Clock::time_point now = Clock::now();
    const double asked = t.uncapped ? 0.0 : t.period_us / 1e6;
    if (t.last_frame_real != Clock::time_point{}) {
        // One slow frame (a load, a hitch) counts as at most a 30th of a
        // second: beyond that the game slows down, as on the PSP.
        const double sample = std::clamp(std::chrono::duration<double>(now - t.last_frame_real).count(),
                                         1.0 / 2000.0, 1.0 / 30.0);
        t.frame_seconds = t.frame_seconds <= 0.0 ? sample : t.frame_seconds + (sample - t.frame_seconds) / 8.0;
    }
    t.last_frame_real = now;
    if (t.time_block == 0u || t.frame_seconds <= 0.0) return;
    // On time (within 4%): exactly the asked step, so motion is even.
    const double seconds = t.frame_seconds > asked * 1.04 ? t.frame_seconds : asked;
    if (seconds != asked) ++t.adapted;
    t.step_base = static_cast<float>(seconds * kPspRefresh);
}

void wait_for_tick(AllegrexContext &ctx) {
    TickState &t = tick();
    const double now = static_cast<double>(kernel().now_us());
    ++t.frames;
    ++t.window_frames;
    measure_frame();
    if (t.time_block != 0u) write_step(g_step_wobble && (t.frames & 1u) != 0u ? 1.5f : 1.0f);
    // Uncapped runs the same clock at 1000 Hz (a catch-up wait of its own fed
    // back into the frame time: it held uncapped at 72-97 FPS, 2026-11-08), so
    // frames come as fast as the PC allows and the step follows the measured
    // frame time.
    double due = now;
    if (loading_now()) {
        // Loading: no pacing; the clock starts again after it.
        t.next_frame_us = -1.0;
    } else {
        if (t.next_frame_us < 0.0 || now > t.next_frame_us + t.period_us) {
            if (t.next_frame_us >= 0.0) ++t.late;
            t.next_frame_us = now;
        }
        due = t.next_frame_us;
        t.next_frame_us += t.period_us;
    }
    // When frames come back to back (uncapped, or a rate the PC only just
    // makes), nothing waits, and emulated time (charged only for the game's own
    // running) falls behind real time: the game's timers and vblanks ran at
    // 65% in 3D at 640 FPS uncapped. Wait out the lag the kernel itself sees,
    // which costs no real time (it is behind, so the kernel does not sleep).
    if (const auto mapped = kernel().real_time_of(kernel().now_us())) {
        const double lag_us =
            std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - *mapped).count();
        if (lag_us > 1000.0 && lag_us < 100000.0) {
            due = std::max(due, now + lag_us);
            ++t.caught_up;
        }
    }
    if (now >= due) {
        kernel().finish(ctx, 0u);
        return;
    }
    kernel().delay_current(ctx, static_cast<std::uint64_t>(std::ceil(due - now)), 0u);
}

}  // namespace

void set_step_wobble(bool on) { g_step_wobble = on && g_step_sites_active; }
bool step_wobble() { return g_step_wobble; }

float corrected_step() { return g_step_sites_active ? tick().step_base : 0.0f; }

// The rate now: "0" (the game's own), "uncapped" or 30..1000 frames a second.
bool set_frame_rate(const std::string &value) {
    TickState &t = tick();
    if (!t.installed) return false;
    auto &memory = kernel().runtime().memory();
    if (value == "0") {
        if (!t.active) return true;
        t.active = false;
        g_step_sites_active = false;
        g_step_wobble = false;
        // Back to the game's own interval and step (what 0x08844B04 works out
        // at 59.94 Hz: step = interval x scale).
        const std::uint32_t interval = t.game_interval;
        const float base = static_cast<float>(interval);
        memory.store32(vsync_interval(), interval);
        const std::uint32_t module = at(kEuRateModule);
        memory.store32(module + 0u, std::bit_cast<std::uint32_t>(kPspRefresh));
        memory.store32(module + 4u, interval);
        memory.store32(module + 8u, std::bit_cast<std::uint32_t>(base));
        if (t.time_block != 0u) {
            const float scale = std::bit_cast<float>(memory.load32(t.time_block + 36u));
            memory.store32(t.time_block + 32u, std::bit_cast<std::uint32_t>(base));
            memory.store32(t.time_block + 28u, std::bit_cast<std::uint32_t>(base * scale));
            memory.store32(t.engine_step, std::bit_cast<std::uint32_t>(base * scale));
        }
        settings::current().frame_rate = t.saved_frame_rate;
        std::cerr << "[vc3-tick] the game's own frame rate (interval " << interval << ")\n";
        return true;
    }
    const bool uncapped = value == "uncapped";
    const double rate = uncapped ? 1000.0 : std::strtod(value.c_str(), nullptr);  // uncapped: a 1000 Hz ceiling
    if (!(rate >= 30.0 && rate <= 1000.0)) {
        std::cerr << "[vc3-tick] frame rate " << value << " ignored (30 to 1000, or uncapped)\n";
        return false;
    }
    if (!t.active) t.saved_frame_rate = settings::current().frame_rate;
    t.rate = rate;
    t.uncapped = uncapped;
    t.period_us = 1e6 / rate;
    t.next_frame_us = -1.0;
    t.frame_seconds = 0.0;
    t.last_frame_real = {};
    // Real frames only: no interpolated ones in between.
    settings::current().frame_rate = settings::FrameRate::Fps30;
    if (t.time_block != 0u) {
        t.step_base = kPspRefresh / static_cast<float>(rate);
        g_step_sites_active = true;
    }
    t.active = true;
    if (t.starting) {  // the vblank hook writes them from the first vblank on
        std::cerr << "[vc3-tick] the game's frame loop runs "
                  << (uncapped ? std::string("uncapped") : "at " + std::to_string(rate) + " Hz")
                  << " (the PSP's vblank stays at 59.94); step " << t.step_base << " of a PSP frame\n";
        return true;
    }
    memory.store32(t.interval_address, 1u);
    if (t.time_block != 0u) {
        memory.store32(t.rate_module + 4u, 1u);
        write_step(1.0f);
    }
    std::cerr << "[vc3-tick] the game's frame loop runs "
              << (uncapped ? std::string("uncapped, the step measured each frame") : "at " + std::to_string(rate) + " Hz")
              << " (the PSP's vblank stays at 59.94)"
              << (t.time_block != 0u ? ". The game's step is " : ". The game's step is not corrected: it runs faster")
              << (t.time_block != 0u ? std::to_string(t.step_base) + " of a PSP frame." : std::string()) << "\n";
    return true;
}

bool frame_rate_live() { return tick().installed; }

void install_tick(Runtime &rt) {
    const std::string &text = options::get(options::Key::TickHz);
    if (!code_matches(rt, kEuSetInterval)) {
        std::cerr << "[vc3-tick] the frame-rate module is not where expected; frame rate stays the game's\n";
        return;
    }
    TickState &t = tick();
    t.installed = true;
    t.saved_frame_rate = settings::current().frame_rate;
    t.frame_wait_return = at(kEuFrameWaitReturn);
    t.interval_address = vsync_interval();
    rt.register_function(at(kEuSetInterval), &set_interval, "vc3_set_frame_interval");
    if (env("TICK_NO_STEP") == nullptr) {
        t.rate_module = at(kEuRateModule);
        t.time_block = at(kEuTimeBlock);
        t.engine_step = at(kEuEngineStep);
        if (t.rate_module == 0u || t.time_block == 0u || t.engine_step == 0u) t.time_block = 0u;
    }
    kernel().add_vblank_hook(&on_tick);
    t.starting = true;
    if (text != "0") (void)set_frame_rate(text);
    t.starting = false;
}

void register_tick(HleRegistrar &hle) {
    // Bound at every frame rate: at the game's own rate too, the loading screen
    // runs unpaced (no wait for the vblank at the frame start).
    HleFunction inner = hle.bound_function("sceDisplay", kWaitVblankStartCbNid);
    if (!inner) {
        std::cerr << "[vc3-tick] sceDisplayWaitVblankStartCB is not bound; frames stay on the vblank\n";
        return;
    }
    if (loading_state().enabled)
        std::cerr << "[vc3-tick] loading screens run unpaced (VC3_LOADING_UNPACED=1)\n";
    hle.bind("sceDisplay", kWaitVblankStartCbNid, [inner = std::move(inner)](Runtime &rt, AllegrexContext &ctx) mutable {
        const TickState &t = tick();
        if (t.active && ctx.gpr[31] == t.frame_wait_return) {
            wait_for_tick(ctx);
            return;
        }
        // The game's own rate: the frame start's vblank wait is skipped while
        // loading.
        if (!t.active && ctx.gpr[31] == at(kEuFrameWaitReturn) && loading_now()) {
            kernel().finish(ctx, 0u);
            return;
        }
        inner(rt, ctx);
    });
}

}  // namespace portablekit::vc3

// Called by the patched generated code (cmake/vc3_step_sites.cmake) in place
// of trunc.w.s at each site.
extern "C" std::uint32_t vc3_step_trunc(std::uint32_t pc, float value) noexcept {
    using namespace portablekit::vc3;
    if (!g_step_sites_active || !std::isfinite(value)) return psp_trunc(value);
    // The battle HUD's morale gauge (0x08991A38 / 0x08991A58: its move is
    // trunc(step x 5), or x 4) is updated on the PSP's own vblank, about 60
    // times a second at any frame rate (measured 2026-11-16 at 240 Hz: 58-60
    // updates a second moving 77, a quarter of the game's rate), not once a
    // game frame. So it takes the step the game itself chose (its interval:
    // 1, or 2 in battle), and moves as at the game's rate at any rate.
    if (pc == 0x08991A38u || pc == 0x08991A58u) {
        const TickState &t = tick();
        const float step = t.time_block != 0u ? std::bit_cast<float>(portablekit::kernel().runtime().memory().load32(t.time_block + 28u))
                                              : 0.0f;
        if (step > 1e-4f) value = value / step * static_cast<float>(t.game_interval);
    }
    for (StepSite &site : g_step_sites) {
        if (site.pc != pc) continue;
        // Where each site first runs, in order with the rest of the log (to
        // find what a grenade's throw reaches, 2026-11-16).
        if (site.calls == 0u)
            std::cerr << "[vc3-tick] whole-step site 0x" << std::hex << site.pc << std::dec << " first reached (value "
                      << value << ")\n";
        ++site.calls;
        const double total = site.remainder + static_cast<double>(value) - site.bias;
        // Whole steps so far; 1e-6 so 0.363 x 165 frames lands on 60, not 59.
        const double whole = total >= 0.0 ? std::floor(total + 1e-6) : std::ceil(total - 1e-6);
        site.remainder = total - whole;
        return psp_trunc(whole);
    }
    return psp_trunc(value);
}

// Thrown and bouncing objects (cmake/vc3_sites.cmake vc3_patch_flight_sites,
// after step sites 0x089D1630 / 0x089D7D88): each object's flight time (+0x784,
// whole 1/60 s ticks) gains this frame's step with its own remainder, kept here
// with the time it should then have, so a time the game set itself (0 at each
// new segment) starts afresh. The shared site remainder spread the ticks over
// every object in flight; and as whole ticks, at 240 Hz an object moved one
// frame in four and its move was zero in between.
namespace portablekit::vc3 {
namespace {
struct Flight {
    std::uint32_t time = 0u;  // +0x784 as it should be after this frame's step
    double fraction = 0.0;    // the part of a tick not yet in it
};
std::unordered_map<std::uint32_t, Flight> g_flights;
}  // namespace
}  // namespace portablekit::vc3

extern "C" std::uint32_t vc3_flight_step(std::uint32_t object, std::uint32_t time, std::uint32_t whole) noexcept {
    using namespace portablekit::vc3;
    if (!g_step_sites_active) return whole;
    const TickState &t = tick();
    if (t.time_block == 0u) return whole;
    const float step = std::bit_cast<float>(portablekit::kernel().runtime().memory().load32(t.time_block + 28u));
    if (!std::isfinite(step) || step <= 0.0f) return whole;
    if (g_flights.size() > 256u) g_flights.clear();
    Flight &flight = g_flights[object];
    if (flight.time != time) flight.fraction = 0.0;  // new, or set by the game
    const double total = flight.fraction + static_cast<double>(step);
    const double ticks = std::floor(total + 1e-6);
    flight.fraction = std::max(0.0, total - ticks);
    const auto added = static_cast<std::uint32_t>(static_cast<std::int32_t>(ticks));
    flight.time = time + added;
    static bool told = false;
    if (!told) {
        told = true;
        std::cerr << "[vc3-tick] flight time: per-object steps and exact placing (object 0x" << std::hex << object
                  << std::dec << ", step " << step << ")\n";
    }
    return added;
}

// The flight time the object is placed by: its whole ticks and the part of one.
extern "C" float vc3_flight_time(std::uint32_t object, float time) noexcept {
    using namespace portablekit::vc3;
    if (!g_step_sites_active) return time;
    const auto found = g_flights.find(object);
    if (found == g_flights.end()) return time;
    const Flight &flight = found->second;
    if (static_cast<float>(static_cast<std::int32_t>(flight.time)) != time) return time;
    return time + static_cast<float>(flight.fraction);
}

// The battle HUD's morale gauge (cmake/vc3_step_sites.cmake, after step sites
// 0x0896EC90 / 0x0896ECB4): `amount` is this frame's move, `position` the
// gauge (0 = empty), `morale` its target / 10. A moving gauge at exactly 0
// plays a morale drop, so a rise from 0 must not stand still for a frame,
// which the whole-step amount does above 165 Hz (step x 4 < 1).
extern "C" std::uint32_t vc3_morale_step(std::uint32_t amount, std::uint32_t position, std::uint32_t morale) noexcept {
    using namespace portablekit::vc3;
    static bool told = false;
    if (amount == 0u && position == 0u && static_cast<std::int32_t>(morale) > 0) {
        if (!told) {
            told = true;
            std::cerr << "[vc3-tick] morale gauge: first move from empty made 1 (no false morale drop)\n";
        }
        amount = 1u;
    }
    // Its speed, measured (2026-11-16: the owner found it fast at the game's
    // rate and slower than that at high rates): while it moves, how far a
    // second and in how many updates, for the first 30 seconds of movement.
    static std::uint64_t moved = 0u, updates = 0u, reports = 0u;
    static auto since = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (reports < 30u) {
        if (static_cast<std::int32_t>(amount) > 0) moved += amount, ++updates;
        const double seconds = std::chrono::duration<double>(now - since).count();
        if (seconds >= 1.0) {
            if (moved > 0u) {
                ++reports;
                std::cerr << "[vc3-tick] morale gauge: moved " << moved << " in " << seconds << " s (" << updates
                          << " updates, " << static_cast<double>(moved) / seconds << " a second)\n";
            }
            moved = updates = 0u;
            since = now;
        }
    }
    return amount;
}

// Called by the patched generated code (cmake/vc3_step_sites.cmake) in place
// of a frame-locked `x += value`: the value per frame of the game's own rate,
// spread over ours.
// The real step while vc3_attack_hold has the step set to a game frame.
namespace {
std::uint32_t g_attack_step_saved = 0u;
bool g_attack_step_set = false;
}  // namespace

// Burst fire (vc3_sites.cmake, hook after the call to 0x0891ED94 at
// 0x08923DA8): the attack state fires a shot on every update the check says
// yes, one shot a game frame (1/30 s in combat). At a high frame rate the
// shots go through no faster than that: time is banked per state and a shot
// spends one game frame of it. The first shot of a burst goes at once.
// Weapons with their own shot timer (+0xF4 & 0x800) already use the step.
extern "C" std::uint32_t vc3_attack_ready(std::uint32_t state, std::uint32_t ready) noexcept {
    using namespace portablekit::vc3;
    if (!g_step_sites_active || ready == 0u) return ready;
    // In an update vc3_attack_hold let through (once per game frame), the shot
    // goes as at the game's rate; the gate is for checks made from phase 5.
    if (g_attack_step_set) return ready;
    auto &m = portablekit::kernel().runtime().memory();
    if ((m.load32(state + 0xF4u) & 0x800u) != 0u) return ready;
    const TickState &t = tick();
    if (t.time_block == 0u) return ready;
    // In an update vc3_attack_hold let through, the step there is a whole
    // game frame: bank our own frame's step, or the burst's first two shots
    // would go together.
    const float step = std::bit_cast<float>(g_attack_step_set ? g_attack_step_saved : m.load32(t.time_block + 28u));
    if (!std::isfinite(step) || step <= 0.0f) return ready;
    struct Gate {
        std::uint32_t shots = 0u;
        float banked = 0.0f;
    };
    static std::unordered_map<std::uint32_t, Gate> gates;
    if (gates.size() > 256u) gates.clear();
    const float frame = static_cast<float>(t.game_interval);
    const std::uint32_t shots = m.load32(state + 0xFCu) & 0xFFFFu;
    auto found = gates.find(state);
    if (found == gates.end() || shots == 0u || shots < found->second.shots) {
        Gate &gate = gates[state];
        gate.shots = shots;
        gate.banked = 0.0f;  // a new burst: this shot at once
        return ready;
    }
    Gate &gate = found->second;
    gate.shots = shots;
    gate.banked = std::min(gate.banked + step, 2.0f * frame);
    if (gate.banked + 1e-4f < frame) return 0u;
    gate.banked -= frame;
    return ready;
}

// The attack state's phases other than aiming (+0xF0 = 5, time-based)
// advance once an update: at a high frame rate
// they run once per game frame of time, and that update sees the step of a
// game frame (put back by vc3_attack_done at the update's exit).
extern "C" bool vc3_attack_hold(std::uint32_t state) noexcept {
    using namespace portablekit::vc3;
    if (!g_step_sites_active) return false;
    const TickState &t = tick();
    if (t.time_block == 0u) return false;
    auto &m = portablekit::kernel().runtime().memory();
    const std::uint32_t raw = m.load32(t.time_block + 28u);
    const float step = std::bit_cast<float>(raw);
    if (!std::isfinite(step) || step <= 0.0f) return false;
    static std::unordered_map<std::uint32_t, float> banked;
    if (banked.size() > 256u) banked.clear();
    const std::uint32_t phase = m.load32(state + 0xF0u);
    float &time = banked[state];
    // Aiming (5) is time-based; every other phase, the shots (7) included,
    // runs once per game frame (phase 7 also counts 2 updates after its last
    // shot; found in VC2, 2026-11-23).
    if (phase == 5u) {
        time = 0.0f;
        return false;
    }
    const float frame = static_cast<float>(t.game_interval);
    time = std::min(time + step, 2.0f * frame);
    if (time + 1e-4f < frame) return true;
    time -= frame;
    if (!g_attack_step_set) {
        g_attack_step_saved = raw;
        g_attack_step_set = true;
        m.store32(t.time_block + 28u, std::bit_cast<std::uint32_t>(frame));
    }
    return false;
}

extern "C" void vc3_attack_done() noexcept {
    using namespace portablekit::vc3;
    if (!g_attack_step_set) return;
    g_attack_step_set = false;
    portablekit::kernel().runtime().memory().store32(tick().time_block + 28u, g_attack_step_saved);
}

// The pause before a unit's next burst (2026-11-23, found in VC2): the
// countdown at +0x6034 of each unit (0x088A1558) runs down by the whole steps
// of step site 0x088A1630, whose remainder vc3_step_trunc keeps per site: every
// unit counting down calls it each frame, so each got whole steps several
// times too often. Each unit (`object`) keeps its own remainder here.
extern "C" std::uint32_t vc3_pause_steps(std::uint32_t object, std::uint32_t whole) noexcept {
    using namespace portablekit::vc3;
    if (!g_step_sites_active) return whole;
    const TickState &t = tick();
    if (t.time_block == 0u) return whole;
    const float step = std::bit_cast<float>(g_attack_step_set ? g_attack_step_saved
                                                              : portablekit::kernel().runtime().memory().load32(t.time_block + 28u));
    if (!std::isfinite(step) || step <= 0.0f) return whole;
    static std::unordered_map<std::uint32_t, double> remainders;
    if (remainders.size() > 256u) remainders.clear();
    double &remainder = remainders[object];
    const double total = remainder + static_cast<double>(step);
    const double steps = std::floor(total + 1e-6);
    remainder = std::max(0.0, total - steps);
    return static_cast<std::uint32_t>(steps);
}

// The battle manager's frame (2026-11-23 test; vc3 0x088DD190, one exit 0x088DD2D0):
// AI decisions, attack requests and the hand-offs between a unit's states run
// here once a frame. At the game's rate each hand-off waits a 33 ms frame;
// uncapped ~3 ms, so enemies refired ~80 ms early. At a high frame rate it now
// runs once per game frame of time and sees a game frame's step for that run
// (vc3_manager_done at its exit puts the real step back).
namespace {
std::uint32_t g_manager_step_saved = 0u;
bool g_manager_step_set = false;
}  // namespace

extern "C" bool vc3_manager_hold() noexcept {
    using namespace portablekit::vc3;
    if (!g_step_sites_active || g_manager_step_set) return false;
    const TickState &t = tick();
    if (t.time_block == 0u) return false;
    auto &m = portablekit::kernel().runtime().memory();
    const std::uint32_t raw = m.load32(t.time_block + 28u);
    const float step = std::bit_cast<float>(raw);
    if (!std::isfinite(step) || step <= 0.0f) return false;
    static float banked = 0.0f;
    const float frame = static_cast<float>(t.game_interval);
    banked = std::min(banked + step, 2.0f * frame);
    if (banked + 1e-4f < frame) return true;
    banked -= frame;
    g_manager_step_saved = raw;
    g_manager_step_set = true;
    m.store32(t.time_block + 28u, std::bit_cast<std::uint32_t>(frame));
    return false;
}

extern "C" void vc3_manager_done() noexcept {
    using namespace portablekit::vc3;
    if (!g_manager_step_set) return;
    g_manager_step_set = false;
    portablekit::kernel().runtime().memory().store32(tick().time_block + 28u, g_manager_step_saved);
}

extern "C" float vc3_frame_scale(std::uint32_t pc, float value) noexcept {
    using namespace portablekit::vc3;
    if (!g_step_sites_active) return value;
    if (FrameSite *site = frame_site(pc)) {
        ++site->calls;
        if (site->skipped) return value;
    }
    // Interception fire: the marks note how the move state made its rate this
    // call; a rate the game already multiplied by the step is left alone.
    static bool intercept_stepped = false;
    if (pc == 0x0890E718u || pc == 0x0890E748u) {
        intercept_stepped = pc == 0x0890E748u;
        return value;
    }
    if (pc == 0x0890EA38u && intercept_stepped) return value;
    // Inside an update vc3_attack_hold or vc3_manager_hold let through, which
    // runs once per game frame of time, the move is a whole game frame's, as at
    // the game's rate: scaling it too slowed it twice, so the sniper scope's
    // fade in and out took longer at every higher frame rate (owner
    // 2026-12-09: normal at 60/30, longer with each step up).
    if (g_attack_step_set || g_manager_step_set) return value;
    const TickState &t = tick();
    // Meant per (interval / 59.94) s; a frame of ours is (step_base / 59.94) s:
    // value x step_base / interval (x 0.363 at 165 Hz, x 0.18 in combat).
    return value * t.step_base / static_cast<float>(t.game_interval);
}

// In place of a frame-locked `n += amount` (whole numbers): the same scale as
// vc3_frame_scale, with a running remainder per site, so the counter gains the
// whole part or one more each frame and the right amount over time.
extern "C" std::uint32_t vc3_frame_count(std::uint32_t pc, std::uint32_t amount) noexcept {
    using namespace portablekit::vc3;
    if (!g_step_sites_active) return amount;
    FrameSite *site = frame_site(pc);
    if (site == nullptr) return amount;
    ++site->calls;
    if (site->skipped) return amount;
    // A held update (see vc3_frame_scale) gets the game frame's amount.
    if (g_attack_step_set || g_manager_step_set) return amount;
    const TickState &t = tick();
    const double total = site->remainder + static_cast<double>(static_cast<std::int32_t>(amount)) *
                                               static_cast<double>(t.step_base) / static_cast<double>(t.game_interval);
    const double whole = total >= 0.0 ? std::floor(total + 1e-6) : std::ceil(total - 1e-6);
    site->remainder = total - whole;
    return static_cast<std::uint32_t>(static_cast<std::int32_t>(whole));
}

// The sniper scope's black fade (2026-12-09, as VC2's; cmake/vc3_sites.cmake
// vc3_patch_scope_fade_sites): event 0x14 of the handler around 0x089A6CB8
// moves a 10-unit timer (+0x7C) by the step and draws the black quad at timer
// x 255 / 10: 10 PSP frames at the game's rate. At a high frame rate the
// handler is not run every frame of ours, yet each run added one frame's step,
// so the fade got longer with every rate. At a high rate each run now adds the
// emulated time since that object's last run, in PSP frames (59.94 a second).
// VC3_SCOPE_FADE_FIX=0 leaves the step; VC3_TRACE_SCOPE logs each run.
extern "C" float vc3_scope_fade_step(std::uint32_t object, float step, std::uint32_t which) noexcept {
    using namespace portablekit::vc3;
    static const bool fix = [] {
        const char *v = std::getenv("VC3_SCOPE_FADE_FIX");
        return v == nullptr || std::string(v) != "0";
    }();
    static const bool trace = [] {
        const char *v = std::getenv("VC3_TRACE_SCOPE");
        return v != nullptr && *v != '\0' && std::string(v) != "0";
    }();
    static std::unordered_map<std::uint32_t, std::uint64_t> last;
    if (last.size() > 256u) last.clear();
    const std::uint64_t now = portablekit::kernel().now_us();
    std::uint64_t &previous = last[object];
    const bool first = previous == 0u || now < previous;
    const std::uint64_t since = first ? 0u : now - previous;
    previous = now;
    float amount = step;
    // Only at a high frame rate and within a running fade (a first run, or one
    // after a pause of over 0.2 s, keeps the step); 0 when run again at once.
    if (fix && g_step_sites_active && !first && since <= 200000u)
        amount = static_cast<float>(static_cast<double>(since) * 59.94 / 1e6);
    if (trace) {
        static std::uint32_t lines = 0u;
        if (++lines <= 2000u)
            std::cerr << "[vc3-scope] fade " << (which == 3u ? "in" : "out") << " object 0x" << std::hex << object
                      << std::dec << " t " << now << " us, since " << since << " us, step " << step << " -> " << amount
                      << "\n";
    }
    return amount;
}
