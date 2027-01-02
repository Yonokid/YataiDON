#include "drum_sound.h"

#include <3ds.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

    constexpr int TURNS = 2;
    constexpr int DSP_FIRST = 1;
    constexpr int DSP_CHANNELS = drum_sound::VOICES * TURNS;
    // Every hit takes the channels that have been quiet longest: a stopped channel fades out for some 17 ms, and a
    // sound started on it meanwhile is not heard.
    constexpr size_t FEWEST_CHANNELS = 8;
    constexpr u64 FADE_TICKS = SYSCLOCK_ARM11 / 1000 * 25;
    // CSND's own output rate, so its samples need no interpolating.
    constexpr u32 CHIP_TIMER = 2048;
    constexpr double CHIP_RATE = 67027964.0 / CHIP_TIMER;
    constexpr u32 FULL_VOLUME = 0x8000;
    constexpr float LONGEST_SECONDS = 3.0f;

    struct Samples {
        s16* data = nullptr;
        size_t room = 0;

        bool make_room(size_t count) {
            if (room < count) {
                linearFree(data);
                data = static_cast<s16*>(linearAlloc(count * sizeof(s16)));
                room = data != nullptr ? count : 0;
            }
            return data != nullptr;
        }
        void release() {
            linearFree(data);
            *this = {};
        }
    };

    struct Voice {
        u32 dsp_frames = 0, chip_frames = 0;
        Samples dsp;
        Samples chip;
        bool two_sides = false;
        ndspWaveBuf wave[TURNS] = {};
        int turn = 0;
        int chip_on[2] = {-1, -1};
        bool chip_used = false;
        u64 content = 0;
    };

    Voice voices[drum_sound::VOICES];
    LightLock voice_lock = 1; // open, as LightLock_Init leaves it. Held shortly by the main, input and DSP threads.
    const std::atomic<bool>* suspended_flag = nullptr;
    float given_rate = 44100.0f;
    bool opened = false, has_chip = false;
    std::atomic<bool> use_chip{false};
    struct ChipChannel {
        u32 number = 0;
        u64 quiet_from = 0;
    };
    std::array<ChipChannel, 32> chip_channels{};
    size_t chip_channel_count = 0;

    int dsp_channel(int voice, int turn) {
        return DSP_FIRST + voice * TURNS + turn;
    }

    // voice_lock held. A voice whose sound ended there by itself still names the channel: it has to forget it, or it
    // would stop the sound about to start.
    int take_chip_channel(u64 until) {
        const auto end = chip_channels.begin() + static_cast<ptrdiff_t>(chip_channel_count);
        const auto found = std::ranges::min_element(chip_channels.begin(), end, {}, &ChipChannel::quiet_from);
        found->quiet_from = until;
        const auto channel = static_cast<int>(found - chip_channels.begin());
        for (Voice& voice : voices) {
            std::ranges::replace(voice.chip_on, channel, -1);
        }
        return channel;
    }

    // voice_lock held.
    void stop_on_chip(Voice& voice, u64 now) {
        for (int& on : voice.chip_on) {
            if (on >= 0 && chip_channels[static_cast<size_t>(on)].quiet_from > now) {
                CSND_SetPlayState(chip_channels[static_cast<size_t>(on)].number, 0);
                chip_channels[static_cast<size_t>(on)].quiet_from = now + FADE_TICKS;
            }
            on = -1;
        }
    }

    s16 to_s16(float value) {
        return static_cast<s16>(std::lrintf(std::clamp(value, -1.0f, 1.0f) * 32767.0f));
    }

    u64 hash_of(std::span<const float> samples) {
        u64 value = 0xCBF29CE484222325ULL ^ samples.size();
        const auto* words = reinterpret_cast<const u32*>(samples.data());
        for (size_t i = 0; i < samples.size(); i++) {
            value = (value ^ words[i]) * 0x100000001B3ULL;
        }
        return value;
    }

    void resample(std::span<const float> stereo, int side, s16* out, size_t out_frames) {
        constexpr int REACH = 14, PHASES = 128;
        static std::vector<float> table;
        static float table_rate = 0.0f;
        const double step = static_cast<double>(given_rate) / CHIP_RATE;
        if (table_rate != given_rate) {
            const double cutoff = std::min(1.0, 0.94 / step);
            table.assign(static_cast<size_t>(PHASES + 1) * 2 * REACH, 0.0f);
            for (int phase = 0; phase <= PHASES; phase++) {
                float* row = &table[static_cast<size_t>(phase) * 2 * REACH];
                double sum = 0.0;
                for (int tap = 0; tap < 2 * REACH; tap++) {
                    const double x = tap - (REACH - 1) - static_cast<double>(phase) / PHASES;
                    const double angle = M_PI * x * cutoff;
                    const double window = 0.5 + 0.5 * std::cos(M_PI * std::clamp(x / REACH, -1.0, 1.0));
                    const double value = (std::fabs(x) < 1e-9 ? 1.0 : std::sin(angle) / angle) * window;
                    row[tap] = static_cast<float>(value);
                    sum += value;
                }
                for (int tap = 0; tap < 2 * REACH; tap++) {
                    row[tap] = static_cast<float>(row[tap] / sum);
                }
            }
            table_rate = given_rate;
        }
        const auto frames = static_cast<int>(stereo.size() / 2);
        for (size_t i = 0; i < out_frames; i++) {
            const double at = static_cast<double>(i) * step;
            const int whole = static_cast<int>(at);
            const auto phase = static_cast<int>((at - whole) * PHASES + 0.5);
            const float* row = &table[static_cast<size_t>(phase) * 2 * REACH];
            const int first = whole - (REACH - 1);
            float sum = 0.0f;
            for (int tap = std::max(0, -first); tap < 2 * REACH && first + tap < frames; tap++) {
                sum += row[tap] * stereo[static_cast<size_t>(first + tap) * 2 + static_cast<size_t>(side)];
            }
            out[i] = to_s16(sum);
        }
    }

    // voice_lock held.
    void silence(int index) {
        Voice& voice = voices[index];
        for (int turn = 0; turn < TURNS; turn++) {
            ndspChnWaveBufClear(dsp_channel(index, turn));
        }
        if (has_chip) {
            stop_on_chip(voice, svcGetSystemTick());
            csndExecCmds(true); // the memory may be rewritten or freed after this
        }
    }

    // voice_lock held.
    bool start_on_chip(int index) {
        Voice& voice = voices[index];
        const u32 paddr = osConvertVirtToPhys(voice.chip.data);
        const u32 bytes = voice.chip_frames * sizeof(s16);
        const u32 flags = SOUND_ONE_SHOT | SOUND_FORMAT_16BIT | SOUND_ENABLE | (CHIP_TIMER << 16);
        const u64 now = svcGetSystemTick();
        const u64 ends = now + static_cast<u64>(voice.chip_frames * (SYSCLOCK_ARM11 / CHIP_RATE));
        const int left = take_chip_channel(ends);
        const int right = voice.two_sides ? take_chip_channel(ends) : -1;
        CSND_SetChnRegs(flags | SOUND_CHANNEL(chip_channels[static_cast<size_t>(left)].number), paddr, paddr, bytes,
                        voice.two_sides ? FULL_VOLUME : FULL_VOLUME | (FULL_VOLUME << 16), 0);
        if (right >= 0) {
            CSND_SetChnRegs(flags | SOUND_CHANNEL(chip_channels[static_cast<size_t>(right)].number), paddr + bytes,
                            paddr + bytes, bytes, FULL_VOLUME << 16, 0);
        }
        stop_on_chip(voice, now);
        voice.chip_on[0] = left;
        voice.chip_on[1] = right;
        voice.chip_used = true;
        return R_SUCCEEDED(csndExecCmds(false));
    }

    // voice_lock held.
    void start_on_dsp(int index) {
        Voice& voice = voices[index];
        ndspChnWaveBufClear(dsp_channel(index, voice.turn));
        voice.turn ^= 1;
        ndspChnWaveBufClear(dsp_channel(index, voice.turn));
        ndspChnWaveBufAdd(dsp_channel(index, voice.turn), &voice.wave[voice.turn]);
    }

    bool open_chip() {
        const Result result = csndInit();
        if (R_FAILED(result)) {
            std::printf("drum: CSND did not start (%08lX), so the drum plays on the DSP\n",
                        static_cast<unsigned long>(result));
            return false;
        }
        chip_channel_count = 0;
        for (int channel = 31; channel >= 0; channel--) {
            if ((csndChannels & BIT(channel)) != 0) {
                chip_channels[chip_channel_count++] = {static_cast<u32>(channel), 0};
            }
        }
        std::printf("drum: %u CSND channels\n", static_cast<unsigned>(chip_channel_count));
        if (chip_channel_count < FEWEST_CHANNELS) {
            std::printf("drum: too few, so it plays on the DSP\n");
            csndExit();
            return false;
        }
        return true;
    }

} // namespace

void drum_sound::open(float rate, const std::atomic<bool>& suspended) {
    float volumes[12] = {};
    volumes[0] = volumes[1] = 1.0f;
    for (int channel = DSP_FIRST; channel < DSP_FIRST + DSP_CHANNELS; channel++) {
        ndspChnReset(channel);
        ndspChnSetInterp(channel, NDSP_INTERP_POLYPHASE);
        ndspChnSetRate(channel, rate);
        ndspChnSetFormat(channel, NDSP_FORMAT_STEREO_PCM16);
        ndspChnSetMix(channel, volumes);
    }
    LightLock_Lock(&voice_lock);
    given_rate = rate;
    suspended_flag = &suspended;
    has_chip = use_chip = open_chip();
    opened = true;
    LightLock_Unlock(&voice_lock);
    std::printf("drum: plays on %s\n", use_chip ? "CSND" : "the DSP");
}

void drum_sound::close() {
    LightLock_Lock(&voice_lock);
    if (opened) {
        for (int i = 0; i < VOICES; i++) {
            silence(i);
        }
        opened = false;
        if (has_chip) {
            // A stopped channel fades out over some 17 ms and reads its samples meanwhile.
            svcSleepThread(25'000'000);
            csndExit();
            has_chip = use_chip = false;
        }
        for (Voice& voice : voices) {
            voice.dsp.release();
            voice.chip.release();
            voice = {};
        }
    }
    LightLock_Unlock(&voice_lock);
}

void drum_sound::set(int index, std::span<const float> stereo) {
    Voice& voice = voices[index];
    const u64 content = hash_of(stereo);
    LightLock_Lock(&voice_lock);
    const bool usable = opened, for_chip = has_chip;
    if (usable && voice.content == content) {
        LightLock_Unlock(&voice_lock);
        return;
    }
    const bool was_heard = voice.chip_used;
    if (usable) {
        silence(index);
    }
    voice.dsp_frames = voice.chip_frames = 0; // not played while it is rewritten
    voice.chip_used = false;
    voice.content = 0;
    LightLock_Unlock(&voice_lock);
    const size_t frames = stereo.size() / 2;
    if (!usable || frames == 0 || static_cast<float>(frames) > LONGEST_SECONDS * given_rate) {
        return;
    }
    if (for_chip && was_heard) {
        svcSleepThread(25'000'000);
    }

    u32 dsp_frames = 0, chip_frames = 0;
    if (voice.dsp.make_room(frames * 2)) {
        for (size_t i = 0; i < frames * 2; i++) {
            voice.dsp.data[i] = to_s16(stereo[i]);
        }
        DSP_FlushDataCache(voice.dsp.data, frames * 2 * sizeof(s16));
        dsp_frames = static_cast<u32>(frames);
    }
    bool two_sides = false;
    for (size_t i = 0; i < frames && !two_sides; i++) {
        two_sides = std::fabs(stereo[i * 2] - stereo[i * 2 + 1]) > 1.0f / 32768.0f;
    }
    const auto wanted = static_cast<size_t>(static_cast<double>(frames) * CHIP_RATE / given_rate);
    const size_t sides = two_sides ? 2 : 1;
    if (for_chip && wanted > 0 && voice.chip.make_room(wanted * sides)) {
        for (size_t side = 0; side < sides; side++) {
            resample(stereo, static_cast<int>(side), voice.chip.data + side * wanted, wanted);
        }
        DSP_FlushDataCache(voice.chip.data, wanted * sides * sizeof(s16));
        chip_frames = static_cast<u32>(wanted);
    }

    LightLock_Lock(&voice_lock);
    for (ndspWaveBuf& wave : voice.wave) {
        wave = {};
        wave.data_pcm16 = voice.dsp.data;
        wave.nsamples = dsp_frames;
    }
    voice.two_sides = two_sides;
    voice.dsp_frames = dsp_frames;
    voice.chip_frames = chip_frames;
    voice.content = content;
    LightLock_Unlock(&voice_lock);
}

bool drum_sound::has_sound(int index) {
    LightLock_Lock(&voice_lock);
    const bool has = opened && voices[index].content != 0;
    LightLock_Unlock(&voice_lock);
    return has;
}

bool drum_sound::play(int index) {
    LightLock_Lock(&voice_lock);
    Voice& voice = voices[index];
    bool can = opened && !suspended_flag->load(std::memory_order_relaxed);
    if (can && use_chip && voice.chip_frames != 0 && start_on_chip(index)) {
    } else if (can && voice.dsp_frames != 0) {
        start_on_dsp(index);
    } else {
        can = false;
    }
    LightLock_Unlock(&voice_lock);
    return can;
}

bool drum_sound::on_chip() {
    return use_chip;
}
