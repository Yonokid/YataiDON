#include "loudness.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <ebur128.h>
#include <fstream>
#include <functional>
#include <iomanip>
#include <list>
#include <locale>
#include <mutex>
#include <numbers>
#include <random>
#include <sndfile.h>
#include <spdlog/spdlog.h>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../../platform/platform.h"

#ifdef SUPPORT_FUMEN
#include "../optional/nub.h"
#include "../optional/nus3bank.h"
#endif

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <pthread.h>
#endif

namespace song_loudness {

    float fallback_gain() {
        static const float multiplier = static_cast<float>(std::pow(10.0, fallback_gain_db / 20.0));
        return multiplier;
    }

    float skin_gain() {
        // Short skin cues cannot all provide meaningful integrated loudness measurements.
        static const float multiplier = static_cast<float>(std::pow(10.0, skin_gain_db / 20.0));
        return multiplier;
    }

    bool mixed_by_ffmpeg([[maybe_unused]] int channels, [[maybe_unused]] int format) {
#ifndef YATAIDON_HAS_FFMPEG
        return false;
#else
        if (channels <= 2 || channels > 8) {
            return false;
        }
        const int type = format & SF_FORMAT_TYPEMASK;
        const int samples = format & SF_FORMAT_SUBMASK;
        bool pcm = samples == SF_FORMAT_PCM_16;
#ifndef __ANDROID__
        pcm = pcm || samples == SF_FORMAT_PCM_24;
#endif
        return type == SF_FORMAT_OGG || type == SF_FORMAT_FLAC ||
               ((type == SF_FORMAT_WAV || type == SF_FORMAT_WAVEX) && pcm);
#endif
    }

    static bool valid(const Measurement& measurement) {
        return std::isfinite(measurement.integrated_lufs) && std::isfinite(measurement.true_peak_dbtp) &&
               measurement.integrated_lufs >= -70.0 && measurement.integrated_lufs <= 24.0 &&
               measurement.true_peak_dbtp >= -120.0 && measurement.true_peak_dbtp <= 24.0;
    }

    float gain(const Measurement& measurement) {
        if (!valid(measurement)) {
            return fallback_gain();
        }

        const double db =
            std::min(target_lufs - measurement.integrated_lufs, peak_ceiling_dbtp - measurement.true_peak_dbtp);

        return static_cast<float>(std::pow(10.0, db / 20.0));
    }

    namespace {
        struct Fingerprint {
            uintmax_t size;
            std::int64_t modified;
            bool operator==(const Fingerprint&) const = default;
        };

        Fingerprint fingerprint(const std::filesystem::path& path) {
            const auto modified = std::chrono::duration_cast<std::chrono::duration<std::int64_t, std::nano>>(
                std::filesystem::last_write_time(path).time_since_epoch());

            return {std::filesystem::file_size(path), modified.count()};
        }

        std::string path_key(const std::filesystem::path& path) {
            const auto utf8 = std::filesystem::absolute(path).lexically_normal().generic_u8string();
            return std::string(utf8.begin(), utf8.end());
        }

        std::string cache_name(const std::string& key) {
            uint64_t hash = 14695981039346656037ULL;

            for (unsigned char byte : key) {
                hash = (hash ^ byte) * 1099511628211ULL;
            }

            std::ostringstream name;
            name << std::hex << hash << ".loudness";
            return name.str();
        }

        // Finds the same true peak as libebur128, with the same filter, but leaves out stretches that are too quiet to
        // hold a new maximum. libebur128 filters everything, which took most of the time of a measurement.
        class TruePeak {
            static constexpr int TAPS = 49;
            static constexpr size_t BLOCK = 16;
            int delay = 0;
            std::vector<std::vector<double>> phases;
            double bound = 0.0;
            std::vector<float> history[2];

        public:
            double peak = 0.0;

            explicit TruePeak(int rate) {
                const int factor = rate < 96000 ? 4 : rate < 192000 ? 2 : 1;
                if (factor == 1) {
                    return;
                }
                delay = (TAPS + factor - 1) / factor;
                phases.assign(factor, std::vector<double>(delay, 0.0));
                for (int tap = 0; tap < TAPS; ++tap) {
                    const double x = (tap - (TAPS - 1) / 2.0) * std::numbers::pi / factor;
                    const double sinc = std::fabs(x) > 1e-6 ? std::sin(x) / x : 1.0;
                    const double value = sinc * 0.5 * (1.0 - std::cos(2.0 * std::numbers::pi * tap / (TAPS - 1)));
                    if (std::fabs(value) > 1e-6) {
                        phases[tap % factor][delay - 1 - tap / factor] = value;
                    }
                }
                for (const auto& phase : phases) {
                    double sum = 0.0;
                    for (double value : phase) {
                        sum += std::fabs(value);
                    }
                    bound = std::max(bound, sum);
                }
                for (auto& channel : history) {
                    channel.assign(delay - 1, 0.0f);
                }
            }

            void add(const std::vector<float>& stereo) {
                if (phases.empty()) {
                    return;
                }
                const size_t frames = stereo.size() / 2;
                const size_t before = delay - 1;
                for (size_t side = 0; side < 2; ++side) {
                    auto& input = history[side];
                    input.resize(before + frames);
                    for (size_t frame = 0; frame < frames; ++frame) {
                        input[before + frame] = stereo[frame * 2 + side];
                    }
                    for (size_t start = 0; start < frames; start += BLOCK) {
                        const size_t end = std::min(start + BLOCK, frames);
                        float loudest = 0.0f;
                        for (size_t i = start; i < end + before; ++i) {
                            loudest = std::max(loudest, std::fabs(input[i]));
                        }
                        if (loudest * bound > peak) {
                            filter(&input[start], end - start);
                        }
                    }
                    std::copy(input.end() - before, input.end(), input.begin());
                }
            }

        private:
            void filter(const float* input, size_t count) {
                for (size_t i = 0; i < count; ++i) {
                    for (const auto& phase : phases) {
                        double sum = 0.0;
                        for (int tap = delay - 1; tap >= 0; --tap) {
                            sum += input[i + tap] * phase[tap];
                        }
                        peak = std::max(peak, static_cast<double>(std::fabs(static_cast<float>(sum))));
                    }
                }
            }
        };

        struct Meter {
            ebur128_state* state;
            TruePeak true_peak;
            std::vector<float> stereo;

            explicit Meter(int rate)
                : state(ebur128_init(2, rate, EBUR128_MODE_I | EBUR128_MODE_SAMPLE_PEAK)), true_peak(rate) {}

            ~Meter() {
                if (state) {
                    ebur128_destroy(&state);
                }
            }

            bool add(const float* samples, size_t frames, int channels) {
                if (!state || channels <= 0) {
                    return false;
                }
                stereo.resize(frames * 2);

                for (size_t frame = 0; frame < frames; ++frame) {
                    // Match the mixer's centered mono pan, including its attenuation.
                    stereo[frame * 2] = samples[frame * channels] * (channels == 1 ? 0.5f : 1.0f);
                    stereo[frame * 2 + 1] = channels == 1 ? stereo[frame * 2] : samples[frame * channels + 1];
                    if (!std::isfinite(stereo[frame * 2]) || !std::isfinite(stereo[frame * 2 + 1])) {
                        return false;
                    }
                }

                true_peak.add(stereo);
                return ebur128_add_frames_float(state, stereo.data(), frames) == EBUR128_SUCCESS;
            }

            std::optional<Measurement> finish() {
                if (!state) {
                    return std::nullopt;
                }
                double integrated;
                double peak = true_peak.peak;

                if (ebur128_loudness_global(state, &integrated) != EBUR128_SUCCESS || !std::isfinite(integrated)) {
                    return std::nullopt;
                }

                for (unsigned int channel = 0; channel < 2; ++channel) {
                    double value;
                    if (ebur128_sample_peak(state, channel, &value) != EBUR128_SUCCESS) {
                        return std::nullopt;
                    }
                    peak = std::max(peak, value);
                }

                if (peak <= 0.0 || !std::isfinite(peak)) {
                    return std::nullopt;
                }
                return Measurement{integrated, 20.0 * std::log10(peak)};
            }
        };

        void wait_while_held(const std::atomic<bool>& stopping) {
            while (!stopping && platform_hold_background_work()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }

        std::optional<Measurement> measure(const std::filesystem::path& path, const std::atomic<bool>& stopping,
                                           const std::function<void()>& between) {
#ifdef SUPPORT_FUMEN
            if (path.extension() == ".nus3bank" || path.extension() == ".nub") {
                gen4::DecodedAudio decoded;
                const bool ok =
                    path.extension() == ".nub" ? gen3::decode_nub(path, decoded) : gen4::decode_nus3bank(path, decoded);
                if (!ok || decoded.channels <= 0 || decoded.sample_rate <= 0) {
                    return std::nullopt;
                }
                Meter meter(decoded.sample_rate);
                const size_t frames = decoded.samples.size() / decoded.channels;

                for (size_t offset = 0; offset < frames; offset += 4096) {
                    if (stopping || !meter.add(decoded.samples.data() + offset * decoded.channels,
                                               std::min(size_t{4096}, frames - offset), decoded.channels)) {
                        return std::nullopt;
                    }
                }

                return meter.finish();
            }
#endif

            SF_INFO info{};
#ifdef _WIN32
            SNDFILE* raw = sf_wchar_open(path.c_str(), SFM_READ, &info);
#else
            SNDFILE* raw = sf_open(path.c_str(), SFM_READ, &info);
#endif
            std::unique_ptr<SNDFILE, decltype(&sf_close)> file(raw, sf_close);

            if (!file) {
                return std::nullopt;
            }

            if (info.channels <= 0 || info.samplerate <= 0 || info.frames <= 0) {
                return std::nullopt;
            }
            if (mixed_by_ffmpeg(info.channels, info.format)) {
                return std::nullopt;
            }
            Meter meter(info.samplerate);
            std::vector<float> samples(4096 * info.channels);
            sf_count_t total = 0;

            while (!stopping) {
                const auto frames = sf_readf_float(file.get(), samples.data(), 4096);
                if (frames == 0) {
                    break;
                }
                if (!meter.add(samples.data(), frames, info.channels)) {
                    return std::nullopt;
                }
                total += frames;
                between();
                wait_while_held(stopping);
            }

            if (stopping || total != info.frames || sf_error(file.get()) != SF_ERR_NO_ERROR) {
                return std::nullopt;
            }
            return meter.finish();
        }
    } // namespace

    struct Scanner::Impl {
        struct Entry {
            Fingerprint source;
            std::optional<Measurement> measurement;
            bool complete = false;
            bool active = false;
            std::optional<std::list<std::string>::iterator> queued;
        };

        std::filesystem::path directory;
        const std::string temporary_suffix = "." + std::to_string(std::random_device{}()) + ".tmp";
        std::mutex mutex;
        std::condition_variable wake;
        std::atomic<bool> stopping{false};
        std::list<std::string> jobs;
        std::unordered_map<std::string, Entry> entries;
        std::thread worker;

        explicit Impl(const std::filesystem::path& cache_directory)
            : directory(std::filesystem::absolute(cache_directory)) {
            worker = std::thread([this] { run(); });
        }

        ~Impl() {
            {
                std::scoped_lock lock(mutex);
                stopping = true;
            }
            wake.notify_all();
            if (worker.joinable()) {
                worker.join();
            }
        }

        std::optional<Measurement> load(const std::string& key, const Fingerprint& source) {
            std::ifstream input(directory / cache_name(key));
            input.imbue(std::locale::classic());
            std::string version, stored_key;
            Fingerprint stored{};
            Measurement measured{};

            if (!(input >> version >> std::quoted(stored_key) >> stored.size >> stored.modified >>
                  measured.integrated_lufs >> measured.true_peak_dbtp) ||
                version != "YATAIDON_LOUDNESS_V1" || stored_key != key || stored != source || !valid(measured)) {
                return std::nullopt;
            }

            return measured;
        }

        void save(const std::string& key, const Fingerprint& source, const Measurement& measured) {
            std::filesystem::create_directories(directory);
            const auto path = directory / cache_name(key);
            auto temporary = path;
            temporary += temporary_suffix;
            {
                std::ofstream output(temporary, std::ios::trunc);
                output.imbue(std::locale::classic());

                output << "YATAIDON_LOUDNESS_V1\n"
                       << std::quoted(key) << '\n'
                       << source.size << ' ' << source.modified << '\n'
                       << std::setprecision(17) << measured.integrated_lufs << ' ' << measured.true_peak_dbtp << '\n';

                output.close();
                if (!output) {
                    throw std::runtime_error("Cannot write loudness cache");
                }
            }

#ifdef _WIN32
            if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                throw std::runtime_error("Cannot replace loudness cache");
            }
#else
            std::filesystem::rename(temporary, path);
#endif
        }

        float request(const std::filesystem::path& path, bool priority) {
            if (path.empty()) {
                return fallback_gain();
            }

            try {
                const auto key = path_key(path);
                const auto source = fingerprint(path);
                std::unique_lock guard(mutex);
                auto [position, inserted] = entries.try_emplace(key, Entry{source, {}, false, false, {}});
                auto& entry = position->second;

                if (inserted || entry.source != source) {
                    if (entry.queued) {
                        jobs.erase(*entry.queued);
                    }
                    entry = Entry{source, load(key, source), false, false, {}};
                    entry.complete = entry.measurement.has_value();
                }

                if (!entry.complete && !entry.active) {
                    if (!entry.queued) {
                        jobs.push_back(key);
                        entry.queued = std::prev(jobs.end());
                    }

                    if (priority) {
                        jobs.splice(jobs.begin(), jobs, *entry.queued);
                    }
                    wake.notify_one();
                }

                return entry.measurement ? song_loudness::gain(*entry.measurement) : fallback_gain();
            } catch (const std::exception& error) {
                spdlog::debug("Cannot queue loudness analysis for {}: {}", path.string(), error.what());
                return fallback_gain();
            }
        }

        void look_up(const std::filesystem::path& path) {
            try {
                const auto key = path_key(path);
                const auto source = fingerprint(path);
                {
                    std::scoped_lock guard(mutex);
                    if (entries.contains(key)) {
                        return;
                    }
                }
                // Without the lock: request() must not wait for the storage behind this.
                const auto measurement = load(key, source);
                std::scoped_lock guard(mutex);
                entries.try_emplace(key, Entry{source, measurement, measurement.has_value(), false, {}});
            } catch (const std::exception& error) {
                spdlog::debug("Cannot look up the loudness of {}: {}", path.string(), error.what());
            }
        }

        struct Unsaved {
            std::string key;
            Fingerprint source;
            Measurement measured;
        };

        void run() {
#ifdef _WIN32
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#elif defined(__linux__)
            setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);
#elif defined(__APPLE__)
            pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
#endif
            platform_background_thread();
            std::deque<Unsaved> unsaved;
            const auto save_one = [&] {
                if (unsaved.empty() || platform_hold_background_writes()) {
                    return;
                }
                const Unsaved done = std::move(unsaved.front());
                unsaved.pop_front();
                try {
                    save(done.key, done.source, done.measured);
                } catch (const std::exception& error) {
                    spdlog::warn("Cannot save loudness cache for {}: {}", done.key, error.what());
                }
            };
            while (!stopping) {
                save_one();

                std::string key;
                Fingerprint source{};
                wait_while_held(stopping);
                {
                    std::unique_lock lock(mutex);
                    const auto due = [this] { return stopping || !jobs.empty(); };
                    if (unsaved.empty()) {
                        wake.wait(lock, due);
                    } else if (!wake.wait_for(lock, std::chrono::seconds(3), due)) {
                        continue;
                    }
                    if (stopping) {
                        return;
                    }
                    key = jobs.front();
                    jobs.pop_front();
                    auto& entry = entries.at(key);
                    entry.queued.reset();
                    entry.active = true;
                    source = entry.source;
                }

                std::optional<Measurement> measured;

                try {
                    const auto path = std::filesystem::path(std::u8string(key.begin(), key.end()));
                    measured = measure(path, stopping, save_one);
                    if (stopping) {
                        return;
                    }

                    if (fingerprint(path) != source) {
                        request(path, true);
                        continue;
                    }

                    if (measured) {
                        unsaved.push_back({key, source, *measured});
                        spdlog::debug("Song loudness {}: {:.1f} LUFS, {:.1f} dBTP", key, measured->integrated_lufs,
                                      measured->true_peak_dbtp);
                    } else {
                        spdlog::debug("No loudness measurement for {} (silent, too short, or unsupported audio)", key);
                    }
                } catch (const std::exception& error) {
                    spdlog::warn("Loudness analysis failed for {}: {}", key, error.what());
                }

                std::scoped_lock guard(mutex);
                auto& entry = entries.at(key);

                if (entry.source == source) {
                    entry.measurement = measured;
                    entry.complete = true;
                    entry.active = false;
                }
            }
        }
    };

    Scanner::Scanner(const std::filesystem::path& cache_directory) : impl(std::make_unique<Impl>(cache_directory)) {}
    Scanner::~Scanner() = default;

    void Scanner::enqueue(const std::filesystem::path& path, bool priority) {
        impl->request(path, priority);
    }

    float Scanner::gain_for(const std::filesystem::path& path) {
        return impl->request(path, true);
    }

    void Scanner::look_up(const std::filesystem::path& path) {
        impl->look_up(path);
    }
} // namespace song_loudness
