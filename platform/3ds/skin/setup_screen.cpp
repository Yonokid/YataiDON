#include "setup_screen.h"

#include <3ds.h>
#include <algorithm>
#include <cstdio>
#include <sys/stat.h>
#include <vector>

#include "../../../src/libs/gfx.h"
#include "../files/datafs.h"
#include "../gfx/text_canvas.h"
#include "../system/overlay.h"
#include "skin_image.h"
#include "skin_install.h"

namespace setup_screen {

    namespace {
        constexpr TextCanvas::Color BACK{30, 30, 30}, WHITE{255, 255, 255}, SOFT{190, 190, 190}, DIM{130, 130, 130},
            RED{248, 72, 40}, YELLOW{255, 214, 64}, TROUGH{62, 62, 62};
        constexpr const char* URL = YATAIDON_SKIN_URL;
        constexpr int MEGABYTES = YATAIDON_SKIN_MEGABYTES;

        const std::string& package_on_card() {
            static const std::string path = datafs::SD_ROOT + std::string("/skin.zip");
            return path;
        }

        bool is_there(const std::string& path) {
            struct stat status{};
            return stat(path.c_str(), &status) == 0;
        }

        enum class Answer {
            A,
            B,
            LEAVE
        };

        class Screen {
        public:
            explicit Screen(const std::function<unsigned()>& buttons) : buttons(buttons) {}

            TextCanvas& begin() {
                canvas.clear(BACK);
                canvas.fill(0, 0, TextCanvas::WIDTH, 44, RED);
                canvas.line("YataiDON", 16, 8, 28, WHITE);
                return canvas;
            }

            // Shows it and waits for the next refresh. False once the game is to close.
            bool show() {
                canvas.show();
                gspWaitForVBlank();
                overlay::still_here();
                return !window_should_close();
            }

            unsigned pressed() const { return buttons(); }

            Answer ask(bool has_a, bool has_b) {
                while (show()) {
                    const unsigned down = pressed();
                    if (has_a && (down & KEY_A) != 0) {
                        return Answer::A;
                    }
                    if (has_b && (down & KEY_B) != 0) {
                        return Answer::B;
                    }
                    if ((down & KEY_START) != 0) {
                        return Answer::LEAVE;
                    }
                }
                return Answer::LEAVE;
            }

            void keys(std::initializer_list<std::pair<const char*, const char*>> all) {
                constexpr float SIZE = 16;
                constexpr int GAP = 26;
                int width = -GAP;
                for (const auto& [key, does] : all) {
                    width += canvas.width_of(key, SIZE) + 8 + canvas.width_of(does, SIZE) + GAP;
                }
                int x = (TextCanvas::WIDTH - width) / 2;
                for (const auto& [key, does] : all) {
                    x = canvas.line(key, x, 212, SIZE, YELLOW) + 8;
                    x = canvas.line(does, x, 212, SIZE, WHITE) + GAP;
                }
            }

        private:
            const std::function<unsigned()>& buttons;
            TextCanvas canvas;
        };

        std::string megabytes(uint64_t bytes) {
            return std::to_string((bytes + 500000) / 1000000);
        }

        std::string time_left(const SkinInstall::Progress& progress) {
            if (progress.per_second < 1000 || progress.total <= progress.done) {
                return {};
            }
            const double seconds = static_cast<double>(progress.total - progress.done) / progress.per_second;
            if (seconds < 50) {
                return "less than a minute left";
            }
            const int minutes = static_cast<int>(seconds / 60 + 0.8);
            return "about " + std::to_string(minutes) + (minutes == 1 ? " minute left" : " minutes left");
        }

        void draw_progress(Screen& screen, const SkinInstall::Progress& progress, bool from_card) {
            TextCanvas& canvas = screen.begin();
            canvas.centred(from_card ? "Installing the skin from the SD card" : "Downloading the skin", 62, 20, WHITE);

            const double share =
                progress.total == 0
                    ? 0
                    : std::min(static_cast<double>(progress.done) / static_cast<double>(progress.total), 1.0);
            constexpr int X = 40, Y = 102, WIDTH = TextCanvas::WIDTH - 2 * X, HEIGHT = 22;
            canvas.fill(X - 2, Y - 2, WIDTH + 4, HEIGHT + 4, SOFT);
            canvas.fill(X, Y, WIDTH, HEIGHT, TROUGH);
            canvas.fill(X, Y, static_cast<int>(share * WIDTH), HEIGHT, RED);

            if (progress.total != 0) {
                canvas.line(std::to_string(static_cast<int>(share * 100)) + " %", X, 134, 18, WHITE);
                const std::string amount = megabytes(progress.done) + " of " + megabytes(progress.total) + " MB";
                canvas.line(amount, X + WIDTH - canvas.width_of(amount, 18), 134, 18, WHITE);
            }
            std::string below;
            if (progress.trying_again) {
                below = progress.done == 0 ? "No connection yet. Trying again..."
                                           : "The connection broke off. Trying again...";
            } else if (progress.done == 0) {
                below = from_card ? "" : "Connecting...";
            } else if (progress.per_second > 0) {
                below = std::to_string(static_cast<int>(progress.per_second / 1000)) + " kB/s";
                if (const std::string left = time_left(progress); !left.empty()) {
                    below += ", " + left;
                }
            }
            canvas.centred(below, 160, 16, progress.trying_again ? YELLOW : SOFT);
            canvas.centred("Keep the console open. It goes on where it was if you leave.", 186, 13, DIM);
            screen.keys({{"START", "Leave"}});
        }

        // False if the player left. `error` is empty once the image is there.
        bool install(Screen& screen, const std::string& source, SkinInstall::Progress& last) {
            std::printf("skin: installing from %s\n",
                        source.starts_with("http") ? "the download link" : source.c_str());
            skin_image::clean_up(false);
            SkinInstall install(source, datafs::SD_ROOT, skin_image::FORMAT);
            aptSetSleepAllowed(false); // asleep the console drops its Wi-Fi
            bool stays = true;
            for (int frame = 0; stays; frame++) {
                last = install.progress();
                if (last.ended) {
                    break;
                }
                if (frame % 10 == 0) {
                    draw_progress(screen, last, !source.starts_with("http"));
                }
                stays = screen.show() && (screen.pressed() & KEY_START) == 0;
            }
            aptSetSleepAllowed(true);
            return stays;
        }

        Answer offer(Screen& screen, bool newer, const std::string& url) {
            TextCanvas& canvas = screen.begin();
            int y = canvas.centred(newer ? "There is a newer skin for this version" : "The game needs its skin", 62, 20,
                                   WHITE);
            if (url.empty()) {
                y = canvas.centred("This version does not know yet where to download it.", y + 10, 16, SOFT);
                canvas.centred("Copy the skin package onto the SD card as /3ds/YataiDON/skin.zip and start again.",
                               y + 6, 16, SOFT);
                screen.keys({{"START", "Leave"}});
                return screen.ask(false, false);
            }
            if (!newer) {
                y = canvas.centred("Its pictures and sounds are downloaded once and then stay on the SD card.", y + 8,
                                   16, SOFT);
            }
            canvas.centred("About " + std::to_string(MEGABYTES) + " MB over Wi-Fi, which takes a few minutes.", y + 6,
                           16, SOFT);
            if (newer) {
                screen.keys({{"A", "Download"}, {"B", "Later"}, {"START", "Leave"}});
            } else {
                screen.keys({{"A", "Download"}, {"START", "Leave"}});
            }
            return screen.ask(true, newer);
        }

        Answer tell_error(Screen& screen, const SkinInstall::Progress& last, const char* again, bool can_play) {
            TextCanvas& canvas = screen.begin();
            const int y = canvas.centred(last.error, 66, 18, WHITE);
            canvas.centred(last.details, y + 8, 13, DIM);
            if (can_play) {
                screen.keys({{"A", again}, {"B", "Play with the old skin"}, {"START", "Leave"}});
            } else {
                screen.keys({{"A", again}, {"START", "Leave"}});
            }
            return screen.ask(true, can_play);
        }

        bool get_skin(Screen& screen, const std::string& url, skin_image::Found found, bool agreed) {
            if (found == skin_image::Found::CURRENT ||
                (found == skin_image::Found::OLDER && url.empty() && !is_there(package_on_card()))) {
                return true;
            }
            const bool can_play = found == skin_image::Found::OLDER;
            bool on_card = is_there(package_on_card());
            if (!on_card && !agreed) {
                const Answer answer = offer(screen, can_play, url);
                if (answer != Answer::A) {
                    return answer == Answer::B;
                }
            }
            while (true) {
                const char* const again = on_card ? "Download it" : "Try again";
                SkinInstall::Progress last;
                if (!install(screen, on_card ? package_on_card() : url, last)) {
                    return false;
                }
                if (last.error.empty()) {
                    found = skin_image::mount();
                    if (found != skin_image::Found::NOTHING) {
                        skin_image::clean_up(true);
                        return true;
                    }
                    last.error = "The skin on the SD card cannot be read.";
                }
                on_card = on_card && url.empty(); // a bad package on the card is no reason to be stuck
                const Answer answer = tell_error(screen, last, on_card ? "Try again" : again, can_play);
                if (answer != Answer::A) {
                    return answer == Answer::B;
                }
            }
        }

        constexpr const char* SKINS[] = {"PyTaikoGreen", "YataiDONRed"};
        // No Korean: the package has no font for it (platform_offers_setting).
        constexpr struct {
            const char *code, *label;
        } LANGUAGES[] = {{"en", "English"}, {"ja", "日本語"}, {"zh", "中文"}};

        std::optional<Choices> ask_first(Screen& screen, bool downloads) {
            enum Row {
                SKIN,
                LANGUAGE,
                ONLINE,
                SONGS,
                CONTINUE
            };
            size_t skin = 0, language = 0;
            Choices choices;
            int row = 0;
            const std::string next =
                downloads ? "Downloads the skins: about " + std::to_string(MEGABYTES) + " MB over Wi-Fi, a few minutes."
                          : "Your own songs go into /3ds/YataiDON/Songs.";
            bool changed = true;
            do {
                std::vector<Row> rows{SKIN, LANGUAGE};
#if defined(NETWORK_ENABLED)
                rows.push_back(ONLINE);
                if (choices.online) {
                    rows.push_back(SONGS);
                }
#else
                choices.online = choices.online_songs = false;
#endif
                rows.push_back(CONTINUE);
                const int count = static_cast<int>(rows.size());

                if (changed) {
                    TextCanvas& canvas = screen.begin();
                    for (int i = 0; i < count; i++) {
                        constexpr int X = 36, HEIGHT = 27;
                        const int y = 54 + i * HEIGHT;
                        const TextCanvas::Color color = i == row ? YELLOW : WHITE;
                        if (i == row) {
                            canvas.fill(X - 12, y, TextCanvas::WIDTH - 2 * (X - 12), HEIGHT - 2, TROUGH);
                        }
                        const auto draw = [&](const char* name, std::string value) {
                            if (i == row) {
                                value = "<  " + value + "  >";
                            }
                            canvas.line(name, X, y + 3, 18, color);
                            canvas.line(value, TextCanvas::WIDTH - X - canvas.width_of(value, 18), y + 3, 18, color);
                        };
                        switch (rows[i]) {
                        case SKIN:
                            draw("Skin", SKINS[skin]);
                            break;
                        case LANGUAGE:
                            draw("Language", LANGUAGES[language].label);
                            break;
                        case ONLINE:
                            draw("Online mode", choices.online ? "ON" : "OFF");
                            break;
                        case SONGS:
                            draw("Fetch songs online", choices.online_songs ? "ON" : "OFF");
                            break;
                        case CONTINUE:
                            canvas.centred("Continue", y + 3, 18, color);
                            break;
                        }
                    }
                    constexpr const char* ABOUT[] = {"Both are in the same download.", "Of the menus and song titles.",
                                                     "Play against others on the YataiDON server.",
                                                     "Lists the server's songs. Each is downloaded when you pick it."};
                    canvas.centred(rows[row] == CONTINUE ? next : ABOUT[rows[row]], 192, 13, SOFT);
                    if (rows[row] == CONTINUE) {
                        screen.keys({{"A", "Continue"}, {"START", "Leave"}});
                    } else {
                        screen.keys({{"D-Pad", "Choose"}, {"A", "Change"}, {"START", "Leave"}});
                    }
                }

                const unsigned down = screen.pressed();
                changed = down != 0;
                if ((down & KEY_START) != 0) {
                    return std::nullopt;
                }
                if ((down & KEY_UP) != 0) {
                    row = (row + count - 1) % count;
                } else if ((down & KEY_DOWN) != 0) {
                    row = (row + 1) % count;
                } else if ((down & (KEY_A | KEY_LEFT | KEY_RIGHT)) != 0) {
                    const size_t step = (down & KEY_LEFT) != 0 ? 1 : 0;
                    switch (rows[row]) {
                    case SKIN:
                        skin = (skin + 1) % std::size(SKINS);
                        break;
                    case LANGUAGE:
                        language = (language + 1 + step) % std::size(LANGUAGES);
                        break;
                    case ONLINE:
                        choices.online = !choices.online;
                        break;
                    case SONGS:
                        choices.online_songs = !choices.online_songs;
                        break;
                    case CONTINUE:
                        if ((down & KEY_A) != 0) {
                            choices.skin = SKINS[skin];
                            choices.language = LANGUAGES[language].code;
                            choices.online_songs = choices.online && choices.online_songs;
                            return choices;
                        }
                        break;
                    }
                }
            } while (screen.show());
            return std::nullopt;
        }
    } // namespace

    Outcome run(const Wishes& wishes) {
        Outcome outcome;
        Screen screen(wishes.buttons);
        const std::string url = wishes.skin_url.empty() ? URL : wishes.skin_url;
        const skin_image::Found found = skin_image::mount();
        bool agreed = false;
        if (wishes.first_start) {
            agreed = found != skin_image::Found::CURRENT && !url.empty() && !is_there(package_on_card());
            outcome.choices = ask_first(screen, agreed);
            if (!outcome.choices) {
                return outcome;
            }
        }
        outcome.play = get_skin(screen, url, found, agreed);
        return outcome;
    }

} // namespace setup_screen
