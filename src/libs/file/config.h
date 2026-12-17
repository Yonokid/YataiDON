#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <toml++/toml.h>
#include <vector>

#include "../network/online_songs.h"

namespace fs = std::filesystem;

struct Config;
// Platform overrides applied after config.toml is read, and extra keys written when saving
// (implemented per platform; no-ops on most).
void platform_load_config(Config& config, const toml::table& file);
void platform_save_config(const Config& config, toml::table& out);

struct GeneralConfig {
    bool fps_counter = false;
    int audio_offset = 0;
    int visual_offset = 0;
    std::string language = "en";
    bool song_timer = false;
    bool judge_counter = false;
    bool show_timing_offset = false;
    bool offset_bar = false;
    std::string log_level = "info";
    int practice_mode_bar_delay = 1;
    std::string score_method = "shinuchi";
    bool display_bpm = false;
    int webcam_number = -1;
    bool touch_input = false;
    float touch_drum_size = 1.0f;
    bool skin_updater = true;
    bool auto_update = true;
    bool fast_transitions = false;
    bool ignore_account_appearance = true;
    bool discord_rpc = true;
};

struct LimitsConfig {
    bool timer_frozen = true;
    int song_limit = 0;
    int practice_time_limit = 120; // seconds, 0 = unlimited
};

struct CardReaderConfig {
    std::string backend = "serial";
    std::string device;
    bool enabled = false;
    std::string port = "/dev/ttyUSB0";
    int baudrate = 38400;
};

struct NetworkConfig {
    std::string access_code_1;
    std::string access_code_2;
    bool online_play = false;
    bool sync_scores = false;
    bool auto_login = true;
    bool guest_mode = false; // seats joined without a card play as guests: nothing is saved
};

struct PathsConfig {
    std::vector<fs::path> tja_path;
    online_songs::Manifests song_manifests; // tja_path entries that are manifest URLs, and the mirror each became
    fs::path start_path; // box folder song select opens in: absolute or relative to a tja_path; empty for the roots
    fs::path skin;
};

struct KeysConfig {
    int exit_key = 0;
    int fullscreen_key = 0;
    int borderless_key = 0;
    int back_key = 0;
    int restart_key = 0;
    // Menus use a fixed gamepad layout instead of the drum bindings (see input.cpp)
    bool gamepad_menu_layout = false;
};

struct DrumBindings {
    std::vector<int> left_kat;
    std::vector<int> left_don;
    std::vector<int> right_don;
    std::vector<int> right_kat;
};

struct MidiConfig {
    // Case-sensitive substring of the MIDI port name; empty disables MIDI.
    std::string device;
    // MIDI channels are exposed to config as 1-16; 0 accepts any channel.
    int channel = 0;
    // Parallel arrays: MIDI note -> gamepad button number.
    std::vector<int> notes;
    std::vector<int> buttons;
};

struct AudioConfig {
    int device_type = 0;
    std::string device; // Output device name (empty = system default)
    int sample_rate = 44100;
    int buffer_size = 128;
    std::vector<int> asio_channel;
    bool operator==(const AudioConfig&) const = default;
};

struct VolumeConfig {
    float global = 1.0f;
    float sound = 1.0f;
    float music = 0.8f;
    float voice = 1.0f;
    float hitsound = 1.0f;
    float attract_mode = 1.0f;
    bool operator==(const VolumeConfig&) const = default;
};

struct VideoConfig {
    bool fullscreen = false;
    bool borderless = false;
    int target_fps = -1;
    bool vsync = false;
    std::string renderer = "auto";
    bool song_videos = true;
};

struct Config {
    GeneralConfig general;
    LimitsConfig limits;
    CardReaderConfig card_reader;
    NetworkConfig network;
    PathsConfig paths;
    KeysConfig keys;
    DrumBindings keys_1p;
    DrumBindings keys_2p;
    DrumBindings gamepad_1p;
    DrumBindings gamepad_2p;
    MidiConfig midi;
    AudioConfig audio;
    VolumeConfig volume;
    VideoConfig video;
};

std::string getKeyString(int key_code);

std::vector<int> parseIntArray(const toml::array& arr);

Config get_config();

void save_config(const Config& config);

// Writes a default config.toml (or dev-config.toml) when none exists yet, so
// the game ships without a bundled config and generates one on first boot.
void ensure_config_file(const Config& config);
