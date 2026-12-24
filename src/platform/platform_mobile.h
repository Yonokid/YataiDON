#pragma once

#include <string_view>

// Internal to the iOS and Android platform sources (platform_mobile.cpp).

// Pauses the game clock and audio while the app is backgrounded.
void mobile_install_lifecycle_handlers();

// Settings that do nothing on either phone OS.
bool mobile_offers_setting(std::string_view path);
