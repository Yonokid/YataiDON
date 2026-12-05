#include "box_song_osu.h"

SongBoxOsu::SongBoxOsu(const fs::path& path, const BoxDef& box_def, SongParser parser,
                       std::array<std::string, 5> prepared_hashes)
    : SongBox(path, box_def, std::move(parser), std::move(prepared_hashes)) {
    // The base constructor already parsed the metadata and owns the parser -
    // read from the member instead of keeping two more copies alive.
    text_name = this->parser.get_difficulty_name();

    is_favorite = false;
    diff_fade_in = tex.require_animation<FadeAnimation>(12);
}
