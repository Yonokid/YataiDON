#include "picture_names.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "datafs.h"
#include "packed_file.h"

namespace picture_names {

    using packed_file::fnv1a64;
    using packed_file::read_all;

    struct Skin {
        struct Row {
            uint64_t hash; // FNV-1a of "Skins/<skin>/Graphics/..."
            uint32_t first, count;
        };
        static constexpr uint32_t IS_FOLDER = 0x80000000;
        std::vector<Row> folders;      // sorted by hash
        std::vector<uint32_t> entries; // where a name starts in `names`; a folder's are sorted by name
        std::vector<char> names;
    };

    namespace {

        constexpr std::string_view SKINS = "/Skins/";
        constexpr std::string_view GRAPHICS = "/Graphics";

        std::mutex mutex;
        std::vector<std::pair<std::string, std::shared_ptr<const Skin>>> skins;

        bool read(std::FILE* file, Skin& skin) {
            struct {
                char magic[4];
                uint32_t folders, entries, name_bytes;
            } header{};
            constexpr uint32_t MOST = 1u << 20; // of anything, against a damaged file's numbers
            return std::fread(&header, sizeof(header), 1, file) == 1 && std::memcmp(header.magic, "YPN1", 4) == 0 &&
                   header.folders < MOST && header.entries < MOST && header.name_bytes < MOST &&
                   read_all(file, skin.folders, header.folders) && read_all(file, skin.entries, header.entries) &&
                   read_all(file, skin.names, header.name_bytes) && !skin.names.empty() && skin.names.back() == '\0' &&
                   std::ranges::all_of(
                       skin.entries, [&](uint32_t e) { return (e & ~Skin::IS_FOLDER) < skin.names.size(); }) &&
                   std::ranges::all_of(
                       skin.folders,
                       [&](const Skin::Row& row) {
                           return row.first <= skin.entries.size() && row.count <= skin.entries.size() - row.first;
                       });
        }

        std::shared_ptr<const Skin> of(std::string_view name) {
            std::scoped_lock lock(mutex);
            for (const auto& [known, skin] : skins) {
                if (known == name) {
                    return skin;
                }
            }
            std::shared_ptr<Skin> skin;
            const std::string path = datafs::in_build("/Skins/" + std::string(name) + "/Baked/names.bin");
            if (std::FILE* file = std::fopen(path.c_str(), "rb")) {
                skin = std::make_shared<Skin>();
                if (!read(file, *skin)) {
                    std::printf("pictures: %s is damaged\n", path.c_str());
                    skin.reset();
                }
                std::fclose(file);
            }
            skins.emplace_back(name, skin);
            return skin;
        }

        const char* name_of(const Skin& skin, uint32_t entry) {
            return skin.names.data() + (entry & ~Skin::IS_FOLDER);
        }

    } // namespace

    Folder folder(std::string_view path) {
        if (!path.starts_with(SKINS)) {
            return {};
        }
        const size_t end = path.find('/', SKINS.size());
        if (end == std::string_view::npos || !path.substr(end).starts_with(GRAPHICS)) {
            return {};
        }
        std::shared_ptr<const Skin> skin = of(path.substr(SKINS.size(), end - SKINS.size()));
        if (skin == nullptr) {
            return {};
        }
        const uint64_t hash = fnv1a64(path.substr(1));
        const auto row = std::ranges::lower_bound(skin->folders, hash, {}, &Skin::Row::hash);
        if (row == skin->folders.end() || row->hash != hash) {
            return {};
        }
        const uint32_t first = row->first, count = row->count;
        return {std::move(skin), first, count};
    }

    Entry entry(const Folder& folder, uint32_t index) {
        const uint32_t entry = folder.skin->entries[folder.first + index];
        return {name_of(*folder.skin, entry), (entry & Skin::IS_FOLDER) != 0};
    }

    Kind find(std::string_view path) {
        const size_t slash = path.rfind('/');
        const Folder parent = slash == std::string_view::npos ? Folder{} : folder(path.substr(0, slash));
        if (!parent) {
            return Kind::NOTHING;
        }
        const auto first = parent.skin->entries.begin() + parent.first, last = first + parent.count;
        const std::string_view name = path.substr(slash + 1);
        const auto found = std::lower_bound(
            first, last, name, [&](uint32_t e, std::string_view n) { return name_of(*parent.skin, e) < n; });
        if (found == last || name_of(*parent.skin, *found) != name) {
            return Kind::NOTHING;
        }
        return (*found & Skin::IS_FOLDER) ? Kind::FOLDER : Kind::PICTURE;
    }

} // namespace picture_names
