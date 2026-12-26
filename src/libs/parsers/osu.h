#pragma once

#include <array>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "tja.h"

class OsuParser {
public:
    fs::path file_path;
    TJAMetadata metadata;
    TJAEXData ex_data;
    std::string difficulty_name;

    OsuParser() = default;
    explicit OsuParser(const fs::path& path);
    void get_metadata() {}
    std::string get_difficulty_name() { return difficulty_name; }

    std::tuple<NoteList, std::deque<NoteList>, std::deque<NoteList>, std::deque<NoteList>> notes_to_position(int diff);

    std::string get_diff_hash(int difficulty);

private:
    double slider_multiplier = 1.4;
    // Each timing point: {time_ms, beat_length, meter, effects}
    std::vector<std::array<double, 4>> timing_points;
    std::vector<double> timing_point_bpm;
    std::string hit_objects_text;

    NoteList cached_notes;
    bool notes_built = false;

    static std::string read_file(const fs::path& path);
    static std::vector<std::string_view> split_lines(std::string_view text);
    static std::map<std::string, std::string> read_section_dict(const std::vector<std::string_view>& lines,
                                                                std::string_view header);
    static std::vector<std::vector<double>> read_section_list(const std::vector<std::string_view>& lines,
                                                              std::string_view header);
    static std::string read_hit_objects(const std::vector<std::string_view>& lines);
    size_t timing_points_until(double ms) const;
    double get_scroll_multiplier(double ms) const;
    double get_bpm_at(double ms) const;
    NoteList& get_notes();
};
