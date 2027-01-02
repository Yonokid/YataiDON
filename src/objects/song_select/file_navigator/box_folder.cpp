#include "box_folder.h"

#include "../../../libs/audio/audio.h"
#include "../../../platform/platform.h"

FolderBox::FolderBox(const fs::path& path, const BoxDef& box_def) : BaseBox(path, box_def) {
    this->text_name = box_def.name;
    enter_fade = std::make_unique<FadeAnimation>(250);
}

FolderBox::~FolderBox() {
    if (!custom_voice.empty()) {
        audio.unload_sound(custom_voice);
    }
    release_files();
}

void FolderBox::load_text() {
    BaseBox::load_text();
    load_files();
}

void FolderBox::unload_text() {
    BaseBox::unload_text();
    if (!files_held) {
        release_files();
    }
}

void FolderBox::load_files() {
    if (files_loaded) {
        return;
    }
    files_loaded = true;
    if (is_osu_folder) {
        std::error_code dir_ec;
        auto it = fs::directory_iterator(path, dir_ec);
        auto end = fs::directory_iterator();
        while (!dir_ec && it != end && it->path().extension() != ".jpg" && it->path().extension() != ".png") {
            it++;
        }
        if (!dir_ec && it != end) {
            box_texture = platform_load_folder_picture(it->path());
        }
        return;
    }
    if (fs::exists(path / "box.png")) {
        box_texture = platform_load_folder_picture(path / "box.png");
    }
    if (fs::exists(path / "box_icon.png")) {
        box_icon = platform_load_folder_picture(path / "box_icon.png");
    }
    if (!audio.has_sound(custom_voice) && fs::exists(path / "box.ogg")) {
        custom_voice = audio.load_sound(path / "box.ogg", "box_voice_" + path.string());
    }
}

size_t FolderBox::hold_files() {
    load_files();
    files_held = true;
    size_t bytes = 0;
    for (const auto* picture : {&box_texture, &box_icon}) {
        bytes += picture->has_value() ? static_cast<size_t>((*picture)->width) * (*picture)->height * 4 : 0;
    }
    return bytes;
}

void FolderBox::release_files() {
    for (auto* picture : {&box_texture, &box_icon}) {
        if (picture->has_value()) {
            unload_texture(picture->value());
            picture->reset();
        }
    }
    files_loaded = files_held = false;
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
