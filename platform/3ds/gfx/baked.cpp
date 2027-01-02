#include "baked.h"

#include <3ds.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "../../../src/libs/gfx.h"
#include "../files/datafs.h"
#include "../files/packed_file.h"
#include "gfx_citro3d.h"
#include "page_unpack.h"

namespace baked {

    using packed_file::fnv1a64;
    using packed_file::read_all;

    struct Manifest {
        std::string folder;
        std::vector<Entry> entries;
        std::vector<Page> pages;
        std::vector<Outline> outlines;
        std::vector<std::string> packs;
        std::vector<int> files;
        uint32_t number = 0;
    };

    namespace {

        constexpr std::string_view SKINS = "Skins/";
        constexpr std::string_view GRAPHICS = "Graphics/";

        std::mutex mutex;
        std::unordered_map<std::string, std::unique_ptr<Manifest>> manifests;
        std::unordered_map<const void*, Found> images;
        std::vector<std::string> absent_folders;
        // Packed bytes on their way (read_page, texture_mutex held). The start of a memory page suits the file service.
        alignas(4096) char page_input[PAGE_READ];

        bool sane(const Manifest& manifest) {
            for (const Page& p : manifest.pages) {
                const bool packed = (p.format & PAGE_PACKED) != 0;
                if (p.pack >= manifest.packs.size() || (packed ? p.stored >= p.bytes : p.stored != p.bytes)) {
                    return false;
                }
            }
            for (const Outline& o : manifest.outlines) {
                if (o.corners < 3 || o.corners > std::size(o.at)) {
                    return false;
                }
            }
            return std::all_of(manifest.entries.begin(), manifest.entries.end(),
                               [&](const Entry& e) { return e.page == NO_PAGE || e.page < manifest.pages.size(); });
        }

        std::unique_ptr<Manifest> load_manifest(const std::string& skin) {
            auto manifest = std::make_unique<Manifest>();
            manifest->folder = datafs::in_build("/Skins/" + skin + "/Baked/");
            manifest->number = static_cast<uint32_t>(manifests.size()) + 1;
            FILE* file = std::fopen((manifest->folder + "manifest.bin").c_str(), "rb");
            if (file == nullptr) {
                return manifest;
            }
            struct {
                char magic[4];
                uint32_t entries, packs, pages, outlines, name_bytes;
            } header{};
            std::vector<uint32_t> name_offsets;
            std::vector<char> names;
            const bool started = std::fread(&header, sizeof(header), 1, file) == 1;
            const bool ours = started && std::memcmp(header.magic, "YBM3", 4) == 0;
            bool ok = false;
            if (ours && std::fseek(file, 0, SEEK_END) == 0) {
                // The counts have to add up to the file before memory is taken for them.
                const uint64_t size = sizeof(header) + uint64_t{header.packs} * sizeof(uint32_t) +
                                      uint64_t{header.pages} * sizeof(Page) + uint64_t{header.entries} * sizeof(Entry) +
                                      uint64_t{header.outlines} * sizeof(Outline) + header.name_bytes;
                const long there = std::ftell(file);
                ok = there >= 0 && static_cast<uint64_t>(there) == size &&
                     std::fseek(file, sizeof(header), SEEK_SET) == 0 && read_all(file, name_offsets, header.packs) &&
                     read_all(file, manifest->pages, header.pages) &&
                     read_all(file, manifest->entries, header.entries) &&
                     read_all(file, manifest->outlines, header.outlines) && read_all(file, names, header.name_bytes) &&
                     !names.empty() && names.back() == '\0';
            }
            std::fclose(file);
            if (ok) {
                for (const uint32_t offset : name_offsets) {
                    manifest->packs.emplace_back(offset < names.size() ? names.data() + offset : "");
                }
                ok = sane(*manifest);
            }
            if (!ok) {
                if (started && !ours) {
                    std::printf(
                        "baked: %smanifest.bin is of another version (%.4s, this build reads YBM3), pictures of "
                        "this skin are decoded instead\n",
                        manifest->folder.c_str(), header.magic);
                } else {
                    std::printf("baked: %smanifest.bin is damaged, pictures of this skin are decoded instead\n",
                                manifest->folder.c_str());
                }
                manifest->entries.clear();
                manifest->pages.clear();
                manifest->outlines.clear();
                manifest->packs.clear();
                return manifest;
            }
            manifest->files.assign(manifest->packs.size(), -1);
            std::printf("baked: skin %s: %u pictures, %u pages in %u packs\n", skin.c_str(),
                        static_cast<unsigned>(header.entries), static_cast<unsigned>(header.pages),
                        static_cast<unsigned>(header.packs));
            return manifest;
        }

    } // namespace

    Found find(const char* path) {
        if (path == nullptr) {
            return {};
        }
        std::string_view text(path);
        size_t start = text.find(SKINS);
        while (start != std::string_view::npos && start != 0 && text[start - 1] != '/' && text[start - 1] != ':') {
            start = text.find(SKINS, start + 1);
        }
        if (start == std::string_view::npos) {
            return {};
        }
        text.remove_prefix(start);
        const size_t name_end = text.find('/', SKINS.size());
        if (name_end == std::string_view::npos || text.substr(name_end + 1, GRAPHICS.size()) != GRAPHICS) {
            return {};
        }
        const std::string skin(text.substr(SKINS.size(), name_end - SKINS.size()));
        const Manifest* manifest = nullptr;
        {
            std::scoped_lock lock(mutex);
            auto found = manifests.find(skin);
            if (found == manifests.end()) {
                found = manifests.emplace(skin, load_manifest(skin)).first;
            }
            manifest = found->second.get();
        }
        const uint64_t hash = fnv1a64(text);
        const auto entry = std::lower_bound(manifest->entries.begin(), manifest->entries.end(), hash,
                                            [](const Entry& e, uint64_t h) { return e.hash < h; });
        if (entry == manifest->entries.end() || entry->hash != hash) {
            return {};
        }
        if (entry->page == NO_PAGE && entry->full_w == 0) {
            std::string_view folder = text.substr(name_end + 1 + GRAPHICS.size());
            folder = folder.substr(0, folder.find('/'));
            std::scoped_lock lock(mutex);
            if (std::find(absent_folders.begin(), absent_folders.end(), folder) == absent_folders.end()) {
                absent_folders.emplace_back(folder);
                std::printf("baked: this build has no pictures for %.*s, only their sizes\n",
                            static_cast<int>(folder.size()), folder.data());
            }
        }
        return {manifest, &*entry};
    }

    Found of_image(const Image& image) {
        if (image.data == nullptr) {
            return {};
        }
        std::scoped_lock lock(mutex);
        const auto found = images.find(image.data);
        return found == images.end() ? Found{} : found->second;
    }

    std::span<const Outline> outlines(const Found& found) {
        const auto& all = found.manifest->outlines;
        const auto own = std::ranges::equal_range(all, found.entry - found.manifest->entries.data(), {},
                                                  [](const Outline& o) { return std::ptrdiff_t{o.entry}; });
        return {own.begin(), own.end()};
    }

    const Page& page(const Manifest& manifest, uint32_t index) {
        return manifest.pages[index];
    }

    uint64_t page_key(const Manifest& manifest, uint32_t index) {
        return static_cast<uint64_t>(manifest.number) << 32 | index;
    }

    bool read_page(const Manifest& manifest, uint32_t index, void* target) {
        if (index >= manifest.pages.size()) {
            return false;
        }
        const Page& p = manifest.pages[index];
        if (p.pack >= manifest.packs.size()) {
            return false;
        }
        int& file = const_cast<Manifest&>(manifest).files[p.pack];
        if (file < 0) {
            file = open((manifest.folder + manifest.packs[p.pack]).c_str(), O_RDONLY);
            if (file < 0) {
                std::printf("baked: cannot open %s\n", manifest.packs[p.pack].c_str());
                return false;
            }
        }
        const auto read_on = [&](char* into, uint32_t bytes) {
            uint32_t done = 0;
            while (done < bytes) {
                const ssize_t got = read(file, into + done, bytes - done);
                if (got <= 0) {
                    break;
                }
                done += static_cast<uint32_t>(got);
            }
            return done == bytes;
        };
        const PageRead result = lseek(file, static_cast<off_t>(p.offset), SEEK_SET) < 0
                                    ? PageRead::READ_FAILED
                                    : load_page(read_on, (p.format & PAGE_PACKED) != 0, p.stored,
                                                static_cast<char*>(target), p.bytes, page_input);
        if (result != PageRead::DONE) {
            std::printf("baked: page %lu in %s %s\n", static_cast<unsigned long>(index), manifest.packs[p.pack].c_str(),
                        result == PageRead::DAMAGED ? "is damaged" : "ends early or cannot be read");
            return false;
        }
        return true;
    }

} // namespace baked

Image real_load_image(const char* path) __asm__("__real__Z10load_imagePKc");
Texture real_load_texture(const char* path) __asm__("__real__Z12load_texturePKc");
Texture real_load_texture_mipmapped(const char* path, int filter) __asm__("__real__Z22load_texture_mipmappedPKci");
Rect real_get_image_alpha_border(Image image, float threshold) __asm__("__real__Z22get_image_alpha_border5Imagef");
void real_unload_image(Image image) __asm__("__real__Z12unload_image5Image");

Image wrap_load_image(const char* path) __asm__("__wrap__Z10load_imagePKc");
Texture wrap_load_texture(const char* path) __asm__("__wrap__Z12load_texturePKc");
Texture wrap_load_texture_mipmapped(const char* path, int filter) __asm__("__wrap__Z22load_texture_mipmappedPKci");
Rect wrap_get_image_alpha_border(Image image, float threshold) __asm__("__wrap__Z22get_image_alpha_border5Imagef");
void wrap_unload_image(Image image) __asm__("__wrap__Z12unload_image5Image");

// The linker says nothing when a --wrap name (CMakeLists.txt) no longer exists, and the game would then have no
// pictures. If one of these fails, the function in gfx.h has changed: change the names above and in CMakeLists.txt with
// it.
static_assert(std::is_same_v<decltype(&load_image), decltype(&real_load_image)>);
static_assert(std::is_same_v<decltype(&load_texture), decltype(&real_load_texture)>);
static_assert(std::is_same_v<decltype(&load_texture_mipmapped), decltype(&real_load_texture_mipmapped)>);
static_assert(std::is_same_v<decltype(&get_image_alpha_border), decltype(&real_get_image_alpha_border)>);
static_assert(std::is_same_v<decltype(&unload_image), decltype(&real_unload_image)>);

namespace {
    bool model_picture(const char* path) {
        return path != nullptr && std::strstr(path, "/Models/") != nullptr;
    }
} // namespace

Image wrap_load_image(const char* path) {
    const baked::Found found = baked::find(path);
    if (!found) {
        Image image = real_load_image(path);
        if (model_picture(path) && image.data != nullptr) {
            image.mipmaps = gfx_citro3d::MODEL_PICTURE;
        }
        return image;
    }
    // One blank pixel stands for the picture: its address ties it to the baked entry. At full size these images filled
    // the heap while a song's folders loaded.
    Image image;
    image.width = 1;
    image.height = 1;
    image.mipmaps = 1;
    image.format = pixel_format::GRAYSCALE;
    image.data = std::calloc(1, 1);
    if (image.data == nullptr) {
        return {};
    }
    std::scoped_lock lock(baked::mutex);
    baked::images[image.data] = found;
    return image;
}

void wrap_unload_image(Image image) {
    if (image.data != nullptr) {
        std::scoped_lock lock(baked::mutex);
        baked::images.erase(image.data);
    }
    real_unload_image(image);
}

Rect wrap_get_image_alpha_border(Image image, float threshold) {
    if (const baked::Found found = baked::of_image(image)) {
        const baked::Entry& e = *found.entry;
        return {static_cast<float>(e.border_x), static_cast<float>(e.border_y), static_cast<float>(e.border_w),
                static_cast<float>(e.border_h)};
    }
    return real_get_image_alpha_border(image, threshold);
}

// The originals load through a helper inside their own file, which the linker does not redirect.
Texture wrap_load_texture(const char* path) {
    if (!baked::find(path) && !model_picture(path)) {
        return real_load_texture(path);
    }
    const Image image = load_image(path);
    const Texture texture = load_texture_from_image(image);
    unload_image(image);
    return texture;
}

Texture wrap_load_texture_mipmapped(const char* path, int filter) {
    if (!baked::find(path)) {
        return real_load_texture_mipmapped(path, filter);
    }
    return load_texture(path);
}
