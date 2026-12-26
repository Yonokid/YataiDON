#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Brings local files up to date with a published sha256 manifest. One instance per kind of target, so
// waiting on skins never waits on a game download.
class Updater {
public:
    struct Status {
        bool running = false;            // a pass is currently in progress
        bool finished = false;           // a pass has completed (true even when disabled)
        bool any_updated = false;
        std::string current_skin;        // skin being processed ("" between skins)
        std::string current_file;        // file being downloaded ("" while scanning)
        int files_updated = 0;           // running total of files written this pass
        int files_done = 0;              // files of current_skin downloaded (or failed) so far
        int files_total = 0;             // files of current_skin to download; 0 while checking
        std::vector<std::string> failed; // skins the last download() could not fully fetch
    };

    struct Request {
        std::string name;
        std::string url;
        std::string branch = "main";
    };

    // False on builds without an HTTP client: skins must already be installed.
    static bool available();

    void download(std::vector<Request> requests);

    // Every installed skin that has a .skin-repo
    void start();

    // The game itself; a no-op on builds without an update channel
    void start_game();

    bool in_progress();

    bool finished();

    bool applying_updates();

    bool updated_this_pass();

    Status snapshot();

    void shutdown();

private:
    struct Target {
        std::string name;
        std::filesystem::path root;
        std::filesystem::path tmp;   // staging folder under root
        std::filesystem::path cache; // hash cache file
        std::string manifest_url;
        std::vector<std::string> file_urls; // per-file bases, tried in order
        std::string archive_url;            // or one zip holding every file
        // nothing is replaced unless every file arrived; replaced files are moved aside, not overwritten
        bool all_or_nothing = false;
    };

    void begin_pass();
    void run(std::function<void()> pass);
    void scan_skins();
    bool update(const Target& target);
    bool update_skin(const std::filesystem::path& skin_dir, const std::string& repo_url, const std::string& branch);
    void update_game();
    void set_current_skin(const std::string& name);
    void set_current_file(const std::string& file);
    void set_files_total(int total);
    void note_file_done(bool updated);

    std::atomic<bool> started_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> any_updated_{false};
    std::atomic<bool> files_changed_{false};
    std::atomic<bool> stop_{false};

    std::mutex status_mutex_;
    std::string current_skin_;
    std::string current_file_;
    int files_updated_ = 0;
    int files_done_ = 0;
    int files_total_ = 0;
    std::vector<std::string> failed_;

    std::thread thread_;
};

extern Updater skin_updater;
extern Updater game_updater;
