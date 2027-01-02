#include "audio.h"

#include "../../platform/platform_ios.h"
#include "../../platform/platform_windows.h"
#include "../asset_cache.h"
#include "../atomic_ref_compat.h"
#include "../profiler.h"
#include "../run_async.h"
#include "loudness.h"
#include "spdlog/spdlog.h"
#ifdef SUPPORT_FUMEN
#include "../optional/nub.h"
#include "../optional/nus3bank.h"
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <unordered_set>

#include "../file/filesystem.h"

#ifdef SUPPORT_FUMEN
static bool is_bank_file(const fs::path& p) {
    auto ext = p.extension();
    return ext == ".nus3bank" || ext == ".nub";
}
static bool decode_bank(const fs::path& p, gen4::DecodedAudio& out) {
    return p.extension() == ".nub" ? gen3::decode_nub(p, out) : gen4::decode_nus3bank(p, out);
}
#endif
#ifdef YATAIDON_HAS_FFMPEG // FFmpeg decodes what libsndfile cannot
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
}

// Decode any audio file to float32 interleaved via FFmpeg.
// Returns false on failure; on success fills frames/sample_rate/channels/data (caller frees).
static bool ffmpeg_decode_float(const fs::path& file, float** out_data, sf_count_t* out_frames, unsigned int* out_rate,
                                unsigned int* out_channels, unsigned int requested_rate = 0,
                                const std::atomic<bool>* cancelled = nullptr) {
    const std::u8string utf8 = file.u8string();
    const std::string path = "file:" + std::string(utf8.begin(), utf8.end());
    AVFormatContext* fmt = nullptr;
    if (cancelled) {
        fmt = avformat_alloc_context();
        if (!fmt) {
            return false;
        }
        fmt->interrupt_callback.callback = [](void* flag) -> int {
            return static_cast<const std::atomic<bool>*>(flag)->load(std::memory_order_relaxed) ? 1 : 0;
        };
        fmt->interrupt_callback.opaque = const_cast<std::atomic<bool>*>(cancelled);
    }
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) {
        return false;
    }
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return false;
    }
    int audio_idx = -1;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            audio_idx = static_cast<int>(i);
            break;
        }
    }
    if (audio_idx < 0) {
        avformat_close_input(&fmt);
        return false;
    }

    auto* par = fmt->streams[audio_idx]->codecpar;
    const AVCodec* codec = avcodec_find_decoder(par->codec_id);
    if (!codec) {
        avformat_close_input(&fmt);
        return false;
    }
    AVCodecContext* dec = avcodec_alloc_context3(codec);
    if (avcodec_parameters_to_context(dec, par) < 0) {
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        return false;
    }
    if (avcodec_open2(dec, codec, nullptr) < 0) {
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        return false;
    }

    SwrContext* swr = nullptr;
    // Keep mono sources mono, like the libsndfile path; the mixer pans them.
    AVChannelLayout out_layout = AV_CHANNEL_LAYOUT_STEREO;
    if (dec->ch_layout.nb_channels == 1) {
        out_layout = AV_CHANNEL_LAYOUT_MONO;
    }
    int out_ch = out_layout.nb_channels;
    const int output_rate = requested_rate ? static_cast<int>(requested_rate) : dec->sample_rate;
    AVChannelLayout in_layout{};
    int in_format = AV_SAMPLE_FMT_NONE;
    int in_rate = 0;
    auto set_input = [&](const AVChannelLayout& layout, int format, int rate) {
        in_format = format;
        in_rate = rate;
        return av_channel_layout_copy(&in_layout, &layout) >= 0 &&
               swr_alloc_set_opts2(&swr, &out_layout, AV_SAMPLE_FMT_FLT, output_rate, &in_layout,
                                   static_cast<AVSampleFormat>(format), rate, 0, nullptr) >= 0 &&
               swr_init(swr) >= 0;
    };
    if (!set_input(dec->ch_layout, dec->sample_fmt, dec->sample_rate)) {
        av_channel_layout_uninit(&in_layout);
        swr_free(&swr);
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        return false;
    }

    std::unique_ptr<float[]> pcm;
    size_t used = 0;
    size_t capacity = 0;
    auto room_for = [&](size_t samples) {
        if (used + samples > capacity) {
            size_t wanted = std::max(used + samples, capacity + capacity / 2);
            if (!pcm && fmt->duration > 0) {
                const double seconds = static_cast<double>(fmt->duration) / AV_TIME_BASE + 1.0;
                const double estimate = seconds * output_rate * out_ch;
                if (estimate < (128u << 20) / sizeof(float)) {
                    wanted = std::max(wanted, static_cast<size_t>(estimate));
                }
            }
            std::unique_ptr<float[]> grown(new float[wanted]);
            std::copy_n(pcm.get(), used, grown.get());
            pcm = std::move(grown);
            capacity = wanted;
        }
        return reinterpret_cast<uint8_t*>(pcm.get() + used);
    };
    AVPacket* pkt = av_packet_alloc();
    AVFrame* frm = av_frame_alloc();
    if (!pkt || !frm) {
        av_packet_free(&pkt);
        av_frame_free(&frm);
        av_channel_layout_uninit(&in_layout);
        swr_free(&swr);
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        return false;
    }

    auto flush_resampler = [&] {
        while (swr) {
            uint8_t* output = room_for(static_cast<size_t>(4096) * out_ch);
            int got = swr_convert(swr, &output, 4096, nullptr, 0);
            if (got <= 0) {
                break;
            }
            used += static_cast<size_t>(got) * out_ch;
        }
    };

    auto drain = [&] {
        while (true) {
            int r = avcodec_receive_frame(dec, frm);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) {
                break;
            }
            if (r < 0) {
                break;
            }
            if (frm->format != in_format || frm->sample_rate != in_rate ||
                av_channel_layout_compare(&frm->ch_layout, &in_layout) != 0) {
                flush_resampler();
                if (!set_input(frm->ch_layout, frm->format, frm->sample_rate)) {
                    spdlog::error("ffmpeg_decode_float: no conversion for a part of {}", path);
                    in_rate = 0;
                    av_frame_unref(frm);
                    continue;
                }
            }
            int64_t n = swr_get_out_samples(swr, frm->nb_samples);
            if (n <= 0) {
                av_frame_unref(frm);
                continue;
            }
            uint8_t* op = room_for(static_cast<size_t>(n) * out_ch);
            int got = swr_convert(swr, &op, static_cast<int>(n), const_cast<const uint8_t**>(frm->extended_data),
                                  frm->nb_samples);

            if (got > 0) {
                used += static_cast<size_t>(got) * out_ch;
            } else if (got < 0) {
                spdlog::error("ffmpeg_decode_float: swr_convert failed for {}", path);
            }
            av_frame_unref(frm);
        }
    };

    while ((!cancelled || !cancelled->load(std::memory_order_relaxed)) && av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == audio_idx) {
            if (avcodec_send_packet(dec, pkt) < 0) {
                spdlog::error("ffmpeg_decode_float: avcodec_send_packet failed for {}", path);
            } else {
                drain();
            }
        }
        av_packet_unref(pkt);
    }
    avcodec_send_packet(dec, nullptr);
    drain();
    flush_resampler();

    av_packet_free(&pkt);
    av_frame_free(&frm);
    av_channel_layout_uninit(&in_layout);
    swr_free(&swr);

    if (used == 0 || (cancelled && cancelled->load(std::memory_order_relaxed))) {
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        return false;
    }

    *out_rate = static_cast<unsigned int>(output_rate);
    *out_channels = static_cast<unsigned int>(out_ch);
    *out_frames = static_cast<sf_count_t>(used / out_ch);
    if (used < capacity / 5 * 4) {
        std::unique_ptr<float[]> exact(new float[used]);
        std::copy_n(pcm.get(), used, exact.get());
        pcm = std::move(exact);
    }
    *out_data = pcm.release();

    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return true;
}
#endif // Android/iOS FFmpeg audio fallback

static sf_count_t vf_get_filelen(void* user_data) {
    auto* vf = static_cast<VirtualFile*>(user_data);
    return static_cast<sf_count_t>(vf->data->size());
}

static sf_count_t vf_seek(sf_count_t offset, int whence, void* user_data) {
    auto* vf = static_cast<VirtualFile*>(user_data);
    sf_count_t size = static_cast<sf_count_t>(vf->data->size());

    switch (whence) {
    case SEEK_SET:
        vf->pos = offset;
        break;
    case SEEK_CUR:
        vf->pos += offset;
        break;
    case SEEK_END:
        vf->pos = size + offset;
        break;
    default:
        return -1;
    }

    vf->pos = std::max<sf_count_t>(vf->pos, 0);
    vf->pos = std::min(vf->pos, size);
    return vf->pos;
}

static sf_count_t vf_read(void* ptr, sf_count_t count, void* user_data) {
    auto* vf = static_cast<VirtualFile*>(user_data);
    sf_count_t remaining = static_cast<sf_count_t>(vf->data->size()) - vf->pos;
    sf_count_t to_read = std::min(count, remaining);
    if (to_read <= 0) {
        return 0;
    }
    std::memcpy(ptr, vf->data->data() + vf->pos, static_cast<std::size_t>(to_read));
    vf->pos += to_read;
    return to_read;
}

static sf_count_t vf_write(const void*, sf_count_t, void*) {
    return 0; // read-only
}

static sf_count_t vf_tell(void* user_data) {
    return static_cast<VirtualFile*>(user_data)->pos;
}

static void free_music_stream(music& mus) {
    if (mus.file_handle) {
        sf_close(mus.file_handle);
        mus.file_handle = nullptr;
    }

    if (mus.pcm_data) {
        delete[] mus.pcm_data;
        mus.pcm_data = nullptr;
    }

    if (mus.stream_buffer) {
        delete[] mus.stream_buffer;
        mus.stream_buffer = nullptr;
    }

    if (mus.resampler) {
        src_delete(mus.resampler);
        mus.resampler = nullptr;
    }

    if (mus.resample_buffer) {
        delete[] mus.resample_buffer;
        mus.resample_buffer = nullptr;
    }
}

AudioEngine::AudioEngine() = default;

#if defined(YATAIDON_HAS_RTAUDIO)
struct RtAudioBackend {
    int device_type;
    RtAudio::Api api;
    const char* name;
};

static const RtAudioBackend* find_rtaudio_backend(int device_type) {
    static constexpr RtAudioBackend backends[] = {
        {1, RtAudio::LINUX_ALSA, "ALSA"},       {2, RtAudio::LINUX_PULSE, "PulseAudio"},
        {3, RtAudio::UNIX_JACK, "JACK"},        {4, RtAudio::LINUX_OSS, "OSS"},
        {5, RtAudio::MACOSX_CORE, "CoreAudio"}, {6, RtAudio::WINDOWS_DS, "DirectSound"},
        {7, RtAudio::WINDOWS_WASAPI, "WASAPI"}, {8, RtAudio::WINDOWS_ASIO, "ASIO"},
    };

    const auto backend = std::ranges::find(backends, device_type, &RtAudioBackend::device_type);
    return backend != std::end(backends) ? backend : nullptr;
}
#endif

bool audio_backend_available(int device_type) {
    if (device_type == 0) {
        return true; // SDL
    }
#if defined(YATAIDON_HAS_RTAUDIO)
    if (const auto* backend = find_rtaudio_backend(device_type)) {
        std::vector<RtAudio::Api> apis;
        RtAudio::getCompiledApi(apis);
        return std::ranges::find(apis, backend->api) != apis.end();
    }
#endif
#ifdef _WIN32
    return device_type == 9 || device_type == 10; // PortAudio WDM-KS / MME
#else
    return false;
#endif
}

std::vector<std::string> enumerate_audio_devices(int device_type) {
    std::vector<std::string> names;

#if defined(YATAIDON_HAS_RTAUDIO)
    if (const auto* backend = find_rtaudio_backend(device_type)) {
        try {
            RtAudio rt(backend->api, [](RtAudioErrorType type, const std::string& errorText) {
                if (type == RTAUDIO_WARNING) {
                    spdlog::warn("RtAudio: {}", errorText);
                } else {
                    spdlog::error("RtAudio: {}", errorText);
                }
            });
            for (unsigned int id : rt.getDeviceIds()) {
                RtAudio::DeviceInfo info = rt.getDeviceInfo(id);
                if (info.outputChannels > 0 && !info.name.empty()) {
                    names.push_back(info.name);
                }
            }
        } catch (const std::exception& e) {
            spdlog::warn("Failed to enumerate RtAudio devices: {}", e.what());
        }
        return names;
    }
#endif

#ifdef _WIN32
    switch (device_type) {
    case 9:
        return win32_enumerate_portaudio_devices(paWDMKS);
    case 10:
        return win32_enumerate_portaudio_devices(paMME);
    default:
        break;
    }
#endif

    // Default (SDL3) backend and any unrecognized type: enumerate SDL3 devices.
    bool init_here = false;
    if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) && SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        init_here = true;
    }

    int count = 0;
    SDL_AudioDeviceID* devices = SDL_GetAudioPlaybackDevices(&count);
    if (devices) {
        for (int i = 0; i < count; i++) {
            const char* name = SDL_GetAudioDeviceName(devices[i]);
            if (name && *name) {
                names.emplace_back(name);
            }
        }
        SDL_free(devices);
    }
    if (init_here) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }
    return names;
}

AudioEngine::~AudioEngine() {
    close_audio_device();
}

void AudioEngine::mix(float* out, unsigned int framesPerBuffer, AudioEngine* engine) {
    PROFILE_SCOPE();

    const unsigned long buffer_size = framesPerBuffer * 2;
    std::memset(out, 0, buffer_size * sizeof(float));

    if (!engine) {
        return;
    }

    std::shared_lock<std::shared_mutex> guard(engine->rw_lock);

    auto mix_sound = [&](const sound& sample, SoundPlayback& snd, int channel) {
        yd::atomic_ref<bool> aref_playing(snd.is_playing);
        yd::atomic_ref<unsigned int> aref_frame(snd.current_frame);
        yd::atomic_ref<bool> aref_restart(snd.restart);

        if (!aref_playing.load(std::memory_order_acquire)) {
            return;
        }

        // play_sound does not wait for the mixer: the position stored at the end of a round would undo a reset
        // made during it, so the request is kept in `restart` until the next round.
        if (aref_restart.load()) {
            aref_restart.store(false);
            aref_frame.store(0, std::memory_order_relaxed);
            yd::atomic_ref<float>(snd.frame_frac).store(0.0f, std::memory_order_relaxed);
        }

        const float volume = yd::atomic_ref<float>(snd.volume).load(std::memory_order_relaxed) *
                             yd::atomic_ref<float>(snd.playback_gain).load(std::memory_order_relaxed) *
                             sample.normalization_gain;

        const float pan = yd::atomic_ref<float>(snd.pan).load(std::memory_order_relaxed);
        unsigned int frame = aref_frame.load(std::memory_order_relaxed);

        const float pitch = yd::atomic_ref<float>(snd.pitch).load(std::memory_order_relaxed);
        const float* data_ptr = sample.data;
        const unsigned int channels = sample.channels;

        unsigned long frames_to_process = framesPerBuffer;
        unsigned long output_index = 0;
        bool still_playing = true;
        // Track the position as integer frame + fractional remainder. The
        // fraction must survive across mix() calls, otherwise non-integer
        // pitches degrade toward trunc(pitch) as the buffer size shrinks
        // (at buffer_size=1, pitch 0.9 never advances and 1.5 plays at 1.0).
        double frame_f =
            static_cast<double>(frame) + yd::atomic_ref<float>(snd.frame_frac).load(std::memory_order_relaxed);

        while (frames_to_process > 0 && still_playing) {
            unsigned long src_frame = static_cast<unsigned long>(frame_f);
            if (src_frame >= sample.frame_count) {
                if (yd::atomic_ref<bool>(snd.loop).load(std::memory_order_relaxed) &&
                    sample.loop_start_frame < sample.frame_count) {
                    frame_f = sample.loop_start_frame;
                    continue;
                }

                still_playing = false;
                break;
            }

            unsigned long src_index = src_frame * channels;
            unsigned long dst_index = output_index * 2;
            float left, right;

            if (channel >= 0) {
                // Preserve both source channels when folding a stereo effect
                // into its player's channel; do not drop half of the recording.
                const float mono =
                    channels == 1 ? data_ptr[src_index] : 0.5f * (data_ptr[src_index] + data_ptr[src_index + 1]);
                left = channel == 0 ? mono : 0.0f;
                right = channel == 1 ? mono : 0.0f;
            } else if (channels == 1) {
                float sample = data_ptr[src_index];
                left = sample * (1.0f - pan);
                right = sample * pan;
            } else {
                left = data_ptr[src_index];
                right = data_ptr[src_index + 1];
                if (pan < 0.5f) {
                    right *= (pan * 2.0f);
                } else if (pan > 0.5f) {
                    left *= ((1.0f - pan) * 2.0f);
                }
            }

            out[dst_index] += left * volume;
            out[dst_index + 1] += right * volume;

            frame_f += pitch;
            output_index++;
            frames_to_process--;
        }
        frame = static_cast<unsigned int>(frame_f);

        yd::atomic_ref<float>(snd.frame_frac).store(frame_f - frame, std::memory_order_relaxed);
        aref_frame.store(frame, std::memory_order_relaxed);
        if (!still_playing) {
            aref_playing.store(false);
            if (aref_restart.load()) {
                // played again while its last frames were mixed (play_sound sets the two in the other order, both
                // sequentially consistent, so one of the sides sees it)
                aref_playing.store(true);
            }
        }
    };
    for (auto& [name, sample] : engine->sounds) {
        mix_sound(sample, sample, -1);
        mix_sound(sample, sample.player_playback[0], 0);
        mix_sound(sample, sample.player_playback[1], 1);
    }

    for (auto& [name, mus] : engine->music_streams) {
        yd::atomic_ref<bool> aref_playing(mus.is_playing);

        if (!aref_playing.load(std::memory_order_acquire)) {
            continue;
        }

        yd::atomic_ref<unsigned long long> aref_frame(mus.current_frame);
        const float volume = yd::atomic_ref<float>(mus.volume).load(std::memory_order_relaxed) * mus.normalization_gain;
        const float pan = yd::atomic_ref<float>(mus.pan).load(std::memory_order_relaxed);
        const float pitch = yd::atomic_ref<float>(mus.pitch).load(std::memory_order_relaxed);
        const bool pitched = pitch != 1.0f && mus.file_handle;

        unsigned long frames_to_process = framesPerBuffer;
        unsigned long output_index = 0;

        if (!pitched && mus.frame_frac > 0.0f) {
            const unsigned int step = mus.frame_frac >= 0.5f ? 1 : 0;
            mus.frame_frac = 0.0f;
            mus.buffer_position += step;
            aref_frame.fetch_add(step, std::memory_order_relaxed);
        }

        while (frames_to_process > 0 && aref_playing.load(std::memory_order_relaxed)) {
            // Between two frames both are needed: the buffer's last one is then kept, ahead of what is read next.
            if (mus.buffer_position + (pitched ? 1 : 0) >= mus.frames_in_buffer) {
                const unsigned int kept = mus.buffer_position < mus.frames_in_buffer ? 1 : 0;
                const unsigned int next_position = mus.buffer_position + kept - mus.frames_in_buffer;

                if (mus.file_handle) {
                    const size_t kept_samples = static_cast<size_t>(kept) * mus.file_info.channels;
                    float* const read_buffer = mus.stream_buffer + kept_samples;
                    const sf_count_t read_size = mus.buffer_size - kept;
                    if (kept > 0) {
                        float* const buffer = mus.resampler ? mus.resample_buffer : mus.stream_buffer;
                        std::memmove(buffer, buffer + static_cast<size_t>(mus.buffer_position) * mus.file_info.channels,
                                     kept_samples * sizeof(float));
                    }
                    sf_count_t frames_read = sf_readf_float(mus.file_handle, read_buffer, read_size);

                    if (frames_read == 0) {
                        if (mus.loop) {
                            sf_seek(mus.file_handle, 0, SEEK_SET);
                            frames_read = sf_readf_float(mus.file_handle, read_buffer, read_size);
                            if (mus.resampler) {
                                src_reset(mus.resampler);
                            }
                            if (frames_read == 0) {
                                // Empty/broken stream even after seeking to the start -- stop
                                // instead of spinning the driver thread forever.
                                aref_playing.store(false, std::memory_order_release);
                                break;
                            }
                        } else {
                            aref_playing.store(false, std::memory_order_release);
                            break;
                        }
                    }

                    if (mus.resampler && frames_read > 0) {
                        double ratio = engine->target_sample_rate / mus.file_info.samplerate;
                        const unsigned int channels = mus.file_info.channels;
                        const long output_budget = static_cast<long>(frames_read * ratio) + 256 - kept;

                        sf_count_t input_consumed = 0;
                        long output_generated = 0;
                        bool resample_error = false;

                        while (input_consumed < frames_read && output_generated < output_budget) {
                            SRC_DATA src_data;
                            src_data.data_in = read_buffer + input_consumed * channels;
                            src_data.input_frames = frames_read - input_consumed;
                            src_data.data_out = mus.resample_buffer + kept_samples + output_generated * channels;
                            src_data.output_frames = output_budget - output_generated;
                            src_data.src_ratio = ratio;
                            src_data.end_of_input = 0;

                            int error = src_process(mus.resampler, &src_data);
                            if (error) {
                                spdlog::error("Resampling error for music stream {}: {}", name, src_strerror(error));
                                aref_playing.store(false, std::memory_order_release);
                                resample_error = true;
                                break;
                            }

                            input_consumed += src_data.input_frames_used;
                            output_generated += src_data.output_frames_gen;

                            if (src_data.input_frames_used == 0 && src_data.output_frames_gen == 0) {
                                spdlog::error("Resampler stalled for music stream {}", name);
                                aref_playing.store(false, std::memory_order_release);
                                resample_error = true;
                                break;
                            }
                        }

                        if (resample_error) {
                            break;
                        }

                        mus.frames_in_buffer = kept + output_generated;
                    } else {
                        mus.frames_in_buffer = kept + frames_read;
                    }

                    mus.buffer_position = next_position;
                } else if (mus.pcm_data) {
                    unsigned long long frame_pos = aref_frame.load(std::memory_order_relaxed);
                    sf_count_t frames_left = (mus.pcm_total_frames > static_cast<sf_count_t>(frame_pos))
                                                 ? mus.pcm_total_frames - static_cast<sf_count_t>(frame_pos)
                                                 : 0;
                    sf_count_t to_fill = std::min(static_cast<sf_count_t>(mus.buffer_size), frames_left);

                    if (to_fill == 0) {
                        aref_playing.store(false, std::memory_order_release);
                        break;
                    }

                    unsigned int ch = static_cast<unsigned int>(mus.file_info.channels);
                    std::memcpy(mus.stream_buffer, mus.pcm_data + frame_pos * ch,
                                static_cast<size_t>(to_fill) * ch * sizeof(float));
                    mus.frames_in_buffer = static_cast<unsigned int>(to_fill);
                    mus.buffer_position = 0;
                } else {
                    aref_playing.store(false, std::memory_order_release);
                    break;
                }
            }

            const unsigned int channels = mus.file_info.channels;
            const float* source_buffer = mus.resampler ? mus.resample_buffer : mus.stream_buffer;

            if (pitched) {
                const unsigned int second = channels > 1 ? 1 : 0;
                const float left_gain = volume * (channels == 1 ? 1.0f - pan : std::min(1.0f, (1.0f - pan) * 2.0f));
                const float right_gain = volume * (channels == 1 ? pan : std::min(1.0f, pan * 2.0f));
                const unsigned int start = mus.buffer_position;
                unsigned int position = start;
                float frac = mus.frame_frac;
                while (frames_to_process > 0 && position + 1 < mus.frames_in_buffer) {
                    const float* from = source_buffer + static_cast<size_t>(position) * channels;
                    const float* to = from + channels;
                    out[output_index * 2] += (from[0] + (to[0] - from[0]) * frac) * left_gain;
                    out[output_index * 2 + 1] += (from[second] + (to[second] - from[second]) * frac) * right_gain;
                    frac += pitch;
                    const unsigned int whole = static_cast<unsigned int>(frac);
                    frac -= static_cast<float>(whole);
                    position += whole;
                    output_index++;
                    frames_to_process--;
                }
                mus.buffer_position = position;
                mus.frame_frac = frac;
                aref_frame.fetch_add(position - start, std::memory_order_relaxed);
                continue;
            }

            unsigned long frames_available =
                mus.frames_in_buffer > mus.buffer_position ? mus.frames_in_buffer - mus.buffer_position : 0;
            unsigned long frames_to_read =
                (frames_to_process < frames_available) ? frames_to_process : frames_available;

            for (unsigned long i = 0; i < frames_to_read; i++) {
                unsigned long src_index = (mus.buffer_position + i) * channels;
                unsigned long dst_index = (output_index + i) * 2;

                float left, right;

                if (channels == 1) {
                    float sample = source_buffer[src_index];
                    left = sample * (1.0f - pan);
                    right = sample * pan;
                } else {
                    left = source_buffer[src_index];
                    right = source_buffer[src_index + 1];
                    if (pan < 0.5f) {
                        right *= (pan * 2.0f);
                    } else if (pan > 0.5f) {
                        left *= ((1.0f - pan) * 2.0f);
                    }
                }

                out[dst_index] += left * volume;
                out[dst_index + 1] += right * volume;
            }

            mus.buffer_position += frames_to_read;
            aref_frame.fetch_add(frames_to_read, std::memory_order_relaxed);
            output_index += frames_to_read;
            frames_to_process -= frames_to_read;
        }
    }

    guard.unlock();

    const float master_vol = engine->master_volume.load(std::memory_order_relaxed);
    for (unsigned long i = 0; i < buffer_size; i++) {
        out[i] = std::clamp(out[i] * master_vol, -1.0f, 1.0f);
    }
}

void AudioEngine::sdl_audio_callback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                                     int /*total_amount*/) {
    AudioEngine* engine = static_cast<AudioEngine*>(userdata);
    if (!engine || additional_amount <= 0) {
        return;
    }

    const int bytes_per_frame = static_cast<int>(sizeof(float)) * 2; // f32 stereo, matches the spec we opened with
    unsigned int frames = static_cast<unsigned int>(additional_amount) / bytes_per_frame;
    if (frames == 0) {
        return;
    }

    size_t needed_floats = static_cast<size_t>(frames) * 2;
    if (engine->sdl_scratch_buffer.size() < needed_floats) {
        engine->sdl_scratch_buffer.resize(needed_floats);
    }

    mix(engine->sdl_scratch_buffer.data(), frames, engine);

    SDL_PutAudioStreamData(stream, engine->sdl_scratch_buffer.data(), static_cast<int>(needed_floats * sizeof(float)));
}

#if defined(YATAIDON_HAS_RTAUDIO)
int AudioEngine::rt_audio_callback(void* outputBuffer, void* /*inputBuffer*/, unsigned int framesPerBuffer,
                                   double /*streamTime*/, unsigned int /*status*/, void* userData) {
    AudioEngine* engine = static_cast<AudioEngine*>(userData);
    engine->rt_callbacks.fetch_add(1, std::memory_order_relaxed);
    float* out = static_cast<float*>(outputBuffer);
    const unsigned int total_channels = engine->rt_total_channels;
    std::memset(out, 0, static_cast<size_t>(framesPerBuffer) * total_channels * sizeof(float));

    if (total_channels == 2 && engine->channel_offsets.size() == 1 && engine->channel_offsets[0] == 0) {
        mix(out, framesPerBuffer, engine);
        return 0;
    }

    size_t needed_floats = static_cast<size_t>(framesPerBuffer) * 2;
    if (engine->sdl_scratch_buffer.size() < needed_floats) {
        engine->sdl_scratch_buffer.resize(needed_floats);
    }
    mix(engine->sdl_scratch_buffer.data(), framesPerBuffer, engine);

    for (unsigned int f = 0; f < framesPerBuffer; f++) {
        const float l = engine->sdl_scratch_buffer[f * 2];
        const float r = engine->sdl_scratch_buffer[f * 2 + 1];
        for (int offset : engine->channel_offsets) {
            out[f * total_channels + offset] = l;
            out[f * total_channels + offset + 1] = r;
        }
    }
    return 0;
}
#endif

#if defined(YATAIDON_HAS_RTAUDIO)
bool AudioEngine::init_rtaudio_device(RtAudio::Api api, const char* label) {
    rt_audio = new RtAudio(api, [](RtAudioErrorType type, const std::string& errorText) {
        if (type == RTAUDIO_WARNING) {
            spdlog::warn("RtAudio: {}", errorText);
        } else {
            spdlog::error("RtAudio: {}", errorText);
        }
    });

    if (rt_audio->getDeviceCount() == 0) {
        spdlog::error("No audio devices found for RtAudio backend: {}", label);
        delete rt_audio;
        rt_audio = nullptr;
        return false;
    }

    std::erase_if(channel_offsets, [](int off) { return off < 0; });
    std::ranges::sort(channel_offsets);
    channel_offsets.erase(std::ranges::unique(channel_offsets).begin(), channel_offsets.end());
    if (channel_offsets.empty()) {
        channel_offsets.push_back(0);
    }

    int max_offset = 0;
    for (int off : channel_offsets) {
        max_offset = std::max(max_offset, off);
    }
    rt_total_channels = static_cast<unsigned int>(max_offset) + 2;

    RtAudio::StreamParameters params;
    params.deviceId = rt_audio->getDefaultOutputDevice();
    params.nChannels = rt_total_channels;
    params.firstChannel = 0;

    if (!device_name.empty()) {
        bool found = false;
        for (unsigned int id : rt_audio->getDeviceIds()) {
            RtAudio::DeviceInfo info = rt_audio->getDeviceInfo(id);
            if (info.outputChannels > 0 && info.name == device_name) {
                params.deviceId = id;
                found = true;
                break;
            }
        }
        if (!found) {
            spdlog::warn("Requested audio device '{}' not found; using default", device_name);
        }
    }

    unsigned int bufferFrames = static_cast<unsigned int>(buffer_size);

    RtAudio::StreamOptions options;
    options.flags = RTAUDIO_MINIMIZE_LATENCY | RTAUDIO_SCHEDULE_REALTIME;
    options.priority = 99;

    RtAudioErrorType err =
        rt_audio->openStream(&params, nullptr, RTAUDIO_FLOAT32, static_cast<unsigned int>(target_sample_rate),
                             &bufferFrames, &AudioEngine::rt_audio_callback, this, &options);
    if (err != RTAUDIO_NO_ERROR) {
        spdlog::error("Failed to open {} stream: {}", label, rt_audio->getErrorText());
        delete rt_audio;
        rt_audio = nullptr;
        return false;
    }

    rt_quiet_ms = 0.0;
    err = rt_audio->startStream();
    if (err != RTAUDIO_NO_ERROR) {
        spdlog::error("Failed to start {} stream: {}", label, rt_audio->getErrorText());
        rt_audio->closeStream();
        delete rt_audio;
        rt_audio = nullptr;
        return false;
    }

    is_ready = true;

    auto dev_info = rt_audio->getDeviceInfo(params.deviceId);
    spdlog::info("Audio Device initialized successfully");
    spdlog::info("    > Backend:       RtAudio | {}", label);
    spdlog::info("    > Device:        {}", dev_info.name);
    spdlog::info("    > Format:        Float32");
    std::string offsets_str;
    for (int off : channel_offsets) {
        offsets_str += (offsets_str.empty() ? "" : ", ") + std::to_string(off);
    }
    spdlog::info("    > Channels:      {} total, stereo duplicated at offsets [{}]", rt_total_channels, offsets_str);
    spdlog::info("    > Sample rate:   {} Hz", rt_audio->getStreamSampleRate());
    spdlog::info("    > Buffer size:   {} frames (actual)", bufferFrames);
    return true;
}
#endif

void AudioEngine::reopen_lost_output([[maybe_unused]] double current_ms) {
#if defined(YATAIDON_HAS_RTAUDIO)
    if (!rt_audio) {
        return;
    }
    // Not every backend reports a lost device, but all of them stop calling back. A slow frame or a computer that
    // slept counts as 100 ms at most.
    const unsigned int callbacks = rt_callbacks.load(std::memory_order_relaxed);
    if (callbacks != rt_callbacks_seen) {
        rt_quiet_ms = 0.0;
    } else {
        rt_quiet_ms += std::clamp(current_ms - rt_checked_ms, 0.0, 100.0);
    }
    rt_callbacks_seen = callbacks;
    rt_checked_ms = current_ms;
    if (rt_quiet_ms < 2000.0) {
        return;
    }

    spdlog::error("The audio device stopped responding; switching to the default output");
    if (rt_audio->isStreamOpen()) {
        rt_audio->closeStream();
    }
    delete rt_audio;
    rt_audio = nullptr;
    if (!init_sdl3_device()) {
        start_silent_output();
    }
#endif
}

void AudioEngine::set_suspended(bool suspended) {
    silent_output_paused = suspended;
    if (!sdl_stream) {
        return;
    }
    if (suspended) {
        SDL_PauseAudioStreamDevice(sdl_stream);
    } else {
        SDL_ResumeAudioStreamDevice(sdl_stream);
    }
}

bool AudioEngine::init_sdl3_device() {
#ifdef YATAIDON_PLATFORM_IOS
    ios_request_audio_buffer();
#endif
    SDL_ResetHint(SDL_HINT_AUDIO_DRIVER);

    char frames_str[16];
    std::snprintf(frames_str, sizeof(frames_str), "%lu", buffer_size);
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, frames_str);

    if (!sdl_audio_subsystem_initialized) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            spdlog::error("Failed to init SDL audio subsystem: {}", SDL_GetError());
            return false;
        }
        sdl_audio_subsystem_initialized = true;
    }

    SDL_AudioSpec spec{};
    spec.format = SDL_AUDIO_F32;
    spec.channels = 2;
    spec.freq = static_cast<int>(target_sample_rate);

    SDL_AudioDeviceID device_id = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    if (!device_name.empty()) {
        int count = 0;
        SDL_AudioDeviceID* devices = SDL_GetAudioPlaybackDevices(&count);
        if (devices) {
            for (int i = 0; i < count; i++) {
                const char* name = SDL_GetAudioDeviceName(devices[i]);
                if (name && device_name == name) {
                    device_id = devices[i];
                    break;
                }
            }
            SDL_free(devices);
        }
        if (device_id == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK) {
            spdlog::warn("Requested audio device '{}' not found; using default", device_name);
        }
    }

    sdl_stream = SDL_OpenAudioDeviceStream(device_id, &spec, AudioEngine::sdl_audio_callback, this);
    if (!sdl_stream) {
        spdlog::error("Failed to open SDL audio device stream: {}", SDL_GetError());
        if (sdl_audio_subsystem_initialized) {
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
            sdl_audio_subsystem_initialized = false;
        }
        return false;
    }

    if (!SDL_ResumeAudioStreamDevice(sdl_stream)) {
        spdlog::error("Failed to start SDL audio stream: {}", SDL_GetError());
        SDL_DestroyAudioStream(sdl_stream);
        sdl_stream = nullptr;
        if (sdl_audio_subsystem_initialized) {
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
            sdl_audio_subsystem_initialized = false;
        }
        return false;
    }

    is_ready = true;

    SDL_AudioSpec actual_spec{};
    int actual_frames = 0;
    SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(sdl_stream), &actual_spec, &actual_frames);

    spdlog::info("Audio Device initialized successfully");
    spdlog::info("    > Backend:       SDL | {}", SDL_GetCurrentAudioDriver());
    spdlog::info("    > Format:        Float32");
    spdlog::info("    > Channels:      {} (requested 2)", actual_spec.channels);
    spdlog::info("    > Sample rate:   {} Hz (requested {} Hz)", actual_spec.freq,
                 static_cast<int>(target_sample_rate));
    spdlog::info("    > Buffer size:   {} frames (device-reported)", actual_frames);
    return true;
}

bool AudioEngine::init_audio_device(const fs::path& sounds_path, const AudioConfig& audio_config,
                                    const VolumeConfig& volume_presets) {
    if (is_ready) {
        close_audio_device();
    }

    this->sounds_path = sounds_path;
    this->target_sample_rate = audio_config.sample_rate <= 0 ? 44100.0 : audio_config.sample_rate;
    this->buffer_size = audio_config.buffer_size;
    this->device_name = audio_config.device;
    this->channel_offsets = audio_config.asio_channel.empty() ? std::vector<int>{0} : audio_config.asio_channel;
    this->volume_presets = volume_presets;

    {
        auto scanner = std::make_shared<song_loudness::Scanner>("cache/loudness");
        std::scoped_lock guard(loudness_scanner_lock);
        loudness_scanner = std::move(scanner);
    }

    this->is_ready = false;
    this->master_volume = 1.0f;

    if (open_output(audio_config) || (audio_config.device_type != 0 && init_sdl3_device())) {
        return true;
    }
    return start_silent_output();
}

bool AudioEngine::start_silent_output() {
    silent_output_stop = false;
    silent_output_paused = false;
    try {
        silent_output = std::thread([this] {
            using clock = std::chrono::steady_clock;
            constexpr unsigned int frames = 512;
            const auto step =
                std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(frames / target_sample_rate));
            std::vector<float> discarded(frames * 2);
            auto next = clock::now();

            while (!silent_output_stop) {
                if (!silent_output_paused) {
                    mix(discarded.data(), frames, this);
                }
                next += step;
                if (clock::now() - next > std::chrono::seconds(1)) {
                    next = clock::now();
                }
                std::this_thread::sleep_until(next);
            }
        });
    } catch (const std::system_error& e) {
        spdlog::error("Failed to start the silent audio output: {}", e.what());
        return false;
    }
    is_ready = true;
    spdlog::warn("No audio device could be opened; the game runs without sound");
    return true;
}

bool AudioEngine::open_output(const AudioConfig& audio_config) {
    try {
        const PlatformMixCallback mix_callback = [](float* out, unsigned int frames, void* context) {
            mix(out, frames, static_cast<AudioEngine*>(context));
        };
        platform_audio = platform_open_audio(mix_callback, this, target_sample_rate, buffer_size);
        if (platform_audio) {
            is_ready = true;
            return true;
        }
#if defined(YATAIDON_HAS_RTAUDIO)
        if (const auto* backend = find_rtaudio_backend(audio_config.device_type)) {
            return init_rtaudio_device(backend->api, backend->name);
        }
#endif
#ifdef _WIN32
        switch (audio_config.device_type) {
        case 9:
            is_ready = win32_init_portaudio_wdmks(target_sample_rate, buffer_size, device_name, mix_callback, this);
            return is_ready;
        case 10:
            is_ready = win32_init_portaudio_mme(target_sample_rate, buffer_size, device_name, mix_callback, this);
            return is_ready;
        default:
            break;
        }
#endif
        return init_sdl3_device();
    } catch (const std::exception& e) {
        spdlog::error("Failed to initialize audio device: {}", e.what());
        return false;
    }
}

void AudioEngine::close_audio_device() {
    std::shared_ptr<song_loudness::Scanner> scanner;
    {
        std::scoped_lock guard(loudness_scanner_lock);
        scanner.swap(loudness_scanner);
    }
    scanner.reset();

    if (!is_ready) {
        return;
    }
    try {
        if (silent_output.joinable()) {
            silent_output_stop = true;
            silent_output.join();
        }
        platform_close_audio(platform_audio);
        platform_audio = nullptr;
        unload_all_sounds();
        unload_all_music();

        if (sdl_stream) {
            SDL_DestroyAudioStream(sdl_stream); // also closes the underlying device
            sdl_stream = nullptr;
        }
        if (sdl_audio_subsystem_initialized) {
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
            sdl_audio_subsystem_initialized = false;
        }
#if defined(YATAIDON_HAS_RTAUDIO)
        if (rt_audio != nullptr) {
            if (rt_audio->isStreamRunning()) {
                rt_audio->stopStream();
            }
            if (rt_audio->isStreamOpen()) {
                rt_audio->closeStream();
            }
            delete rt_audio;
            rt_audio = nullptr;
        }
#endif
#ifdef _WIN32
        win32_close_portaudio();
#endif
        is_ready = false;

        spdlog::info("Audio device closed");
    } catch (const std::exception& e) {
        spdlog::error("Error closing audio device: {}", e.what());
    }
}

bool AudioEngine::is_audio_device_ready() const {
    return is_ready;
}

void AudioEngine::set_master_volume(float volume) {
    master_volume.store(std::clamp(volume, 0.0f, 1.0f), std::memory_order_relaxed);
}

float AudioEngine::get_master_volume() {
    return master_volume.load(std::memory_order_relaxed);
}

std::string AudioEngine::path_to_string(const fs::path& path) const {
#ifdef _WIN32
    return win32_path_to_string(path);
#else
    return path.string();
#endif
}

// A decoded buffer handed over as raw float PCM, resampled to the device rate
// if it does not already match. Returns null on failure; frames and rate are
// updated in place.
static float* adopt_decoded_pcm(std::vector<float>& samples, int channels, unsigned int& frames, unsigned int& rate,
                                double target_rate, int converter = SRC_SINC_FASTEST) {
    float* data = new float[samples.size()];
    std::memcpy(data, samples.data(), samples.size() * sizeof(float));

    if (rate == target_rate) {
        return data;
    }

    double ratio = target_rate / rate;
    long out_frames = static_cast<long>(frames * ratio) + 1;
    float* resampled = new float[static_cast<size_t>(out_frames) * channels];
    SRC_DATA sd{};
    sd.data_in = data;
    sd.input_frames = frames;
    sd.data_out = resampled;
    sd.output_frames = out_frames;
    sd.src_ratio = ratio;
    sd.end_of_input = 1;
    int err = src_simple(&sd, converter, channels);
    delete[] data;
    if (err) {
        delete[] resampled;
        spdlog::error("Resampling a decoded stream failed: {}", src_strerror(err));
        return nullptr;
    }
    frames = static_cast<unsigned int>(sd.output_frames_gen);
    rate = static_cast<unsigned int>(target_rate);
    return resampled;
}

// Decoded sounds and each screen's sound list, kept across screens.
static AssetCache<sound>& decoded_sound_cache() {
    static AssetCache<sound> cache(asset_cache_budget(platform_sound_cache_bytes()));
    return cache;
}
using SoundManifest = std::vector<std::pair<fs::path, std::string>>;
static AssetCache<SoundManifest>& sound_manifest_cache() {
    static AssetCache<SoundManifest> cache(asset_cache_budget(4u << 20));
    return cache;
}

void AudioEngine::store_sound(const std::string& name, const sound& snd) {
    std::unique_lock<std::shared_mutex> guard(rw_lock);
    auto it = sounds.find(name);
    if (it != sounds.end()) {
        yd::atomic_ref<bool>(it->second.is_playing).store(false, std::memory_order_relaxed);
        if (!it->second.cached_data) {
            delete[] it->second.data;
        }
    }
    static unsigned int loads = 0;
    sounds[name] = snd;
    sounds[name].serial = ++loads;
    sounds[name].loop = is_bgm_sound(name);
    for (auto& voice : sounds[name].player_playback) {
        voice = static_cast<const SoundPlayback&>(sounds[name]);
        voice.is_playing = false;
        voice.current_frame = 0;
        voice.frame_frac = 0.0f;
    }
}

void AudioEngine::queue_song_loudness(const fs::path& file_path, bool priority) {
    if (!priority && !platform_traits().measure_loudness_ahead) {
        return;
    }
    if (loudness_scanner) {
        loudness_scanner->enqueue(file_path, priority);
    }
}

void AudioEngine::look_up_song_loudness(const fs::path& file_path) {
    std::shared_ptr<song_loudness::Scanner> scanner;
    {
        std::scoped_lock guard(loudness_scanner_lock);
        scanner = loudness_scanner;
    }
    if (scanner) {
        scanner->look_up(file_path);
    }
}

static bool is_song_sound(const std::string& name) {
    return name == "song" || name.starts_with("song_dan_");
}

float AudioEngine::loaded_sound_gain(const fs::path& file_path, const std::string& name) {
    if (!is_song_sound(name)) {
        return song_loudness::skin_gain();
    }
    return loaded_song_gain(file_path);
}

float AudioEngine::loaded_song_gain(const fs::path& file_path) {
    return loudness_scanner ? loudness_scanner->gain_for(file_path) : song_loudness::fallback_gain();
}

std::string AudioEngine::load_sound_file(const fs::path& file_path, const std::string& name) {
    try {
        std::string cache_key = file_path.lexically_normal().string() + ":" + std::to_string(target_sample_rate);
        if (is_song_sound(name)) {
            std::error_code ec;
            const auto modified = fs::last_write_time(file_path, ec).time_since_epoch().count();
            cache_key += ":" + std::to_string(fs::file_size(file_path, ec));
            cache_key += ":" + std::to_string(static_cast<int64_t>(modified));
        }
        if (auto cached = decoded_sound_cache().get(cache_key)) {
            sound snd = *cached;
            snd.normalization_gain = loaded_sound_gain(file_path, name);
            store_sound(name, snd);
            return name;
        }
        auto install_sound = [&](sound snd) {
            if (decoded_sound_cache().enabled()) {
                // shared PCM: the cache and the loaded sound both keep it alive
                snd.cached_data = std::shared_ptr<float[]>(snd.data);
                const size_t bytes = static_cast<size_t>(snd.frame_count) * snd.channels * sizeof(float);
                decoded_sound_cache().put(cache_key, std::make_shared<sound>(snd), bytes);
            }
            store_sound(name, snd);
        };
        if (is_song_sound(name)) {
            queue_song_loudness(file_path, true);
        }
#ifdef SUPPORT_FUMEN
        if (is_bank_file(file_path)) {
            gen4::DecodedAudio decoded;
            if (!decode_bank(file_path, decoded)) {
                return "";
            }

            unsigned int frames = static_cast<unsigned int>(decoded.frame_count());
            unsigned int rate = static_cast<unsigned int>(decoded.sample_rate);
            float* data = adopt_decoded_pcm(decoded.samples, decoded.channels, frames, rate, target_sample_rate);
            if (!data) {
                return "";
            }

            sound snd{};
            snd.data = data;
            snd.frame_count = frames;
            snd.sample_rate = rate;
            snd.channels = decoded.channels;
            snd.normalization_gain = loaded_sound_gain(file_path, name);
            install_sound(snd);
            spdlog::info("Loaded sound (G.719): {} ({} frames, {} Hz, {} ch)", name, frames, rate, snd.channels);
            return name;
        }
#endif

        SF_INFO file_info;
        SNDFILE* file = open_with_sndfile(file_path, file_info);
        if (!file) {
#ifdef YATAIDON_HAS_FFMPEG // FFmpeg decodes what libsndfile cannot
            float* ff_data = nullptr;
            sf_count_t ff_frames = 0;
            unsigned int ff_rate = 0, ff_ch = 0;
            if (!ffmpeg_decode_float(file_path, &ff_data, &ff_frames, &ff_rate, &ff_ch,
                                     static_cast<unsigned int>(target_sample_rate))) {
                spdlog::error("Failed to open sound file: {} - {} (ffmpeg fallback also failed)", file_path.string(),
                              sf_strerror(nullptr));
                return "";
            }
            sound snd{};
            snd.data = ff_data;
            snd.frame_count = ff_frames;
            snd.sample_rate = ff_rate;
            snd.channels = ff_ch;
            snd.normalization_gain = loaded_sound_gain(file_path, name);
            install_sound(snd);
            spdlog::debug("Loaded sound (ffmpeg): {} ({} frames, {} Hz, {} ch)", name, snd.frame_count, snd.sample_rate,
                          snd.channels);
            return name;
#else
            spdlog::error("Failed to open sound file: {} - {}", file_path.string(), sf_strerror(nullptr));
            return "";
#endif
        }

        const sf_count_t total_frames_sf = file_info.frames;
        const unsigned int channels = static_cast<unsigned int>(file_info.channels);
        if (total_frames_sf <= 0 || channels == 0) {
            sf_close(file);
            return "";
        }
        unsigned int total_frames = static_cast<unsigned int>(total_frames_sf);
        float* data = new float[static_cast<size_t>(total_frames_sf) * channels];

        sf_count_t frames_read = sf_readf_float(file, data, total_frames);
        sf_close(file);

        if (frames_read <= 0) {
            spdlog::error("No audio could be read from sound file: {}", file_path.string());
            delete[] data;
            return "";
        }
        if (frames_read != total_frames) {
            spdlog::warn("Read {} frames, expected {} for sound: {}", frames_read, total_frames, file_path.string());
        }

        sound snd{};
        snd.data = data;
        snd.frame_count = frames_read;
        snd.sample_rate = file_info.samplerate;
        snd.channels = channels;

        if (snd.sample_rate != target_sample_rate) {
            double ratio = target_sample_rate / snd.sample_rate;
            long output_frames = static_cast<long>(frames_read * ratio) + 1;
            float* resampled_data = new float[output_frames * channels];

            SRC_DATA src_data;
            src_data.data_in = data;
            src_data.input_frames = frames_read;
            src_data.data_out = resampled_data;
            src_data.output_frames = output_frames;
            src_data.src_ratio = ratio;
            src_data.end_of_input = 1;

            int error = src_simple(&src_data, SRC_SINC_FASTEST, channels);
            if (error) {
                spdlog::error("Failed to resample sound: {} - {}", file_path.string(), src_strerror(error));
                delete[] data;
                delete[] resampled_data;
                return "";
            }

            delete[] data;
            snd.data = resampled_data;
            snd.frame_count = src_data.output_frames_gen;
            snd.sample_rate = target_sample_rate;
        }

        snd.normalization_gain = loaded_sound_gain(file_path, name);
        install_sound(snd);

        spdlog::debug("Loaded sound: {} ({} frames, {} Hz, {} channels)", name, snd.frame_count, snd.sample_rate,
                      snd.channels);

        return name;

    } catch (const std::exception& e) {
        spdlog::error("Error loading sound {}: {}", file_path.string(), e.what());
        return "";
    }
}

static fs::path loop_intro_path(const fs::path& file) {
    return file.parent_path() / (file.stem().string() + "_start" + file.extension().string());
}

static bool is_loop_intro_file(const fs::path& file) {
    const std::string stem = file.stem().string();
    if (!stem.ends_with("_start")) {
        return false;
    }
    std::error_code ec;
    return fs::exists(file.parent_path() / (stem.substr(0, stem.size() - 6) + file.extension().string()), ec);
}

static constexpr unsigned STREAMED_SOUND_BUFFER_FRAMES = 512;

bool AudioEngine::stream_sound(const fs::path& file_path, const std::string& name) {
    const float limit = platform_traits().sound_stream_seconds;
    if (limit <= 0.0f) {
        return false;
    }
    if (is_streamed_sound(name)) {
        unload_sound(name);
    }
    try {
        SF_INFO info{};
        SNDFILE* file = sf_open(path_to_string(file_path).c_str(), SFM_READ, &info);
        if (!file) {
            return false;
        }
        sf_close(file);
        std::error_code ec;
        const bool has_intro = fs::exists(loop_intro_path(file_path), ec);
        if (!has_intro && static_cast<float>(info.frames) < limit * static_cast<float>(info.samplerate)) {
            return false;
        }
        if (is_song_sound(name)) {
            queue_song_loudness(file_path, true);
        }
        if (has_sound(name)) {
            unload_sound(name);
        }
        if (load_music_stream(file_path, name).empty()) {
            return false;
        }
        const float gain = loaded_sound_gain(file_path, name);
        std::unique_lock<std::shared_mutex> guard(rw_lock);
        auto it = music_streams.find(name);
        if (it == music_streams.end()) {
            return false;
        }
        music& stream = it->second;
        stream.loop = has_intro || is_bgm_sound(name);
        stream.normalization_gain = gain;
        // A song's 4096 frames would take about 4 MB over a game screen's 200-odd sounds.
        if (stream.resampler == nullptr && stream.buffer_size > STREAMED_SOUND_BUFFER_FRAMES) {
            const size_t samples = static_cast<size_t>(STREAMED_SOUND_BUFFER_FRAMES) * stream.file_info.channels;
            if (float* smaller = new (std::nothrow) float[samples]) {
                delete[] stream.stream_buffer;
                stream.stream_buffer = smaller;
                stream.buffer_size = STREAMED_SOUND_BUFFER_FRAMES;
            }
        }
        streamed_sounds[name] = has_intro;
        return true;
    } catch (const std::exception& e) {
        spdlog::error("Error loading sound {}: {}", file_path.string(), e.what());
        unload_music_stream(name);
        return false;
    }
}

bool AudioEngine::is_streamed_sound(const std::string& name) const {
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    return streamed_sounds.contains(name);
}

std::string AudioEngine::load_sound(const fs::path& file_path, const std::string& name) {
    if (stream_sound(file_path, name)) {
        return name;
    }
    const std::string loaded = load_sound_file(file_path, name);
    if (loaded.empty() || is_song_sound(name)) {
        return loaded;
    }
    const fs::path intro = loop_intro_path(file_path);
    std::error_code ec;
    if (!fs::exists(intro, ec)) {
        return loaded;
    }
    const std::string intro_name = name + "_start";
    if (!load_sound_file(intro, intro_name).empty()) {
        attach_loop_intro(name, intro_name);
        unload_sound(intro_name);
    }
    return loaded;
}

void AudioEngine::attach_loop_intro(const std::string& name, const std::string& intro_name) {
    std::unique_lock<std::shared_mutex> guard(rw_lock);
    auto body = sounds.find(name);
    auto intro = sounds.find(intro_name);
    if (body == sounds.end() || intro == sounds.end()) {
        return;
    }
    sound& loop = body->second;
    const sound& head = intro->second;
    if (loop.channels != head.channels) {
        spdlog::warn("Sound {} and its _start differ in channel count; playing the loop alone", name);
        return;
    }
    const size_t head_samples = static_cast<size_t>(head.frame_count) * head.channels;
    const size_t loop_samples = static_cast<size_t>(loop.frame_count) * loop.channels;
    std::shared_ptr<float[]> joined(new float[head_samples + loop_samples]);
    std::memcpy(joined.get(), head.data, head_samples * sizeof(float));
    std::memcpy(joined.get() + head_samples, loop.data, loop_samples * sizeof(float));

    yd::atomic_ref<bool>(loop.is_playing).store(false, std::memory_order_relaxed);
    if (!loop.cached_data) {
        delete[] loop.data;
    }
    loop.cached_data = joined;
    loop.data = joined.get();
    loop.loop_start_frame = head.frame_count;
    loop.frame_count += head.frame_count;
    loop.loop = true;
    for (auto& voice : loop.player_playback) {
        voice.loop = true;
        voice.is_playing = false;
        voice.current_frame = 0;
        voice.frame_frac = 0.0f;
    }
}

bool AudioEngine::has_loop_intro(const std::string& name) {
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    if (auto streamed = streamed_sounds.find(name); streamed != streamed_sounds.end()) {
        return streamed->second;
    }
    auto it = sounds.find(name);
    return it != sounds.end() && it->second.loop_start_frame > 0;
}

void AudioEngine::load_screen_sounds(const std::string& screen_name, std::span<const std::string> skipped) {
    std::vector<std::pair<fs::path, std::string>> queue;
    std::unordered_set<std::string> claimed;

    std::string manifest_key = sounds_path.lexically_normal().string() + "/" + screen_name;
    for (const auto& root : skin_ancestor_roots()) {
        manifest_key += ":" + root.string();
    }
    for (const std::string& subset : skipped) {
        manifest_key += "-" + subset;
    }
    if (auto cached = sound_manifest_cache().get(manifest_key)) {
        queue = *cached;
    } else {
        auto want = [&](const fs::path& file, const std::string& name, bool known_file = false) {
            if (!claimed.insert(name).second) {
                return;
            }
            if (!known_file && !fs::exists(file)) {
                claimed.erase(name);
                return;
            }
            if (is_loop_intro_file(file)) {
                claimed.erase(name);
                return;
            }
            queue.emplace_back(file, name);
        };

        auto scan = [&](const fs::path& dir, std::span<const std::string> left_out = {}) {
            if (!fs::exists(dir)) {
                return;
            }
            try {
                for (const auto& entry : fs::directory_iterator(dir)) {
                    if (entry.is_directory()) {
                        if (std::ranges::contains(left_out, entry.path().filename().string())) {
                            continue;
                        }
                        for (const auto& file : fs::directory_iterator(entry.path())) {
                            if (file.is_regular_file()) {
                                want(file.path(), entry.path().stem().string() + "_" + file.path().stem().string(),
                                     true);
                            }
                        }
                    } else if (entry.is_regular_file()) {
                        want(entry.path(), entry.path().stem().string(), true);
                    }
                }
            } catch (const fs::filesystem_error& e) {
                spdlog::error("load_screen_sounds: error scanning {}: {}", dir.string(), e.what());
            }
        };

        // the ancestors' Sounds (parent, its parent, ...), nearest first: the first file claims a name
        std::vector<fs::path> ancestor_sounds;
        for (const fs::path& root : skin_ancestor_roots()) {
            ancestor_sounds.push_back(root / "Sounds");
        }

        fs::path path = sounds_path / screen_name;
        // A screen without its own sound folder still gets don/kat and the
        // global folder - those are screen-independent. Returning here also
        // took those away, leaving such screens (input_test, loading) silent.
        bool has_screen_sounds = fs::exists(path);
        for (const fs::path& dir : ancestor_sounds) {
            has_screen_sounds = has_screen_sounds || fs::exists(dir / screen_name);
        }
        if (!has_screen_sounds) {
            spdlog::debug("Sounds for screen {} not found", screen_name);
        }

        want(sounds_path / "don.wav", "don");
        for (const fs::path& dir : ancestor_sounds) {
            want(dir / "don.wav", "don");
        }
        want(sounds_path / "ka.wav", "kat");
        for (const fs::path& dir : ancestor_sounds) {
            want(dir / "ka.wav", "kat");
        }

        if (has_screen_sounds) {
            scan(path, skipped);
            for (const fs::path& dir : ancestor_sounds) {
                scan(dir / screen_name, skipped);
            }
        }

        scan(sounds_path / "global");
        for (const fs::path& dir : ancestor_sounds) {
            scan(dir / "global");
        }

        size_t bytes = sizeof(SoundManifest);
        for (const auto& [file, name] : queue) {
            bytes += sizeof(SoundManifest::value_type) + file.string().size() + name.size();
        }
        sound_manifest_cache().put(manifest_key, std::make_shared<SoundManifest>(queue), bytes);
    }
    unsigned hw = std::thread::hardware_concurrency();
    size_t workers = std::min<size_t>(queue.size(), hw ? hw : 4);
    if (workers <= 1) {
        for (const auto& [file, name] : queue) {
            load_sound(file, name);
        }
    } else {
        std::atomic<size_t> next{0};
        std::vector<std::thread> pool;
        pool.reserve(workers);
        const auto load_queued = [this, &queue, &next] {
            for (size_t i = next.fetch_add(1); i < queue.size(); i = next.fetch_add(1)) {
                try {
                    load_sound(queue[i].first, queue[i].second);
                } catch (const std::exception& e) { // out of a thread it would end the program
                    spdlog::error("Error loading sound {}: {}", queue[i].second, e.what());
                }
            }
        };
        for (size_t w = 0; w < workers; ++w) {
            try {
                const OptionalThreads fewer_will_do;
                pool.emplace_back(load_queued);
            } catch (const std::system_error& e) {
                spdlog::warn("Screen sounds: only {} of {} threads started: {}", w, workers, e.what());
                load_queued();
                break;
            }
        }
        for (auto& t : pool) {
            t.join();
        }
    }
}

void AudioEngine::load_meanwhile(std::function<void()> work) {
    loading.push_back(run_async([work = std::move(work)] {
        const PlayerWaitsForThisThread hurry;
        try {
            work();
        } catch (const std::exception& e) {
            spdlog::error("Error loading sounds: {}", e.what());
        }
    }));
}

void AudioEngine::finish_loading() {
    loading.clear();
}

void AudioEngine::unload_sound(const std::string& name) {
    if (is_streamed_sound(name)) {
        unload_music_stream(name);
        return;
    }
    std::unique_lock<std::shared_mutex> guard(rw_lock);
    auto it = sounds.find(name);
    if (it != sounds.end()) {
        sound& snd = it->second;

        yd::atomic_ref<bool>(snd.is_playing).store(false, std::memory_order_relaxed);

        if (snd.data) {
            if (!snd.cached_data) {
                delete[] snd.data;
            }
            snd.data = nullptr;
        }

        sounds.erase(it);
    } else {
        spdlog::warn("Sound {} not found", name);
    }
}

void AudioEngine::unload_all_sounds() {
    finish_loading();
    std::vector<std::string> names;
    {
        std::shared_lock<std::shared_mutex> guard(rw_lock);
        names.reserve(sounds.size());
        for (const auto& [name, _] : sounds) {
            names.push_back(name);
        }
        for (const auto& [name, _] : streamed_sounds) {
            names.push_back(name);
        }
    }

    for (const auto& name : names) {
        unload_sound(name);
    }

    spdlog::info("All sounds unloaded");
}

uint64_t AudioEngine::sound_play_count(const std::string& name) {
    std::scoped_lock g(play_count_lock);
    auto it = play_counts.find(name);
    return it == play_counts.end() ? 0 : it->second;
}

static float get_preset_volume(const VolumeConfig& volumes, VolumePreset preset) {
    struct PresetVolume {
        VolumePreset preset;
        float VolumeConfig::* member;
    };

    static constexpr PresetVolume presets[] = {
        {VolumePreset::SOUND, &VolumeConfig::sound},
        {VolumePreset::MUSIC, &VolumeConfig::music},
        {VolumePreset::VOICE, &VolumeConfig::voice},
        {VolumePreset::HITSOUND, &VolumeConfig::hitsound},
        {VolumePreset::ATTRACT_MODE, &VolumeConfig::attract_mode},
    };

    const auto match = std::ranges::find(presets, preset, &PresetVolume::preset);
    return match != std::end(presets) ? volumes.*(match->member) : 1.0f;
}

thread_local int PlayerSoundScope::current = 0;
PlayerSoundScope::PlayerSoundScope(PlayerNum player) : previous(current) {
    current = static_cast<int>(player);
}
PlayerSoundScope::~PlayerSoundScope() {
    current = previous;
}

void AudioEngine::set_two_player_mode(bool enabled) {
    std::unique_lock guard(rw_lock);
    two_player_mode = enabled;
    if (!enabled) {
        for (auto& [name, sample] : sounds) {
            for (auto& voice : sample.player_playback) {
                voice.restart = false;
                voice.is_playing = false;
            }
        }
    }
}

int AudioEngine::sound_player(const std::string& name, VolumePreset preset) const {
    if (!two_player_mode || preset == VolumePreset::MUSIC || is_bgm_sound(name)) {
        return -1;
    }
    const int player = PlayerSoundScope::player();
    if (player == 1 || player == 2) {
        return player - 1;
    }
    // Existing skins also identify player-specific announcements by name.
    if (name.ends_with("_1p")) {
        return 0;
    }
    if (name.ends_with("_2p")) {
        return 1;
    }
    return -1;
}

std::array<SoundPlayback*, 3> AudioEngine::sound_playbacks(sound& sample, const std::string& name) {
    const int player = sound_player(name);
    if (player >= 0) {
        return {&sample.player_playback[player], nullptr, nullptr};
    }
    return {&sample, &sample.player_playback[0], &sample.player_playback[1]};
}

void AudioEngine::play_player_sound(const std::string& name, PlayerNum player, VolumePreset preset, float gain) {
    PlayerSoundScope scope(player);
    play_sound(name, preset, gain);
}

void AudioEngine::play_sound(const std::string& name, VolumePreset volume_preset, float gain) {
    if (const int muted = muted_player.load(std::memory_order_relaxed);
        muted != 0 && muted == PlayerSoundScope::player() && volume_preset != VolumePreset::MUSIC) {
        return;
    }
    bool first_request;
    {
        std::scoped_lock g(play_count_lock);
        first_request = ++play_counts[name] == 1;
    }
    if (is_streamed_sound(name)) {
        stop_music_stream(name);
        play_music_stream(name, volume_preset);
        return;
    }
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    auto it = sounds.find(name);
    if (it != sounds.end()) {
        const int player = sound_player(name, volume_preset);
        SoundPlayback& snd = player < 0 ? static_cast<SoundPlayback&>(it->second) : it->second.player_playback[player];

        if (volume_preset != VolumePreset::NONE) {
            const float volume = get_preset_volume(volume_presets, volume_preset);
            yd::atomic_ref<float>(snd.volume).store(volume, std::memory_order_relaxed);
        }
        if (player >= 0 && volume_preset == VolumePreset::HITSOUND) {
            yd::atomic_ref<float>(snd.pan).store(player == 0 ? 0.0f : 1.0f, std::memory_order_relaxed);
        }

        yd::atomic_ref<float>(snd.playback_gain).store(std::max(gain, 0.0f), std::memory_order_relaxed);
        yd::atomic_ref<unsigned int>(snd.current_frame).store(0, std::memory_order_relaxed);
        yd::atomic_ref<float>(snd.frame_frac).store(0.0f, std::memory_order_relaxed);
        yd::atomic_ref<bool>(snd.restart).store(true);
        yd::atomic_ref<bool>(snd.is_playing).store(true);
    } else if (first_request) {
        spdlog::warn("Requested sound is not loaded: {}", name);
    }
}

bool AudioEngine::render_player_sound(const std::string& name, PlayerNum player, VolumePreset preset,
                                      RenderedSound& held, const std::function<float*(size_t frames)>& room) {
    PlayerSoundScope scope(player);
    if (muted_player.load(std::memory_order_relaxed) == static_cast<int>(player) || is_streamed_sound(name)) {
        return false;
    }
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    const auto it = sounds.find(name);
    if (it == sounds.end() || it->second.data == nullptr) {
        return false;
    }
    const sound& sample = it->second;
    const int side = sound_player(name, preset);
    const SoundPlayback& snd = side < 0 ? static_cast<const SoundPlayback&>(sample) : sample.player_playback[side];
    if (snd.loop || snd.pitch != 1.0f) {
        return false;
    }
    const float volume = get_preset_volume(volume_presets, preset) * sample.normalization_gain;
    const float master = master_volume.load(std::memory_order_relaxed);
    const RenderedSound wanted{sample.serial, side, snd.pan, volume, master};
    if (held == wanted) {
        return true;
    }
    float* stereo = room(sample.frame_count);
    if (stereo == nullptr) {
        return false;
    }
    held = wanted;
    for (size_t i = 0; i < sample.frame_count; ++i) {
        const float first = sample.data[i * sample.channels];
        const float second = sample.channels > 1 ? sample.data[i * sample.channels + 1] : first;
        float left, right;
        if (side >= 0) {
            const float mono = sample.channels == 1 ? first : 0.5f * (first + second);
            left = side == 0 ? mono : 0.0f;
            right = side == 1 ? mono : 0.0f;
        } else if (sample.channels == 1) {
            left = first * (1.0f - snd.pan);
            right = first * snd.pan;
        } else {
            left = snd.pan > 0.5f ? first * ((1.0f - snd.pan) * 2.0f) : first;
            right = snd.pan < 0.5f ? second * (snd.pan * 2.0f) : second;
        }
        stereo[i * 2] = std::clamp(left * volume * master, -1.0f, 1.0f);
        stereo[i * 2 + 1] = std::clamp(right * volume * master, -1.0f, 1.0f);
    }
    return true;
}

bool AudioEngine::has_sound(const std::string& name) {
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    return sounds.contains(name) || streamed_sounds.contains(name);
}

void AudioEngine::stop_sound(const std::string& name) {
    if (is_streamed_sound(name)) {
        stop_music_stream(name);
        return;
    }
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    auto it = sounds.find(name);
    if (it != sounds.end()) {
        for (auto* voice : sound_playbacks(it->second, name)) {
            if (voice) {
                yd::atomic_ref<bool>(voice->restart).store(false);
                yd::atomic_ref<bool>(voice->is_playing).store(false);
                yd::atomic_ref<unsigned int>(voice->current_frame).store(0, std::memory_order_relaxed);
                yd::atomic_ref<float>(voice->frame_frac).store(0.0f, std::memory_order_relaxed);
            }
        }
    } else {
        spdlog::warn("Sound {} not found", name);
    }
}

void AudioEngine::set_sound_loop(const std::string& name, bool loop) {
    if (is_streamed_sound(name)) {
        std::unique_lock<std::shared_mutex> guard(rw_lock);
        if (auto it = music_streams.find(name); it != music_streams.end()) {
            it->second.loop = loop;
        }
        return;
    }
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    auto it = sounds.find(name);
    if (it != sounds.end()) {
        for (auto* voice : sound_playbacks(it->second, name)) {
            if (voice) {
                yd::atomic_ref<bool>(voice->loop).store(loop, std::memory_order_relaxed);
            }
        }
    }
}

bool AudioEngine::is_sound_playing(const std::string& name) {
    if (is_streamed_sound(name)) {
        return is_music_stream_playing(name);
    }
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    auto it = sounds.find(name);
    if (it != sounds.end()) {
        return std::ranges::any_of(sound_playbacks(it->second, name), [](auto* voice) {
            return voice && yd::atomic_ref<bool>(voice->is_playing).load(std::memory_order_relaxed);
        });
    }
    spdlog::warn("Sound {} not found", name);
    return false;
}

void AudioEngine::set_sound_volume(const std::string& name, float volume) {
    if (is_streamed_sound(name)) {
        set_music_volume(name, volume);
        return;
    }
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    auto it = sounds.find(name);
    if (it != sounds.end()) {
        for (auto* voice : sound_playbacks(it->second, name)) {
            if (voice) {
                yd::atomic_ref<float>(voice->volume).store(std::clamp(volume, 0.0f, 1.0f), std::memory_order_relaxed);
            }
        }
    } else {
        spdlog::warn("Sound {} not found", name);
    }
}

void AudioEngine::set_sound_pitch(const std::string& name, float pitch) {
    pitch = std::isfinite(pitch) ? std::clamp(pitch, 0.01f, 16.0f) : 1.0f;
    if (is_streamed_sound(name)) {
        std::shared_lock<std::shared_mutex> guard(rw_lock);
        if (auto it = music_streams.find(name); it != music_streams.end()) {
            yd::atomic_ref<float>(it->second.pitch).store(pitch, std::memory_order_relaxed);
        }
        return;
    }
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    auto it = sounds.find(name);
    if (it != sounds.end()) {
        for (auto* voice : sound_playbacks(it->second, name)) {
            if (voice) {
                yd::atomic_ref<float>(voice->pitch).store(pitch, std::memory_order_relaxed);
            }
        }
    } else {
        spdlog::warn("Sound {} not found", name);
    }
}

float AudioEngine::get_sound_pitch(const std::string& name) const {
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    if (auto it = music_streams.find(name); it != music_streams.end()) {
        return yd::atomic_ref<float>(const_cast<float&>(it->second.pitch)).load(std::memory_order_relaxed);
    }
    if (auto it = sounds.find(name); it != sounds.end()) {
        return yd::atomic_ref<float>(const_cast<float&>(it->second.pitch)).load(std::memory_order_relaxed);
    }
    return 1.0f;
}

float AudioEngine::get_sound_time_played(const std::string& name) const {
    if (is_streamed_sound(name)) {
        return get_music_time_played(name);
    }
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    auto it = sounds.find(name);
    if (it != sounds.end()) {
        const int player = sound_player(name);
        const SoundPlayback& voice =
            player < 0 ? static_cast<const SoundPlayback&>(it->second) : it->second.player_playback[player];
        unsigned int frame = yd::atomic_ref<unsigned int>(const_cast<unsigned int&>(voice.current_frame))
                                 .load(std::memory_order_relaxed);
        return static_cast<float>(frame) / static_cast<float>(target_sample_rate);
    }
    spdlog::warn("Sound {} not found", name);
    return 0.0f;
}

float AudioEngine::get_sound_time_length(const std::string& name) const {
    if (is_streamed_sound(name)) {
        return get_music_time_length(name);
    }
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    auto it = sounds.find(name);
    if (it != sounds.end()) {
        return static_cast<float>(it->second.frame_count) / static_cast<float>(target_sample_rate);
    }
    spdlog::warn("Sound {} not found", name);
    return 0.0f;
}

void AudioEngine::seek_sound(const std::string& name, float position) {
    if (is_streamed_sound(name)) {
        seek_music_stream(name, position);
        return;
    }
    std::unique_lock<std::shared_mutex> guard(rw_lock);
    auto it = sounds.find(name);
    if (it != sounds.end()) {
        sound& snd = it->second;
        unsigned int frame =
            static_cast<unsigned int>(std::max(position, 0.0f) * static_cast<float>(target_sample_rate));
        for (auto* voice : sound_playbacks(snd, name)) {
            if (voice) {
                yd::atomic_ref<bool>(voice->restart).store(false);
                yd::atomic_ref<unsigned int>(voice->current_frame)
                    .store(std::min(frame, snd.frame_count), std::memory_order_relaxed);
                yd::atomic_ref<float>(voice->frame_frac).store(0.0f, std::memory_order_relaxed);
            }
        }
    } else {
        spdlog::warn("Sound {} not found", name);
    }
}

bool AudioEngine::prepare_nus3bank_pcm(const fs::path& file_path, PreparedPCM& out, bool quick_resample) {
#ifdef SUPPORT_FUMEN
    gen4::DecodedAudio decoded;
    if (!decode_bank(file_path, decoded)) {
        return false;
    }

    unsigned int frames = static_cast<unsigned int>(decoded.frame_count());
    unsigned int rate = static_cast<unsigned int>(decoded.sample_rate);
    float* data = adopt_decoded_pcm(decoded.samples, decoded.channels, frames, rate, target_sample_rate,
                                    quick_resample ? SRC_LINEAR : SRC_SINC_FASTEST);
    if (!data) {
        return false;
    }

    out.data.reset(data);
    out.frames = frames;
    out.rate = rate;
    out.channels = decoded.channels;
    out.preview_ms = decoded.preview_ms;
    out.source_path = file_path.string();
    return true;
#else
    (void)file_path;
    (void)out;
    (void)quick_resample;
    return false;
#endif
}

bool AudioEngine::prepare_music_pcm(const fs::path& file_path, PreparedPCM& out, const std::atomic<bool>& cancelled) {
#ifndef YATAIDON_HAS_FFMPEG
    (void)file_path;
    (void)out;
    (void)cancelled;
    return false;
#else
    if (cancelled.load(std::memory_order_relaxed)) {
        return false;
    }
    float* data = nullptr;
    sf_count_t frames = 0;
    unsigned rate = 0, channels = 0;
    if (!ffmpeg_decode_float(file_path, &data, &frames, &rate, &channels, static_cast<unsigned int>(target_sample_rate),
                             &cancelled)) {
        return false;
    }
    out.data.reset(data);
    out.frames = static_cast<unsigned>(frames);
    out.rate = rate;
    out.channels = static_cast<int>(channels);
    out.source_path = file_path.string();
    return !cancelled.load(std::memory_order_relaxed);
#endif
}

std::string AudioEngine::load_music_stream_prepared(PreparedPCM&& pcm, const std::string& name) {
    if (!pcm.data || pcm.frames == 0 || pcm.channels <= 0) {
        return "";
    }

    music mus{};
    mus.file_info.channels = pcm.channels;
    mus.file_info.samplerate = static_cast<int>(pcm.rate);
    mus.file_path = pcm.source_path;
    mus.normalization_gain = name == "preview" ? loaded_song_gain(pcm.source_path) : 1.0f;
    mus.pcm_data = pcm.data.release();
    mus.pcm_total_frames = pcm.frames;
    mus.buffer_size = 4096;
    mus.stream_buffer = new float[mus.buffer_size * pcm.channels];
    unload_music_stream(name);
    {
        std::unique_lock<std::shared_mutex> guard(rw_lock);
        music_streams[name] = mus;
    }
    spdlog::info("Loaded prepared music stream: {} ({} frames, {} Hz, {} ch)", name, pcm.frames, pcm.rate,
                 pcm.channels);
    return name;
}

// A file stream is decoded and resampled inside the audio callback, a buffer at a time: small, so that no single
// callback takes long.
static constexpr unsigned int STREAM_BUFFER_FRAMES = 512;

SNDFILE* AudioEngine::open_with_sndfile(const fs::path& file_path, SF_INFO& info) const {
    info = SF_INFO{};
    SNDFILE* file = nullptr;
#ifdef _WIN32
    file = sf_wchar_open(file_path.wstring().c_str(), SFM_READ, &info);
#endif
    if (!file) {
#ifdef YATAIDON_SNDFILE_PCM_ONLY
        const auto ext = file_path.extension().string();
        if (ext == ".wav" || ext == ".aif" || ext == ".aiff")
#endif
            file = sf_open(path_to_string(file_path).c_str(), SFM_READ, &info);
    }
    if (file && song_loudness::mixed_by_ffmpeg(info.channels, info.format)) {
        sf_close(file);
        file = nullptr;
    }
    return file;
}

bool AudioEngine::can_stream([[maybe_unused]] const fs::path& file_path) const {
#ifndef YATAIDON_HAS_FFMPEG
    return STREAMS_EVERYTHING;
#else
    SF_INFO info;
    SNDFILE* file = open_with_sndfile(file_path, info);
    if (file) {
        sf_close(file);
    }
    return file != nullptr;
#endif
}

std::string AudioEngine::load_music_stream(const fs::path& file_path, const std::string& name) {
    try {
#ifdef SUPPORT_FUMEN
        if (is_bank_file(file_path)) {
            PreparedPCM pcm;
            if (!prepare_nus3bank_pcm(file_path, pcm)) {
                return "";
            }
            return load_music_stream_prepared(std::move(pcm), name);
        }
#endif

        SF_INFO file_info;
        SNDFILE* file = open_with_sndfile(file_path, file_info);
        if (!file) {
#ifdef YATAIDON_HAS_FFMPEG // FFmpeg decodes what libsndfile cannot
            float* ff_data = nullptr;
            sf_count_t ff_frames = 0;
            unsigned int ff_rate = 0, ff_ch = 0;
            if (!ffmpeg_decode_float(file_path, &ff_data, &ff_frames, &ff_rate, &ff_ch,
                                     static_cast<unsigned int>(target_sample_rate))) {
                spdlog::error("Failed to open music file: {} - {} (ffmpeg fallback also failed)", file_path.string(),
                              sf_strerror(nullptr));
                return "";
            }

            music mus{};
            mus.file_info.channels = static_cast<int>(ff_ch);
            mus.file_info.samplerate = static_cast<int>(ff_rate);
            mus.file_path = file_path.string();
            mus.normalization_gain = name == "preview" ? loaded_song_gain(file_path) : 1.0f;
            mus.pcm_data = ff_data;
            mus.pcm_total_frames = ff_frames;
            mus.buffer_size = 4096;
            mus.stream_buffer = new float[mus.buffer_size * ff_ch];
            unload_music_stream(name);
            {
                std::unique_lock<std::shared_mutex> guard(rw_lock);
                music_streams[name] = mus;
            }
            spdlog::debug("Loaded music stream (ffmpeg): {} ({} frames, {} Hz, {} ch)", name, ff_frames, ff_rate,
                          ff_ch);
            return name;
#else
            spdlog::error("Failed to open music file: {} - {}", file_path.string(), sf_strerror(nullptr));
            return "";
#endif
        }

        music mus{};
        mus.file_handle = file;
        mus.file_info = file_info;
        mus.file_path = file_path.string();
        mus.normalization_gain = name == "preview" ? loaded_song_gain(file_path) : 1.0f;

        mus.buffer_size = STREAM_BUFFER_FRAMES;
        mus.stream_buffer = new float[mus.buffer_size * file_info.channels];

        if (file_info.samplerate != target_sample_rate) {
            int error;
            mus.resampler = src_new(SRC_SINC_FASTEST, file_info.channels, &error);
            if (!mus.resampler) {
                spdlog::error("Failed to create resampler for music stream {}: {}", name, src_strerror(error));
                sf_close(file);
                delete[] mus.stream_buffer;
                return "";
            }

            double ratio = target_sample_rate / file_info.samplerate;
            unsigned int resample_buffer_size = static_cast<unsigned int>(mus.buffer_size * ratio) + 256;
            mus.resample_buffer = new float[resample_buffer_size * file_info.channels];

            spdlog::info("Music stream {} will be resampled from {} Hz to {} Hz", name, file_info.samplerate,
                         target_sample_rate);
        }

        unload_music_stream(name);
        {
            std::unique_lock<std::shared_mutex> guard(rw_lock);
            music_streams[name] = mus;
        }

        spdlog::debug("Loaded music stream: {} ({} frames, {} Hz, {} channels)", name, file_info.frames,
                      file_info.samplerate, file_info.channels);

        return name;

    } catch (const std::exception& e) {
        spdlog::error("Error loading music stream {}: {}", file_path.string(), e.what());
        return "";
    }
}

#ifdef YATAIDON_HAS_FFMPEG
std::string AudioEngine::load_music_stream_memory(const av::AVAudioStream& audio_stream, const std::string& name) {
    try {
        std::vector<uint8_t> encoded = audio_stream.encoded_bytes();
        if (encoded.empty()) {
            spdlog::error("load_music_stream_memory: no audio data for stream '{}'", name);
            return "";
        }

        // Build the struct and move it into the map BEFORE opening the sndfile
        // handle, so that vio_cursor lives at its final stable address when
        // sf_open_virtual stores a pointer to it.
        music mus{};
        mus.memory_buffer = std::make_shared<std::vector<uint8_t>>(std::move(encoded));
        mus.file_path = "<memory:" + name + ">";
        mus.buffer_size = STREAM_BUFFER_FRAMES;

        std::unique_lock<std::shared_mutex> guard(rw_lock);
        if (auto previous = music_streams.extract(name)) {
            free_music_stream(previous.mapped()); // handle/buffers/resampler
        }
        music& stored = music_streams[name] = std::move(mus); // reference into the map â€“ stable address

        // vio_cursor now lives inside the map entry and will never move again.
        stored.vio_cursor = VirtualFile{stored.memory_buffer, 0};

        SF_VIRTUAL_IO vio{};
        vio.get_filelen = vf_get_filelen;
        vio.seek = vf_seek;
        vio.read = vf_read;
        vio.write = vf_write;
        vio.tell = vf_tell;

        SF_INFO file_info{};
        std::memset(&file_info, 0, sizeof(SF_INFO));

        stored.file_handle = sf_open_virtual(&vio, SFM_READ, &file_info, &stored.vio_cursor);
        if (!stored.file_handle) {
            spdlog::error("load_music_stream_memory: sf_open_virtual failed for '{}': {}", name, sf_strerror(nullptr));
            music_streams.erase(name);
            return "";
        }

        stored.file_info = file_info;
        stored.stream_buffer = new float[stored.buffer_size * file_info.channels];

        if (file_info.samplerate != target_sample_rate) {
            int error;
            stored.resampler = src_new(SRC_SINC_FASTEST, file_info.channels, &error);
            if (!stored.resampler) {
                spdlog::error("Failed to create resampler for memory stream '{}': {}", name, src_strerror(error));
                sf_close(stored.file_handle);
                delete[] stored.stream_buffer;
                music_streams.erase(name);
                return "";
            }
            double ratio = target_sample_rate / file_info.samplerate;
            unsigned int resample_buf_size = static_cast<unsigned int>(stored.buffer_size * ratio) + 256;
            stored.resample_buffer = new float[resample_buf_size * file_info.channels];
            spdlog::info("Memory music stream '{}' will be resampled from {} Hz to {} Hz", name, file_info.samplerate,
                         target_sample_rate);
        }

        spdlog::debug("Loaded memory music stream: '{}' ({} frames, {} Hz, {} channels)", name, file_info.frames,
                      file_info.samplerate, file_info.channels);
        return name;

    } catch (const std::exception& e) {
        spdlog::error("Error loading memory music stream '{}': {}", name, e.what());
        return "";
    }
}
#endif // YATAIDON_HAS_FFMPEG

void AudioEngine::play_music_stream(const std::string& name, VolumePreset volume_preset) {
    std::unique_lock<std::shared_mutex> guard(rw_lock);
    auto it = music_streams.find(name);
    if (it != music_streams.end()) {
        music& mus = it->second;

        if (volume_preset != VolumePreset::NONE) {
            const float volume = get_preset_volume(volume_presets, volume_preset);
            yd::atomic_ref<float>(mus.volume).store(volume, std::memory_order_relaxed);
        }

        yd::atomic_ref<unsigned long long>(mus.current_frame).store(0, std::memory_order_relaxed);
        yd::atomic_ref<bool>(mus.is_playing).store(true, std::memory_order_release);
    } else {
        spdlog::warn("Sound {} not found", name);
    }
}

float AudioEngine::get_music_time_length(const std::string& name) const {
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    auto it = music_streams.find(name);
    if (it != music_streams.end()) {
        if (it->second.pcm_data) {
            return static_cast<float>(it->second.pcm_total_frames) / static_cast<float>(target_sample_rate);
        }
        // file_info.frames/samplerate are in the source file's own rate --
        // pcm_data above is already resampled to target_sample_rate, but
        // this file-backed stream is not.
        return static_cast<float>(it->second.file_info.frames) / static_cast<float>(it->second.file_info.samplerate);
    }
    spdlog::warn("Music stream {} not found", name);
    return 0.0f;
}

float AudioEngine::get_music_time_played(const std::string& name) const {
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    auto it = music_streams.find(name);
    if (it != music_streams.end()) {
        unsigned long long frame =
            yd::atomic_ref<unsigned long long>(const_cast<unsigned long long&>(it->second.current_frame))
                .load(std::memory_order_relaxed);
        return static_cast<float>(frame) / static_cast<float>(target_sample_rate);
    }
    spdlog::warn("Music stream {} not found", name);
    return 0.0f;
}

void AudioEngine::set_music_volume(const std::string& name, float volume) {
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    auto it = music_streams.find(name);
    if (it != music_streams.end()) {
        yd::atomic_ref<float>(it->second.volume).store(std::clamp(volume, 0.0f, 1.0f), std::memory_order_relaxed);
    } else {
        spdlog::warn("Sound {} not found", name);
    }
}

bool AudioEngine::is_music_stream_valid(const std::string& name) const {
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    return music_streams.contains(name);
}

bool AudioEngine::is_music_stream_playing(const std::string& name) const {
    std::shared_lock<std::shared_mutex> guard(rw_lock);
    auto it = music_streams.find(name);
    if (it != music_streams.end()) {
        return yd::atomic_ref<bool>(const_cast<bool&>(it->second.is_playing)).load(std::memory_order_relaxed);
    }
    spdlog::warn("Sound {} not found", name);
    return false;
}

void AudioEngine::stop_music_stream(const std::string& name) {
    std::unique_lock<std::shared_mutex> guard(rw_lock);
    auto it = music_streams.find(name);
    if (it != music_streams.end()) {
        music& mus = it->second;
        mus.is_playing = false;
        mus.current_frame = 0;
        mus.frame_frac = 0.0f;
        mus.buffer_position = 0;
        mus.frames_in_buffer = 0;

        if (mus.file_handle) {
            sf_seek(mus.file_handle, 0, SEEK_SET);
            if (mus.resampler) {
                src_reset(mus.resampler);
            }
        }
    } else {
        spdlog::warn("Music stream {} not found", name);
    }
}

void AudioEngine::unload_music_stream(const std::string& name) {
    decltype(music_streams)::node_type unloaded;
    {
        std::unique_lock<std::shared_mutex> guard(rw_lock);
        unloaded = music_streams.extract(name);
        streamed_sounds.erase(name);
    }
    // Closing the file can take a while, and the mixer waits for whoever holds the lock.
    if (unloaded) {
        free_music_stream(unloaded.mapped());
        spdlog::debug("Unloaded music stream: {}", name);
    }
}

void AudioEngine::unload_all_music() {
    std::vector<std::string> names;
    {
        std::shared_lock<std::shared_mutex> guard(rw_lock);
        names.reserve(music_streams.size());
        for (const auto& [name, _] : music_streams) {
            names.push_back(name);
        }
    }

    for (const auto& name : names) {
        unload_music_stream(name);
    }

    spdlog::info("All music streams unloaded");
}

void AudioEngine::seek_music_stream(const std::string& name, float position) {
    std::unique_lock<std::shared_mutex> guard(rw_lock);
    auto it = music_streams.find(name);
    if (it != music_streams.end()) {
        music& mus = it->second;

        if (mus.file_handle) {
            sf_count_t frame_position = static_cast<sf_count_t>(position * mus.file_info.samplerate);

            frame_position = std::max<sf_count_t>(frame_position, 0);
            if (frame_position >= mus.file_info.frames) {
                frame_position = mus.file_info.frames - 1;
            }

            sf_seek(mus.file_handle, frame_position, SEEK_SET);
            if (mus.resampler) {
                src_reset(mus.resampler);
            }

            mus.buffer_position = 0;
            mus.frames_in_buffer = 0;
            mus.frame_frac = 0.0f;
            mus.current_frame =
                static_cast<unsigned long long>(std::max(position, 0.0f) * static_cast<float>(target_sample_rate));
        } else if (mus.pcm_data) {
            unsigned long long frame_pos =
                static_cast<unsigned long long>(std::max(position, 0.0f) * static_cast<float>(target_sample_rate));
            frame_pos = std::min(frame_pos, static_cast<unsigned long long>(mus.pcm_total_frames));
            yd::atomic_ref<unsigned long long>(mus.current_frame).store(frame_pos, std::memory_order_relaxed);
            mus.buffer_position = 0;
            mus.frames_in_buffer = 0;
        }
    } else {
        spdlog::warn("Music stream {} not found", name);
    }
}

AudioEngine audio;
