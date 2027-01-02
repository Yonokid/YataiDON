#pragma once

#include <array>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "../../../libs/gfx/color_utils.h"
#include "../../../libs/gfx/texture.h"

class GradientTextures {
public:
    static constexpr std::array<const char*, 3> BOX = {"folder_texture_left", "folder_texture", "folder_texture_right"};
    static constexpr std::array<const char*, 4> BACKGROUND = {
        "folder_background_edge", "folder_background", "folder_background_folder_edge", "folder_background_folder"};

    GradientTextures() = default;
    explicit GradientTextures(std::vector<Color> stops);

    bool active() const { return stops_.size() > 1; }
    const std::vector<Color>& stops() const { return stops_; }

    std::shared_ptr<TextureObject> get(const std::string& name);

    // Call once a frame until it returns true.
    bool prepare(std::span<const char* const> names);

    static void cancel_prepared();
    // When the game closes, before the renderer does.
    static void stop_preparing();

private:
    std::string key_of(const TextureObject* source, const std::string& name) const;
    std::shared_ptr<TextureObject> made_before(const std::string& key, const std::string& name,
                                               const TextureObject* source);

    std::vector<Color> stops_;
    std::string stops_key;
    std::map<std::string, std::shared_ptr<TextureObject>> cache;
    std::vector<std::string> asked;
};
