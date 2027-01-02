#pragma once

#include "../../../libs/global_data.h"
#include "box_base.h"

class FolderBox : public BaseBox {
public:
    int tja_count{0};
    bool is_osu_folder = false;
    std::map<int, Crown> crown;
    std::map<int, Crown> crown_p2;
    bool entered = false;
    bool genre_voice_started = false;
    bool genre_voice_pending = false;
    std::string custom_voice;
    std::string hover_voice() const;
    std::unique_ptr<FadeAnimation> enter_fade;
    std::optional<Texture> box_texture;
    std::optional<Texture> box_icon;

    FolderBox(const fs::path& path, const BoxDef& box_def);
    ~FolderBox() override;

    void load_text() override;
    void unload_text() override;
    // Loads the cover, icon and voice now and keeps them until release_files(). Returns the pictures' bytes.
    size_t hold_files();
    void release_files();

    void update(double current_time) override;

    void enter_box() override;
    void exit_box() override;

    const char* lua_kind() const override { return "folder"; }

protected:
    uint64_t look() const override {
        uint64_t look = BaseBox::look() * 0x100000001B3 + (box_icon ? box_icon->id : 0);
        for (const auto* player : {&crown, &crown_p2}) {
            look = look * 64 + (player->empty() ? 0
                                                : 1 + player->rbegin()->first * 8 +
                                                      static_cast<uint64_t>(player->rbegin()->second));
        }
        return look;
    }

private:
    bool files_loaded = false;
    bool files_held = false;
    void load_files();
};
