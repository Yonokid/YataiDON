// Pictures made before the frame that first draws them, where the platform makes textures on other threads. What is not
// ready in time is made when it is drawn.
#include <algorithm>
#include <iterator>
#include <utility>

#include "../../../libs/gfx/text.h"
#include "../../../platform/platform.h"
#include "color_utils.h"
#include "navigator.h"

namespace {
    constexpr int BOXES_AHEAD = 12;
    constexpr size_t MAX_COMING = 4;
    constexpr int BOXES_SHOWN = 8;
    constexpr double LONGEST_HOLD_MS = 1000;
    constexpr double NAMES_MS = 2;

    const PreparedPresentation* presentation(const PreparedEntry& entry) {
        return std::visit(
            [](const auto& prepared) -> const PreparedPresentation* {
                if constexpr (std::is_base_of_v<PreparedPresentation, std::remove_cvref_t<decltype(prepared)>>) {
                    return &prepared;
                } else {
                    return nullptr;
                }
            },
            entry);
    }
} // namespace

void Navigator::prepare_coming(const std::deque<LoadResult>& results) {
    if (!platform_traits().textures_off_main_thread) {
        return;
    }
    const std::vector<Color>* before = nullptr;
    for (const LoadResult& result : results) {
        for (const PreparedEntry& entry : result.entries) {
            const PreparedPresentation* const box = presentation(entry);
            if (!box || result.id != request_id) {
                continue;
            }
            const BoxDef& def = box->box_def;
            const std::vector<Color>& colours = !def.box_color.empty() ? def.box_color : def.back_color;
            if (colours.size() < 2 || (before && *before == colours) || coming.size() >= MAX_COMING) {
                continue;
            }
            before = &colours;
            if (GradientTextures gradients(colours); !gradients.prepare(GradientTextures::BOX)) {
                coming.push_back(std::move(gradients));
            }
        }
    }
}

void Navigator::prepare_pictures() {
    if (!platform_traits().textures_off_main_thread) {
        return;
    }
    for (auto it = coming.begin(); it != coming.end();) {
        it = it->prepare(GradientTextures::BOX) ? coming.erase(it) : it + 1;
    }
    const int count = static_cast<int>(items.size());
    if (open_index < 0 || open_index >= count) {
        return;
    }
    BaseBox* const open = items[open_index].get();
    if (open != ahead_of || count != ahead_count) {
        ahead_of = open;
        ahead_count = count;
        ahead_ready = false;
    }
    if (ahead_ready) {
        return;
    }
    ahead_ready = open->gradients.prepare(GradientTextures::BOX);
    const int reach = std::min(BOXES_AHEAD, count / 2);
    for (int offset = 1; offset <= reach; offset++) {
        for (const int i : {open_index + offset, open_index - offset + count}) {
            ahead_ready &= items[i % count]->gradients.prepare(GradientTextures::BOX);
        }
    }
    if (dynamic_cast<FolderBox*>(open)) {
        ahead_ready &= open->gradients.prepare(GradientTextures::BACKGROUND);
    }
}

bool Navigator::hold_wheel() {
    if (!platform_traits().textures_off_main_thread || synchronous_load || inline_state || items.empty()) {
        return false;
    }
    if (wheel_held_since == 0.0) {
        wheel_held_since = get_current_ms();
        names_ready = 0;
    }
    const int count = static_cast<int>(items.size());
    const int reach = std::min(BOXES_SHOWN, count / 2);
    for (const double start = get_current_ms(); names_ready <= 2 * reach && get_current_ms() - start < NAMES_MS;) {
        items[(open_index - reach + names_ready++ + count) % count]->preregister_text();
    }
    bool ready = names_ready > 2 * reach;
    for (int offset = -reach; offset <= reach; offset++) {
        BaseBox& box = *items[(open_index + offset + count) % count];
        ready &= box.gradients.prepare(GradientTextures::BOX);
    }
    if (!ready && get_current_ms() - wheel_held_since < LONGEST_HOLD_MS) {
        return true;
    }
    wheel_held_since = 0.0;
    return false;
}

void Navigator::hold_folder_files() {
    size_t left = platform_traits().folder_picture_budget;
    for (const auto& box : items) {
        if (left == 0) {
            return;
        }
        if (auto* folder = dynamic_cast<FolderBox*>(box.get())) {
            left -= std::min(left, folder->hold_files());
        }
    }
}

void Navigator::prepare_first_frame() {
    hold_folder_files();
    if (!platform_traits().textures_off_main_thread) {
        return;
    }
    for (int i = 0; i < std::ssize(items); i++) {
        BaseBox& box = *items[i];
        const auto shown = [&](float at) {
            return at > -100 && at < (vertical_gallery ? tex.screen_height : tex.screen_width) + 100;
        };
        if (shown(box.move_target()) && shown(vertical_gallery ? box.position : box.box_x())) {
            for (const char* const name : GradientTextures::BOX) {
                box.gradients.get(name);
            }
        }
    }
}

void Navigator::forget_prepared() {
    coming.clear();
    GradientTextures::cancel_prepared();
    ahead_of = nullptr;
    wheel_held_since = 0.0;
}
