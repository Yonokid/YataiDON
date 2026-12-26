#include "osu.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "../math/md5.h"

namespace {
    bool is_digit(char c) {
        return c >= '0' && c <= '9';
    }

    bool is_data_line(std::string_view line) {
        return !line.empty() && (is_digit(line[0]) || line[0] == '-' || line[0] == '+');
    }

    // The next number in `line` from `pos` on, as the pattern [-+]?\d*\.?\d+ finds it, and moves `pos` past it; empty:
    // none.
    std::string_view next_number(std::string_view line, size_t& pos) {
        for (; pos < line.size(); pos++) {
            const size_t start = pos;
            size_t end = pos + (line[pos] == '-' || line[pos] == '+' ? 1 : 0);
            const size_t whole = end;
            while (end < line.size() && is_digit(line[end])) {
                end++;
            }
            const bool digits = end > whole;
            if (end + 1 < line.size() && line[end] == '.' && is_digit(line[end + 1])) {
                end += 2;
                while (end < line.size() && is_digit(line[end])) {
                    end++;
                }
            } else if (!digits) {
                continue;
            }
            pos = end;
            return line.substr(start, end - start);
        }
        return {};
    }

    // The file an event line names, as the pattern ^\s*(?:Video|\d+),\d+,"([^"]+)" finds it: Video,offset,"filename" or
    // 0,0,"filename". Empty: another kind of event.
    std::string_view event_file(std::string_view line) {
        size_t pos = 0;
        const auto skip_digits = [&] {
            const size_t start = pos;
            while (pos < line.size() && is_digit(line[pos])) {
                pos++;
            }
            return pos > start;
        };
        const auto skip = [&](std::string_view text) {
            if (!line.substr(pos).starts_with(text)) {
                return false;
            }
            pos += text.size();
            return true;
        };
        while (pos < line.size() && std::isspace(static_cast<unsigned char>(line[pos]))) {
            pos++;
        }
        if ((!skip("Video") && !skip_digits()) || !skip(",") || !skip_digits() || !skip(",\"")) {
            return {};
        }
        const size_t end = line.find('"', pos);
        return end == std::string_view::npos ? std::string_view{} : line.substr(pos, end - pos);
    }
} // namespace

std::string OsuParser::read_file(const fs::path& path) {
    std::string text;
    std::ifstream f(path, std::ios::binary);
    std::vector<char> block(16384);
    while (f.read(block.data(), static_cast<std::streamsize>(block.size())), f.gcount() > 0) {
        text.append(block.data(), static_cast<size_t>(f.gcount()));
    }
    return text;
}

std::vector<std::string_view> OsuParser::split_lines(std::string_view text) {
    std::vector<std::string_view> lines;
    lines.reserve(static_cast<size_t>(std::ranges::count(text, '\n')) + 1);
    while (!text.empty()) {
        const size_t end = std::min(text.find('\n'), text.size());
        std::string_view line = text.substr(0, end);
        if (line.ends_with('\r')) {
            line.remove_suffix(1);
        }
        lines.push_back(line);
        text.remove_prefix(std::min(end + 1, text.size()));
    }
    return lines;
}

std::map<std::string, std::string> OsuParser::read_section_dict(const std::vector<std::string_view>& lines,
                                                                std::string_view header) {
    std::map<std::string, std::string> result;
    bool in_section = false;
    for (const auto& line : lines) {
        if (line.starts_with('[')) {
            in_section = line == header;
            continue;
        }
        if (!in_section) {
            continue;
        }
        auto colon = line.find(':');
        if (colon == std::string_view::npos) {
            continue;
        }
        std::string key(line.substr(0, colon));
        std::string val(line.substr(colon + 1));
        // trim whitespace
        auto ltrim = [](std::string& s) { s.erase(0, s.find_first_not_of(" \t")); };
        auto rtrim = [](std::string& s) {
            auto p = s.find_last_not_of(" \t\r\n");
            if (p != std::string::npos) {
                s.erase(p + 1);
            }
        };
        ltrim(key);
        rtrim(key);
        ltrim(val);
        rtrim(val);
        result[key] = val;
    }
    return result;
}

std::vector<std::vector<double>> OsuParser::read_section_list(const std::vector<std::string_view>& lines,
                                                              std::string_view header) {
    std::vector<std::vector<double>> result;
    bool in_section = false;
    for (const auto& line : lines) {
        if (line.starts_with('[')) {
            in_section = line == header;
            continue;
        }
        if (!in_section || !is_data_line(line)) {
            continue;
        }
        std::vector<double> nums;
        nums.reserve(8);
        size_t pos = 0;
        for (auto number = next_number(line, pos); !number.empty(); number = next_number(line, pos)) {
            try {
                nums.push_back(std::stod(std::string(number)));
            } catch (const std::out_of_range&) {
                nums.push_back(0.0);
            }
        }
        if (!nums.empty()) {
            result.push_back(std::move(nums));
        }
    }
    return result;
}

std::string OsuParser::read_hit_objects(const std::vector<std::string_view>& lines) {
    std::string result;
    bool in_section = false;
    for (const auto& line : lines) {
        if (line.starts_with('[')) {
            in_section = line == "[HitObjects]";
        } else if (in_section && is_data_line(line)) {
            result += line;
            result += '\n';
        }
    }
    return result;
}

size_t OsuParser::timing_points_until(double ms) const {
    return static_cast<size_t>(
        std::ranges::partition_point(timing_points, [ms](const auto& tp) { return !(tp[0] > ms); }) -
        timing_points.begin());
}

double OsuParser::get_scroll_multiplier(double ms) const {
    double base_scroll = (slider_multiplier >= 1.37 && slider_multiplier <= 1.47) ? 1.0 : slider_multiplier / 1.40;
    double current_scroll = 1.0;
    if (const size_t count = timing_points_until(ms); count > 0 && timing_points[count - 1][1] < 0) {
        current_scroll = -100.0 / timing_points[count - 1][1];
    }
    return current_scroll * base_scroll;
}

double OsuParser::get_bpm_at(double ms) const {
    const size_t count = timing_points_until(ms);
    return count > 0 ? timing_point_bpm[count - 1] : 120.0;
}

OsuParser::OsuParser(const fs::path& path) : file_path(path) {
    metadata = TJAMetadata();
    ex_data = TJAEXData();

    const std::string text = read_file(path);
    const auto lines = split_lines(text);
    if (lines.empty()) {
        spdlog::warn("OsuParser: empty or unreadable file: {}", path.string());
        return;
    }

    auto general = read_section_dict(lines, "[General]");
    auto osu_meta = read_section_dict(lines, "[Metadata]");
    auto difficulty = read_section_dict(lines, "[Difficulty]");
    auto tp_data = read_section_list(lines, "[TimingPoints]");
    hit_objects_text = read_hit_objects(lines);

    // Slider multiplier
    if (difficulty.contains("SliderMultiplier")) {
        try {
            double sm = std::stod(difficulty["SliderMultiplier"]);
            if (sm > 0.0) {
                slider_multiplier = sm;
            } else {
                spdlog::warn("OsuParser: invalid SliderMultiplier '{}', using default", difficulty["SliderMultiplier"]);
            }
        } catch (const std::exception& e) {
            spdlog::warn("OsuParser: failed to parse SliderMultiplier '{}': {}", difficulty["SliderMultiplier"],
                         e.what());
        }
    }

    // Timing points: store {time_ms, beat_length, meter, effects}
    for (const auto& row : tp_data) {
        if (row.size() >= 2) {
            double meter = row.size() > 2 && row[2] > 0 ? row[2] : 4.0;
            double effects = row.size() > 7 ? row[7] : 0.0;
            timing_points.push_back({row[0], row[1], meter, effects});
        }
    }
    // stable_sort + tie-breaker: an inherited (green) and uninherited (red) point
    // often share the same offset, and get_scroll_multiplier()/get_bpm_at() depend
    // on the uninherited (positive beatLength) one being processed first.
    std::ranges::stable_sort(timing_points, [](const std::array<double, 4>& a, const std::array<double, 4>& b) {
        if (a[0] != b[0]) {
            return a[0] < b[0];
        }
        return a[1] > b[1]; // uninherited (positive beatLength) first
    });
    timing_point_bpm.reserve(timing_points.size());
    for (double bpm = 120.0; const auto& tp : timing_points) {
        if (tp[1] > 0 && tp[1] < 60000) {
            bpm = 60000.0 / tp[1];
        }
        timing_point_bpm.push_back(bpm);
    }

    // Metadata
    if (osu_meta.contains("Title")) {
        metadata.title["en"] = osu_meta["Title"];
    }
    if (osu_meta.contains("Artist")) {
        metadata.subtitle["en"] = osu_meta["Artist"];
    }
    if (osu_meta.contains("TitleUnicode")) {
        metadata.title["ja"] = osu_meta["TitleUnicode"];
    }
    if (osu_meta.contains("ArtistUnicode")) {
        metadata.subtitle["ja"] = osu_meta["ArtistUnicode"];
    }
    if (osu_meta.contains("Version")) {
        difficulty_name = osu_meta["Version"];
    }

    if (general.contains("AudioFilename")) {
        metadata.wave = path.parent_path() / general["AudioFilename"];
    }
    if (general.contains("PreviewTime")) {
        try {
            metadata.demostart = std::stod(general["PreviewTime"]) / 1000.0;
        } catch (const std::exception& e) {
            spdlog::warn("OsuParser: invalid PreviewTime '{}': {}", general["PreviewTime"], e.what());
        }
    }

    metadata.offset = -30.0 / 1000.0;

    // Background/video from Events section
    {
        static constexpr std::string_view video_extensions[] = {".mp4", ".avi", ".mkv", ".mov", ".flv"};
        static constexpr std::string_view image_extensions[] = {".jpg", ".jpeg", ".png", ".bmp"};

        bool in_events = false;
        for (const auto& line : lines) {
            if (line == "[Events]") {
                in_events = true;
                continue;
            }
            if (line.starts_with('[')) {
                if (in_events) {
                    break;
                }
                continue;
            }
            if (!in_events) {
                continue;
            }
            const std::string_view name = event_file(line);
            if (name.empty()) {
                continue;
            }
            fs::path candidate = path.parent_path() / std::string(name);
            std::string ext = candidate.extension().string();
            std::ranges::transform(ext, ext.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (std::ranges::contains(video_extensions, ext)) {
                metadata.bgmovie = candidate;
                break;
            }

            if (std::ranges::contains(image_extensions, ext)) {
                metadata.preimage = candidate;
                break;
            }
        }
    }

    // BPM from first uninherited timing point
    double first_beat_length = 500.0; // default 120 BPM
    for (const auto& tp : timing_points) {
        if (tp[1] > 0 && tp[1] < 60000) {
            first_beat_length = tp[1];
            break;
        }
    }
    metadata.bpm = 60000.0 / first_beat_length;

    // One course entry (difficulty 0 = Easy slot, used for all osu songs)
    metadata.course_data[0] = CourseData{};
    metadata.course_data[0].is_nameless = true;
}

NoteList& OsuParser::get_notes() {
    if (notes_built) {
        return cached_notes;
    }

    double first_bpm = metadata.bpm;
    double first_beat_length = (first_bpm > 0) ? 60000.0 / first_bpm : 500.0;

    int counter = 0;

    std::vector<std::string> line;
    for (std::string_view rest = hit_objects_text; !rest.empty();) {
        std::string_view object = rest.substr(0, rest.find('\n'));
        rest.remove_prefix(object.size() + 1);
        line.clear();
        while (!object.empty() && line.size() < 8) {
            const size_t end = std::min(object.find(','), object.size());
            line.emplace_back(object.substr(0, end));
            object.remove_prefix(std::min(end + 1, object.size()));
        }
        if (line.size() < 5) {
            continue;
        }

        double note_time;
        int obj_type;
        int hit_sound;
        try {
            note_time = std::stod(line[2]);
            obj_type = std::stoi(line[3]);
            hit_sound = std::stoi(line[4]);
        } catch (const std::exception& e) {
            spdlog::warn("OsuParser: skipping malformed hit object line: {}", e.what());
            continue;
        }
        double scroll = get_scroll_multiplier(note_time);
        double bpm_here = get_bpm_at(note_time);

        bool is_circle = (obj_type & 1) != 0;  // type bit 0
        bool is_slider = (obj_type & 2) != 0;  // type bit 1
        bool is_spinner = (obj_type & 8) != 0; // type bit 3

        if (is_circle) {
            Note note;
            note.hit_ms = note_time;
            note.bpm = bpm_here;
            note.scroll_x = scroll;
            note.scroll_y = 0.0;
            note.display = true;
            note.index = counter++;
            note.moji = 1;

            bool kat = (hit_sound & (2 | 8)) != 0; // whistle or clap bit -> kat
            bool big = (hit_sound & 4) != 0;       // finish bit -> big don/kat
            if (big && kat) {
                note.type = NoteType::KAT_L;
                note.moji = 6;
            } else if (big) {
                note.type = NoteType::DON_L;
                note.moji = 5;
            } else if (kat) {
                note.type = NoteType::KAT;
                note.moji = 4;
            } else {
                note.type = NoteType::DON;
            }

            cached_notes.notes.push_back(note);

        } else if (is_slider) {
            // Drumroll: compute duration (field 7 is the slider "length")
            double slider_len = 0.0;
            if (line.size() > 7) {
                try {
                    slider_len = std::stod(line[7]);
                } catch (const std::exception&) {
                }
            }
            // Field 6 is the slide (repeat) count.
            int slides = 1;
            if (line.size() > 6) {
                try {
                    slides = std::stoi(line[6]);
                } catch (const std::exception&) {
                }
            }
            slides = std::max(slides, 1);

            double beat_len_at = first_beat_length;
            // Effective slider velocity multiplier from inherited (green) timing
            // points; an uninherited (red) point resets it back to 1.0.
            double sv = 1.0;
            if (const size_t count = timing_points_until(note_time); count > 0) {
                if (const double inherited = timing_points[count - 1][1]; inherited < 0) {
                    sv = -100.0 / inherited;
                }
                for (size_t i = count; i-- > 0;) {
                    if (timing_points[i][1] > 0) {
                        beat_len_at = timing_points[i][1];
                        break;
                    }
                }
            }
            double slider_time = slider_len / (slider_multiplier * 100.0 * sv) * beat_len_at * slides;

            bool big = (hit_sound & 4) != 0; // finish bit -> big roll head
            NoteType head_type = big ? NoteType::ROLL_HEAD_L : NoteType::ROLL_HEAD;

            Note head;
            head.type = head_type;
            head.hit_ms = note_time;
            head.bpm = bpm_here;
            head.scroll_x = scroll;
            head.scroll_y = 0.0;
            head.display = true;
            head.index = counter++;
            head.color = 255;
            head.moji = big ? 8 : 7;

            Note tail;
            tail.type = NoteType::TAIL;
            tail.hit_ms = note_time + slider_time;
            tail.bpm = bpm_here;
            tail.scroll_x = scroll;
            tail.scroll_y = 0.0;
            tail.display = true;
            tail.index = counter++;
            tail.moji = 10;

            cached_notes.notes.push_back(head);
            cached_notes.notes.push_back(tail);

        } else if (is_spinner) {
            // Balloon (field 5 is the spinner "endTime")
            double end_time = note_time + 1000.0;
            if (line.size() > 5) {
                try {
                    end_time = std::stod(line[5]);
                } catch (const std::exception&) {
                }
            }

            Note head;
            head.type = NoteType::BALLOON_HEAD;
            head.hit_ms = note_time;
            head.bpm = bpm_here;
            head.scroll_x = scroll;
            head.scroll_y = 0.0;
            head.display = true;
            head.index = counter++;
            head.count = 20;
            head.moji = 10;

            Note tail;
            tail.type = NoteType::TAIL;
            tail.hit_ms = end_time;
            tail.bpm = bpm_here;
            tail.scroll_x = scroll;
            tail.scroll_y = 0.0;
            tail.display = true;
            tail.index = counter++;
            tail.moji = 9;

            cached_notes.notes.push_back(head);
            cached_notes.notes.push_back(tail);
        }
    }

    double last_ms = 0.0;
    for (const Note& n : cached_notes.notes) {
        last_ms = std::max(last_ms, n.hit_ms);
    }
    std::vector<const std::array<double, 4>*> red_points;
    for (const auto& tp : timing_points) {
        if (tp[1] > 0 && tp[1] < 60000) {
            red_points.push_back(&tp);
        }
    }
    std::deque<Note> barlines;
    for (size_t i = 0; i < red_points.size(); ++i) {
        const auto& tp = *red_points[i];
        double section_end = i + 1 < red_points.size() ? (*red_points[i + 1])[0] : last_ms + 1.0;
        constexpr double min_measure_ms = 1.0;
        constexpr double max_measures = 100000.0;
        double measure_ms = std::max({tp[1] * tp[2], min_measure_ms, (section_end - tp[0]) / max_measures});
        bool omit_first = (static_cast<int>(tp[3]) & 8) != 0;

        for (double t = tp[0]; t < section_end - 1.0; t += measure_ms) {
            if (omit_first && t == tp[0]) {
                continue;
            }
            Note bar;
            bar.type = NoteType::BARLINE;
            bar.hit_ms = t;
            bar.bpm = get_bpm_at(t);
            bar.scroll_x = get_scroll_multiplier(t);
            bar.scroll_y = 0.0;
            bar.display = true;
            bar.index = counter++;
            barlines.push_back(bar);
        }
    }
    cached_notes.notes.insert(cached_notes.notes.end(), barlines.begin(), barlines.end());

    std::ranges::stable_sort(cached_notes.notes, [](const Note& a, const Note& b) {
        if (a.hit_ms != b.hit_ms) {
            return a.hit_ms < b.hit_ms;
        }
        return a.type == NoteType::BARLINE && b.type != NoteType::BARLINE;
    });

    // Build timeline from uninherited timing points (BPM changes)
    for (const auto& tp : timing_points) {
        if (tp[1] > 0 && tp[1] < 60000) {
            TimelineObject tl;
            tl.start_time = tp[0];
            tl.end_time = tp[0];
            tl.bpm = 60000.0 / tp[1];
            cached_notes.timeline.push_back(tl);
        }
    }

    modifier_moji(cached_notes);
    notes_built = true;
    return cached_notes;
}

std::tuple<NoteList, std::deque<NoteList>, std::deque<NoteList>, std::deque<NoteList>>
OsuParser::notes_to_position(int /*diff*/) {
    return {get_notes(), {}, {}, {}};
}

std::string OsuParser::get_diff_hash(int /*difficulty*/) {
    const NoteList& notes = get_notes();
    if (notes.notes.empty()) {
        return "";
    }
    std::vector<unsigned char> buffer;
    for (const Note& n : notes.notes) {
        auto h = n.hash();
        const unsigned char* bytes = reinterpret_cast<const unsigned char*>(&h);
        buffer.insert(buffer.end(), bytes, bytes + sizeof(h));
    }
    return md5_hexdigest(buffer);
}
