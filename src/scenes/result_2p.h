#pragma once

#include "result.h"

class Result2PScreen : public ResultScreen {
public:
    bool two_player_audio() const override { return true; }

    Result2PScreen() = default;

    void on_screen_start() override;
    std::optional<Screens> update() override;
};
