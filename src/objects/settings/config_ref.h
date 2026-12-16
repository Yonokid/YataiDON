#pragma once

#include <optional>
#include <variant>

#include "../../libs/file/config_fields.h"
#include "../../libs/file/scores.h"
#include "../../libs/global_data.h"

struct ConfigRef {
    std::variant<bool*, int*, float*, std::string*, std::vector<int>*, fs::path*, std::vector<fs::path>*> ptr;

    ConfigRef(bool* p) : ptr(p) {}
    ConfigRef(int* p) : ptr(p) {}
    ConfigRef(float* p) : ptr(p) {}
    ConfigRef(std::string* p) : ptr(p) {}
    ConfigRef(std::vector<int>* p) : ptr(p) {}
    ConfigRef(fs::path* p) : ptr(p) {}
    ConfigRef(std::vector<fs::path>* p) : ptr(p) {}

    bool get_bool() const {
        if (auto* p = std::get_if<bool*>(&ptr)) {
            return **p;
        }
        throw std::runtime_error("ConfigRef: not a bool");
    }
    int get_int() const {
        if (auto* p = std::get_if<int*>(&ptr)) {
            return **p;
        }
        throw std::runtime_error("ConfigRef: not an int");
    }
    float get_float() const {
        if (auto* p = std::get_if<float*>(&ptr)) {
            return **p;
        }
        throw std::runtime_error("ConfigRef: not a float");
    }
    std::vector<int> get_vec() const {
        if (auto* p = std::get_if<std::vector<int>*>(&ptr)) {
            return **p;
        }
        throw std::runtime_error("ConfigRef: not a vector<int>");
    }
    std::string get_str() const {
        if (auto* p = std::get_if<fs::path*>(&ptr)) {
            return (*p)->string();
        }
        if (auto* p = std::get_if<std::string*>(&ptr)) {
            return **p;
        }
        throw std::runtime_error("ConfigRef: not a string/path");
    }

    void set_bool(bool v) {
        if (auto* p = std::get_if<bool*>(&ptr)) {
            **p = v;
        } else {
            throw std::runtime_error("ConfigRef: not a bool");
        }
    }
    void set_int(int v) {
        if (auto* p = std::get_if<int*>(&ptr)) {
            **p = v;
        } else {
            throw std::runtime_error("ConfigRef: not an int");
        }
    }
    void set_float(float v) {
        if (auto* p = std::get_if<float*>(&ptr)) {
            **p = v;
        } else {
            throw std::runtime_error("ConfigRef: not a float");
        }
    }
    void set_vec(const std::vector<int>& v) {
        if (auto* p = std::get_if<std::vector<int>*>(&ptr)) {
            **p = v;
        } else {
            throw std::runtime_error("ConfigRef: not a vector<int>");
        }
    }
    void set_str(const std::string& v) {
        if (auto* p = std::get_if<fs::path*>(&ptr)) {
            **p = v;
            return;
        }
        if (auto* p = std::get_if<std::string*>(&ptr)) {
            **p = v;
            return;
        }
        throw std::runtime_error("ConfigRef: not a string/path");
    }

    bool is_bool() const { return std::holds_alternative<bool*>(ptr); }
    bool is_int() const { return std::holds_alternative<int*>(ptr); }
    bool is_float() const { return std::holds_alternative<float*>(ptr); }
    bool is_vec() const { return std::holds_alternative<std::vector<int>*>(ptr); }
    bool is_str() const { return std::holds_alternative<std::string*>(ptr) || std::holds_alternative<fs::path*>(ptr); }
};

inline ConfigRef get_config_ref(const std::string& path) {
    Config* c = global_data.config;
    if (!c) {
        throw std::runtime_error("Config not initialized");
    }

    std::optional<ConfigRef> ordinary;
    const auto slash = path.find('/');
    const std::string_view section = std::string_view(path).substr(0, slash);
    const std::string_view key =
        slash == std::string::npos ? std::string_view{} : std::string_view(path).substr(slash + 1);

    visit_config_fields(*c, [&](std::string_view name, std::string_view field, auto& value, bool setting) {
        if (setting && section == name && key == field) {
            ordinary.emplace(&value);
        }
    });

    if (ordinary) {
        return *ordinary;
    }

    // paths
    if (path == "paths/skin") {
        return &c->paths.skin;
    }
    if (path == "paths/tja_path") {
        return &c->paths.tja_path;
    }
    // network
    if (path == "network/access_code_1") {
        return &c->network.access_code_1;
    }
    if (path == "network/access_code_2") {
        return &c->network.access_code_2;
    }
    // nameplate_1p → player 1 data cache
    if (path.starts_with("nameplate_") && !_scores_manager_ptr) {
        throw std::runtime_error("Scores manager not initialized");
    }
    if (path == "nameplate_1p/name") {
        return &scores_manager.player_1_data.username;
    }
    if (path == "nameplate_1p/title") {
        return &scores_manager.player_1_data.title;
    }
    if (path == "nameplate_1p/title_bg") {
        return &scores_manager.player_1_data.title_bg;
    }
    if (path == "nameplate_1p/dan") {
        return &scores_manager.player_1_data.dan;
    }
    if (path == "nameplate_1p/gold") {
        return &scores_manager.player_1_data.gold;
    }
    if (path == "nameplate_1p/rainbow") {
        return &scores_manager.player_1_data.rainbow;
    }
    // nameplate_2p → player 2 data cache
    if (path == "nameplate_2p/name") {
        return &scores_manager.player_2_data.username;
    }
    if (path == "nameplate_2p/title") {
        return &scores_manager.player_2_data.title;
    }
    if (path == "nameplate_2p/title_bg") {
        return &scores_manager.player_2_data.title_bg;
    }
    if (path == "nameplate_2p/dan") {
        return &scores_manager.player_2_data.dan;
    }
    if (path == "nameplate_2p/gold") {
        return &scores_manager.player_2_data.gold;
    }
    if (path == "nameplate_2p/rainbow") {
        return &scores_manager.player_2_data.rainbow;
    }
    // keys (single ints stored in config)
    if (path == "keys/exit_key") {
        return &c->keys.exit_key;
    }
    if (path == "keys/fullscreen_key") {
        return &c->keys.fullscreen_key;
    }
    if (path == "keys/borderless_key") {
        return &c->keys.borderless_key;
    }
    if (path == "keys/back_key") {
        return &c->keys.back_key;
    }
    if (path == "keys/restart_key") {
        return &c->keys.restart_key;
    }
    // keys_1p/2p / gamepad (vector<int>)
    if (path == "keys_1p/left_kat") {
        return &c->keys_1p.left_kat;
    }
    if (path == "keys_1p/left_don") {
        return &c->keys_1p.left_don;
    }
    if (path == "keys_1p/right_don") {
        return &c->keys_1p.right_don;
    }
    if (path == "keys_1p/right_kat") {
        return &c->keys_1p.right_kat;
    }
    if (path == "keys_2p/left_kat") {
        return &c->keys_2p.left_kat;
    }
    if (path == "keys_2p/left_don") {
        return &c->keys_2p.left_don;
    }
    if (path == "keys_2p/right_don") {
        return &c->keys_2p.right_don;
    }
    if (path == "keys_2p/right_kat") {
        return &c->keys_2p.right_kat;
    }
    if (path == "gamepad_1p/left_kat") {
        return &c->gamepad_1p.left_kat;
    }
    if (path == "gamepad_1p/left_don") {
        return &c->gamepad_1p.left_don;
    }
    if (path == "gamepad_1p/right_don") {
        return &c->gamepad_1p.right_don;
    }
    if (path == "gamepad_1p/right_kat") {
        return &c->gamepad_1p.right_kat;
    }
    if (path == "gamepad_2p/left_kat") {
        return &c->gamepad_2p.left_kat;
    }
    if (path == "gamepad_2p/left_don") {
        return &c->gamepad_2p.left_don;
    }
    if (path == "gamepad_2p/right_don") {
        return &c->gamepad_2p.right_don;
    }
    if (path == "gamepad_2p/right_kat") {
        return &c->gamepad_2p.right_kat;
    }

    throw std::runtime_error("Unknown config path: " + path);
}
