#include "skin_image.h"

#include <3ds.h>
#include <cstdio>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "../files/datafs.h"

namespace skin_image {

    const int FORMAT = YATAIDON_SKIN_FORMAT;
    const int REVISION = YATAIDON_SKIN_REVISION;

    namespace {
        struct Image {
            std::string name;
            int format, revision;
        };
        std::string mounted;

        std::vector<Image> on_card() {
            std::vector<Image> images;
            if (DIR* const folder = opendir(datafs::SD_ROOT)) {
                while (const dirent* entry = readdir(folder)) {
                    Image image{entry->d_name, 0, 0};
                    int end = 0;
                    if (std::sscanf(entry->d_name, "skin-f%d-r%d.romfs%n", &image.format, &image.revision, &end) == 2 &&
                        end > 0 && image.name.size() == static_cast<size_t>(end)) {
                        images.push_back(std::move(image));
                    }
                }
                closedir(folder);
            }
            return images;
        }

        bool mount_one(const std::string& name) {
            const std::string path = datafs::SD_ROOT + ("/" + name);
            Handle file = 0;
            // romfsMountFromFile wants the system's handle, not the C library's; it closes it in every case.
            if (R_FAILED(FSUSER_OpenFileDirectly(&file, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""),
                                                 fsMakePath(PATH_ASCII, path.c_str() + sizeof("sdmc:") - 1),
                                                 FS_OPEN_READ, 0)) ||
                R_FAILED(romfsMountFromFile(file, 0, "skin"))) {
                return false;
            }
            struct stat status{};
            if (stat("skin:/Skins", &status) != 0) {
                romfsUnmount("skin");
                return false;
            }
            return true;
        }
    } // namespace

    Found mount() {
        struct stat status{};
        if (stat("romfs:/Skins", &status) == 0) {
            return Found::CURRENT;
        }
        unmount();
        std::vector<Image> images = on_card();
        while (true) {
            const Image* best = nullptr;
            for (const Image& image : images) {
                if (image.format == FORMAT && (best == nullptr || image.revision > best->revision)) {
                    best = &image;
                }
            }
            if (best == nullptr) {
                return Found::NOTHING;
            }
            if (mount_one(best->name)) {
                mounted = best->name;
                datafs::use_skin_image(true);
                std::printf("skin: %s\n", mounted.c_str());
                return best->revision < REVISION ? Found::OLDER : Found::CURRENT;
            }
            std::printf("skin: %s cannot be used\n", best->name.c_str());
            images.erase(images.begin() + (best - images.data()));
        }
    }

    void unmount() {
        if (!mounted.empty()) {
            datafs::use_skin_image(false);
            romfsUnmount("skin");
            mounted.clear();
        }
    }

    void clean_up(bool all_but_mounted) {
        for (const Image& image : on_card()) {
            if (image.format != FORMAT || (all_but_mounted && !mounted.empty() && image.name != mounted)) {
                std::printf("skin: %s is no longer needed\n", image.name.c_str());
                unlink((datafs::SD_ROOT + ("/" + image.name)).c_str());
            }
        }
    }

} // namespace skin_image
