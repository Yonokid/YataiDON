#pragma once

#include <string>

struct DiscordActivity {
    std::string details;
    std::string state;
    bool timed = false;
    std::string url;
    bool operator==(const DiscordActivity&) const = default;
};

void discord_update(const DiscordActivity& activity);

void discord_shutdown();
