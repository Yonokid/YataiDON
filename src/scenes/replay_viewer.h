#pragma once

#include "game.h"

class ReplayViewerScreen : public GameScreen {
public:
    ReplayViewerScreen() : GameScreen("game") {}

    static bool load(const fs::path& file);

    TouchInput touch_input() const override { return TouchInput::SCREEN; }
    std::string background_scene_preset() const override { return {}; }
    std::optional<Screens> global_keys() override;
    std::optional<Screens> update() override;

private:
    bool failed = false;
};
