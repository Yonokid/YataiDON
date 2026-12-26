#include "box_folder.h"

#include "../../../libs/audio/audio.h"

FolderBox::FolderBox(const fs::path& path, const BoxDef& box_def) : BaseBox(path, box_def) {
    this->text_name = box_def.name;
    enter_fade = std::make_unique<FadeAnimation>(250);
}

FolderBox::~FolderBox() {
    if (!custom_voice.empty()) {
        audio.unload_sound(custom_voice);
    }
    if (box_texture.has_value()) {
        unload_texture(box_texture.value());
    }
    if (box_icon.has_value()) {
        unload_texture(box_icon.value());
    }
}

void FolderBox::load_text() {
    BaseBox::load_text();
    if (is_osu_folder) {
        std::error_code dir_ec;
        auto it = fs::directory_iterator(path, dir_ec);
        auto end = fs::directory_iterator();
        while (!dir_ec && it != end && it->path().extension() != ".jpg" && it->path().extension() != ".png") {
            it++;
        }
        if (!dir_ec && it != end) {
            box_texture = load_texture_mipmapped((it->path()).string().c_str());
        }
    } else if (fs::exists(fs::path(path / "box.png")) && !box_texture.has_value()) {
        box_texture = load_texture_mipmapped((path / "box.png").string().c_str());
    }
    if (!is_osu_folder && fs::exists(path / "box_icon.png") && !box_icon.has_value()) {
        box_icon = load_texture_mipmapped((path / "box_icon.png").string().c_str());
    }
    if (!is_osu_folder && !audio.has_sound(custom_voice) && fs::exists(path / "box.ogg")) {
        custom_voice = audio.load_sound(path / "box.ogg", "box_voice_" + path.string());
    }
    text_loaded = true;
}

void FolderBox::unload_text() {
    BaseBox::unload_text();
    if (box_texture.has_value()) {
        unload_texture(box_texture.value());
        box_texture.reset();
    }
    if (box_icon.has_value()) {
        unload_texture(box_icon.value());
        box_icon.reset();
    }
}

std::string FolderBox::hover_voice() const {
    if (collection == WAIWAI_MODE_COLLECTION) {
        return "voice_waiwai_open";
    }
    if (collection == WAIWAI_NORMAL_COLLECTION) {
        return "voice_waiwai_exit";
    }
    if (!custom_voice.empty()) {
        return custom_voice;
    }
    return "genre_voice_" + std::to_string(static_cast<int>(genre_index));
}

void FolderBox::update(double current_time) {
    bool is_open_prev = yellow_box_opened;
    enter_fade->update(current_time);
    BaseBox::update(current_time);

    if (!is_open_prev && yellow_box_opened) {
        genre_voice_pending = global_data.hold_genre_voice;
        if (!genre_voice_pending && !audio.is_sound_playing("voice_enter")) {
            audio.play_sound(hover_voice(), VolumePreset::VOICE);
            genre_voice_started = true;
        }
    } else if (yellow_box_opened && genre_voice_pending && !global_data.hold_genre_voice) {
        genre_voice_pending = false;
        audio.play_sound(hover_voice(), VolumePreset::VOICE);
        genre_voice_started = true;
    } else if (!yellow_box_opened) {
        genre_voice_pending = false;
        if (genre_voice_started) {
            audio.stop_sound(hover_voice());
            genre_voice_started = false;
        }
    }
}

void FolderBox::enter_box() {
    entered = true;
    enter_fade->start();
    if (genre_voice_started) {
        audio.stop_sound(hover_voice());
    }
}

void FolderBox::exit_box() {
    entered = false;
    enter_fade->reset();
}
