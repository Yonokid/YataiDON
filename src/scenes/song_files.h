#pragma once

#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

#include "../libs/network/online_songs.h"
#include "../libs/screen.h"

class SongFilesScreen : public Screen {
private:
    enum class View {
        ROOTS,
        FOLDER,
        PICK,
        LIST, // the songs of a song_list.txt
        ADD,  // browsing for songs to put in that list
    };
    enum class Modal {
        NONE,
        RENAME,
        BOX,
        CONFIRM,
    };
    enum class Action {
        UP,
        OPEN,
        NEW_BOX,
        EDIT_BOX,
        RENAME,
        REMOVE,
        CUT,
        COPY,
        PASTE,
        ADD_ROOT,
        REMOVE_ROOT,
        MOVE_ROOT_UP,
        MOVE_ROOT_DOWN,
        ADD_HERE,
        EXIT,
        MODAL_OK,
        MODAL_CANCEL,
        DOWNLOAD_ALL,
        VERSION_SORT,
        CANCEL_JOB,
        NEW_LIST,
        ADD_SONGS,
    };
    struct Entry {
        std::filesystem::path path;
        std::string name;
        bool dir = false;
        bool box = false;
        bool chart = false;
        bool online = false;
        std::string url;   // online roots: the manifest
        std::string title; // online roots: the manifest's title, empty before a sync
    };
    struct Button {
        std::string label;
        Action action;
        Rect rect;
    };

    View view = View::ROOTS;
    std::filesystem::path cwd;
    std::filesystem::path root;
    std::filesystem::path list_path; // the song list open in LIST and ADD
    std::vector<Entry> entries;
    int cursor = 0;
    float scroll = 0.0f;
    float list_top = 0.0f;

    std::optional<std::filesystem::path> clip;
    bool clip_cut = false;
    std::string status;
    bool status_error = false;

    Modal modal = Modal::NONE;
    std::string input;
    std::filesystem::path modal_target;
    std::vector<std::string> box_values;
    int box_row = 0;
    int box_language = 0;
    bool language_open = false;
    float box_scroll = 0.0f;
    Action confirm_action = Action::REMOVE;
    std::string confirm_text;

    std::future<std::string> job;
    std::string job_done;
    std::string job_label = "Working...";
    bool job_marks_changed = true;
    std::stop_source job_stop{std::nostopstate};
    std::shared_ptr<online_songs::Progress> job_progress;
    std::string confirm_url;
    bool changed = false;
    bool roots_changed = false;
    bool exit_requested = false;

    std::vector<Button> toolbar;
    std::vector<Button> modal_buttons;
    std::optional<Vec2> drag_last;

    bool pad_used = false; // show the gamepad highlight and hint
    Action pad_focus = Action::OPEN;
    std::optional<int> modal_focus;

    float s() const { return tex.screen_height / 720.0f; }
    float row_height() const { return 36.0f * s(); }
    Rect list_rect() const;
    float box_row_height() const { return 40.0f * s(); }
    Rect box_rows_rect() const;
    Rect language_rect(int option) const;
    std::string& box_value(int row);
    void set_language(int language);

    const Entry* selected() const;
    bool can_paste() const;
    void info(std::string text);
    void fail(std::string text);
    void list(const std::optional<std::filesystem::path>& select = std::nullopt);
    void enter(const std::filesystem::path& path);
    void go_up();
    void layout_toolbar();
    void layout_modal();
    void run(Action action);
    void paste();
    void open_list(const std::filesystem::path& file);
    void add_to_list(const std::filesystem::path& chart);
    void edit_list(int to);
    void open_box_modal(const std::filesystem::path& folder);
    void finish_modal(bool ok);
    void start_job(std::function<std::string()> work, std::string done, std::string label = "Working...",
                   bool marks_changed = true);
    void start_download_all();
    void update_job_input();
    void move_cursor(int row);
    void clamp_scroll();
    void tap(Vec2 world);
    void box_select(int row);
    void scroll_box(float dy);
    void cycle_choice(int step);
    bool save_box();
    void update_box_form();
    void update_modal();
    void handle_keys();
    int page_rows() const;
    int focused_button() const;
    int focused_modal_button() const;
    void handle_pad(int button);
    void handle_pad_modal(int button);
    const char* pad_hint() const;
    void draw_text(const std::string& text, float x, float y, float size, Color color) const;
    void draw_buttons(const std::vector<Button>& buttons, int focus = -1) const;
    void draw_box_form() const;
    std::string wrap_confirm(const std::string& text) const;
    void draw_modal() const;

public:
    TouchInput touch_input() const override { return TouchInput::SCREEN; }
    SongFilesScreen() : Screen("song_files") {}
    ~SongFilesScreen() override { job_stop.request_stop(); }

    void on_screen_start() override;
    Screens on_screen_end(Screens next_screen) override;
    std::optional<Screens> update() override;
    void draw() override;
};
