#pragma once

#include <string_view>

#include "config.h"

// Ordinary persisted fields; specialized conversions and overrides stay with their callers.
template<class ConfigType, class Visitor>
void visit_config_fields(ConfigType& config, Visitor&& visit) {
    auto section = [&](std::string_view name, auto& values, auto fields) {
        fields(
            [&](std::string_view key, auto member, bool setting = true) { visit(name, key, values.*member, setting); });
    };

    section("general", config.general, [](auto field) {
        field("fps_counter", &GeneralConfig::fps_counter);
        field("audio_offset", &GeneralConfig::audio_offset);
        field("visual_offset", &GeneralConfig::visual_offset);
        field("language", &GeneralConfig::language);
        field("song_timer", &GeneralConfig::song_timer);
        field("judge_counter", &GeneralConfig::judge_counter);
        field("show_timing_offset", &GeneralConfig::show_timing_offset);
        field("offset_bar", &GeneralConfig::offset_bar);
        field("log_level", &GeneralConfig::log_level);
        field("practice_mode_bar_delay", &GeneralConfig::practice_mode_bar_delay);
        field("score_method", &GeneralConfig::score_method);
        field("display_bpm", &GeneralConfig::display_bpm);
        field("webcam_number", &GeneralConfig::webcam_number, false);
        field("touch_input", &GeneralConfig::touch_input);
        field("touch_drum_size", &GeneralConfig::touch_drum_size);
        field("skin_updater", &GeneralConfig::skin_updater, false);
        field("auto_update", &GeneralConfig::auto_update, false);
        field("fast_transitions", &GeneralConfig::fast_transitions, false);
        field("ignore_account_appearance", &GeneralConfig::ignore_account_appearance, false);
        field("discord_rpc", &GeneralConfig::discord_rpc);
    });

    section("limits", config.limits, [](auto field) {
        field("timer_frozen", &LimitsConfig::timer_frozen);
        field("song_limit", &LimitsConfig::song_limit);
        field("practice_time_limit", &LimitsConfig::practice_time_limit);
    });

    section("network", config.network, [](auto field) {
        field("online_play", &NetworkConfig::online_play);
        field("sync_scores", &NetworkConfig::sync_scores);
        field("online_songs", &NetworkConfig::online_songs);
        field("auto_login", &NetworkConfig::auto_login, false);
        field("guest_mode", &NetworkConfig::guest_mode);
    });

    section("card_reader", config.card_reader, [](auto field) {
        field("enabled", &CardReaderConfig::enabled, false);
        field("backend", &CardReaderConfig::backend, false);
        field("device", &CardReaderConfig::device, false);
        field("port", &CardReaderConfig::port, false);
        field("baudrate", &CardReaderConfig::baudrate, false);
    });

    section("keys", config.keys,
            [](auto field) { field("gamepad_menu_layout", &KeysConfig::gamepad_menu_layout, false); });

    section("midi", config.midi, [](auto field) {
        field("device", &MidiConfig::device, false);
        field("channel", &MidiConfig::channel, false);
    });

    section("audio", config.audio, [](auto field) {
        field("device_type", &AudioConfig::device_type);
        field("device", &AudioConfig::device);
        field("sample_rate", &AudioConfig::sample_rate);
        field("buffer_size", &AudioConfig::buffer_size);
    });

    section("volume", config.volume, [](auto field) {
        field("sound", &VolumeConfig::sound);
        field("music", &VolumeConfig::music);
        field("voice", &VolumeConfig::voice);
        field("hitsound", &VolumeConfig::hitsound);
        field("attract_mode", &VolumeConfig::attract_mode);
    });

    section("video", config.video, [](auto field) {
        field("fullscreen", &VideoConfig::fullscreen);
        field("borderless", &VideoConfig::borderless);
        field("target_fps", &VideoConfig::target_fps);
        field("vsync", &VideoConfig::vsync);
        field("renderer", &VideoConfig::renderer);
        field("song_videos", &VideoConfig::song_videos);
    });
}
