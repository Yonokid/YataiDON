// dr_mp3 decodes the frames. What it has around that is not used: it leaves out frames it cannot decode, and everything
// after them would sound too early.

#include "mp3_file.h"

#include <algorithm>
#include <cstring>

#define DR_MP3_IMPLEMENTATION
#define DR_MP3_NO_STDIO
#define DRMP3_API static
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "dr_mp3.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

struct Mp3FrameDecoder {
    drmp3dec state{};
};

namespace {
    constexpr uint32_t BUFFER_BYTES = 16 * 1024;
    constexpr uint32_t INDEX_STEP = 16;
    // Frames read again before the one sought, because later ones refer back to their data. Only the last two are
    // decoded.
    constexpr uint32_t LEAD_IN = 12, LEAD_IN_MPEG2 = 88;
    constexpr uint32_t DECODED_LEAD_IN = 2;
    constexpr uint32_t DECODER_DELAY = 529; // of every MP3 decoder; the tag counts the encoder's alone
    constexpr uint32_t LONGEST_SEARCH = 1u << 16;
    constexpr uint32_t HEADER = DRMP3_HDR_SIZE;

    uint32_t be32(const uint8_t* bytes) {
        return static_cast<uint32_t>(bytes[0]) << 24 | static_cast<uint32_t>(bytes[1]) << 16 |
               static_cast<uint32_t>(bytes[2]) << 8 | bytes[3];
    }

    uint32_t frame_bytes(const uint8_t* header) {
        const int bytes = drmp3_hdr_frame_bytes(header, 0);
        return bytes > 0 ? static_cast<uint32_t>(bytes + drmp3_hdr_padding(header)) : 0; // 0: free format
    }

    bool is_id3(const uint8_t* bytes) {
        return std::memcmp(bytes, "ID3", 3) == 0 && ((bytes[6] | bytes[7] | bytes[8] | bytes[9]) & 0x80) == 0;
    }

    uint32_t id3_bytes(const uint8_t* bytes) {
        const uint32_t body = static_cast<uint32_t>(bytes[6]) << 21 | static_cast<uint32_t>(bytes[7]) << 14 |
                              static_cast<uint32_t>(bytes[8]) << 7 | bytes[9];
        return body + ((bytes[5] & 0x10) != 0 ? 20 : 10); // with a footer or without
    }
} // namespace

Mp3File::Mp3File() = default;

Mp3File::~Mp3File() {
    if (file != nullptr) {
        std::fclose(file);
    }
}

bool Mp3File::see(uint32_t offset, uint32_t bytes) {
    if (offset > file_size || bytes > file_size - offset || bytes > BUFFER_BYTES) {
        return false;
    }
    if (offset >= buffer_offset && offset + bytes <= buffer_offset + buffer_bytes) {
        return true;
    }
    uint32_t kept = 0;
    if (offset >= buffer_offset && offset < buffer_offset + buffer_bytes) {
        kept = buffer_offset + buffer_bytes - offset;
        std::memmove(buffer.data(), view(offset), kept);
    }
    const uint32_t from = offset + kept, wanted = std::min(BUFFER_BYTES - kept, file_size - from);
    buffer_offset = offset;
    buffer_bytes = kept;
    if (std::fseek(file, static_cast<long>(from), SEEK_SET) == 0) {
        buffer_bytes += static_cast<uint32_t>(std::fread(buffer.data() + kept, 1, wanted, file));
    }
    return bytes <= buffer_bytes;
}

bool Mp3File::is_frame(const uint8_t* header) const {
    return drmp3_hdr_compare(first_header, header) != 0 && frame_bytes(header) != 0 &&
           (DRMP3_HDR_IS_MONO(header) ? 1 : 2) == channel_count;
}

bool Mp3File::find_first(uint32_t from) {
    while (see(from, 10) && is_id3(view(from))) {
        from += id3_bytes(view(from));
    }
    for (uint32_t at = from; at < from + LONGEST_SEARCH && see(at, HEADER); at++) {
        const uint8_t* header = view(at);
        if (header[0] != 0xFF || !drmp3_hdr_valid(header) || frame_bytes(header) == 0) {
            continue;
        }
        std::memcpy(first_header, header, HEADER);
        channel_count = DRMP3_HDR_IS_MONO(header) ? 1 : 2;
        const uint32_t next = at + frame_bytes(header);
        if (next == file_size || (see(next, HEADER) && is_frame(view(next)))) {
            sound_offset = at;
            return true;
        }
    }
    return false;
}

bool Mp3File::find_frame(uint32_t from, Frame& found) {
    for (uint32_t at = from; at < from + LONGEST_SEARCH && see(at, HEADER); at++) {
        if (is_frame(view(at))) {
            const uint32_t bytes = frame_bytes(view(at));
            if (at + bytes > file_size) {
                return false; // cut off
            }
            // Among other data four bytes may look like a header: there another has to follow.
            if (at == from || at + bytes == file_size ||
                (see(at + bytes, HEADER) && is_frame(view(at + bytes)) && see(at, HEADER))) {
                found = {at, bytes};
                return true;
            }
            if (!see(at, HEADER)) {
                return false;
            }
        }
        if (file_size - at == 128 && std::memcmp(view(at), "TAG", 3) == 0) {
            return false;
        }
        if (at == from && see(at, 10) && is_id3(view(at))) { // files joined together
            from += id3_bytes(view(at));
            at = from - 1;
        }
    }
    return false;
}

// "Xing" or "Info", with what LAME and FFmpeg add, or "VBRI". False if this is not one.
bool Mp3File::read_tag(const Frame& frame) {
    if (!see(frame.offset, frame.bytes)) {
        return false;
    }
    const uint8_t* const bytes = view(frame.offset);
    const uint8_t* const end = bytes + frame.bytes;
    if (frame.bytes >= HEADER + 32 + 18 && std::memcmp(bytes + HEADER + 32, "VBRI", 4) == 0) {
        total = be32(bytes + HEADER + 32 + 14) * frame_samples;
        return true;
    }
    const bool mpeg1 = DRMP3_HDR_TEST_MPEG1(bytes) != 0;
    const uint8_t* at = bytes + HEADER + (channel_count == 2 ? (mpeg1 ? 32 : 17) : (mpeg1 ? 17 : 9));
    if (DRMP3_HDR_IS_CRC(bytes) && at + 6 <= end && std::memcmp(at, "Xing", 4) != 0 &&
        std::memcmp(at, "Info", 4) != 0) {
        at += 2;
    }
    if (at + 8 > end || (std::memcmp(at, "Xing", 4) != 0 && std::memcmp(at, "Info", 4) != 0)) {
        return false;
    }
    const uint32_t flags = be32(at + 4);
    at += 8;
    uint32_t frames = 0;
    if ((flags & 1) != 0 && at + 4 <= end) {
        frames = be32(at);
        at += 4;
    }
    at += ((flags & 2) != 0 ? 4 : 0) + ((flags & 4) != 0 ? 100 : 0) + ((flags & 8) != 0 ? 4 : 0);
    if (frames == 0 || frames > UINT32_MAX / 2 / frame_samples) {
        return true;
    }
    tag_frames = frames;
    total = frames * frame_samples;
    if (at + 24 <= end && at[0] != 0) {
        const uint32_t before = (static_cast<uint32_t>(at[21]) << 4 | at[22] >> 4) + DECODER_DELAY;
        const uint32_t behind = (at[22] & 0x0Fu) << 8 | at[23];
        const uint32_t padding = behind > DECODER_DELAY ? behind - DECODER_DELAY : 0;
        if (before + padding < total) {
            skip = before;
            total -= before + padding;
        }
    }
    return true;
}

uint32_t Mp3File::end_of_sound() {
    uint32_t end = file_size;
    if (end >= 128 && see(end - 128, 128) && std::memcmp(view(end - 128), "TAG", 3) == 0) {
        end -= 128;
    }
    if (end >= 32 && see(end - 32, 32) && std::memcmp(view(end - 32), "APETAGEX", 8) == 0) {
        const uint8_t* footer = view(end - 32);
        const uint32_t body = static_cast<uint32_t>(footer[12]) | static_cast<uint32_t>(footer[13]) << 8 |
                              static_cast<uint32_t>(footer[14]) << 16 | static_cast<uint32_t>(footer[15]) << 24;
        const uint32_t bytes = body + ((footer[23] & 0x80) != 0 ? 32 : 0);
        end -= std::min(end, std::max<uint32_t>(bytes, 32u));
    }
    return std::max(end, sound_offset);
}

// At a constant bit rate it follows from the size. Else every frame is looked at.
void Mp3File::count_frames(uint32_t end) {
    const uint32_t span = end - sound_offset;
    bool constant = true;
    for (uint32_t place = 0; place < 8 && constant; place++) {
        Frame frame{};
        // From the second frame on: the first of a file may be a small one of silence.
        uint32_t at = sound_offset + static_cast<uint32_t>(static_cast<uint64_t>(span) * place / 8);
        for (int i = 0; i < 4 && find_frame(place == 0 ? at : at + 1, frame); i++) {
            constant &= view(frame.offset)[2] >> 4 == first_header[2] >> 4;
            at = place == 0 ? frame.offset + frame.bytes : frame.offset + frame.bytes - 1;
        }
    }
    if (constant) {
        const uint64_t bits = static_cast<uint64_t>(drmp3_hdr_bitrate_kbps(first_header)) * 1000 * frame_samples;
        const uint64_t eight_seconds = 8ULL * static_cast<uint64_t>(sample_rate);
        const uint64_t frames = (span * eight_seconds + bits / 2) / bits;
        total = static_cast<uint32_t>(std::min<uint64_t>(frames * frame_samples, UINT32_MAX / 2));
        tag_frames =
            total / frame_samples; // as if a tag had told: open() then knows it as even, and seeks need no walk
        return;
    }
    Frame frame{};
    while (find_frame(next_offset, frame)) {
        step(frame);
    }
    total = next_number * frame_samples;
}

uint32_t Mp3File::even_offset(uint32_t number) const {
    const uint64_t bits = static_cast<uint64_t>(drmp3_hdr_bitrate_kbps(first_header)) * 1000 * frame_samples;
    return sound_offset + static_cast<uint32_t>(number * bits / 8 / static_cast<uint32_t>(sample_rate));
}

bool Mp3File::find_even(uint32_t number) {
    const uint32_t about = even_offset(number);
    for (uint32_t at = about - 1; at <= about + 1; at++) {
        if (see(at, HEADER) && is_frame(view(at)) && view(at)[2] >> 4 == first_header[2] >> 4) {
            const uint32_t behind = at + frame_bytes(view(at));
            if (see(behind, HEADER) && is_frame(view(behind))) {
                next_offset = at;
                next_number = number;
                return true;
            }
        }
    }
    return false;
}

void Mp3File::step(const Frame& frame) {
    if (next_number == index.size() * INDEX_STEP) {
        index.push_back(frame.offset);
    }
    next_offset = frame.offset + frame.bytes;
    next_number++;
}

bool Mp3File::open(std::FILE* from) {
    file = from;
    if (file == nullptr || std::fseek(file, 0, SEEK_END) != 0) {
        return false;
    }
    std::setvbuf(file, nullptr, _IONBF, 0);
    const long size = std::ftell(file);
    if (size <= 0) {
        return false;
    }
    file_size = static_cast<uint32_t>(size);
    buffer.resize(BUFFER_BYTES);
    if (!find_first(0)) {
        return false;
    }
    sample_rate = static_cast<int>(drmp3_hdr_sample_rate_hz(first_header));
    frame_samples = drmp3_hdr_frame_samples(first_header);
    const Frame first{sound_offset, frame_bytes(first_header)};
    if (DRMP3_HDR_IS_LAYER_1(first_header) == 0 && read_tag(first)) {
        sound_offset += first.bytes;
    }
    next_offset = sound_offset;
    const uint32_t end = end_of_sound();
    if (total == 0) {
        count_frames(end);
    }
    if (tag_frames > 0) {
        const uint32_t fill = even_offset(tag_frames);
        even = fill <= end + 1 && end <= fill + 1;
    }
    seek(0);
    return total > 0;
}

// Without `sound` only its data is kept, for the frames that refer back to it. A frame that cannot be decoded is
// silent, never left out.
bool Mp3File::decode_next(bool sound) {
    Frame frame{};
    if (!find_frame(next_offset, frame) || !see(frame.offset, frame.bytes)) {
        return false;
    }
    if (!decoder) {
        decoder = std::make_unique<Mp3FrameDecoder>();
        decoded.resize(static_cast<size_t>(DRMP3_MAX_SAMPLES_PER_FRAME));
    }
    drmp3dec_frame_info info{};
    const int samples = drmp3dec_decode_frame(&decoder->state, view(frame.offset), static_cast<int>(frame.bytes),
                                              sound ? decoded.data() : nullptr, &info);
    if (samples != static_cast<int>(frame_samples)) {
        std::fill(decoded.begin(), decoded.end(), int16_t{0});
    }
    decoded_from = 0;
    decoded_to = sound ? frame_samples : 0;
    step(frame);
    return true;
}

uint32_t Mp3File::read(int16_t* out, uint32_t frames) {
    frames = std::min(frames, total - std::min(total, position));
    uint32_t done = 0;
    while (done < frames) {
        if (decoded_from == decoded_to && !decode_next(true)) {
            break;
        }
        const uint32_t there = decoded_to - decoded_from;
        if (to_drop > 0) {
            const uint32_t dropped = std::min(to_drop, there);
            decoded_from += dropped;
            to_drop -= dropped;
            continue;
        }
        const uint32_t now = std::min(there, frames - done);
        std::memcpy(out + static_cast<size_t>(done) * channel_count,
                    decoded.data() + static_cast<size_t>(decoded_from) * channel_count,
                    static_cast<size_t>(now) * channel_count * sizeof(int16_t));
        decoded_from += now;
        done += now;
    }
    position += done;
    return done;
}

void Mp3File::seek(uint32_t frame) {
    position = frame;
    const uint64_t place = static_cast<uint64_t>(frame) + skip;
    const uint32_t number = static_cast<uint32_t>(place / frame_samples);
    const uint32_t lead_in = DRMP3_HDR_TEST_MPEG1(first_header) != 0 ? LEAD_IN : LEAD_IN_MPEG2;
    const uint32_t start = number > lead_in ? number - lead_in : 0;
    // From the nearest place known before it, or from here.
    if (!index.empty()) {
        const uint32_t known = std::min(start / INDEX_STEP, static_cast<uint32_t>(index.size() - 1));
        if (next_number > start || known * INDEX_STEP > next_number) {
            next_number = known * INDEX_STEP;
            next_offset = index[known];
        }
    }
    if (even && start > next_number + INDEX_STEP) {
        find_even(start);
    }
    Frame passed{};
    while (next_number < start && find_frame(next_offset, passed)) {
        step(passed);
    }
    if (decoder) {
        *decoder = {};
    }
    while (next_number < number && decode_next(next_number + DECODED_LEAD_IN >= number)) {
    }
    decoded_from = decoded_to = 0;
    to_drop = static_cast<uint32_t>(place % frame_samples);
}
