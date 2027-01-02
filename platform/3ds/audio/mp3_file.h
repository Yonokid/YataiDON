#pragma once

#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

struct Mp3FrameDecoder;

// Begins and ends where libsndfile with libmpg123 does on a desktop: the encoder's silence is left out where the LAME
// tag tells its length. Otherwise a song would be up to 50 ms off its notes.
class Mp3File {
public:
    Mp3File();
    ~Mp3File();
    Mp3File(const Mp3File&) = delete;
    Mp3File& operator=(const Mp3File&) = delete;

    // Takes the file over, also when it answers false.
    bool open(std::FILE* from);

    int channels() const { return channel_count; }
    int rate() const { return sample_rate; }
    // The length by the file's tag, else counted or worked out from its size. A cut file may hold less.
    uint32_t length() const { return total; }

    uint32_t read(int16_t* out, uint32_t frames);
    // To exactly this frame. The first time it goes far into a file, it reads the file up to there, unless all frames
    // of the file are known to be of one size.
    void seek(uint32_t frame);

private:
    struct Frame {
        uint32_t offset, bytes;
    };

    bool see(uint32_t offset, uint32_t bytes);
    const uint8_t* view(uint32_t offset) const { return buffer.data() + (offset - buffer_offset); }
    bool is_frame(const uint8_t* header) const;
    bool find_first(uint32_t from);
    bool find_frame(uint32_t from, Frame& found);
    bool read_tag(const Frame& frame);
    uint32_t end_of_sound();
    void count_frames(uint32_t end);
    uint32_t even_offset(uint32_t number) const; // where a frame begins, give or take a byte, when they are even
    bool find_even(uint32_t number);
    void step(const Frame& frame);
    bool decode_next(bool sound);

    std::FILE* file = nullptr;
    uint32_t file_size = 0;
    std::vector<uint8_t> buffer;
    uint32_t buffer_offset = 0, buffer_bytes = 0;

    uint8_t first_header[4] = {};
    int channel_count = 0, sample_rate = 0;
    uint32_t frame_samples = 0;
    uint32_t sound_offset = 0;
    uint32_t tag_frames = 0;
    bool even = false; // as many as fill the file at one bit rate: no other data between them
    uint32_t skip = 0;
    uint32_t total = 0;

    std::vector<uint32_t> index;
    uint32_t next_offset = 0;
    uint32_t next_number = 0;

    std::unique_ptr<Mp3FrameDecoder> decoder;
    std::vector<int16_t> decoded;
    uint32_t decoded_from = 0, decoded_to = 0;
    uint32_t to_drop = 0;
    uint32_t position = 0;
};
