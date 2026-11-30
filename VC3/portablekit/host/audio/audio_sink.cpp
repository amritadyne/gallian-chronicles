#include "../profile.hpp"
#include "audio/audio_sink.hpp"

#include "settings/settings.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

#if defined(PORTABLEKIT_HAS_SDL_AUDIO)
#include <SDL3/SDL.h>
#endif

namespace portablekit::audio {
namespace {

// ~186 ms. Long enough that a slow guest frame does not underrun, short enough
// that the guest's audio never lags visibly behind what is on screen.
constexpr std::size_t kRingFrames = 8192u;
// The device is kept at least two guest buffers ahead of the write cursor.
constexpr std::size_t kPrebufferFrames = 2048u;

// Drift (2026-11-30, players on Bluetooth and the owner's headphones: pops).
// The guest writes on the kernel's clock, the device plays on its own; any
// difference between them used to pile up until the device ran dry (a gap of
// silence and the producers snapped forward) or the ring overflowed (sound
// thrown away): both a pop. Now the device's playback speed follows how full
// the ring is, within +-0.5% (inaudible), so the two stay in step; and the
// amount kept ahead grows to cover the largest piece the device takes at once
// (Bluetooth takes large, uneven pieces). <prefix>_AUDIO_NO_DRIFT turns it off.
// The speed change is done here, by reading the ring at a fractional step with
// cubic interpolation (2026-11-30): handing it to SDL as a new frequency ratio
// at each device request made fast, faint clicks (owner: "tiny stones"; gone
// with the speed following off).
constexpr double kMaxDrift = 0.005;
constexpr double kDriftGain = 0.05;      // speed change per target's worth of error
constexpr double kFillSmoothing = 0.02;  // per device request
[[nodiscard]] bool drift_follow() {
    static const bool enabled = portablekit::env("AUDIO_NO_DRIFT") == nullptr;
    return enabled;
}

// The mix is kept at 32 bits, so sounds that add up past full scale are not
// cut off as they are added; the limiter below brings the sum back under
// full scale smoothly as it leaves the ring (2026-11-24: the hard clip at
// each add was the worst fault in both games' sound).
// <prefix>_AUDIO_HARD_CLIP restores the old behaviour (clip at each add and
// at the output, no limiter).
[[nodiscard]] bool hard_clip() {
    static const bool enabled = portablekit::env("AUDIO_HARD_CLIP") != nullptr;
    return enabled;
}

// The limiter: full scale is 32767; it holds the output under kCeiling. The
// gain follows the loudest frame of the next kLookahead frames, so it is
// already down when a peak arrives: attack over about kAttackFrames, release
// over about kReleaseSeconds. A last gentle curve above kKnee catches what
// the gain could not.
constexpr double kCeiling = 31130.0;     // about -0.45 dB
constexpr double kKnee = 29500.0;
constexpr std::size_t kLookahead = 64u;  // ~1.5 ms
constexpr double kAttackFrames = 16.0;
constexpr double kReleaseSeconds = 0.35;  // 0.15 until 2026-11-24: let go slower, less pumping

// Headroom (2026-11-24, owner on good headphones): the whole mix is lowered by
// about 3 dB before the limiter, so it only catches the rare spike. Before,
// loud VC2 battles had the limiter turning sound down in 39 of 143 seconds
// (15% of all frames), which squashes and pumps. <prefix>_AUDIO_FULL_LEVEL
// keeps the old level.
[[nodiscard]] double headroom() {
    static const double gain = portablekit::env("AUDIO_FULL_LEVEL") != nullptr ? 1.0 : 0.70795;  // -3 dB
    return gain;
}

[[nodiscard]] std::int16_t soft_output(double value) noexcept {
    const double magnitude = std::abs(value);
    if (magnitude > kKnee) {
        const double room = 32767.0 - kKnee;
        const double over = magnitude - kKnee;
        const double shaped = kKnee + room * std::tanh(over / room);
        value = value < 0.0 ? -shaped : shaped;
    }
    return static_cast<std::int16_t>(std::clamp(std::lround(value), -32768L, 32767L));
}

// Minimal 16-bit PCM WAV writer. The sizes are patched on close, so a run that
// is killed still leaves a file that most players will accept.
class WavWriter {
public:
    bool open(const std::string &path) {
        stream_.open(path, std::ios::binary | std::ios::trunc);
        if (!stream_) return false;
        static const char header[44] = {};
        stream_.write(header, sizeof(header));
        return true;
    }
    [[nodiscard]] bool active() const { return stream_.is_open(); }
    void write(const std::int16_t *samples, std::size_t count) {
        stream_.write(reinterpret_cast<const char *>(samples), static_cast<std::streamsize>(count * 2u));
        written_ += count;
    }
    void close() {
        if (!stream_.is_open()) return;
        flush();
        stream_.close();
    }
    // Rewrites the sizes in place so a run that is killed still leaves a file
    // that plays up to the last complete second.
    void flush() {
        if (!stream_.is_open()) return;
        const auto data_bytes = static_cast<std::uint32_t>(written_ * 2u);
        const std::uint32_t byte_rate = kSampleRate * kChannels * 2u;
        stream_.seekp(0);
        put("RIFF", 4);
        put32(36u + data_bytes);
        put("WAVEfmt ", 8);
        put32(16u);
        put16(1u);
        put16(static_cast<std::uint16_t>(kChannels));
        put32(kSampleRate);
        put32(byte_rate);
        put16(static_cast<std::uint16_t>(kChannels * 2u));
        put16(16u);
        put("data", 4);
        put32(data_bytes);
        stream_.seekp(0, std::ios::end);
        stream_.flush();
    }

private:
    void put(const char *text, std::size_t size) { stream_.write(text, static_cast<std::streamsize>(size)); }
    void put16(std::uint16_t value) {
        const std::uint8_t bytes[2] = {static_cast<std::uint8_t>(value), static_cast<std::uint8_t>(value >> 8u)};
        stream_.write(reinterpret_cast<const char *>(bytes), 2);
    }
    void put32(std::uint32_t value) {
        const std::uint8_t bytes[4] = {static_cast<std::uint8_t>(value), static_cast<std::uint8_t>(value >> 8u),
                                       static_cast<std::uint8_t>(value >> 16u), static_cast<std::uint8_t>(value >> 24u)};
        stream_.write(reinterpret_cast<const char *>(bytes), 4);
    }
    std::ofstream stream_;
    std::size_t written_{};
};

} // namespace

struct AudioSink::Impl {
    std::mutex lock;
    std::vector<std::int32_t> ring = std::vector<std::int32_t>(kRingFrames * kChannels, 0);
    double limiter_gain{1.0};
    std::uint64_t read_position{};   // frames handed to the device
    std::uint64_t write_end{};       // frames any producer has written up to
    bool started{};
    bool closed{};
    bool enabled{true};
    bool trace{};

    WavWriter dump;
    std::vector<std::int16_t> scratch;

    // Statistics over the current one-second reporting window.
    std::uint64_t window_frames{};
    std::uint64_t window_silent{};
    std::uint64_t window_dropped{};
    std::uint64_t window_limited{};   // frames the limiter turned down
    std::uint64_t window_over{};      // frames that were past full scale before it
    std::int32_t window_peak{};
    double window_energy{};
    std::uint64_t total_frames{};
    std::uint64_t total_silent{};
    std::uint64_t total_dropped{};
    std::uint64_t seconds{};

    float gain{1.0f};
#if defined(PORTABLEKIT_HAS_SDL_AUDIO)
    SDL_AudioStream *stream{};
#endif

    // Drift following (see kMaxDrift): how far ahead the producers are kept
    // (`target`, frames), from the largest device request this window and
    // the last; the ring's fill before each request, smoothed; the speed
    // last given to the device.
    std::size_t target{kPrebufferFrames};
    std::size_t largest_pull{};
    std::size_t previous_largest_pull{};
    std::uint64_t pull_window{};
    double fill_average{-1.0};
    double ratio{1.0};
    // The speed change: frames taken off the ring, not yet passed (stereo,
    // interleaved; pending[0..1] is the frame before the read point), and the
    // read point's fraction between pending frames 1 and 2.
    std::vector<double> pending = std::vector<double>(kChannels, 0.0);
    double phase{};
    std::uint64_t window_snaps{};  // producers snapped forward after running dry

    // A device request of `frames`: grows the target at once to cover it,
    // and lets it shrink again only after ~2 s without such a request.
    void note_pull(std::size_t frames) {
        largest_pull = std::max(largest_pull, frames);
        pull_window += frames;
        if (pull_window >= 2u * kSampleRate) {
            previous_largest_pull = largest_pull;
            largest_pull = 0u;
            pull_window = 0u;
        }
        const std::size_t pull = std::max(largest_pull, previous_largest_pull);
        target = std::clamp<std::size_t>(pull + kPrebufferFrames, kPrebufferFrames, kRingFrames - kPrebufferFrames);
    }

    // The device speed that keeps the ring's fill near the target, from the
    // fill before this request; 1 while no producer is ahead (silence).
    double follow(std::uint64_t fill) {
        if (!drift_follow() || fill == 0u) {
            fill_average = -1.0;
            return 1.0;
        }
        const double now = static_cast<double>(fill);
        fill_average = fill_average < 0.0 ? now : fill_average + kFillSmoothing * (now - fill_average);
        const double error = (fill_average - static_cast<double>(target)) / static_cast<double>(target);
        return 1.0 + std::clamp(error * kDriftGain, -kMaxDrift, kMaxDrift);
    }

    // Takes `count` frames off the front of the ring into `out` (which may be
    // null when nobody is listening), zeroing them so the next lap starts
    // clean. Frames past `write_end` were never written and come out silent.
    void retire(std::size_t count, std::int16_t *out, bool played) {
        const std::uint64_t available = write_end > read_position ? write_end - read_position : 0u;
        const std::uint64_t silent = count > available ? count - available : 0u;
        const auto slot_of = [this](std::uint64_t position) {
            return static_cast<std::size_t>(position % kRingFrames) * kChannels;
        };
        const auto peak_at = [this](std::size_t slot) {
            return std::max(std::abs(static_cast<double>(ring[slot])), std::abs(static_cast<double>(ring[slot + 1u]))) *
                   headroom();
        };
        const double attack = std::exp(-1.0 / kAttackFrames);
        const double release = std::exp(-1.0 / (kReleaseSeconds * static_cast<double>(kSampleRate)));
        for (std::size_t frame = 0; frame < count; ++frame) {
            const std::size_t slot = slot_of(read_position + frame);
            std::int16_t left = 0;
            std::int16_t right = 0;
            if (hard_clip()) {
                left = static_cast<std::int16_t>(std::clamp(ring[slot], -32768, 32767));
                right = static_cast<std::int16_t>(std::clamp(ring[slot + 1u], -32768, 32767));
            } else {
                // The loudest frame from here to kLookahead ahead (frames not
                // written yet read as what is there, usually silence).
                double ahead = 0.0;
                for (std::size_t look = 0; look < kLookahead; ++look)
                    ahead = std::max(ahead, peak_at(slot_of(read_position + frame + look)));
                const double target = ahead > kCeiling ? kCeiling / ahead : 1.0;
                limiter_gain = target < limiter_gain ? target + (limiter_gain - target) * attack
                                                     : target + (limiter_gain - target) * release;
                const double now = peak_at(slot);
                if (now > 32767.0) ++window_over;
                if (limiter_gain < 0.999) ++window_limited;
                left = soft_output(static_cast<double>(ring[slot]) * headroom() * limiter_gain);
                right = soft_output(static_cast<double>(ring[slot + 1u]) * headroom() * limiter_gain);
            }
            ring[slot] = 0;
            ring[slot + 1u] = 0;
            if (out != nullptr) {
                out[frame * kChannels] = left;
                out[frame * kChannels + 1u] = right;
            }
            const std::int32_t magnitude = std::max(std::abs(static_cast<std::int32_t>(left)),
                                                    std::abs(static_cast<std::int32_t>(right)));
            window_peak = std::max(window_peak, magnitude);
            window_energy += static_cast<double>(left) * left + static_cast<double>(right) * right;
        }
        read_position += count;
        window_frames += count;
        window_silent += silent;
        total_frames += count;
        total_silent += silent;
        if (!played) {
            window_dropped += count;
            total_dropped += count;
        }
        if (dump.active() && out != nullptr) dump.write(out, count * kChannels);
        if (window_frames >= kSampleRate) report();
    }

    // `frames` frames for the device at speed `ratio`: the ring read at a
    // fractional step, each output frame a Catmull-Rom cubic through the four
    // nearest ring frames. At speed 1 and fraction 0 a frame comes out as it
    // went in. Ring frames are retired (limiter, dump, statistics) as the read
    // point reaches them.
    void resample(std::size_t frames, std::int16_t *out, double ratio) {
        const std::size_t have = pending.size() / kChannels;
        const auto last = static_cast<std::size_t>(phase + static_cast<double>(frames - 1u) * ratio);
        const std::size_t need = last + 4u;  // the frame before, the pair around the point, the one after
        if (need > have) {
            const std::size_t more = need - have;
            scratch.resize(more * kChannels);
            retire(more, scratch.data(), true);
            for (std::size_t i = 0; i < more * kChannels; ++i) pending.push_back(static_cast<double>(scratch[i]));
        }
        for (std::size_t frame = 0; frame < frames; ++frame) {
            const double position = phase + static_cast<double>(frame) * ratio;
            const auto whole = static_cast<std::size_t>(position);
            const double t = position - static_cast<double>(whole);
            const std::size_t base = (whole + 1u) * kChannels;  // pending frame 1 is the read point at 0
            for (std::size_t side = 0; side < kChannels; ++side) {
                const double y0 = pending[base - kChannels + side];
                const double y1 = pending[base + side];
                const double y2 = pending[base + kChannels + side];
                const double y3 = pending[base + 2u * kChannels + side];
                const double value =
                    y1 + 0.5 * t * (y2 - y0 + t * (2.0 * y0 - 5.0 * y1 + 4.0 * y2 - y3 + t * (3.0 * (y1 - y2) + y3 - y0)));
                out[frame * kChannels + side] =
                    static_cast<std::int16_t>(std::clamp(std::lround(value), -32768L, 32767L));
            }
        }
        phase += static_cast<double>(frames) * ratio;
        const auto advance = static_cast<std::size_t>(phase);
        phase -= static_cast<double>(advance);
        pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(advance * kChannels));
    }

    void report() {
        const double rms = std::sqrt(window_energy / static_cast<double>(window_frames * kChannels));
        ++seconds;
        if (dump.active()) dump.flush();
        if (trace) {
            std::printf("[audio] %llus frames=%llu peak=%d rms=%.1f silent=%llu dropped=%llu over=%llu limited=%llu "
                    "snaps=%llu ahead=%.0f target=%zu speed=%.4f\n",
                        static_cast<unsigned long long>(seconds),
                        static_cast<unsigned long long>(window_frames), window_peak, rms,
                        static_cast<unsigned long long>(window_silent),
                        static_cast<unsigned long long>(window_dropped),
                        static_cast<unsigned long long>(window_over),
                        static_cast<unsigned long long>(window_limited),
                        static_cast<unsigned long long>(window_snaps), fill_average, target, ratio);
            std::fflush(stdout);
        }
        window_frames = 0u;
        window_silent = 0u;
        window_dropped = 0u;
        window_over = 0u;
        window_limited = 0u;
        window_snaps = 0u;
        window_peak = 0;
        window_energy = 0.0;
    }
};

namespace {

#if defined(PORTABLEKIT_HAS_SDL_AUDIO)
void SDLCALL feed_device(void *user, SDL_AudioStream *stream, int additional, int) {
    if (additional <= 0) return;
    auto *impl = static_cast<AudioSink::Impl *>(user);
    const std::size_t frames = static_cast<std::size_t>(additional) / (kChannels * 2u);
    if (frames == 0u) return;
    std::lock_guard<std::mutex> guard(impl->lock);
    impl->note_pull(frames);
    const std::uint64_t fill = impl->write_end > impl->read_position ? impl->write_end - impl->read_position : 0u;
    const double ratio = impl->follow(fill);
    impl->ratio = ratio;
    static std::vector<std::int16_t> output;
    output.resize(frames * kChannels);
    if (drift_follow()) impl->resample(frames, output.data(), ratio);
    else impl->retire(frames, output.data(), true);
    SDL_PutAudioStreamData(stream, output.data(), static_cast<int>(frames * kChannels * 2u));
}
#endif

} // namespace

AudioSink::AudioSink() : impl_(std::make_unique<Impl>()) {}
AudioSink::~AudioSink() { shutdown(); }

AudioSink &AudioSink::instance() {
    static AudioSink sink;
    return sink;
}

void AudioSink::initialize() {
    Impl &impl = *impl_;
    if (impl.started) return;
    impl.started = true;
    impl.trace = portablekit::env("TRACE_AUDIO") != nullptr;
    impl.enabled = portablekit::env("NO_AUDIO") == nullptr;
    const settings::Settings &player = settings::current();
    impl.gain = player.mute ? 0.0f : static_cast<float>(player.volume) / 100.0f;

    if (const char *path = portablekit::env("AUDIO_DUMP")) {
        if (impl.dump.open(path))
            std::cout << "Audio: writing the mix to " << path << "\n";
        else
            std::cerr << "Audio: cannot write " << path << "\n";
    }

    if (!impl.enabled) {
        std::cout << "Audio: disabled by " << portablekit::env_name("NO_AUDIO") << "\n";
        return;
    }
#if defined(PORTABLEKIT_HAS_SDL_AUDIO)
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        std::cerr << "Audio: SDL_InitSubSystem failed (" << SDL_GetError() << "); running silent\n";
        return;
    }
    SDL_AudioSpec spec{};
    spec.format = SDL_AUDIO_S16LE;
    spec.channels = static_cast<int>(kChannels);
    spec.freq = static_cast<int>(kSampleRate);
    impl.stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, &feed_device, &impl);
    if (impl.stream == nullptr) {
        std::cerr << "Audio: SDL_OpenAudioDeviceStream failed (" << SDL_GetError() << "); running silent\n";
        return;
    }
    SDL_SetAudioStreamGain(impl.stream, impl.gain);
    SDL_ResumeAudioStreamDevice(impl.stream);
    std::cout << "Audio: 44100 Hz stereo playback open\n";
#else
    std::cout << "Audio: built without SDL; running silent\n";
#endif
}

void AudioSink::shutdown() {
    Impl &impl = *impl_;
    if (impl.closed) return;
    impl.closed = true;
#if defined(PORTABLEKIT_HAS_SDL_AUDIO)
    if (impl.stream != nullptr) {
        SDL_DestroyAudioStream(impl.stream);
        impl.stream = nullptr;
    }
#endif
    std::lock_guard<std::mutex> guard(impl.lock);
    if (impl.dump.active()) impl.dump.close();
    if (impl.trace) {
        std::printf("[audio] total frames=%llu silent=%llu dropped=%llu\n",
                    static_cast<unsigned long long>(impl.total_frames),
                    static_cast<unsigned long long>(impl.total_silent),
                    static_cast<unsigned long long>(impl.total_dropped));
        std::fflush(stdout);
    }
}

void AudioSink::set_volume(float gain) {
    Impl &impl = *impl_;
    impl.gain = std::clamp(gain, 0.0f, 1.0f);
#if defined(PORTABLEKIT_HAS_SDL_AUDIO)
    if (impl.stream != nullptr) {
        SDL_SetAudioStreamGain(impl.stream, impl.gain);
        std::cout << "Audio: output gain " << SDL_GetAudioStreamGain(impl.stream) << "\n";
    }
#endif
}

bool AudioSink::has_device() const {
#if defined(PORTABLEKIT_HAS_SDL_AUDIO)
    return impl_->stream != nullptr;
#else
    return false;
#endif
}

void AudioSink::set_paused(bool paused) {
#if defined(PORTABLEKIT_HAS_SDL_AUDIO)
    Impl &impl = *impl_;
    if (impl.stream == nullptr) return;
    if (paused) SDL_PauseAudioStreamDevice(impl.stream);
    else SDL_ResumeAudioStreamDevice(impl.stream);
#else
    (void)paused;
#endif
}

namespace {
template <typename Sample>
void mix_into(AudioSink::Impl &impl, std::uint64_t &cursor, const Sample *frames, std::size_t count,
              std::uint32_t left_volume, std::uint32_t right_volume);
} // namespace

void AudioSink::mix(std::uint64_t &cursor, const std::int16_t *frames, std::size_t count,
                    std::uint32_t left_volume, std::uint32_t right_volume) {
    mix_into(*impl_, cursor, frames, count, left_volume, right_volume);
}

void AudioSink::mix_precise(std::uint64_t &cursor, const std::int32_t *frames, std::size_t count,
                            std::uint32_t left_volume, std::uint32_t right_volume) {
    mix_into(*impl_, cursor, frames, count, left_volume, right_volume);
}

namespace {
template <typename Sample>
void mix_into(AudioSink::Impl &impl, std::uint64_t &cursor, const Sample *frames, std::size_t count,
              std::uint32_t left_volume, std::uint32_t right_volume) {
    if (count == 0u) return;
    std::lock_guard<std::mutex> guard(impl.lock);

    // A buffer larger than the whole ring would overwrite its own start; only
    // its tail can survive, so drop the head rather than corrupt the lap.
    if (count > kRingFrames) {
        const std::size_t skipped = count - kRingFrames;
        frames += skipped * kChannels;
        cursor += skipped;
        count = kRingFrames;
    }

    // A cursor behind the device belongs to a producer that stalled; restart it
    // at the write target rather than writing frames that already played.
    // Only once it is really behind (2026-11-30): snapping a producer that
    // was merely close left a gap of silence, a pop, of its own.
    if (cursor < impl.read_position) {
        cursor = impl.read_position + impl.target;
        ++impl.window_snaps;
    }

    // The ring cannot hold what a runaway producer wants to write. Retire the
    // oldest frames unplayed to make room: the device misses them, but the
    // stream stays continuous and the dump stays complete.
    const std::uint64_t end = cursor + count;
    if (end > impl.read_position + kRingFrames) {
        const auto excess = static_cast<std::size_t>(end - (impl.read_position + kRingFrames));
        impl.scratch.resize(excess * kChannels);
        impl.retire(excess, impl.scratch.data(), false);
    }

    const std::int64_t left_gain = static_cast<std::int64_t>(std::min<std::uint32_t>(left_volume, 0x8000u));
    const std::int64_t right_gain = static_cast<std::int64_t>(std::min<std::uint32_t>(right_volume, 0x8000u));
    const bool clip = hard_clip();
    for (std::size_t frame = 0; frame < count; ++frame) {
        const std::size_t slot = static_cast<std::size_t>((cursor + frame) % kRingFrames) * kChannels;
        const auto left = static_cast<std::int32_t>((static_cast<std::int64_t>(frames[frame * kChannels]) * left_gain) >> 15);
        const auto right = static_cast<std::int32_t>((static_cast<std::int64_t>(frames[frame * kChannels + 1u]) * right_gain) >> 15);
        std::int32_t &out_left = impl.ring[slot];
        std::int32_t &out_right = impl.ring[slot + 1u];
        out_left = clip ? std::clamp(out_left + left, -32768, 32767) : out_left + left;
        out_right = clip ? std::clamp(out_right + right, -32768, 32767) : out_right + right;
    }
    cursor += count;
    impl.write_end = std::max(impl.write_end, cursor);

    // Without a device nothing drains the ring, so keep it moving here.
#if defined(PORTABLEKIT_HAS_SDL_AUDIO)
    const bool draining = impl.stream != nullptr;
#else
    const bool draining = false;
#endif
    if (!draining && impl.write_end > impl.read_position + kPrebufferFrames) {
        const auto ready = static_cast<std::size_t>(impl.write_end - impl.read_position - kPrebufferFrames);
        impl.scratch.resize(ready * kChannels);
        impl.retire(ready, impl.scratch.data(), true);
    }
}
} // namespace

} // namespace portablekit::audio
