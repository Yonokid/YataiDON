#include "player.h"

#include <algorithm>
#include <iterator>
#include <string_view>

#include "../../libs/audio/audio.h"
#include "../../libs/file/scores.h"
#include "../../libs/gfx/text.h"
#include "../../libs/input/input.h"
#include "../../libs/network/network.h"
#include "../../libs/notify.h"
#include "file_navigator/box_back.h"
#include "song_select_script.h"

void SongSelectPlayer::try_lua_selector(bool is_half, float fade_in, int pass) {
    if (script) {
        script->draw_selector(this, is_half, fade_in, pass);
    }
}

SongSelectPlayer::SongSelectPlayer(PlayerNum player_num) : player_num(player_num) {
    PlayerSoundScope audio_owner(player_num);
    std::string player_id = (player_num == global_data.first_login_player) ? global_data.config->network.access_code_1
                                                                           : global_data.config->network.access_code_2;
    if (auto p = scores_manager.get_player_data(player_id)) {
        player_data = *p;
    }

    nameplate = Nameplate(player_data.username, player_data.title, player_num, player_data.dan, player_data.gold,
                          player_data.rainbow, player_data.title_bg);

    selected_difficulty = Difficulty::BACK;
    prev_diff = Difficulty::BACK;
    selected_song = false;
    is_ready = false;
    is_ura = false;
    voice_played = false;
    ura_toggle = 0;
    diff_select_move_right = false;
    last_moved = 0;

    chara = make_chara_from_player_data(&player_data, player_num == PlayerNum::P2);
    if (!player_data.player_id.empty()) {
        chara->set_don_colors(player_data.chara_color_1, player_data.chara_color_2, player_data.chara_color_3);
        chara->apply_face(player_data.chara_face_index);
    } else {
        chara->set_don_colors(chara_default_color_1(player_num), chara_default_color_2(player_num),
                              {249, 240, 225, 255});
    }
    start_song_select_idle(*chara);

    diff_selector_move_1 = tex.require_animation<MoveAnimation>(26, true);
    diff_selector_move_2 = tex.require_animation<MoveAnimation>(27, true);
    selected_diff_bounce = tex.require_animation<MoveAnimation>(33, true);
    selected_diff_fadein = tex.require_animation<FadeAnimation>(34, true);
    selected_diff_highlight_fade = tex.require_animation<FadeAnimation>(35, true);
    selected_diff_text_resize = tex.require_animation<TextureResizeAnimation>(36, true);
    selected_diff_text_fadein = tex.require_animation<FadeAnimation>(37, true);
}

void SongSelectPlayer::update(double current_time) {
    PlayerSoundScope audio_owner(player_num);
    selected_diff_bounce->update(current_time);
    selected_diff_fadein->update(current_time);
    selected_diff_highlight_fade->update(current_time);
    selected_diff_text_resize->update(current_time);
    selected_diff_text_fadein->update(current_time);
    diff_selector_move_1->update(current_time);
    diff_selector_move_2->update(current_time);
    nameplate.update(current_time);
    chara->update(current_time);

    if (neiro_selector.has_value()) {
        neiro_selector->update(current_time);
        if (neiro_selector->is_finished) {
            neiro_selector.reset();
            scores_manager.save_player_data(player_data);
            push_modifiers();
            chara->set_anim(AnimIndex::DON_SELECT_PANELDOWN);
        }
    }

    if (modifier_selector.has_value()) {
        modifier_selector->update(current_time);
        if (modifier_selector->is_finished) {
            modifier_selector.reset();
            scores_manager.save_player_data(player_data);
            push_modifiers();
            chara->set_anim(AnimIndex::DON_SELECT_PANELDOWN);
        }
    }
    if (ura_switch.has_value()) {
        ura_switch->update(current_time);
    }
    if (voice_played && (global_data.config->general.fast_transitions || !is_voice_playing())) {
        is_ready = true;
    }
}

void SongSelectPlayer::push_modifiers() {
    if (!global_data.config->network.online_play || !network.is_online()) {
        return;
    }
    const std::string code = get_player_id(player_num);
    if (code.empty()) {
        return;
    }
    network.push_modifiers(code, player_data);
}

std::string SongSelectPlayer::own_start_voice() const {
    return !start_voice.empty() ? start_voice
                                : "voice_start_song_" + std::to_string(static_cast<int>(player_num)) + "p";
}

bool SongSelectPlayer::is_voice_playing() {
    return audio.is_sound_playing(!shared_start_voice.empty() ? shared_start_voice : own_start_voice());
}

static constexpr int ONI_COMMAND_COUNT = 10;
static constexpr double ONI_OPEN_MS = 2000.0;

void SongSelectPlayer::hide_oni() {
    oni_hidden = false;
    oni_command = 0;
    oni_open_ms = -1.0;
    SongBox* song = dynamic_cast<SongBox*>(navigator.get_current_item());
    if (!song) {
        return;
    }
    song->oni_locked = false;
    // the slot opens from the course left of it, so the chart needs one
    if (!tex.options[SCO::HIDDEN_ONI] || !std::ranges::contains(curr_diffs, Difficulty::ONI) ||
        curr_diffs.front() >= Difficulty::ONI) {
        return;
    }
    std::erase_if(curr_diffs, [](Difficulty d) { return d >= Difficulty::ONI; });
    song->oni_locked = true;
    oni_hidden = true;
}

void SongSelectPlayer::open_oni() {
    oni_open_ms = get_current_ms();
    audio.play_player_sound("oni_open", player_num, VolumePreset::SOUND);
}

void SongSelectPlayer::init_diff_cursor() {
    hide_oni();
    // Ura mode follows the song: a chart with only an ura course opens in ura mode (there is
    // no oni to toggle from), and a chart without one leaves it.
    const bool has_ura = std::ranges::contains(curr_diffs, Difficulty::URA);
    const bool has_oni = std::ranges::contains(curr_diffs, Difficulty::ONI);
    if (has_ura && !has_oni) {
        is_ura = true;
    } else if (!has_ura && is_ura) {
        is_ura = false;
    }
    ura_toggle = 0;
    if (SongBox* song = dynamic_cast<SongBox*>(navigator.get_current_item())) {
        song->is_ura = is_ura;
    }

    selected_difficulty = Difficulty::BACK;
    prev_diff = Difficulty::BACK;
    int last = global_data.last_difficulty[static_cast<int>(player_num)];
    if (last < static_cast<int>(Difficulty::EASY)) {
        return;
    }

    Difficulty desired = static_cast<Difficulty>(std::min(last, static_cast<int>(Difficulty::ONI)));

    // the oni slot holds ura in ura mode
    auto slot = [&](Difficulty d) -> Difficulty {
        if (d == Difficulty::URA) {
            return is_ura ? Difficulty::ONI : Difficulty::BACK;
        }
        if (d == Difficulty::ONI) {
            return is_ura ? Difficulty::BACK : Difficulty::ONI;
        }
        return d;
    };
    Difficulty pick = Difficulty::BACK;
    for (Difficulty raw : curr_diffs) {
        Difficulty d = slot(raw);
        if (d < Difficulty::EASY || d > Difficulty::ONI) {
            continue;
        }
        if (d <= desired && (pick == Difficulty::BACK || d > pick)) {
            pick = d;
        }
    }
    if (pick == Difficulty::BACK) {
        // nothing at or below the remembered difficulty - take the lowest
        for (Difficulty raw : curr_diffs) {
            Difficulty d = slot(raw);
            if (d < Difficulty::EASY || d > Difficulty::ONI) {
                continue;
            }
            if (pick == Difficulty::BACK || d < pick) {
                pick = d;
            }
        }
    }
    if (pick != Difficulty::BACK) {
        if (pick == Difficulty::ONI && is_ura) {
            pick = Difficulty::URA;
        }
        selected_difficulty = pick;
        prev_diff = pick;
    }
}

void start_song_select_idle(Chara3D& chara) {
    chara.set_natural_speed(true);
    chara.set_anim(AnimIndex::DON_RESULT_CLEAR_LOOP);
}

void SongSelectPlayer::play_motion(AnimIndex anim, bool both) {
    chara->set_anim(anim);
    if (both && partner) {
        partner->chara->set_anim(anim);
    }
}

void SongSelectPlayer::play_course_motion() {
    if (partner && !partner->voice_played) {
        chara->set_anim(AnimIndex::DON_ENTRY1P_SELECT_LOOP);
    } else {
        play_motion(AnimIndex::DON_SELECT1P_OUT);
    }
}

void SongSelectPlayer::reset_selection() {
    if (voice_played) {
        start_song_select_idle(*chara);
    }
    is_ready = false;
    selected_song = false;
    voice_played = false;
    back_locked = false;
}

void SongSelectPlayer::start_background_diffs() {
    selected_diff_text_resize->start();
    selected_diff_text_fadein->start();
    selected_diff_highlight_fade->start();
}

void SongSelectPlayer::sync_ura(bool ura) {
    if (voice_played || is_ready) {
        return;
    }
    if (is_ura == ura) {
        return;
    }
    is_ura = ura;
    ura_toggle = 0;
    if (selected_difficulty == Difficulty::ONI || selected_difficulty == Difficulty::URA) {
        selected_difficulty = Difficulty(7 - static_cast<int>(selected_difficulty));
    }
}

SongSelectState SongSelectPlayer::select_song() {
    audio.play_player_sound("don", player_num, VolumePreset::HITSOUND);
    BaseBox* item = navigator.get_current_item();
    if (navigator.is_directory(item) && item->genre_index == GenreIndex::DAN) {
        const auto player_index = static_cast<int>(player_num);
        global_data.session_data[player_index].selected_dan_folder = item->path;
        if (player_index >= 0 && player_index < std::ssize(global_data.dan_folder)) {
            global_data.dan_folder[player_index] = item->path;
        }
        return SongSelectState::DAN_SELECTED;
    }
    if (navigator.is_directory(item) && item->genre_index == GenreIndex::TUTORIAL) {
        return SongSelectState::TUTORIAL_SELECTED;
    }

    if (navigator.is_directory(item) && item->collection == ONLINE_PASS_COLLECTION) {
        return SongSelectState::OPPONENT_PICK_SELECTED;
    }
    if (navigator.is_directory(item) && item->collection == WAIWAI_NORMAL_COLLECTION) {
        return SongSelectState::NORMAL_MODE_SELECTED;
    }
    if (navigator.is_directory(item) && item->collection == WAIWAI_TUTORIAL_COLLECTION) {
        return SongSelectState::WAIWAI_TUTORIAL_SELECTED;
    }
    if (navigator.is_directory(item) && item->collection == WAIWAI_MODE_COLLECTION) {
        return SongSelectState::WAIWAI_MODE_SELECTED;
    }

    if (navigator.is_song(item)) {
        SongBox* song_item = dynamic_cast<SongBox*>(item);
        curr_diffs = song_item->get_diffs();
        if (curr_diffs.empty()) {
            return SongSelectState::BROWSING;
        }
        navigator.enter_diff_select();
        audio.play_sound("voice_select_diff", VolumePreset::VOICE);
        selected_song = true;
        init_diff_cursor();
        selected_diff_bounce->start();
        selected_diff_fadein->start();
        play_motion(AnimIndex::DON_FULL_COMBO);
        return SongSelectState::SONG_SELECTED;
    }

    if (navigator.open_folder() != nullptr && dynamic_cast<BackBox*>(item) != nullptr) {
        navigator.close_folder();
    } else if (navigator.is_directory(item)) {
        navigator.load_current_directory(item->path);
    }
    if (!navigator.diff_sort_ready()) {
        play_motion(AnimIndex::DON_FULL_COMBO);
    }
    return SongSelectState::BROWSING;
}

SongSelectState SongSelectPlayer::handle_input_browsing(double current_ms) {
    const bool shared_keys = solo || player_num == PlayerNum::P1;
    const auto shared_key = [&](int scancode) { return shared_keys && key_pressed(scancode); };

    bool l_kat = is_l_kat_pressed(player_num) || shared_key(SDL_SCANCODE_LEFT);
    bool r_kat = is_r_kat_pressed(player_num) || shared_key(SDL_SCANCODE_RIGHT);
    bool l_don = is_l_don_pressed(player_num) || shared_key(SDL_SCANCODE_RETURN);
    bool r_don = is_r_don_pressed(player_num) || shared_key(SDL_SCANCODE_RETURN);
    float wheel = shared_keys ? mouse_wheel() : 0.0f;

    if (shared_key(SDL_SCANCODE_F5)) {
        navigator.refresh();
        notify("Song list refreshed");
        return SongSelectState::BROWSING;
    }

    constexpr double BIG_KAT_MS = 30.0;
    if (l_kat) {
        last_l_kat_ms = current_ms;
    }
    if (r_kat) {
        last_r_kat_ms = current_ms;
    }
    if ((l_kat || r_kat) && std::abs(last_l_kat_ms - last_r_kat_ms) <= BIG_KAT_MS && navigator.close_folder()) {
        last_l_kat_ms = last_r_kat_ms = -1000.0;
        hold_dir = 0;
        pending_select_ms = -1;
        return SongSelectState::BROWSING;
    }

    bool navigated = false;
    if (shared_key(SDL_SCANCODE_LCTRL) || (l_kat && current_ms <= last_moved + 50)) {
        audio.play_player_sound("skip", player_num, VolumePreset::SOUND);
        navigator.skip_left();
        play_motion(AnimIndex::DON_COMBO);
        last_moved = current_ms;
        navigated = true;
    } else if (l_kat || wheel > 0) {
        audio.play_player_sound("kat", player_num, VolumePreset::HITSOUND);
        navigator.move_left();
        last_moved = current_ms;
        navigated = true;
    }

    if (shared_key(SDL_SCANCODE_RCTRL) || (r_kat && current_ms <= last_moved + 50)) {
        audio.play_player_sound("skip", player_num, VolumePreset::SOUND);
        navigator.skip_right();
        play_motion(AnimIndex::DON_COMBO);
        last_moved = current_ms;
        navigated = true;
    } else if (r_kat || wheel < 0) {
        audio.play_player_sound("kat", player_num, VolumePreset::HITSOUND);
        navigator.move_right();
        last_moved = current_ms;
        navigated = true;
    }

    int dir = is_kat_held(true, player_num) ? -1 : is_kat_held(false, player_num) ? 1 : 0;
    if (l_kat || r_kat) {
        hold_dir = dir;
        hold_start = current_ms;
        next_repeat = current_ms + 350;
    } else if (dir != hold_dir) {
        hold_dir = 0;
    }
    if (hold_dir && !navigated && current_ms >= next_repeat) {
        audio.play_player_sound("kat", player_num, VolumePreset::HITSOUND);
        if (hold_dir < 0) {
            navigator.move_left();
        } else {
            navigator.move_right();
        }
        last_moved = current_ms;
        next_repeat = current_ms + 70;
    }

    if (shared_key(SDL_SCANCODE_SPACE)) {
        BaseBox* item = navigator.get_current_item();
        if (navigator.is_song(item)) {
            navigator.toggle_favorite(static_cast<SongBox*>(item));
            audio.play_player_sound("add_favorite", player_num, VolumePreset::SOUND);
        }
    }

    // A don pressed with (or just after) a move would open the new box while the wheel still
    // scrolls; the skin then plays the decide on the box it last drew open (the old one), which
    // stays open over the new one. The don waits until the box the cursor moved to has stopped
    // and been drawn open for a frame (at most 500 ms).
    if (current_ms - last_browse_ms > 100.0) {
        pending_select_ms = -1; // pressed before another state took the input
        open_frames = 0;
    }
    last_browse_ms = current_ms;
    BaseBox* current = navigator.get_current_item();
    open_frames = (current && std::string_view(current->draw_state()) != "closed") ? open_frames + 1 : 0;
    if (l_don || r_don || std::exchange(touch_select, false)) {
        pending_select_ms = current_ms;
    }
    const bool settled = open_frames >= 2 || current_ms - pending_select_ms >= 500.0;
    if (pending_select_ms >= 0 && !navigated && settled) {
        pending_select_ms = -1;
        BaseBox* item = navigator.get_current_item();
        if (navigator.is_directory(item) && item->collection == COLLECTIONS[5]) {
            search_guard = true;
            search_guard_until_ms = get_current_ms() + 150.0;
            return SongSelectState::SEARCHING;
        }
        return select_song();
    }
    return SongSelectState::BROWSING;
}

std::optional<std::pair<int, int>> SongSelectPlayer::handle_input_diff_sort(DiffSortSelect* diff_sort_selector) {
    if (is_l_kat_pressed(player_num)) {
        diff_sort_selector->input_left();
        if (!tex.options[SCO::ONE_MENU_SORT]) {
            audio.play_player_sound("kat", player_num, VolumePreset::HITSOUND);
        }
    }
    if (is_r_kat_pressed(player_num)) {
        diff_sort_selector->input_right();
        if (!tex.options[SCO::ONE_MENU_SORT]) {
            audio.play_player_sound("kat", player_num, VolumePreset::HITSOUND);
        }
    }
    if (is_l_don_pressed(player_num) || is_r_don_pressed(player_num)) {
        if (!tex.options[SCO::ONE_MENU_SORT]) {
            audio.play_player_sound("don", player_num, VolumePreset::HITSOUND);
        }
        return diff_sort_selector->input_select();
    }
    return std::nullopt;
}

// Strip leading / trailing blanks: ASCII whitespace and the ideographic space U+3000.
static std::string trim_search(std::string s) {
    auto blank_at = [&](size_t i, size_t& len) {
        unsigned char b = static_cast<unsigned char>(s[i]);
        if (b == ' ' || b == '\t' || b == '\r' || b == '\n') {
            len = 1;
            return true;
        }
        if (b == 0xE3 && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x80 &&
            static_cast<unsigned char>(s[i + 2]) == 0x80) {
            len = 3;
            return true;
        }
        return false;
    };
    size_t len = 0;
    while (!s.empty() && blank_at(0, len)) {
        s.erase(0, len);
    }
    for (;;) {
        if (s.empty()) {
            break;
        }
        if (s.size() >= 3 && blank_at(s.size() - 3, len) && len == 3) {
            s.resize(s.size() - 3);
            continue;
        }
        if (blank_at(s.size() - 1, len) && len == 1) {
            s.pop_back();
            continue;
        }
        break;
    }
    return s;
}

static bool any_don_key_down(PlayerNum player_num) {
    const auto& c = *global_data.config;
    auto down = [](const std::vector<int>& keys) {
        return std::ranges::any_of(keys, [](int k) { return key_down(k); });
    };
    if (player_num != PlayerNum::P2 && (down(c.keys_1p.left_don) || down(c.keys_1p.right_don))) {
        return true;
    }
    if (player_num != PlayerNum::P1 && (down(c.keys_2p.left_don) || down(c.keys_2p.right_don))) {
        return true;
    }
    return false;
}

std::optional<std::string> SongSelectPlayer::handle_input_search() {
    // The guard is for physical keyboards. An on-screen keyboard (a console's native dialog)
    // returns a completed query, never the opening drum key: don't discard a fast result.
    if (SDL_HasScreenKeyboardSupport()) {
        search_guard = false;
    }
    if (search_guard) {
        // The don press is seen by the input thread a few ms before raylib's own key state
        // and the typed character catch up, so the opening keystroke (F/J) would land in the
        // query. Swallow typed input for a short grace period and until every don key is up.
        while (char_pressed() > 0) {
        }
        if (get_current_ms() >= search_guard_until_ms && !any_don_key_down(player_num)) {
            search_guard = false;
        }
        return std::nullopt;
    }

    TextEditAction action = poll_text_edit(search_string);
#if defined(PLATFORM_ANDROID) || defined(YATAIDON_PLATFORM_IOS)
    if (action == TextEditAction::None && (is_l_don_pressed(player_num) || is_r_don_pressed(player_num))) {
        action = TextEditAction::Confirm;
    }
#endif
    if (action == TextEditAction::Confirm || action == TextEditAction::Cancel) {
        std::string result = action == TextEditAction::Confirm ? trim_search(search_string) : "";
        search_string = "";
        clear_input_buffers();
        return result;
    }
    return std::nullopt;
}

static bool neiro_slot_used() {
    return !tex.options[SCO::OPTION_NEIRO_ROW] || global_data.current_screen == "BATTLE_SELECT";
}

std::optional<Difficulty> SongSelectPlayer::difficulty_at(Vec2 world) {
    if (script && script->has_difficulty_at()) {
        const auto diff = script->difficulty_at(this, world);
        if (!diff || *diff < static_cast<int>(Difficulty::BACK) || *diff > static_cast<int>(Difficulty::URA)) {
            return std::nullopt;
        }
        return Difficulty(*diff);
    }
    const float s = tex.screen_scale;
    float course_pitch = 115 * s;
    float option_pitch = 70 * s;
    if (const SkinInfo* pitch = tex.get_skin_config(SC::SONG_SELECT_DIFF_PITCH)) {
        if (pitch->x > 0) {
            course_pitch = pitch->x;
        }
        if (pitch->y > 0) {
            option_pitch = pitch->y;
        }
    }
    const std::string prefix = "diff_select/" + std::to_string(static_cast<int>(player_num)) + "p_outline";
    const auto hit = [&](const TextureObject* t, float dx) {
        return t && world.x >= t->x[0] + dx && world.x < t->x[0] + dx + t->x2[0] && world.y >= t->y[0] &&
               world.y < t->y[0] + t->y2[0];
    };
    const TextureObject* course = tex.get_texture(prefix);
    for (int d = static_cast<int>(Difficulty::EASY); d <= static_cast<int>(Difficulty::ONI); d++) {
        if (hit(course, static_cast<float>(d) * course_pitch)) {
            return d == static_cast<int>(Difficulty::ONI) && is_ura ? Difficulty::URA : Difficulty(d);
        }
    }
    const TextureObject* option = tex.get_texture(prefix + "_back");
    for (int d = static_cast<int>(Difficulty::BACK); d <= static_cast<int>(Difficulty::NEIRO); d++) {
        if (hit(option, static_cast<float>(d + 3) * option_pitch)) {
            return Difficulty(d);
        }
    }
    return std::nullopt;
}

void SongSelectPlayer::lock_back() {
    if (back_locked) {
        return;
    }
    back_locked = true;
    if (selected_difficulty == Difficulty::BACK && !is_ready && !curr_diffs.empty()) {
        walk_difficulty_to(curr_diffs.front());
    }
}

bool SongSelectPlayer::close_panels_on_timeout() {
    if (voice_played || is_ready || (!modifier_selector.has_value() && !neiro_selector.has_value())) {
        return false;
    }
    for (int row = 0; modifier_selector.has_value() && !modifier_selector->is_confirmed && row < 64; row++) {
        modifier_selector->confirm(); // steps past each row, the last one closes the panel
    }
    if (neiro_selector.has_value()) {
        neiro_selector->confirm();
        if (!neiro_selector->is_confirmed) { // still sliding in, nothing picked yet
            neiro_selector.reset();
            chara->set_anim(AnimIndex::DON_SELECT_PANELDOWN);
        }
    }
    return true;
}

void SongSelectPlayer::save_open_panels() {
    if (close_panels_on_timeout()) {
        scores_manager.save_player_data(player_data);
        push_modifiers();
    }
}

void SongSelectPlayer::confirm_on_timeout() {
    if (voice_played || is_ready || curr_diffs.empty()) {
        return;
    }
    close_panels_on_timeout();
    // the cursor may rest on back or an option slot
    if (selected_difficulty < Difficulty::EASY || !std::ranges::contains(curr_diffs, selected_difficulty)) {
        selected_difficulty = curr_diffs.front();
        apply_ura_mode();
    }
    audio.play_player_sound("don", player_num, VolumePreset::HITSOUND);
    voice_played = true;
    start_background_diffs();
    play_course_motion();
    if (shared_start_voice.empty()) {
        audio.play_player_sound(own_start_voice(), player_num, VolumePreset::VOICE);
    }
}

SongSelectState SongSelectPlayer::handle_input_selecting() {
    bool l_kat = is_l_kat_pressed(player_num);
    bool r_kat = is_r_kat_pressed(player_num);
    bool l_don = is_l_don_pressed(player_num);
    bool r_don = is_r_don_pressed(player_num);

    if (voice_played) {
        return SongSelectState::SONG_SELECTED;
    }
    if (oni_open_ms >= 0.0 && get_current_ms() - oni_open_ms < ONI_OPEN_MS) {
        return SongSelectState::SONG_SELECTED;
    }
    // the slot appears once the open animation ends (here or on the other player's side)
    if (oni_hidden) {
        SongBox* song = dynamic_cast<SongBox*>(navigator.get_current_item());
        if (song && (oni_open_ms >= 0.0 || !song->oni_locked)) {
            song->oni_locked = false;
            curr_diffs = song->get_diffs();
            oni_hidden = false;
        }
    }

    const bool ura_swipe = std::exchange(touch_ura_swipe, false);
    if (ura_swipe && !modifier_selector && !neiro_selector && std::ranges::contains(curr_diffs, Difficulty::ONI) &&
        std::ranges::contains(curr_diffs, Difficulty::URA)) {
        walk_difficulty_to(Difficulty::ONI);
        if (selected_difficulty == Difficulty::ONI || selected_difficulty == Difficulty::URA) {
            toggle_ura_mode();
            selected_diff_bounce->start();
            selected_diff_fadein->start();
        }
        return SongSelectState::SONG_SELECTED;
    }

    // A tapped slot is walked to as the drum would, so skipped courses and the option slots behave the same.
    // A course needs a second tap to start; option slots and back act on the first.
    if (const auto target = std::exchange(touch_difficulty, std::nullopt);
        target && !modifier_selector && !neiro_selector) {
        const auto slot = [](Difficulty d) { return d == Difficulty::URA ? 3 : static_cast<int>(d); };
        if (slot(*target) != slot(selected_difficulty)) {
            walk_difficulty_to(*target);
            audio.play_player_sound("kat", player_num, VolumePreset::HITSOUND);
            if (selected_difficulty >= Difficulty::EASY) {
                selected_diff_bounce->start();
                selected_diff_fadein->start();
            }
            if (*target >= Difficulty::EASY || slot(*target) != slot(selected_difficulty)) {
                return SongSelectState::SONG_SELECTED;
            }
        }
        l_don = true;
    }

    if (l_kat) {
        if (modifier_selector.has_value()) {
            audio.play_player_sound("kat", player_num, VolumePreset::HITSOUND);
            modifier_selector->left();
        } else if (neiro_selector.has_value()) {
            neiro_selector->left();
        } else {
            audio.play_player_sound("kat", player_num, VolumePreset::HITSOUND);
            navigate_difficulty_left();
            if (selected_difficulty >= Difficulty::EASY) {
                selected_diff_bounce->start();
                selected_diff_fadein->start();
            }
        }
    } else if (r_kat) {
        if (modifier_selector.has_value()) {
            audio.play_player_sound("kat", player_num, VolumePreset::HITSOUND);
            modifier_selector->right();
        } else if (neiro_selector.has_value()) {
            neiro_selector->right();
        } else {
            audio.play_player_sound("kat", player_num, VolumePreset::HITSOUND);
            Difficulty prev_difficulty = selected_difficulty;
            navigate_difficulty_right();
            if (selected_difficulty >= Difficulty::EASY) {
                selected_diff_bounce->start();
                if (prev_difficulty != selected_difficulty) {
                    selected_diff_fadein->start();
                }
            }
        }
    } else if (l_don || r_don) {
        audio.play_player_sound("don", player_num, VolumePreset::HITSOUND);
        if (modifier_selector.has_value()) {
            modifier_selector->confirm();
        } else if (neiro_selector.has_value()) {
            neiro_selector->confirm();
        } else {
            if (selected_difficulty == Difficulty::MODIFIER) {
                modifier_selector = ModifierSelector(player_num, &player_data);
                chara->set_anim(AnimIndex::DON_SELECT_PANELUP);
            } else if (selected_difficulty == Difficulty::NEIRO && !neiro_in_option_panel()) {
                neiro_selector = NeiroSelector(player_num, &player_data);
                chara->set_anim(AnimIndex::DON_SELECT_PANELUP);
            } else if (selected_difficulty >= Difficulty::EASY) {
                voice_played = true;
                start_background_diffs();
                play_course_motion();
                if (shared_start_voice.empty()) {
                    audio.play_player_sound(own_start_voice(), player_num, VolumePreset::VOICE);
                }
            } else if (selected_difficulty == Difficulty::BACK && !back_locked) {
                is_ready = true;
            }
        }
    }
    return SongSelectState::SONG_SELECTED;
}

void SongSelectPlayer::navigate_difficulty_left() {
    diff_select_move_right = false;

    if (is_ura && selected_difficulty == Difficulty::URA) {
        diff_selector_move_1->start();
        prev_diff = selected_difficulty;
        Difficulty below = Difficulty::BACK;
        for (Difficulty d : curr_diffs) {
            if (d >= Difficulty::EASY && d <= Difficulty::HARD && (below == Difficulty::BACK || d > below)) {
                below = d;
            }
        }
        selected_difficulty =
            (below != Difficulty::BACK) ? below : (neiro_slot_used() ? Difficulty::NEIRO : Difficulty::MODIFIER);
    } else if (back_locked && selected_difficulty == Difficulty::MODIFIER) {
        // no-op: back is closed once time is up
    } else if (selected_difficulty == Difficulty::NEIRO || selected_difficulty == Difficulty::MODIFIER) {
        diff_selector_move_2->start();
        prev_diff = selected_difficulty;
        selected_difficulty = Difficulty(static_cast<int>(selected_difficulty) - 1);
    } else if (selected_difficulty == Difficulty::BACK) {
        // no-op
    } else if (!std::ranges::contains(curr_diffs, selected_difficulty)) {
        prev_diff = selected_difficulty;
        diff_selector_move_1->start();
        selected_difficulty = curr_diffs.front();
    } else if (selected_difficulty == curr_diffs.front()) {
        diff_selector_move_2->start();
        prev_diff = selected_difficulty;
        selected_difficulty = neiro_slot_used() ? Difficulty::NEIRO : Difficulty::MODIFIER;
    } else {
        diff_selector_move_1->start();
        prev_diff = selected_difficulty;
        auto it = std::ranges::find(curr_diffs, selected_difficulty);
        selected_difficulty = *std::prev(it);
    }
}

void SongSelectPlayer::walk_difficulty_to(Difficulty target) {
    const auto slot = [](Difficulty d) { return d == Difficulty::URA ? 3 : static_cast<int>(d); };
    const int dir = slot(target) > slot(selected_difficulty) ? 1 : -1;
    for (int step = 0; step < 8 && (slot(target) - slot(selected_difficulty)) * dir > 0; step++) {
        const Difficulty before = selected_difficulty;
        if (dir > 0 && selected_difficulty == curr_diffs.back()) {
            break;
        }
        dir > 0 ? navigate_difficulty_right() : navigate_difficulty_left();
        if (selected_difficulty == before) {
            break;
        }
    }
}

void SongSelectPlayer::navigate_difficulty_right() {
    diff_select_move_right = true;

    if (oni_hidden && selected_difficulty == curr_diffs.back()) {
        if (oni_open_ms < 0.0 && ++oni_command >= ONI_COMMAND_COUNT) {
            open_oni();
        }
        return;
    }

    bool has_ura = std::ranges::contains(curr_diffs, Difficulty::URA);
    bool has_oni = std::ranges::contains(curr_diffs, Difficulty::ONI);

    if (is_ura && has_ura && selected_difficulty == Difficulty::HARD) {
        prev_diff = selected_difficulty;
        selected_difficulty = Difficulty::URA;
        diff_selector_move_1->start();
    }

    if ((selected_difficulty == Difficulty::ONI || selected_difficulty == Difficulty::URA) && has_ura && has_oni) {
        ura_toggle = (ura_toggle + 1) % 10;
        if (ura_toggle == 0) {
            toggle_ura_mode();
        }
    } else if (selected_difficulty == Difficulty::NEIRO ||
               (selected_difficulty == Difficulty::MODIFIER && !neiro_slot_used())) {
        prev_diff = selected_difficulty;
        selected_difficulty = curr_diffs.front();
        apply_ura_mode();
        diff_selector_move_2->start();
        diff_selector_move_1->start();
    } else if (selected_difficulty == Difficulty::MODIFIER || selected_difficulty == Difficulty::BACK) {
        prev_diff = selected_difficulty;
        selected_difficulty = Difficulty(static_cast<int>(selected_difficulty) + 1);
        diff_selector_move_2->start();
    } else if (selected_difficulty < curr_diffs.back()) {
        prev_diff = selected_difficulty;
        auto it = std::ranges::find(curr_diffs, selected_difficulty);
        selected_difficulty = *std::next(it);
        apply_ura_mode();
        diff_selector_move_1->start();
    }
}

void SongSelectPlayer::apply_ura_mode() {
    if (is_ura && selected_difficulty == Difficulty::ONI && std::ranges::contains(curr_diffs, Difficulty::URA)) {
        selected_difficulty = Difficulty::URA;
    }
}

void SongSelectPlayer::toggle_ura_mode() {
    ura_toggle = 0;
    is_ura = !is_ura;
    audio.play_player_sound("ura_switch", player_num, VolumePreset::SOUND);
    selected_difficulty = Difficulty(7 - static_cast<int>(selected_difficulty));
    ura_switch.emplace();
    ura_switch->start(is_ura);
    SongBox* song = dynamic_cast<SongBox*>(navigator.get_current_item());
    if (song) {
        song->is_ura = is_ura;
    }
}

void SongSelectPlayer::draw_background_diffs(SongSelectState state) {
    if (!selected_song || state != SongSelectState::SONG_SELECTED || selected_difficulty < Difficulty::EASY) {
        return;
    }
    if (script) {
        script->draw_background_diffs(this);
    }
}

void SongSelectPlayer::draw(SongSelectState state, bool is_half, float diff_fade_in) {
    PlayerSoundScope audio_owner(player_num);
    if (selected_song && state == SongSelectState::SONG_SELECTED) {
        try_lua_selector(is_half, diff_fade_in, 1);
    }

    float offset = 0.0f;
    if (neiro_selector.has_value()) {
        offset = option_panel_offset(neiro_selector->move, neiro_selector->is_confirmed);
    }
    if (modifier_selector.has_value()) {
        offset = option_panel_offset(modifier_selector->move, modifier_selector->is_confirmed);
    }

    // a skin that draws the option panel itself keeps the character where it is
    if (option_panel_by_lua) {
        offset = 0.0f;
    }

    if (player_num == PlayerNum::P1) {
        auto [nx, ny] = tex.nameplate_xy("song_select_1p");
        nameplate.draw(nx, ny);
        auto [cx, cy] = tex.chara_xy("song_select_1p");
        chara->draw(cx, cy + (offset * 0.6f), tex.chara_scale("song_select_1p"));
    } else {
        auto [nx, ny] = tex.nameplate_xy("song_select_2p");
        nameplate.draw(nx, ny);
        auto [cx, cy] = tex.chara_xy("song_select_2p");
        chara->draw(cx, cy + (offset * 0.6f), tex.chara_scale("song_select_2p"));
    }

    bool panel_by_lua = false;
    if (neiro_selector.has_value() && script) {
        panel_by_lua = script->draw_option_panel(this, 2) || panel_by_lua;
    }
    if (modifier_selector.has_value() && script) {
        panel_by_lua = script->draw_option_panel(this, 1) || panel_by_lua;
    }
    option_panel_by_lua = panel_by_lua;
    if (ura_switch.has_value()) {
        ura_switch->draw();
    }
}
