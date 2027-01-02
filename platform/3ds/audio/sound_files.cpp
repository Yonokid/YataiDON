// The linker hands libsndfile's calls to the __wrap_ functions at the end of this file. Any thread but the mixer's gets
// a plain blocking read. The mixer's read never waits: it takes what a feeder has decoded ahead into a ring, or returns
// a little silence, so a stream is never late against the mixer's clock. The warmer decodes each stream's first
// CACHE_FRAMES when it is opened, so that it starts at once. A skin's "<name>_start" is the lead-in of the looping
// "<name>": the two are presented as one file, and a seek to 0 from the mixer's thread goes to where the lead-in ends.
// Files are resampled here with linear interpolation: libsamplerate costs a fifth of a core per stream.

#include "sound_files.h"

#include <3ds.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <sndfile.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../../../src/libs/audio/audio.h"
#include "../files/datafs.h"
#include "../files/packed_file.h"
#include "../lua/lua_heap.h"
#include "../system/heap_count.h"
#include "../system/run_heap.h"
#include "../system/threads.h"
#include "mp3_file.h"

#define STB_VORBIS_HEADER_ONLY
extern "C" {
#include "stb_vorbis.c"

SNDFILE* __real_sf_open(const char* path, int mode, SF_INFO* info);
int __real_sf_close(SNDFILE* file);
sf_count_t __real_sf_readf_float(SNDFILE* file, float* out, sf_count_t frames);
sf_count_t __real_sf_seek(SNDFILE* file, sf_count_t frames, int whence);
int __real_sf_error(SNDFILE* file);
const char* __real_sf_strerror(SNDFILE* file);
}

namespace {

    constexpr u32 MAGIC = 0x4D545359;
    // Has to last until a decoder has been started for the stream and has caught up.
    constexpr u32 CACHE_FRAMES = 8192;
    // A power of two; 1.49 s. Has to outlast the longest wait for the card (up to 1.1 s).
    constexpr u32 RING_FRAMES = 65536;
    constexpr int RINGS = 12;
    constexpr int FEEDERS = 2;
    constexpr u32 CHUNK_FRAMES = 1024;
    constexpr u32 SKIP_FRAMES = 32768;
    constexpr u32 GAP_FRAMES = 256;
    constexpr u32 START_WAIT_FRAMES = 8192;
    // The same for a stream whose start is not decoded yet: a voice line that starts late is whole, one that is not
    // waited for is cut.
    constexpr u32 COLD_START_WAIT_FRAMES = 66150;
    // A stream sent to a place that is not cached stays silent until this much is decoded ahead of it.
    constexpr u32 SETTLE_FRAMES = 11025;
    // Ogg files up to this size are read into memory whole, so that their decoders never wait for the card. They stay
    // up to the budget, the least recently used going first.
    constexpr u32 HOLD_FILE_BYTES = 256 * 1024;
    constexpr int HOLD_BUDGET_BYTES = 6 << 20;
    constexpr size_t FILE_BUFFER = 16 * 1024;
    constexpr s32 FEEDER_PRIORITY = 0x1C; // below the mixer's thread (0x1A) and the character's poses (0x1B)
    constexpr u64 TICKS_PER_SECOND = SYSCLOCK_ARM11;

    std::atomic<int> mixer_rate{0};

    // The bytes of a stream's files, where they are held in memory. Each is set once: when the stream is
    // opened, from what earlier screens left in memory, or by the warmer.
    // They live in memory of their own (run_heap.h).
    run_heap file_memory = RUN_HEAP(4096, 256, HOLD_BUDGET_BYTES >> 20);
    class Bytes {
    public:
        explicit Bytes(u32 size)
            : bytes(static_cast<unsigned char*>(run_heap_take(&file_memory, size))), length(size) {}
        ~Bytes() {
            if (bytes != nullptr) {
                run_heap_give(&file_memory, bytes);
            }
        }
        Bytes(const Bytes&) = delete;
        Bytes& operator=(const Bytes&) = delete;
        unsigned char* data() const {
            return bytes; // null where there was no room
        }
        size_t size() const { return length; }

    private:
        unsigned char* bytes;
        size_t length;
    };
    struct Held {
        std::atomic<const Bytes*> body{nullptr}, intro{nullptr};
        std::shared_ptr<const Bytes> body_owner, intro_owner; // what keeps the two above alive
    };

    thread_local bool on_mixer_thread = false;

    enum class Kind : u8 {
        OTHER,
        VORBIS,
        MP3
    };

    struct FileInfo {
        bool ok = false;
        Kind kind = Kind::OTHER;
        int channels = 0;
        int rate = 0;
        u32 frames = 0;
        u32 bytes = 0;
    };

    u32 le32(const unsigned char* bytes) {
        return static_cast<u32>(bytes[0]) | static_cast<u32>(bytes[1]) << 8 | static_cast<u32>(bytes[2]) << 16 |
               static_cast<u32>(bytes[3]) << 24;
    }

    // Reads only the first and last page: setting up a decoder costs tens of milliseconds a file.
    bool probe_vorbis_quickly(std::FILE* file, FileInfo& info) {
        unsigned char head[64];
        if (std::fseek(file, 0, SEEK_SET) != 0 || std::fread(head, 1, sizeof(head), file) != sizeof(head)) {
            return false;
        }
        const size_t packet = 27 + head[26];
        if (packet + 16 > sizeof(head) || head[packet] != 1 || std::memcmp(head + packet + 1, "vorbis", 6) != 0) {
            return false;
        }
        info.channels = head[packet + 11];
        info.rate = static_cast<int>(le32(head + packet + 12));
        if (std::fseek(file, 0, SEEK_END) != 0) {
            return false;
        }
        const long size = std::ftell(file);
        info.bytes = static_cast<u32>(std::max(size, 0L));
        for (const long want : {8192L, 70000L}) {
            const long length = std::min(size, want);
            std::vector<unsigned char> tail(static_cast<size_t>(length));
            if (std::fseek(file, size - length, SEEK_SET) != 0 ||
                std::fread(tail.data(), 1, tail.size(), file) != tail.size()) {
                return false;
            }
            for (long at = length - 27; at >= 0; at--) {
                const unsigned char* page = tail.data() + at;
                if (std::memcmp(page, "OggS", 4) != 0 || page[4] != 0 || at + 27 + page[26] > length) {
                    continue;
                }
                long page_size = 27 + page[26];
                for (int i = 0; i < page[26]; i++) {
                    page_size += page[27 + i];
                }
                if (at + page_size != length) {
                    continue;
                }
                if (le32(page + 10) != 0 || le32(page + 6) == 0xFFFFFFFFu) {
                    return false;
                }
                info.frames = le32(page + 6);
                return true;
            }
            if (length == size) {
                break;
            }
        }
        return false;
    }

    FileInfo probe(const char* path) {
        FileInfo info;
        std::FILE* file = std::fopen(path, "rb");
        if (file == nullptr) {
            return info;
        }
        std::setvbuf(file, nullptr, _IONBF, 0);
        unsigned char magic[4] = {};
        const bool ogg = std::fread(magic, 1, 4, file) == 4 && std::memcmp(magic, "OggS", 4) == 0;
        if (ogg) {
            info.kind = Kind::VORBIS;
            if (!probe_vorbis_quickly(file, info)) {
                std::fseek(file, 0, SEEK_SET);
                int error = 0;
                if (stb_vorbis* decoder = stb_vorbis_open_file(file, 0, &error, nullptr)) {
                    const stb_vorbis_info details = stb_vorbis_get_info(decoder);
                    info.channels = details.channels;
                    info.rate = static_cast<int>(details.sample_rate);
                    info.frames = stb_vorbis_stream_length_in_samples(decoder);
                    stb_vorbis_close(decoder);
                }
            }
            std::fclose(file);
        } else {
            std::fclose(file);
            SF_INFO details = {};
            if (SNDFILE* opened = __real_sf_open(path, SFM_READ, &details)) {
                info.channels = details.channels;
                info.rate = details.samplerate;
                info.frames = static_cast<u32>(std::max<sf_count_t>(details.frames, 0));
                __real_sf_close(opened);
            } else if (Mp3File mp3; mp3.open(std::fopen(path, "rb"))) {
                info.kind = Kind::MP3;
                info.channels = mp3.channels();
                info.rate = mp3.rate();
                info.frames = mp3.length();
            }
        }
        info.ok = info.frames > 0 && info.rate > 0 && (info.channels == 1 || info.channels == 2);
        return info;
    }

    class FileDecoder {
    public:
        FileDecoder(std::string path, Kind kind, const std::atomic<const Bytes*>* held)
            : path(std::move(path)), kind(kind), held(held) {}
        ~FileDecoder() {
            if (decoder != nullptr) {
                stb_vorbis_close(decoder);
            }
            if (file != nullptr) {
                std::fclose(file);
            }
            std::free(buffer);
            if (other != nullptr) {
                __real_sf_close(other);
            }
        }
        FileDecoder(const FileDecoder&) = delete;
        FileDecoder& operator=(const FileDecoder&) = delete;

        u32 read(s16* out, u32 start, u32 frames, int channels) {
            if (!open()) {
                return 0;
            }
            if (start >= end) {
                return 0;
            }
            if (start != position && mp3) {
                mp3->seek(start);
                position = start;
            }
            if (start != position) {
                // A short way ahead (or near the start of the file) is cheaper decoded and dropped than sought:
                // the Vorbis decoder's first seek reads through the file's last 64 KB to learn its length.
                if (start < position && start <= SKIP_FRAMES) {
                    if (decoder != nullptr) {
                        stb_vorbis_seek_start(decoder);
                    } else {
                        __real_sf_seek(other, 0, SEEK_SET);
                    }
                    position = 0;
                }
                if (start > position && start - position <= SKIP_FRAMES) {
                    s16 dropped[1024];
                    const u32 block = static_cast<u32>(std::size(dropped)) / static_cast<u32>(channels);
                    while (position < start) {
                        const u32 want = std::min(block, start - position);
                        const u32 got = decode(dropped, want, channels);
                        position += got;
                        if (got < want) {
                            break;
                        }
                    }
                }
                if (start != position) {
                    if (decoder != nullptr) {
                        stb_vorbis_seek(decoder, start);
                    } else {
                        __real_sf_seek(other, start, SEEK_SET);
                    }
                    position = start;
                }
            }
            const u32 done = decode(out, frames, channels);
            position += done;
            if (mp3 && done < frames) {
                end = position;
            }
            return done;
        }

    private:
        u32 decode(s16* out, u32 frames, int channels) {
            if (mp3) {
                return mp3->read(out, frames);
            }
            if (decoder != nullptr) {
                return static_cast<u32>(std::max(0, stb_vorbis_get_samples_short_interleaved(
                                                        decoder, channels, out, static_cast<int>(frames) * channels)));
            }
            return static_cast<u32>(std::max<sf_count_t>(0, sf_readf_short(other, out, frames)));
        }

        bool open() {
            if (decoder != nullptr || other != nullptr || mp3) {
                return true;
            }
            if (failed) {
                return false;
            }
            const Bytes* bytes =
                kind == Kind::VORBIS && held != nullptr ? held->load(std::memory_order_acquire) : nullptr;
            if (bytes != nullptr) {
                int error = 0;
                decoder = stb_vorbis_open_memory(bytes->data(), static_cast<int>(bytes->size()), &error, nullptr);
            }
            if (decoder != nullptr) {
                position = 0;
                return true;
            }
            if (kind == Kind::VORBIS) {
                file = std::fopen(path.c_str(), "rb");
                if (file != nullptr) {
                    buffer = static_cast<char*>(std::malloc(FILE_BUFFER));
                    if (buffer != nullptr) {
                        std::setvbuf(file, buffer, _IOFBF, FILE_BUFFER);
                    }
                    int error = 0;
                    decoder = stb_vorbis_open_file(file, 0, &error, nullptr);
                }
            } else if (kind == Kind::MP3) {
                auto opened = std::make_unique<Mp3File>();
                if (opened->open(std::fopen(path.c_str(), "rb"))) {
                    mp3 = std::move(opened);
                }
            } else {
                SF_INFO details = {};
                other = __real_sf_open(path.c_str(), SFM_READ, &details);
            }
            failed = decoder == nullptr && other == nullptr && !mp3;
            if (failed) {
                std::printf("sound: %s cannot be decoded\n", path.c_str());
            }
            position = 0;
            return !failed;
        }

        std::string path;
        Kind kind;
        const std::atomic<const Bytes*>* held;
        bool failed = false;
        std::FILE* file = nullptr;
        char* buffer = nullptr;
        stb_vorbis* decoder = nullptr;
        SNDFILE* other = nullptr;
        std::unique_ptr<Mp3File> mp3;
        u32 position = 0;
        u32 end = UINT32_MAX;
    };

    struct Track {
        std::string path;
        std::string intro_path;
        Kind kind = Kind::OTHER;
        Kind intro_kind = Kind::OTHER;
        int channels = 0;
        u32 intro_native = 0;
        u32 total_native = 0;
        u64 step = 1ULL << 32; // the files' frames per output frame, 32.32
        u32 loop_start = 0;
        u32 total = 0;
        u32 bytes = 0, intro_bytes = 0;
        std::shared_ptr<Held> held = std::make_shared<Held>();

        bool is_song() const { return total > 60u * static_cast<u32>(mixer_rate.load(std::memory_order_relaxed)); }

        bool in_memory() const {
            return held->body.load(std::memory_order_relaxed) != nullptr &&
                   (intro_path.empty() || held->intro.load(std::memory_order_relaxed) != nullptr);
        }
    };

    class Cursor {
    public:
        explicit Cursor(const Track& track) : track(track) {}

        // `frames` output frames from `position` on, silence past the end. Cheapest when read in order.
        void read(s16* out, u32 position, u32 frames) {
            if (track.step == 1ULL << 32) {
                read_native(out, position, frames);
                return;
            }
            const int channels = track.channels;
            const u32 last = track.total_native - 1;
            const u32 first_needed = static_cast<u32>((static_cast<u64>(position) * track.step) >> 32);
            const u32 last_needed =
                std::min(last, static_cast<u32>((static_cast<u64>(position + frames - 1) * track.step) >> 32) + 1);
            if (first_needed >= window_start && first_needed < window_start + window_frames) {
                const u32 skip = first_needed - window_start;
                window.erase(window.begin(), window.begin() + static_cast<long>(skip) * channels);
                window_frames -= skip;
            } else {
                window.clear();
                window_frames = 0;
            }
            window_start = first_needed;
            if (last_needed >= window_start + window_frames) {
                const u32 more = last_needed + 1 - (window_start + window_frames);
                window.resize(static_cast<size_t>(window_frames + more) * channels);
                read_native(window.data() + static_cast<size_t>(window_frames) * channels, window_start + window_frames,
                            more);
                window_frames += more;
            }
            for (u32 i = 0; i < frames; i++) {
                const u64 at = static_cast<u64>(position + i) * track.step;
                const u32 a = std::min(last, static_cast<u32>(at >> 32)) - window_start;
                const u32 b = std::min(a + 1, window_frames - 1);
                const s32 weight = static_cast<s32>((at & 0xFFFFFFFFu) >> 17);
                for (int c = 0; c < channels; c++) {
                    const s32 from = window[static_cast<size_t>(a) * channels + c];
                    const s32 to = window[static_cast<size_t>(b) * channels + c];
                    out[static_cast<size_t>(i) * channels + c] = static_cast<s16>(from + ((to - from) * weight >> 15));
                }
            }
        }

        void release() {
            intro.reset();
            body.reset();
            window.clear();
            window.shrink_to_fit();
            window_frames = 0;
        }

    private:
        void read_native(s16* out, u32 start, u32 frames) {
            const int channels = track.channels;
            while (frames > 0) {
                u32 done = 0;
                if (start < track.intro_native) {
                    if (!intro) {
                        intro = std::make_unique<FileDecoder>(track.intro_path, track.intro_kind, &track.held->intro);
                    }
                    const u32 want = std::min(frames, track.intro_native - start);
                    done = intro->read(out, start, want, channels);
                    if (done < want) {
                        std::memset(out + static_cast<size_t>(done) * channels, 0,
                                    static_cast<size_t>(want - done) * channels * sizeof(s16));
                        done = want;
                    }
                } else if (start < track.total_native) {
                    if (!body) {
                        body = std::make_unique<FileDecoder>(track.path, track.kind, &track.held->body);
                    }
                    const u32 want = std::min(frames, track.total_native - start);
                    done = body->read(out, start - track.intro_native, want, channels);
                    if (done < want) {
                        std::memset(out + static_cast<size_t>(done) * channels, 0,
                                    static_cast<size_t>(want - done) * channels * sizeof(s16));
                        done = want;
                    }
                } else {
                    std::memset(out, 0, static_cast<size_t>(frames) * channels * sizeof(s16));
                    done = frames;
                }
                out += static_cast<size_t>(done) * channels;
                start += done;
                frames -= done;
            }
        }

        const Track& track;
        std::unique_ptr<FileDecoder> intro, body;
        std::vector<s16> window;
        u32 window_start = 0;
        u32 window_frames = 0;
    };

    struct Stream;

    struct Ring {
        s16* data = nullptr;
        std::atomic<u32> head{0}, tail{0}; // frames written and read since the ring was last set up
        u32 base = 0;                      // the stream's frame at count 0
        u32 answers = 0;                   // the request (Stream::serial) the content belongs to
        Stream* owner = nullptr;
    };

    struct Stream {
        u32 magic = MAGIC;
        Track track;

        s16* head_cache = nullptr;
        u32 head_frames = 0;
        s16* loop_cache = nullptr;
        u32 loop_frames = 0;
        std::atomic<bool> caches_ready{false};

        // The mixer's side. Also touched by seeks from other threads, which the engine only makes while it
        // keeps the mixer out.
        std::atomic<u32> want{0};
        u32 start_wait = START_WAIT_FRAMES;
        bool settling = false;
        std::atomic<u32> serial{0};
        std::atomic<u32> request_from{0};
        std::atomic<u64> last_read{0};
        std::atomic<Ring*> ring{nullptr};
        std::atomic<bool> reading{false};

        std::unique_ptr<Cursor> feed;
        u32 feed_from = 0;

        std::unique_ptr<Cursor> blocking;
        u32 blocking_from = 0;

        int busy = 0;
        bool claimed = false;
        bool wants_warming = false;
        std::atomic<bool> closed{false};

        ~Stream() {
            magic = 0;
            std::free(head_cache);
            std::free(loop_cache);
        }
    };

    LightLock registry_lock, probe_lock, staged_lock, keep_lock;

    struct Kept {
        std::shared_ptr<const Bytes> bytes;
        u64 used = 0;
    };
    std::unordered_map<std::string, Kept> kept; // under keep_lock

    // Released also when an allocation under it fails.
    struct Holding {
        explicit Holding(LightLock& lock) : lock(lock) { LightLock_Lock(&lock); }
        ~Holding() { LightLock_Unlock(&lock); }
        Holding(const Holding&) = delete;
        Holding& operator=(const Holding&) = delete;
        LightLock& lock;
    };

    std::shared_ptr<const Bytes> kept_file(const std::string& path) {
        std::shared_ptr<const Bytes> bytes;
        const Holding holding(keep_lock);
        if (const auto found = kept.find(path); found != kept.end()) {
            found->second.used = svcGetSystemTick();
            bytes = found->second.bytes;
        }
        return bytes;
    }

    // Lets go of files no stream uses, the least recently used first. Null if there is none: out of a worker thread an
    // exception would end the program.
    std::shared_ptr<Bytes> place_for_file(u32 size) {
        const Holding holding(keep_lock);
        while (true) {
            try {
                if (auto place = std::make_shared<Bytes>(size); place->data() != nullptr) {
                    return place;
                }
            } catch (const std::bad_alloc&) {
                return nullptr;
            }
            auto oldest = kept.end();
            for (auto it = kept.begin(); it != kept.end(); ++it) {
                if (it->second.bytes.use_count() == 1 &&
                    (oldest == kept.end() || it->second.used < oldest->second.used)) {
                    oldest = it;
                }
            }
            if (oldest == kept.end()) {
                return nullptr;
            }
            kept.erase(oldest);
        }
    }

    void keep_file(const std::string& path, const std::shared_ptr<const Bytes>& bytes) {
        const Holding holding(keep_lock);
        kept.try_emplace(path, Kept{bytes, svcGetSystemTick()});
    }

    void drop_unused_files() {
        for (auto it = kept.begin(); it != kept.end();) {
            if (it->second.bytes.use_count() == 1) {
                it = kept.erase(it);
            } else {
                ++it;
            }
        }
    }

    void attach(const std::string& path, std::atomic<const Bytes*>& slot, std::shared_ptr<const Bytes>& owner) {
        if (std::shared_ptr<const Bytes> bytes = kept_file(path)) {
            owner = std::move(bytes);
            slot.store(owner.get(), std::memory_order_release);
        }
    }
    std::vector<Stream*> streams;
    Ring rings[RINGS];
    LightEvent feeder_wake, warmer_wake;
    std::atomic<bool> workers_started{false};
    std::atomic<bool> feeder_running{false};
    std::atomic<bool> feeders_may_wait{false};
    int slow_jobs = 0;
    thread_local char open_error[160];

    struct Locked {
        Locked() { LightLock_Lock(&registry_lock); }
        ~Locked() { LightLock_Unlock(&registry_lock); }
    };

    // Called with the registry lock held, by whoever finished working on a stream.
    void release_rings(const Stream* stream) {
        for (Ring& ring : rings) {
            if (ring.owner == stream) {
                ring.owner = nullptr;
            }
        }
    }

    void done_with(Stream* stream) {
        if (--stream->busy == 0 && stream->closed.load(std::memory_order_relaxed)) {
            release_rings(stream);
            delete stream;
        }
    }

    void detach(Stream& stream) {
        stream.ring.store(nullptr);
        while (stream.reading.load()) {
            svcSleepThread(50'000);
        }
    }

    void to_float(float* out, const s16* in, size_t samples) {
        for (size_t i = 0; i < samples; i++) {
            out[i] = static_cast<float>(in[i]) * (1.0f / 32768.0f);
        }
    }

    u32 follow(const Stream& stream, u32 position) {
        if (!stream.caches_ready.load(std::memory_order_acquire)) {
            return position;
        }
        if (position < stream.head_frames) {
            return stream.head_frames;
        }
        if (stream.loop_cache != nullptr && position >= stream.track.loop_start &&
            position < stream.track.loop_start + stream.loop_frames) {
            return stream.track.loop_start + stream.loop_frames;
        }
        return position;
    }

    void request(Stream& stream, u32 position) {
        stream.want = position;
        if (position == 0) {
            const bool ready = stream.caches_ready.load(std::memory_order_acquire);
            stream.start_wait = ready ? START_WAIT_FRAMES : COLD_START_WAIT_FRAMES;
            if (!ready) {
                LightEvent_Signal(&warmer_wake); // which may have passed it over
            }
        }
        const u32 from = follow(stream, position);
        stream.settling = position != 0 && from == position;
        stream.request_from.store(from, std::memory_order_relaxed);
        if (stream.serial.fetch_add(1) + 1 == 0) {
            stream.serial.store(1);
        }
        LightEvent_Signal(&feeder_wake);
    }

    sf_count_t read_for_mixer(Stream& stream, float* out, sf_count_t count) {
        const Track& track = stream.track;
        if (stream.want >= track.total || count <= 0) {
            return 0;
        }
        const u32 wanted = static_cast<u32>(std::min<sf_count_t>(count, track.total - stream.want));
        const int channels = track.channels;
        if (stream.serial.load(std::memory_order_relaxed) == 0) {
            request(stream, stream.want);
        }
        stream.last_read.store(svcGetSystemTick(), std::memory_order_relaxed);

        u32 done = 0;
        bool feed = true;
        stream.reading.store(true);
        if (Ring* ring = stream.ring.load(); ring != nullptr && ring->answers == stream.serial.load()) {
            u32 tail = ring->tail.load(std::memory_order_relaxed);
            const u32 head = ring->head.load(std::memory_order_acquire);
            u32 position = ring->base + tail;
            if (position < stream.want) {
                const u32 stale = std::min<u32>(head - tail, stream.want - position);
                tail += stale;
                position += stale;
            }
            const bool hold = stream.settling && head - tail < SETTLE_FRAMES && ring->base + head < track.total;
            if (position == stream.want && head != tail && !hold) {
                stream.settling = false;
                done = std::min(wanted, head - tail);
                const u32 at = tail & (RING_FRAMES - 1);
                const u32 first = std::min(done, RING_FRAMES - at);
                to_float(out, ring->data + static_cast<size_t>(at) * channels, static_cast<size_t>(first) * channels);
                to_float(out + static_cast<size_t>(first) * channels, ring->data,
                         static_cast<size_t>(done - first) * channels);
                tail += done;
            }
            ring->tail.store(tail, std::memory_order_release);
            feed = head - tail < RING_FRAMES / 2;
        }
        stream.reading.store(false);

        if (done == 0 && stream.caches_ready.load(std::memory_order_acquire)) {
            if (stream.want < stream.head_frames) {
                done = std::min(wanted, stream.head_frames - stream.want);
                to_float(out, stream.head_cache + static_cast<size_t>(stream.want) * channels,
                         static_cast<size_t>(done) * channels);
            } else if (stream.loop_cache != nullptr && stream.want >= track.loop_start &&
                       stream.want < track.loop_start + stream.loop_frames) {
                const u32 at = stream.want - track.loop_start;
                done = std::min(wanted, stream.loop_frames - at);
                to_float(out, stream.loop_cache + static_cast<size_t>(at) * channels,
                         static_cast<size_t>(done) * channels);
            }
        }
        if (done == 0) {
            done = std::min(wanted, GAP_FRAMES);
            std::memset(out, 0, static_cast<size_t>(done) * channels * sizeof(float));
            if (stream.want == 0 && stream.start_wait >= done) {
                stream.start_wait -= done;
                LightEvent_Signal(&feeder_wake);
                return done;
            }
            if (stream.settling) {
                stream.want += done;
                LightEvent_Signal(&feeder_wake);
                return done;
            }
        }
        stream.want += done;
        if (feed) {
            LightEvent_Signal(&feeder_wake);
        }
        return done;
    }

    sf_count_t read_blocking(Stream& stream, float* out, sf_count_t count) {
        const Track& track = stream.track;
        if (stream.blocking_from >= track.total || count <= 0) {
            return 0;
        }
        const u32 wanted = static_cast<u32>(std::min<sf_count_t>(count, track.total - stream.blocking_from));
        if (!stream.blocking) {
            stream.blocking = std::make_unique<Cursor>(track);
            Locked lock;
            stream.wants_warming = false;
        }
        s16 block[2048];
        const u32 block_frames = static_cast<u32>(std::size(block)) / static_cast<u32>(track.channels);
        for (u32 done = 0; done < wanted;) {
            const u32 now = std::min(block_frames, wanted - done);
            stream.blocking->read(block, stream.blocking_from + done, now);
            to_float(out + static_cast<size_t>(done) * track.channels, block,
                     static_cast<size_t>(now) * track.channels);
            done += now;
        }
        stream.blocking_from += wanted;
        return wanted;
    }

    u64 quiet_for(const Stream& stream, u64 now) {
        const u64 read = stream.last_read.load(std::memory_order_relaxed);
        return read > now ? 0 : now - read;
    }

    bool is_active(const Stream& stream, u64 now) {
        return stream.last_read.load(std::memory_order_relaxed) != 0 && quiet_for(stream, now) < TICKS_PER_SECOND;
    }

    // With the registry lock held. A stream that has ended or stopped gives its ring and its decoder (0.4 MB) back
    // after a while; its cached start covers it when it is played again. A paused song keeps its own longer: resumed in
    // mid-song, it would be silent until a new decoder was ready.
    void release_quiet_rings(u64 now) {
        for (Ring& ring : rings) {
            Stream* owner = ring.owner;
            if (owner != nullptr && owner->busy == 0 && !owner->claimed &&
                quiet_for(*owner, now) > (owner->track.is_song() ? 120 : 3) * TICKS_PER_SECOND) {
                detach(*owner);
                owner->feed.reset();
                ring.owner = nullptr;
            }
        }
    }

    Ring* take_ring(Stream& stream, u64 now) {
        Ring* best = nullptr;
        u64 best_quiet = TICKS_PER_SECOND / 2;
        for (Ring& ring : rings) {
            if (ring.owner == nullptr) {
                best = &ring;
                break;
            }
            const u64 quiet = quiet_for(*ring.owner, now);
            if (ring.owner->busy == 0 && quiet > best_quiet) {
                best = &ring;
                best_quiet = quiet;
            }
        }
        if (best == nullptr) {
            return nullptr;
        }
        if (best->owner != nullptr) {
            detach(*best->owner);
            best->owner->feed.reset();
        }
        best->owner = &stream;
        best->head.store(0);
        best->tail.store(0);
        best->answers = 0;
        return best;
    }

    bool feed_stream(Stream& stream, Ring* ring) {
        const Track& track = stream.track;
        const u32 serial = stream.serial.load();
        if (ring->answers != serial) {
            u32 from = stream.request_from.load();
            // A ring of its own again after another stream had it: the request is long answered, and decoding on from
            // there would stay silent until it had caught up with the place reached since.
            if (ring->answers == 0) {
                from = std::max(from, follow(stream, stream.want.load()));
            }
            if (stream.serial.load() != serial) {
                return true;
            }
            detach(stream);
            ring->head.store(0);
            ring->tail.store(0);
            ring->base = from;
            ring->answers = serial;
            stream.feed_from = from;
            stream.ring.store(ring);
        } else if (stream.ring.load() == nullptr) {
            stream.ring.store(ring);
        }
        if (!stream.feed) {
            stream.feed = std::make_unique<Cursor>(track);
        }
        for (int chunk = 0; chunk < 4; chunk++) {
            const u32 head = ring->head.load(std::memory_order_relaxed);
            const u32 space = RING_FRAMES - (head - ring->tail.load(std::memory_order_acquire));
            if (stream.feed_from >= track.total || space < CHUNK_FRAMES || stream.serial.load() != serial ||
                stream.closed.load(std::memory_order_relaxed)) {
                return stream.serial.load() != serial;
            }
            const u32 at = head & (RING_FRAMES - 1);
            const u32 frames = std::min({CHUNK_FRAMES, RING_FRAMES - at, track.total - stream.feed_from});
            stream.feed->read(ring->data + static_cast<size_t>(at) * track.channels, stream.feed_from, frames);
            stream.feed_from += frames;
            ring->head.store(head + frames, std::memory_order_release);
        }
        return true;
    }

    // With the registry lock held. Whether every feeder may be waiting for the card at once. Then a stopped sound has
    // to be decoded beforehand.
    bool look_at_the_card(u64 now) {
        int reading = 0;
        for (const Ring& ring : rings) {
            const Stream* owner = ring.owner;
            if (owner == nullptr || owner->track.in_memory()) {
                continue;
            }
            reading += owner->track.is_song() ? FEEDERS : owner->claimed || is_active(*owner, now);
        }
        feeders_may_wait.store(reading >= FEEDERS, std::memory_order_relaxed);
        return reading >= FEEDERS;
    }

    struct Job {
        Stream* stream = nullptr;
        Ring* ring = nullptr;
        bool slow = false;
    };

    // The stream that needs decoding most: the one with the least decoded ahead. A stream that needs a decoder
    // started or a seek counts as having nothing, but only one feeder at a time takes such a job, so the other
    // is always free to keep the streams that are playing fed. `more` says there is work for another feeder.
    Job pick_job(bool& more) {
        Locked lock;
        const u64 now = svcGetSystemTick();
        release_quiet_rings(now);
        const bool may_have_waited = look_at_the_card(now);
        Job best;
        u32 best_ahead = UINT32_MAX;
        int candidates = 0;
        for (Stream* stream : streams) {
            const u32 serial = stream->serial.load(std::memory_order_relaxed);
            if (stream->claimed || serial == 0) {
                continue;
            }
            Ring* ring = nullptr;
            for (Ring& candidate : rings) {
                if (candidate.owner == stream) {
                    ring = &candidate;
                }
            }
            const bool fresh = ring == nullptr || stream->feed == nullptr || ring->answers != serial;
            // Stopped, or not begun: its cached beginning covers a start, and the mixer's first read calls the feeder.
            // If no feeder may be free then it is decoded beforehand, but after everything that plays.
            const bool waiting = fresh && stream->want.load() == 0 && stream->track.in_memory() &&
                                 stream->caches_ready.load(std::memory_order_acquire);
            if (waiting && !feeders_may_wait.load(std::memory_order_relaxed)) {
                continue;
            }
            if (ring == nullptr) {
                const bool needs_ring = stream->request_from.load(std::memory_order_relaxed) < stream->track.total;
                if (!is_active(*stream, now) || !needs_ring) {
                    continue;
                }
                ring = take_ring(*stream, now);
                if (ring == nullptr) {
                    continue;
                }
                look_at_the_card(now);
            }
            // From memory a start or a seek costs processor time only: both feeders may do those at once.
            const bool slow = fresh && !stream->track.in_memory();
            u32 ahead = waiting ? RING_FRAMES : 0;
            if (!fresh) {
                ahead = ring->head.load(std::memory_order_relaxed) - ring->tail.load(std::memory_order_relaxed);
                if (stream->feed_from >= stream->track.total || RING_FRAMES - ahead < CHUNK_FRAMES) {
                    continue;
                }
            }
            candidates++;
            if (slow && slow_jobs >= FEEDERS - 1) {
                continue;
            }
            if (ahead < best_ahead) {
                best = {stream, ring, slow};
                best_ahead = ahead;
            }
        }
        if (best.stream != nullptr) {
            best.stream->claimed = true;
            best.stream->busy++;
            slow_jobs += best.slow;
        }
        more = candidates > 1 || (!may_have_waited && feeders_may_wait.load(std::memory_order_relaxed));
        return best;
    }

    void feeder_main(void*) {
        while (feeder_running.load(std::memory_order_relaxed) && !yataidon_3ds_closing()) {
            bool more = false;
            const Job job = pick_job(more);
            if (job.stream == nullptr) {
                LightEvent_WaitTimeout(&feeder_wake, 20'000'000);
                continue;
            }
            if (more) {
                LightEvent_Signal(&feeder_wake);
            }
            try {
                feed_stream(*job.stream, job.ring);
            } catch (const std::bad_alloc&) {
                // Out of heap for a decoder: this round is skipped; the stream is tried again on the next one.
            }
            Locked lock;
            job.stream->claimed = false;
            slow_jobs -= job.slow;
            done_with(job.stream);
        }
    }

    void hold(const std::string& path, u32 bytes, std::atomic<const Bytes*>& slot,
              std::shared_ptr<const Bytes>& owner) {
        if (slot.load(std::memory_order_relaxed) != nullptr || bytes == 0 || bytes > HOLD_FILE_BYTES) {
            return;
        }
        if (std::shared_ptr<const Bytes> kept = kept_file(path)) {
            owner = std::move(kept);
            slot.store(owner.get(), std::memory_order_release);
            return;
        }
        std::FILE* file = std::fopen(path.c_str(), "rb");
        if (file == nullptr) {
            return;
        }
        std::setvbuf(file, nullptr, _IONBF, 0);
        try {
            const std::shared_ptr<Bytes> content = place_for_file(bytes);
            if (content != nullptr && std::fread(content->data(), 1, bytes, file) == bytes) {
                keep_file(path, content);
                owner = content;
                slot.store(content.get(), std::memory_order_release);
            }
        } catch (const std::bad_alloc&) {
            // As above: only this worker goes without.
        }
        std::fclose(file);
    }

    void warm(Stream& stream) {
        const Track& track = stream.track;
        if (track.kind == Kind::VORBIS) {
            hold(track.path, track.bytes, track.held->body, track.held->body_owner);
        }
        if (!track.intro_path.empty() && track.intro_kind == Kind::VORBIS) {
            hold(track.intro_path, track.intro_bytes, track.held->intro, track.held->intro_owner);
        }
        Cursor cursor(track);
        const u32 head_frames = std::min(CACHE_FRAMES, track.total);
        auto* head = static_cast<s16*>(std::malloc(static_cast<size_t>(head_frames) * track.channels * sizeof(s16)));
        if (head == nullptr) {
            return;
        }
        cursor.read(head, 0, head_frames);
        if (track.loop_start > 0 && track.loop_start < track.total) {
            const u32 loop_frames = std::min(CACHE_FRAMES, track.total - track.loop_start);
            auto* loop =
                static_cast<s16*>(std::malloc(static_cast<size_t>(loop_frames) * track.channels * sizeof(s16)));
            if (loop != nullptr) {
                cursor.read(loop, track.loop_start, loop_frames);
                stream.loop_cache = loop;
                stream.loop_frames = loop_frames;
            }
        }
        stream.head_cache = head;
        stream.head_frames = head_frames;
        stream.caches_ready.store(true, std::memory_order_release);
    }

    void warmer_main() {
        for (;;) {
            LightEvent_Wait(&warmer_wake);
            if (yataidon_3ds_closing()) {
                return;
            }
            // The engine opens a sound once to look at its length and closes it again at once.
            svcSleepThread(3'000'000);
            while (!yataidon_3ds_closing()) {
                Stream* next = nullptr;
                {
                    Locked lock;
                    // The newest first: what was opened last is about to be played. Not a song that was sent on from
                    // its start (a preview).
                    for (auto it = streams.rbegin(); it != streams.rend(); ++it) {
                        if ((*it)->wants_warming && !((*it)->track.is_song() && (*it)->want.load() != 0)) {
                            next = *it;
                            next->wants_warming = false;
                            next->busy++;
                            break;
                        }
                    }
                }
                if (next == nullptr) {
                    break;
                }
                try {
                    warm(*next);
                } catch (const std::bad_alloc&) {
                    // Out of heap: the stream starts without its cached beginning.
                }
                Locked lock;
                done_with(next);
            }
        }
    }

    void start_workers() {
        if (workers_started.exchange(true)) {
            return;
        }
        auto* memory = static_cast<s16*>(std::malloc(static_cast<size_t>(RINGS) * RING_FRAMES * 2 * sizeof(s16)));
        for (int i = 0; i < RINGS && memory != nullptr; i++) {
            rings[i].data = memory + static_cast<size_t>(i) * RING_FRAMES * 2;
        }
        feeder_running = memory != nullptr;
        if (feeder_running) {
            int started = 0;
            for (int i = 0; i < FEEDERS; i++) {
                started +=
                    yataidon_3ds_start_lasting_thread(feeder_main, 64 * 1024, FEEDER_PRIORITY, 3 - i, -2, nullptr);
            }
            feeder_running = started > 0;
        }
        if (!feeder_running) {
            std::printf("sound: the thread that decodes ahead could not be started; streams stay silent\n");
        }
        yataidon_3ds_at_closing([] {
            LightEvent_Signal(&warmer_wake);
            LightEvent_Signal(&feeder_wake);
        });
        try {
            std::thread(warmer_main).detach();
        } catch (const std::system_error&) {
            // Streams start without their cached beginnings. Thrown on from here, on a loader's thread, it would end
            // the program.
            std::printf("sound: the thread that caches beginnings could not be started\n");
        }
    }

    struct Setup {
        Setup() {
            LightLock_Init(&registry_lock);
            LightLock_Init(&probe_lock);
            LightLock_Init(&staged_lock);
            LightLock_Init(&keep_lock);
            LightEvent_Init(&feeder_wake, RESET_ONESHOT);
            LightEvent_Init(&warmer_wake, RESET_ONESHOT);
        }
    } setup;

    // The engine opens every sound twice and asks for a lead-in beside each. Sound files do not change while the game
    // runs.
    std::unordered_map<std::string, FileInfo> probed; // under probe_lock

    // What the build found out (tools/stage_content.py, index_sounds): looking at a file takes about 30 ms, and a
    // screen opens a hundred.
    struct StagedSound {
        uint64_t path;
        u32 frames, bytes, rate, channels;
    };
    struct StagedSkin {
        std::string folder;
        std::vector<StagedSound> sounds;
    };
    std::vector<std::unique_ptr<const StagedSkin>> staged; // under staged_lock

    const StagedSkin& staged_skin(std::string_view folder) {
        const Holding holding(staged_lock);
        for (const auto& skin : staged) {
            if (skin->folder == folder) {
                return *skin;
            }
        }
        auto skin = std::make_unique<StagedSkin>();
        skin->folder = folder;
        if (std::FILE* file = std::fopen(datafs::in_build("/" + skin->folder + "index.bin").c_str(), "rb")) {
            struct {
                char magic[4];
                u32 count;
            } header{};
            if (std::fread(&header, sizeof(header), 1, file) == 1 && std::memcmp(header.magic, "YSI1", 4) == 0 &&
                header.count < 100000) {
                skin->sounds.resize(header.count);
                if (std::fread(skin->sounds.data(), sizeof(StagedSound), skin->sounds.size(), file) !=
                    skin->sounds.size()) {
                    skin->sounds.clear();
                }
            }
            std::fclose(file);
            std::printf("sound: %u sounds in %s are known from the build\n", static_cast<unsigned>(skin->sounds.size()),
                        skin->folder.c_str());
        }
        staged.push_back(std::move(skin));
        return *staged.back();
    }

    // False: the index does not answer. True with `info` not ok: the skin has no such file.
    bool staged_sound(const char* path, FileInfo& info) {
        const std::string_view text(path);
        const size_t start = text.find("Skins/");
        const size_t sounds = start == std::string_view::npos ? start : text.find("/Sounds/", start);
        if (sounds == std::string_view::npos || (start > 0 && text[start - 1] != '/' && text[start - 1] != ':')) {
            return false;
        }
        const std::string_view name = text.substr(start), folder = text.substr(start, sounds + 8 - start);
        const std::vector<StagedSound>& sounds_known = staged_skin(folder).sounds;
        // A file on the card stands in front of the build's.
        if (sounds_known.empty() || name.find("//") != std::string_view::npos ||
            name.find("/.") != std::string_view::npos || datafs::card_may_have(path)) {
            return false;
        }
        const uint64_t hash = packed_file::fnv1a64(name);
        const auto found = std::ranges::lower_bound(sounds_known, hash, {}, &StagedSound::path);
        if (found == sounds_known.end() || found->path != hash) {
            // Only of a lead-in is it known that there is none: other names may be sounds the index leaves out.
            const size_t dot = name.rfind('.');
            return dot != std::string_view::npos && name.substr(0, dot).ends_with("_start") &&
                   name.substr(dot) == ".ogg";
        }
        info.ok = true;
        info.kind = Kind::VORBIS;
        info.channels = static_cast<int>(found->channels);
        info.rate = static_cast<int>(found->rate);
        info.frames = found->frames;
        info.bytes = found->bytes;
        return true;
    }

    FileInfo probe_once(const char* path, bool keep_failure) {
        {
            const Holding holding(probe_lock);
            if (const auto found = probed.find(path); found != probed.end()) {
                return found->second;
            }
        }
        FileInfo info;
        if (!staged_sound(path, info)) {
            info = probe(path);
        }
        if (info.ok || keep_failure) {
            const Holding holding(probe_lock);
            if (probed.size() >= 4096) {
                probed.clear();
            }
            probed[path] = info;
        }
        return info;
    }

    std::string intro_of(const std::string& path) {
        const size_t slash = path.find_last_of('/');
        const size_t dot = path.find_last_of('.');
        if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) {
            return {};
        }
        if (dot >= 6 && path.compare(dot - 6, 6, "_start") == 0) {
            return {};
        }
        return path.substr(0, dot) + "_start" + path.substr(dot);
    }

    Stream* own(SNDFILE* file) {
        auto* stream = reinterpret_cast<Stream*>(file);
        return stream != nullptr && stream->magic == MAGIC ? stream : nullptr;
    }

} // namespace

void sound_files::set_mixer_rate(int rate) {
    mixer_rate = rate;
}

void sound_files::this_is_the_mixer_thread() {
    on_mixer_thread = true;
}

namespace {
    std::mutex prepare_mutex;
    std::condition_variable prepare_wake;
    std::string prepare_path;              // under prepare_mutex; the latest request
    std::vector<std::string> prepare_done; // under prepare_mutex; the latest few finished, newest last
    bool prepare_started = false;

    void finish_preparing(std::string path) {
        std::scoped_lock lock(prepare_mutex);
        if (prepare_done.size() >= 8) {
            prepare_done.erase(prepare_done.begin());
        }
        prepare_done.push_back(std::move(path));
    }

    // The file prepare_main() could not make sense of last. For a moment only: a failure may have been the card's.
    struct Failure {
        std::string path, why;
        u64 at = 0;
    };
    Failure failure; // under prepare_mutex
    constexpr u64 FAILURE_HOLDS = SYSCLOCK_ARM11;

    const char* why_not(const FileInfo& info) {
        return info.kind == Kind::VORBIS ? "not a mono or stereo Ogg Vorbis file" : __real_sf_strerror(nullptr);
    }

    bool failed_just_now(const char* path, char* why, size_t room) {
        std::scoped_lock lock(prepare_mutex);
        if (failure.path != path || svcGetSystemTick() - failure.at > FAILURE_HOLDS) {
            return false;
        }
        std::snprintf(why, room, "%s", failure.why.c_str());
        return true;
    }

    void prepare_main() {
        for (;;) {
            std::string path;
            {
                std::unique_lock lock(prepare_mutex);
                prepare_wake.wait(lock, [] { return !prepare_path.empty() || yataidon_3ds_closing(); });
                if (yataidon_3ds_closing()) {
                    return;
                }
                path = std::move(prepare_path);
                prepare_path.clear();
            }
            try {
                struct stat status;
                if (stat(path.c_str(), &status) == 0) {
                    if (const FileInfo info = probe_once(path.c_str(), false); !info.ok) {
                        Failure now{path, why_not(info), svcGetSystemTick()};
                        std::scoped_lock lock(prepare_mutex);
                        failure = std::move(now);
                    } else {
                        sound_files::probe(path);
                    }
                    audio.look_up_song_loudness(path);
                }
            } catch (const std::bad_alloc&) {
                // Then it is probed when it is opened. Out of this thread it would end the program.
            }
            finish_preparing(std::move(path));
        }
    }
} // namespace

void sound_files::probe(const std::string& path) noexcept {
    try {
        probe_once(path.c_str(), false);
        if (const std::string intro = intro_of(path); !intro.empty()) {
            probe_once(intro.c_str(), true);
        }
    } catch (const std::bad_alloc&) {
        // Then it is probed when it is opened.
    }
}

bool sound_files::prepared(const std::string& path) {
    if (path.empty()) {
        return true;
    }
    std::scoped_lock lock(prepare_mutex);
    return std::ranges::find(prepare_done, path) != prepare_done.end();
}

void sound_files::prepare(std::string path) {
    if (path.empty()) {
        return;
    }
    {
        std::scoped_lock lock(prepare_mutex);
        if (!prepare_started) {
            try {
                std::thread(prepare_main).detach();
                prepare_started = true;
                yataidon_3ds_at_closing([] {
                    std::scoped_lock wake(prepare_mutex);
                    prepare_wake.notify_all();
                });
            } catch (const std::system_error&) { // no thread to be had now: it is probed when it is opened
            }
        }
        if (failure.path == path) {
            failure = {};
        }
        if (prepare_started) {
            prepare_path = std::move(path);
            prepare_wake.notify_one();
            return;
        }
    }
    finish_preparing(std::move(path));
}

void sound_files::release_kept() {
    {
        const Holding holding(keep_lock);
        drop_unused_files();
    }
    run_heap_trim(&file_memory);
}

// From an allocation that failed, on any thread: never waits for the lock (the failure may be inside it).
extern "C" size_t yataidon_3ds_free_caches(void) {
    if (LightLock_TryLock(&keep_lock) != 0) {
        return 0;
    }
    drop_unused_files();
    LightLock_Unlock(&keep_lock);
    return run_heap_trim(&file_memory) + lua_heap_trim();
}

extern "C" {

SNDFILE* __wrap_sf_open(const char* path, int mode, SF_INFO* info) {
    if (mode != SFM_READ || path == nullptr || info == nullptr) {
        return __real_sf_open(path, mode, info);
    }
    open_error[0] = '\0';
    if (failed_just_now(path, open_error, sizeof(open_error))) {
        return nullptr;
    }
    const FileInfo body = probe_once(path, false);
    if (!body.ok) {
        std::snprintf(open_error, sizeof(open_error), "%s", why_not(body));
        return nullptr;
    }
    auto* stream = new Stream();
    Track& track = stream->track;
    track.path = path;
    track.kind = body.kind;
    track.channels = body.channels;
    track.total_native = body.frames;
    track.bytes = body.bytes;
    if (track.kind == Kind::VORBIS) {
        attach(track.path, track.held->body, track.held->body_owner);
    }
    if (const std::string intro_path = intro_of(track.path); !intro_path.empty()) {
        const FileInfo intro = probe_once(intro_path.c_str(), true);
        if (intro.ok && intro.channels == body.channels && intro.rate == body.rate) {
            track.intro_path = intro_path;
            track.intro_kind = intro.kind;
            track.intro_native = intro.frames;
            track.intro_bytes = intro.bytes;
            if (track.intro_kind == Kind::VORBIS) {
                attach(track.intro_path, track.held->intro, track.held->intro_owner);
            }
            track.total_native += intro.frames;
        } else if (intro.ok) {
            std::printf("sound: %s and its _start differ in rate or channels; playing the loop alone\n", path);
        }
    }
    const int rate = mixer_rate.load() > 0 ? mixer_rate.load() : body.rate;
    track.step = (static_cast<u64>(body.rate) << 32) / static_cast<u64>(rate);
    if (rate == body.rate) {
        track.loop_start = track.intro_native;
        track.total = track.total_native;
    } else {
        track.loop_start = static_cast<u32>(static_cast<u64>(track.intro_native) * rate / body.rate);
        track.total = static_cast<u32>(static_cast<u64>(track.total_native) * rate / body.rate);
    }
    *info = {};
    info->frames = track.total;
    info->samplerate = rate;
    info->channels = track.channels;
    info->format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    info->sections = 1;
    info->seekable = 1;

    start_workers();
    const bool streamed = !track.intro_path.empty() ||
                          static_cast<float>(track.total) >= sound_files::STREAM_SECONDS * static_cast<float>(rate);
    {
        Locked lock;
        stream->wants_warming = streamed;
        streams.push_back(stream);
    }
    if (streamed) {
        LightEvent_Signal(&warmer_wake);
    }
    return reinterpret_cast<SNDFILE*>(stream);
}

int __wrap_sf_close(SNDFILE* file) {
    Stream* stream = own(file);
    if (stream == nullptr) {
        return __real_sf_close(file);
    }
    Locked lock;
    std::erase(streams, stream);
    stream->ring.store(nullptr);
    stream->closed.store(true);
    // A feeder may be writing into the stream's ring right now: the ring is given back when it has finished
    // (done_with), not here, or another stream could be handed a ring that is still being written into.
    if (stream->busy == 0) {
        release_rings(stream);
        delete stream;
    }
    return 0;
}

sf_count_t __wrap_sf_readf_float(SNDFILE* file, float* out, sf_count_t frames) {
    Stream* stream = own(file);
    if (stream == nullptr) {
        return __real_sf_readf_float(file, out, frames);
    }
    return on_mixer_thread ? read_for_mixer(*stream, out, frames) : read_blocking(*stream, out, frames);
}

sf_count_t __wrap_sf_seek(SNDFILE* file, sf_count_t frames, int whence) {
    Stream* stream = own(file);
    if (stream == nullptr) {
        return __real_sf_seek(file, frames, whence);
    }
    if (whence != SEEK_SET) {
        return -1;
    }
    u32 position = static_cast<u32>(std::clamp<sf_count_t>(frames, 0, stream->track.total));
    if (on_mixer_thread && position == 0) {
        position = stream->track.loop_start;
    }
    stream->blocking_from = position;
    request(*stream, position);
    return position;
}

int __wrap_sf_error(SNDFILE* file) {
    return own(file) != nullptr ? SF_ERR_NO_ERROR : __real_sf_error(file);
}

const char* __wrap_sf_strerror(SNDFILE* file) {
    if (file == nullptr && open_error[0] != '\0') {
        return open_error;
    }
    return own(file) != nullptr ? "No Error." : __real_sf_strerror(file);
}

} // extern "C"
