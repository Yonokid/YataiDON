// threadCreate, not std::thread: threads.c moves a std::thread's priority up and down, the opposite of what sound
// needs.

#include "audio_ndsp.h"

#include <3ds.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <spdlog/spdlog.h>
#include <vector>

#include "../../../src/libs/notify.h"
#include "drum_sound.h"
#include "sound_files.h"

namespace {

    constexpr int CHANNEL = 0;
    constexpr int BUFFERS = 8;
    // With too little the DSP runs dry when the thread is late; every millisecond is one between the mixer's clock and
    // the speaker.
    constexpr double QUEUE_MS = 24.0;
    constexpr unsigned long MIN_FRAMES = 256;
    constexpr unsigned long MAX_FRAMES = 2048;
    constexpr size_t STACK = 64 * 1024;
    // The DSP takes sound in once a frame of 160 samples and puts it out about one and a half frames later. An
    // estimate: the console has not been measured with a microphone.
    constexpr double DSP_FRAME_MS = 160.0 * 1000.0 / 32728.0;
    constexpr double DSP_OUT_MS = 1.5 * DSP_FRAME_MS;
    // Above the main thread (0x30), the workers and the sound feeders; below the DSP's own thread and the touch
    // sampler (both 0x18, both brief).
    constexpr s32 PRIORITY = 0x1A;

    struct Device {
        PlatformMixCallback mix = nullptr;
        void* context = nullptr;
        double sample_rate = 0.0;
        unsigned long frames = 0;
        const std::atomic<bool>* suspended = nullptr;
        bool dsp = false;
        int queue_ahead = 2;
        Thread thread = nullptr;
        LightEvent wake;
        std::atomic<bool> running{true};
        ndspWaveBuf wave[BUFFERS] = {};
        s16* pcm = nullptr; // BUFFERS buffers, linear memory
        std::vector<float> mixed;
    };

    Device* current = nullptr;

    constexpr Result NO_FIRMWARE = MAKERESULT(RL_PERMANENT, RS_NOTFOUND, RM_DSP, RD_NOT_FOUND);
    const char* no_sound = nullptr;
    constexpr const char* NOT_STARTED = "No sound: the sound chip did not start";

    void dsp_frame(void* device) {
        LightEvent_Signal(&static_cast<Device*>(device)->wake);
    }

    // std::lrintf(sample * 32767), without the library call: the instruction rounds as lrintf does, by the thread's
    // rounding mode. The mixer's output lies in -1..1 already; the saturation only keeps a mistake there from wrapping.
    s16 to_pcm16(float sample) {
        s32 value;
        asm("vcvtr.s32.f32 %0, %1" : "=t"(value) : "t"(sample * 32767.0f));
        asm("ssat %0, #16, %0" : "+r"(value) : : "cc");
        return static_cast<s16>(value);
    }

    void mix_into(Device& device, s16* out) {
        device.mix(device.mixed.data(), static_cast<unsigned int>(device.frames), device.context);
        if (out == nullptr) {
            return;
        }
        const float* in = device.mixed.data();
        for (size_t i = 0; i < device.frames * 2; i++) {
            out[i] = to_pcm16(in[i]);
        }
    }

    int buffers_waiting(const Device& device) {
        int waiting = 0;
        for (const ndspWaveBuf& wave : device.wave) {
            waiting += wave.status == NDSP_WBUF_QUEUED || wave.status == NDSP_WBUF_PLAYING;
        }
        return waiting;
    }

    void dsp_thread(void* argument) {
        Device& device = *static_cast<Device*>(argument);
        sound_files::this_is_the_mixer_thread();
        while (device.running.load(std::memory_order_relaxed)) {
            LightEvent_Wait(&device.wake);
            if (!device.running.load(std::memory_order_relaxed) || device.suspended->load(std::memory_order_relaxed)) {
                continue;
            }
            int waiting = buffers_waiting(device);
            for (ndspWaveBuf& wave : device.wave) {
                if (waiting >= device.queue_ahead) {
                    break;
                }
                if (wave.status == NDSP_WBUF_QUEUED || wave.status == NDSP_WBUF_PLAYING) {
                    continue;
                }
                mix_into(device, wave.data_pcm16);
                DSP_FlushDataCache(wave.data_pcm16, device.frames * 2 * sizeof(s16));
                ndspChnWaveBufAdd(CHANNEL, &wave);
                waiting++;
            }
        }
    }

    void silent_thread(void* argument) {
        Device& device = *static_cast<Device*>(argument);
        sound_files::this_is_the_mixer_thread();
        // Each buffer has its own time to be mixed at: a sleep of one buffer's length after each mix ran 2 % slow.
        const double period = SYSCLOCK_ARM11 * static_cast<double>(device.frames) / device.sample_rate;
        constexpr double TOO_LATE = 0.05 * SYSCLOCK_ARM11;
        double next = static_cast<double>(svcGetSystemTick());
        while (device.running.load(std::memory_order_relaxed)) {
            if (!device.suspended->load(std::memory_order_relaxed)) {
                mix_into(device, nullptr);
            }
            next += period;
            const double now = static_cast<double>(svcGetSystemTick());
            if (now - next > TOO_LATE) {
                next = now;
            }
            if (next > now) {
                svcSleepThread(static_cast<s64>((next - now) * 1e9 / SYSCLOCK_ARM11));
            }
        }
    }

    bool start_dsp(Device& device) {
        const Result result = ndspInit();
        if (R_FAILED(result)) {
            const bool missing = result == NO_FIRMWARE;
            no_sound = missing ? "No sound: DSP firmware missing (sdmc:/3ds/dspfirm.cdc)" : NOT_STARTED;
            spdlog::error("No sound: the DSP did not start ({:08X}){}", static_cast<u32>(result),
                          missing ? ". The console's DSP firmware is not at sdmc:/3ds/dspfirm.cdc" : "");
            return false;
        }
        device.pcm = static_cast<s16*>(linearAlloc(BUFFERS * device.frames * 2 * sizeof(s16)));
        if (device.pcm == nullptr) {
            no_sound = NOT_STARTED;
            spdlog::error("No sound: no linear memory for the sound buffers");
            ndspExit();
            return false;
        }
        std::memset(device.pcm, 0, BUFFERS * device.frames * 2 * sizeof(s16));
        ndspSetOutputMode(NDSP_OUTPUT_STEREO);
        ndspChnReset(CHANNEL);
        ndspChnSetInterp(CHANNEL, NDSP_INTERP_POLYPHASE);
        ndspChnSetRate(CHANNEL, static_cast<float>(device.sample_rate));
        ndspChnSetFormat(CHANNEL, NDSP_FORMAT_STEREO_PCM16);
        float volumes[12] = {};
        volumes[0] = volumes[1] = 1.0f;
        ndspChnSetMix(CHANNEL, volumes);
        for (int i = 0; i < BUFFERS; i++) {
            device.wave[i].data_pcm16 = device.pcm + static_cast<size_t>(i) * device.frames * 2;
            device.wave[i].nsamples = device.frames;
            device.wave[i].status = NDSP_WBUF_FREE;
        }
        drum_sound::open(static_cast<float>(device.sample_rate), *device.suspended);
        ndspSetCallback(dsp_frame, &device);
        return true;
    }

} // namespace

PlatformAudioDevice* audio_ndsp::open(PlatformMixCallback mix, void* context, double& sample_rate,
                                      unsigned long& frames, const std::atomic<bool>& suspended) {
    auto* device = new Device();
    device->mix = mix;
    device->context = context;
    device->sample_rate = sample_rate;
    device->frames = std::clamp(frames, MIN_FRAMES, MAX_FRAMES);
    device->queue_ahead =
        std::clamp(static_cast<int>(std::ceil(QUEUE_MS * sample_rate / 1000.0 / static_cast<double>(device->frames))),
                   2, BUFFERS - 1);
    device->suspended = &suspended;
    device->mixed.assign(device->frames * 2, 0.0f);
    sound_files::set_mixer_rate(static_cast<int>(sample_rate));
    LightEvent_Init(&device->wake, RESET_ONESHOT);
    no_sound = nullptr;
    device->dsp = start_dsp(*device);
    const ThreadFunc entry = device->dsp ? dsp_thread : silent_thread;
    device->thread = threadCreate(entry, device, STACK, PRIORITY, 2, false);
    if (device->thread == nullptr) {
        device->thread = threadCreate(entry, device, STACK, PRIORITY, -2, false);
    }
    if (device->thread == nullptr) {
        no_sound = NOT_STARTED;
        spdlog::error("No sound: the sound thread could not be created");
        if (device->dsp) {
            ndspSetCallback(nullptr, nullptr);
            drum_sound::close();
            ndspExit();
            linearFree(device->pcm);
        }
        delete device;
        return nullptr;
    }
    frames = device->frames;
    current = device;
    std::printf("sound: %s, mixer at %.0f Hz, %lu frames a buffer, %d buffers ahead (%.0f ms)\n",
                device->dsp ? "DSP started" : "silent", device->sample_rate, device->frames, device->queue_ahead,
                1000.0 * device->queue_ahead * static_cast<double>(device->frames) / device->sample_rate);
    return reinterpret_cast<PlatformAudioDevice*>(device);
}

void audio_ndsp::close(PlatformAudioDevice* handle) {
    auto* device = reinterpret_cast<Device*>(handle);
    if (device == nullptr) {
        return;
    }
    // The device closes when the skin reloads, which needs one 7 MB block: the heap can run out there.
    sound_files::release_kept();
    if (current == device) {
        current = nullptr;
    }
    device->running = false;
    if (device->dsp) {
        ndspSetCallback(nullptr, nullptr);
        drum_sound::close();
    }
    LightEvent_Signal(&device->wake);
    threadJoin(device->thread, U64_MAX);
    threadFree(device->thread);
    if (device->dsp) {
        ndspChnWaveBufClear(CHANNEL);
        ndspExit();
        linearFree(device->pcm);
    }
    delete device;
}

void audio_ndsp::tell_player(const std::string& screen) {
    static bool told = false;
    static int frames = 0;
    if (no_sound == nullptr || told || (screen != "TITLE" && screen != "ENTRY")) {
        return;
    }
    if (++frames == 60) {
        notify(no_sound);
        told = true;
    }
}

double audio_ndsp::song_lag_ms() {
    const Device* device = current;
    if (device == nullptr || !device->dsp) {
        return 0.0;
    }
    // Filled once a DSP frame by whole buffers: on average one DSP frame less than all of it waits.
    const double queued =
        1000.0 * device->queue_ahead * static_cast<double>(device->frames) / device->sample_rate - DSP_FRAME_MS;
    // On the DSP a drum sound waits half a frame, then takes the DSP's own time as well.
    return drum_sound::on_chip() ? queued + DSP_OUT_MS : queued - 0.5 * DSP_FRAME_MS;
}
