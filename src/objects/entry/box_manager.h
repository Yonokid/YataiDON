#pragma once

#include <memory>
#include <string>
#include <vector>

#include "box.h"

class BoxManager {
private:
    std::vector<Screens> box_locations;
    std::vector<std::unique_ptr<Box>> boxes;
    int num_boxes = 0;
    int selected_box_index{0};
    int target_box_index{-1}; // a tapped board the selection is still stepping towards
    FadeAnimation* fade_out;
    bool is_2p;
    bool is_vertical = false;
    int dan_box_index = -1;
    bool dan_available = false;
    bool guest_board = false; // built for guests only: normal game + costumes
    std::string dan_text;
    std::string waiwai_label;
    bool waiwai_board = false;
    bool online_board = false;
    bool access_code_board = false; // the settings slot shows the Access Code board

    static constexpr int MAX_VISIBLE = 6;
    int first_visible = 0;
    float scroll_x = 0;
    float box_pitch = 0;
    double last_update_ms = 0;

    void scroll_to_selection();
    bool is_visible(int index) const;
    bool waiwai_replaces_game() const;
    void build_board_list();
    void change_board_list();

public:
    bool costume_menu_open{false};
    bool shop_request{false};
    bool bncoin_request{false};
    bool access_code_request{false};
    PlayerNum opening_player = PlayerNum::P1;

    explicit BoxManager(bool two_player = false);
    bool check_board_list_change() const;
    bool selection_allowed() const;
    bool is_disabled(int index) const; // greyed out: shown but not selectable
    void select_box();
    void start_selected();
    bool is_box_selected() const;
    bool request_pending() const { return costume_menu_open || shop_request || bncoin_request || access_code_request; }
    bool is_finished() const;
    bool is_costume_box() const;
    void open_costume_menu(PlayerNum player_num = PlayerNum::P1);
    Screens selected_box() const;
    void move_left();
    void move_right();
    std::optional<int> box_at(Vec2 world);
    int selected_index() const { return selected_box_index; }
    // Steps the selection one board per move animation until it reaches `index`.
    void move_to(int index) { target_box_index = index; }
    void update(double current_time_ms, bool two_player);
    void draw();
};
