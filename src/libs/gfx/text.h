#pragma once

#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../gfx.h"
#include "color_utils.h"
#include "texture.h"

class LabelGlyphs;

class FontManager {
private:
    fs::path font_path;
    uint64_t generation;

    struct SizedFont {
        Font font{}; // texture + recs + glyph structs; glyph images are fresh crops, not aliases of `cache`
        std::unordered_set<int> codepoints; // only what was asked for AT THIS SIZE
        std::vector<GlyphInfo> cache;       // rasterized once per codepoint (images owned here)
        bool atlas_dirty = false;
        uint64_t last_used = 0;
        bool loaded = false;
    };

    std::shared_ptr<const std::vector<unsigned char>> font_data; // the .ttf bytes, read once
    uintmax_t font_size_on_disk = 0;
    fs::file_time_type font_time{};

    // font_data, or the built-in default font until init() loads a skin font
    std::span<const unsigned char> font_bytes() const {
        return font_data ? std::span<const unsigned char>(*font_data) : default_font_ttf();
    }

    bool rasterize_new(SizedFont& entry, int font_size, const std::vector<int>& cps);   // font_mutex held
    void rebuild_atlas(SizedFont& entry, int font_size);                                // font_mutex held
    void release_font(SizedFont& entry);                                                // font_mutex held
    void release_cache(SizedFont& entry);                                               // font_mutex held
    bool register_codepoints(SizedFont& entry, int font_size, const std::string& text); // font_mutex held

    std::unordered_map<int, SizedFont> fonts;
    uint64_t use_clock = 0;

    using GlyphMetrics = std::unordered_map<int, std::optional<GlyphInfo>>;
    std::map<std::tuple<int, float, float>, GlyphMetrics> metrics;
    size_t metrics_count = 0;
    static constexpr size_t MAX_METRICS = 4096;

    void add_metrics(GlyphMetrics& known, const std::vector<int>& cps, int font_size, float layout_font_size,
                     float layout_spacing); // font_mutex held

    std::shared_ptr<LabelGlyphs> label_glyphs;

    mutable std::mutex font_mutex;

    static constexpr size_t MAX_SIZED_FONTS = 32;

    SizedFont& acquire(const std::string& text, int font_size); // font_mutex held
    void evict_lru(int keep_size);                              // font_mutex held

public:
    FontManager();
    bool init(const fs::path& font_path);
    void unload();
    Font get_font(const std::string& text, int font_size);
    // Free with unload_font.
    Font metrics_font(const std::string& text, int font_size, float layout_font_size = 0.0f,
                      float layout_spacing = 0.0f);
    void register_text(const std::string& text, int font_size);
    std::shared_ptr<LabelGlyphs> glyphs_for_labels() const;
    uint64_t cache_generation() const;

    void load_text_config(const fs::path& skin_root);

    std::string get_text_label(const std::string& key);

    const SkinInfo* get_text_info(const std::string& key);
    SkinInfo* get_text_info_mut(const std::string& key);
    const SkinInfo* get_skin_config(SC key) const;
};

enum class LocalizedTextFallback {
    NONE,
    ENGLISH,
    ENGLISH_OR_FIRST,
    REQUIRED_ENGLISH,
};

inline std::string localized_text(const std::map<std::string, std::string>& values, const std::string& language,
                                  LocalizedTextFallback fallback) {
    if (auto it = values.find(language); it != values.end()) {
        return it->second;
    }
    if (const size_t region = language.find_first_of("-_"); region != std::string::npos) {
        std::string code = language;
        code[region] = language[region] == '_' ? '-' : '_';
        for (const std::string& other : {code, language.substr(0, region)}) {
            if (auto it = values.find(other); it != values.end()) {
                return it->second;
            }
        }
    }

    if (fallback == LocalizedTextFallback::NONE) {
        return "";
    }
    if (fallback == LocalizedTextFallback::REQUIRED_ENGLISH) {
        return values.at("en");
    }

    if (auto it = values.find("en"); it != values.end()) {
        return it->second;
    }

    if (fallback == LocalizedTextFallback::ENGLISH_OR_FIRST && !values.empty()) {
        return values.begin()->second;
    }

    return "";
}

struct CachedOutlinedText;
struct TextBuildJob;

// Fill color for the bytes [begin, end) of a text with its markup removed.
struct TextColorSpan {
    size_t begin;
    size_t end;
    Color color;
};

// OutlinedText reads <c=#RRGGBB>...</c> in its text as a fill color for that part (box.def titles use this).
// `text` without those tags, for code that compares or counts what is shown.
std::string strip_text_markup(const std::string& text);

class OutlinedText {
private:
    std::string text;
    std::optional<Texture> texture;
    std::shared_ptr<CachedOutlinedText> cached_texture;
    std::string cache_key;

    std::shared_ptr<TextBuildJob> build_job;

    struct Source {
        uint64_t font;
        int font_size;
        Color color, outline_color;
        bool is_vertical;
        float outline_thickness, spacing, v_advance;
        std::string font_name, text;
        bool operator==(const Source&) const = default;
    };
    std::unique_ptr<Source> source;
    std::unique_ptr<OutlinedText> rebuilt;
    double last_drawn_ms = 0.0;
    bool dropped = false;
    size_t texture_bytes = 0;

    void count_texture(size_t bytes);
    void discount_texture();
    void abandon_build();
    bool take_same_texture();
    static void drop_idle_labels();
    void rebuild_texture();

public:
    float width = 0.0f;
    float height = 0.0f;
    float x_offset = 0.0f;
    float y_offset = 0.0f;
    int top_extra = 0;
    // Layout pixels -> pixels of the built image (platform_text_raster_scale). top_extra is in image pixels.
    float raster_scale = 1.0f;
    // Layout pixels by which the image's border is wider than it would be at raster scale 1 (the border has a
    // fixed part in image pixels). Taken off the reported size and the draw position.
    float raster_inset = 0.0f;
    // Skin config entry this text takes its x/y offset from (empty for code-placed text).
    std::string position_key;

    OutlinedText(std::string text, int font_size, Color color, Color outline_color, bool is_vertical,
                 float outline_thickness = 5.0f, float spacing = 2.0f, float v_advance = 1.0f,
                 const std::string& font_name = "");

    ~OutlinedText();

    bool upload_pending();

    bool is_ready() const { return texture.has_value(); }

    const std::string& get_text() const { return text; }

    void draw(const DrawTextureParams& = {});
};

extern FontManager font_manager;
void stop_text_building();

// Skin font by name ("Fonts/<name>[.ttf]"); empty or unloadable -> the default font_manager.
FontManager& named_font_manager(const std::string& name);
void unload_named_fonts();

// Writes the entry's current x/y back into the skin json it was loaded from.
bool save_text_position(const std::string& key);
