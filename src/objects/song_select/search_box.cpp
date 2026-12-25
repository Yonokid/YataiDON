#include "search_box.h"

#include <algorithm>

#include "song_select_script.h"

SearchBox::SearchBox() {
    current_search = "";
    bg_resize = tex.require_animation<TextureResizeAnimation>(19);
    diff_fade_in = tex.require_animation<FadeAnimation>(20);
    bg_resize->start();
    diff_fade_in->start();
}

void SearchBox::unlock_input() {
    diff_fade_in->unlock_input();
}

void SearchBox::update(double current_ms) {
    bg_resize->update(current_ms);
    diff_fade_in->update(current_ms);
}

void SearchBox::draw(SongSelectScript* script) {
    if (script) {
        script->draw_search_box(current_search, bg_resize->attribute, diff_fade_in->attribute);
    }
}
