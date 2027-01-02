#pragma once

#include <functional>
#include <optional>
#include <string>

// What has to be settled before the game can draw: the skins are downloaded on the first start, after the questions of
// the game's own first-run screen (onboarding.cpp).
namespace setup_screen {

    struct Wishes {
        bool first_start = false;
        std::string skin_url;
        std::function<unsigned()> buttons;
    };
    struct Choices {
        std::string skin, language;
        bool online = true, online_songs = true;
    };
    struct Outcome {
        bool play = false;
        std::optional<Choices> choices;
    };
    Outcome run(const Wishes& wishes);

} // namespace setup_screen
