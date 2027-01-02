#include "skin_unpack.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <miniz.h>
#include <rapidjson/document.h>
#include <string_view>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace {
    constexpr size_t HEADER = 30; // of a zip entry, before its name
    constexpr size_t ABOUT_LIMIT = 16 * 1024;
    constexpr uint64_t SPARE = 4 * 1024 * 1024; // on the card, beside the image
    constexpr uint64_t SIZE_LIMIT = 1ull << 31; // of an image: files there end at 4 GB
    constexpr uint32_t NOT_HERE = 0xFFFFFFFF;   // a size that only zip64's fields tell

    uint32_t number(std::string_view from, size_t at, size_t bytes) {
        uint32_t value = 0;
        for (size_t i = bytes; i-- > 0;) {
            value = value << 8 | static_cast<unsigned char>(from[at + i]);
        }
        return value;
    }

    std::string part_name(size_t part) {
        char name[24];
        std::snprintf(name, sizeof(name), "image.%03u", static_cast<unsigned>(part));
        return name;
    }
} // namespace

struct SkinUnpacker::Inflater {
    tinfl_decompressor state;
    size_t at = 0;
    // A power of two.
    unsigned char window[128 * 1024];
};

SkinUnpacker::SkinUnpacker(std::string folder, int format)
    : folder(std::move(folder)), format(format), inflater(std::make_unique<Inflater>()) {}

SkinUnpacker::~SkinUnpacker() {
    if (image >= 0) {
        close(image);
    }
}

SkinUnpacker::State SkinUnpacker::fail(std::string why) {
    reason = std::move(why);
    return State::FAILED;
}

void SkinUnpacker::begin_again() {
    header.clear();
    in_data = false;
    about.clear();
    written = parts_done * part_size;
    hash = hash_of_parts;
    if (image >= 0) {
        lseek(image, static_cast<off_t>(written), SEEK_SET);
    }
}

SkinUnpacker::State SkinUnpacker::feed(const char* data, size_t length) {
    while (length > 0) {
        size_t used = 0;
        if (!in_data) {
            size_t wanted = HEADER;
            if (header.size() >= HEADER) {
                wanted += number(header, 26, 2) + number(header, 28, 2);
            }
            used = std::min(length, wanted - header.size());
            header.append(data, used);
            if (header.size() == HEADER && wanted == HEADER) {
                if (number(header, 0, 4) != 0x04034B50) {
                    return fail("This file is not a skin package.");
                }
                wanted += number(header, 26, 2) + number(header, 28, 2);
            }
            if (header.size() == wanted) {
                if (!take_header()) {
                    return State::FAILED;
                }
                in_data = true;
                if (stored == 0) {
                    if (const State state = end_entry(); state != State::MORE) {
                        return state;
                    }
                }
            }
        } else {
            used = std::min<size_t>(length, stored - taken);
            if (const State state = take_data(data, used); state != State::MORE) {
                return state;
            }
            taken += static_cast<uint32_t>(used);
            if (taken == stored) {
                if (const State state = end_entry(); state != State::MORE) {
                    return state;
                }
            }
        }
        data += used;
        length -= used;
    }
    return State::MORE;
}

bool SkinUnpacker::take_header() {
    const uint32_t flags = number(header, 6, 2), method = number(header, 8, 2);
    crc = number(header, 14, 4);
    stored = number(header, 18, 4);
    unpacked = number(header, 22, 4);
    const std::string_view name = std::string_view(header).substr(HEADER, number(header, 26, 2));
    entry = name == "skin.json" ? Entry::ABOUT : name.starts_with("image.") ? Entry::PART : Entry::OTHER;
    // Bit 0: encrypted. Bit 3: the sizes come after the data.
    if ((flags & 9) != 0 || (method != 0 && method != MZ_DEFLATED) || stored == NOT_HERE || unpacked == NOT_HERE ||
        (method == 0 && stored != unpacked)) {
        fail("The skin package was packed in a way that the game cannot read.");
        return false;
    }
    deflated = method == MZ_DEFLATED;
    if (entry == Entry::PART) {
        if (size == 0 || name != part_name(parts_done) || unpacked != std::min(part_size, size - written)) {
            fail("The parts of the skin package are not in order.");
            return false;
        }
    } else if (entry == Entry::ABOUT && unpacked > ABOUT_LIMIT) {
        fail("The skin package describes itself in a way that the game cannot read.");
        return false;
    }
    taken = given = 0;
    crc_so_far = MZ_CRC32_INIT;
    tinfl_init(&inflater->state);
    inflater->at = 0;
    return true;
}

SkinUnpacker::State SkinUnpacker::take_data(const char* data, size_t length) {
    if (entry == Entry::OTHER) {
        return State::MORE;
    }
    const std::string damaged = "The skin package is damaged.";
    if (!deflated) {
        return output(data, length) ? State::MORE : State::FAILED;
    }
    const auto* in = reinterpret_cast<const mz_uint8*>(data);
    while (true) {
        Inflater& to = *inflater;
        size_t got = length, room = sizeof(to.window) - to.at;
        const bool last = taken + (reinterpret_cast<const char*>(in) - data) + length == stored;
        const tinfl_status status = tinfl_decompress(&to.state, in, &got, to.window, to.window + to.at, &room,
                                                     last ? 0 : TINFL_FLAG_HAS_MORE_INPUT);
        in += got;
        length -= got;
        to.at += room;
        if (to.at == sizeof(to.window) || status == TINFL_STATUS_DONE) {
            if (!output(reinterpret_cast<const char*>(to.window), to.at)) {
                return State::FAILED;
            }
            to.at = 0;
        }
        if (status == TINFL_STATUS_NEEDS_MORE_INPUT) {
            return State::MORE;
        }
        if (status == TINFL_STATUS_DONE) {
            return length == 0 && last ? State::MORE : fail(damaged);
        }
        if (status != TINFL_STATUS_HAS_MORE_OUTPUT) {
            return fail(damaged);
        }
    }
}

bool SkinUnpacker::output(const char* data, size_t length) {
    if (length > unpacked - given) {
        fail("The skin package is damaged.");
        return false;
    }
    given += static_cast<uint32_t>(length);
    crc_so_far = static_cast<uint32_t>(mz_crc32(crc_so_far, reinterpret_cast<const mz_uint8*>(data), length));
    if (entry == Entry::ABOUT) {
        about.append(data, length);
        return true;
    }
    return write_image(data, length);
}

bool SkinUnpacker::write_image(const char* data, size_t length) {
    hash.add(data, length);
    while (length > 0) {
        const ssize_t done = write(image, data, length);
        if (done <= 0) {
            fail(std::string("The SD card did not take the skin: ") +
                 (done == 0 || errno == ENOSPC ? "it is full." : std::strerror(errno)));
            return false;
        }
        data += done;
        length -= static_cast<size_t>(done);
        written += static_cast<uint64_t>(done);
    }
    return true;
}

SkinUnpacker::State SkinUnpacker::end_entry() {
    if (entry != Entry::OTHER && (given != unpacked || crc_so_far != crc)) {
        return fail("The skin package is damaged.");
    }
    entry_at += header.size() + stored;
    header.clear();
    in_data = false;
    if (entry == Entry::ABOUT) {
        return read_about();
    }
    return entry == Entry::PART ? end_part() : State::MORE;
}

SkinUnpacker::State SkinUnpacker::describe(std::string_view json) {
    about = json;
    return read_about();
}

std::string SkinUnpacker::image_name() const {
    return part_name(parts_done);
}

SkinUnpacker::State SkinUnpacker::feed_image(const char* data, size_t length) {
    while (length > 0) {
        const uint64_t part_left = std::min(size, (parts_done + 1) * part_size) - written;
        const size_t now = static_cast<size_t>(std::min<uint64_t>(length, part_left));
        if (!write_image(data, now)) {
            return State::FAILED;
        }
        data += now;
        length -= now;
        if (now == part_left) {
            if (const State state = end_part(); state != State::MORE) {
                return state;
            }
        }
    }
    return State::MORE;
}

SkinUnpacker::State SkinUnpacker::end_part() {
    parts_done++;
    if (written < size) {
        hash_of_parts = hash;
        note_part();
        return State::MORE;
    }
    const bool good = fsync(image) == 0;
    const bool closed = close(image) == 0;
    image = -1;
    const std::string unfinished = folder + "/skin.part";
    if (hash.finish() != sha256) { // the next try starts from the beginning
        unlink((unfinished + ".txt").c_str());
        unlink(unfinished.c_str());
        return fail("The skin package is damaged.");
    }
    unlink(path.c_str()); // the card's file system does not rename onto a file
    if (!good || !closed || rename(unfinished.c_str(), path.c_str()) != 0) {
        return fail(std::string("The SD card did not take the skin: ") + std::strerror(errno));
    }
    unlink((unfinished + ".txt").c_str());
    return State::DONE;
}

SkinUnpacker::State SkinUnpacker::read_about() {
    const auto count = [](const rapidjson::Value& in, const char* name) -> uint64_t {
        const auto found = in.FindMember(name);
        return found != in.MemberEnd() && found->value.IsUint64() ? found->value.GetUint64() : 0;
    };
    rapidjson::Document document;
    document.Parse(about.data(), about.size());
    about.clear();
    if (document.HasParseError() || !document.IsObject()) {
        return fail("The skin package describes itself in a way that the game cannot read.");
    }
    const uint64_t its_format = count(document, "format"), revision = count(document, "revision");
    if (its_format != static_cast<uint64_t>(format)) {
        return fail("The skin package is made for " +
                    std::string(its_format > static_cast<uint64_t>(format) ? "a newer" : "an older") +
                    " version of the game.");
    }
    size = count(document, "image_size");
    part_size = count(document, "part_size");
    const auto hash = document.FindMember("image_sha256");
    if (size == 0 || size > SIZE_LIMIT || part_size == 0 || part_size > SIZE_LIMIT || part_size % Sha256::BLOCK != 0 ||
        revision > 99999 || hash == document.MemberEnd() || !hash->value.IsString() ||
        hash->value.GetStringLength() != 64) {
        return fail("The skin package describes itself in a way that the game cannot read.");
    }
    sha256 = hash->value.GetString();
    path = folder + "/skin-f" + std::to_string(format) + "-r" + std::to_string(revision) + ".romfs";
    return go_on_or_start();
}

// Each line: the image's hash, the parts on the card, where the next one is in the zip, and the hash so far. Lines are
// only ever added, so one that was cut off takes none of the others with it.
SkinUnpacker::State SkinUnpacker::go_on_or_start() {
    const bool from_files = entry_at == 0; // no zip was read
    const std::string unfinished = folder + "/skin.part", notes = unfinished + ".txt";
    size_t parts = 0;
    unsigned long long offset = 0;
    struct stat status{};
    const uint64_t there = stat(unfinished.c_str(), &status) == 0 ? static_cast<uint64_t>(status.st_size) : 0;
    if (std::FILE* const file = std::fopen(notes.c_str(), "r")) {
        char line[200], whole[65], so_far[65];
        unsigned count = 0;
        unsigned long long at = 0;
        while (std::fgets(line, sizeof(line), file) != nullptr) {
            if (std::strchr(line, '\n') != nullptr &&
                std::sscanf(line, "%64s %u %llu %64s", whole, &count, &at, so_far) == 4 && sha256 == whole &&
                count * part_size <= there && count * part_size < size && (at > entry_at || from_files) &&
                hash.take_up(so_far, count * part_size)) {
                parts = count;
                offset = at;
            }
        }
        std::fclose(file);
    }
    struct statvfs card{};
    if (const uint64_t needed = size + SPARE - std::min(there, size);
        statvfs(folder.c_str(), &card) == 0 && static_cast<uint64_t>(card.f_bavail) * card.f_frsize < needed) {
        return fail("The SD card needs " + std::to_string(needed / 1000000 + 1) + " MB of free space for the skin.");
    }
    image = open(unfinished.c_str(), parts > 0 ? O_WRONLY : O_WRONLY | O_CREAT | O_TRUNC, 0666);
    parts_done = parts;
    hash_of_parts = hash;
    written = parts * part_size;
    if (image < 0 || lseek(image, static_cast<off_t>(written), SEEK_SET) < 0) {
        return fail(std::string("The SD card did not take the skin: ") + std::strerror(errno));
    }
    if (parts == 0) {
        unlink(notes.c_str());
        return State::MORE;
    }
    entry_at = offset;
    return State::MOVED;
}

void SkinUnpacker::note_part() {
    if (fsync(image) != 0) {
        return;
    }
    if (std::FILE* const file = std::fopen((folder + "/skin.part.txt").c_str(), "a")) {
        std::fprintf(file, "%s %u %llu %s\n", sha256.c_str(), static_cast<unsigned>(parts_done),
                     static_cast<unsigned long long>(entry_at), hash_of_parts.put_aside().c_str());
        std::fclose(file);
    }
}
