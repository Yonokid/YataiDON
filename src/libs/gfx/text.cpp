#include "text.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <regex>
#include <spdlog/spdlog.h>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "../../platform/platform.h"
#include "../asset_cache.h"
#include "../file/filesystem.h"
#include "../file/script.h"
#include "../gfx.h"
#include "../global_data.h"
#include "han_fold_table.h"

static std::atomic<uint64_t> next_font_generation{1};

struct CachedOutlinedText {
    Texture texture;
    float width, height;
    int top_extra;
    ~CachedOutlinedText() { unload_texture(texture); }
};

static AssetCache<CachedOutlinedText>& outlined_text_cache() {
    static AssetCache<CachedOutlinedText> cache(asset_cache_budget(48u << 20));
    return cache;
}

static Texture label_texture(const Image& image, float raster_scale) {
    return raster_scale == 1.0f ? load_texture_from_image(image) : platform_load_text_texture(image, raster_scale);
}

class LabelGlyphs {
public:
    explicit LabelGlyphs(std::shared_ptr<const std::vector<unsigned char>> file) : file(std::move(file)) {}
    ~LabelGlyphs() {
        for (auto& [size, glyphs] : sizes) {
            release(glyphs);
        }
    }
    LabelGlyphs(const LabelGlyphs&) = delete;
    LabelGlyphs& operator=(const LabelGlyphs&) = delete;

    void fill(Font& font) {
        std::scoped_lock lock(mutex);
        Size& size = sizes[font.baseSize];
        size.last_used = ++use_clock;
        std::vector<int> fresh;
        for (int i = 0; i < font.glyphCount; i++) {
            const GlyphInfo& glyph = font.glyphs[i];
            if (glyph.image.width > 0 && glyph.image.height > 0 && !size.images.contains(glyph.value)) {
                fresh.push_back(glyph.value);
            }
        }
        rasterize(size, font.baseSize, fresh);
        for (int i = 0; i < font.glyphCount; i++) {
            GlyphInfo& glyph = font.glyphs[i];
            if (const auto made = size.images.find(glyph.value); made != size.images.end()) {
                glyph.image = image_copy(made->second);
            }
        }
        while (sizes.size() > MAX_SIZES) {
            const auto oldest =
                std::ranges::min_element(sizes, {}, [](const auto& entry) { return entry.second.last_used; });
            release(oldest->second);
            sizes.erase(oldest);
        }
    }

private:
    struct Size {
        std::unordered_map<int, Image> images;
        uint64_t last_used = 0;
    };

    static void release(Size& size) {
        for (auto& [codepoint, image] : size.images) {
            unload_image(image);
        }
    }

    void rasterize(Size& size, int font_size, const std::vector<int>& codepoints) {
        if (codepoints.empty()) {
            return;
        }
        const std::span<const unsigned char> ttf = file ? std::span<const unsigned char>(*file) : default_font_ttf();
        for (const GlyphInfo& glyph : load_font_data(ttf, font_size, codepoints)) {
            keep(size, glyph.value, glyph.image);
        }
        for (const int codepoint : codepoints) {
            const int folded = static_cast<int>(han_fold_codepoint(static_cast<uint32_t>(codepoint)));
            if (folded != codepoint && !size.images.contains(codepoint)) {
                for (const GlyphInfo& glyph : load_font_data(ttf, font_size, {{folded}})) {
                    keep(size, codepoint, glyph.image);
                }
            }
        }
    }

    static void keep(Size& size, int codepoint, const Image& image) {
        if (image.data) {
            size.images.emplace(codepoint, image);
        }
    }

    static constexpr size_t MAX_SIZES = 32;

    const std::shared_ptr<const std::vector<unsigned char>> file;
    std::mutex mutex;
    std::unordered_map<int, Size> sizes;
    uint64_t use_clock = 0;
};

// The main thread fills it in and hands it to run(); it belongs to that thread until `done`, and to the main thread
// again after that. A label that goes away just lets go of its job.
struct TextBuildJob {
    std::string text;
    std::vector<TextColorSpan> color_spans;
    float font_size = 0;
    float outline_thickness = 0;
    float v_advance = 1.0f;
    float raster_scale = 1.0f;
    Color color;
    Color outline_color;
    float spacing = 0;
    bool vertical = false;
    Font font;
    std::shared_ptr<LabelGlyphs> glyphs;

    int top_extra = 0;
    std::optional<Image> image;
    std::optional<Texture> texture;
    size_t image_bytes = 0;

    std::atomic<bool> done = false;
    std::atomic<bool> unwanted = false;
    std::atomic<uint64_t> asked = 0;

    TextBuildJob() = default;
    TextBuildJob(const TextBuildJob&) = delete;
    TextBuildJob& operator=(const TextBuildJob&) = delete;
    ~TextBuildJob() {
        unload_font(font);
        if (image) {
            unload_image(*image);
        }
        if (texture) {
            unload_texture(*texture);
        }
    }

    void run() {
        // An exception leaving a worker thread ends the program: a label that cannot be built stays empty.
        try {
            build();
        } catch (const std::exception& e) {
            spdlog::error("Text label not built: {}", e.what());
        }
        unload_font(std::exchange(font, {}));
        glyphs.reset();
        done.store(true, std::memory_order_release);
    }

private:
    void build() {
        if (unwanted.load(std::memory_order_relaxed)) {
            return;
        }
        glyphs->fill(font);
        const Image built = vertical ? build_vertical_text() : build_horizontal_text();
        image = built;
        image_bytes = static_cast<size_t>(built.width) * built.height * 4;
        if (platform_traits().textures_off_main_thread && !unwanted.load(std::memory_order_relaxed)) {
            texture = label_texture(built, raster_scale);
            unload_image(built);
            image.reset();
        }
    }

    Color fill_at(size_t offset, Color base) const;
    Image build_horizontal_text();
    Image build_vertical_text();
};

namespace {
    class TextBuildPool {
    public:
        TextBuildPool() {
            const unsigned cores = std::thread::hardware_concurrency();
            const unsigned n = std::clamp(cores > 0 ? cores / 2 : 2u, 1u, 4u);
            for (unsigned i = 0; i < n; ++i) {
                try {
                    workers.emplace_back([this] { run(); });
                } catch (const std::system_error& e) { // with none at all, submit() builds the labels itself
                    spdlog::warn("Label thread not started: {}", e.what());
                    break;
                }
            }
        }

        void withdraw(const std::shared_ptr<TextBuildJob>& job) {
            std::scoped_lock lock(mutex);
            std::erase(queue, job);
        }

        void submit(const std::shared_ptr<TextBuildJob>& job) {
            if (workers.empty()) {
                job->run();
                return;
            }
            {
                std::scoped_lock lock(mutex);
                ask(*job);
                queue.push_back(job);
            }
            cv.notify_one();
        }

        void ask(TextBuildJob& job) { job.asked.store(++asks, std::memory_order_relaxed); }

        void stop() {
            {
                std::scoped_lock lock(mutex);
                stopping = true;
            }
            cv.notify_all();
            for (std::thread& worker : workers) {
                worker.join();
            }
            workers.clear();
        }

    private:
        void run() {
            for (;;) {
                std::shared_ptr<TextBuildJob> job;
                {
                    std::unique_lock lock(mutex);
                    cv.wait(lock, [this] { return stopping || !queue.empty(); });
                    if (queue.empty()) {
                        return;
                    }
                    const auto next = std::ranges::max_element(
                        queue, {}, [](const auto& waiting) { return waiting->asked.load(std::memory_order_relaxed); });
                    job = std::move(*next);
                    queue.erase(next);
                }
                job->run();
            }
        }

        std::mutex mutex;
        std::condition_variable cv;
        std::deque<std::shared_ptr<TextBuildJob>> queue;
        std::atomic<uint64_t> asks = 0;
        bool stopping = false;
        std::vector<std::thread> workers;
    };

    std::atomic<bool> pool_started = false;

    // Leaked on purpose: the workers must not be joined during static destruction; stop_text_building ends them
    TextBuildPool& text_build_pool() {
        static TextBuildPool* pool = new TextBuildPool();
        pool_started = true;
        return *pool;
    }
} // namespace

void stop_text_building() {
    if (pool_started) {
        text_build_pool().stop();
    }
}

FontManager::FontManager()
    : generation(next_font_generation.fetch_add(1, std::memory_order_relaxed)),
      label_glyphs(std::make_shared<LabelGlyphs>(nullptr)) {}

uint64_t FontManager::cache_generation() const {
    std::scoped_lock lock(font_mutex);
    return generation;
}

static bool font_is_complete(std::span<const unsigned char> data) {
    static constexpr std::string_view used[] = {"CFF ", "GPOS", "cmap", "glyf", "head",
                                                "hhea", "hmtx", "kern", "loca", "maxp"};
    auto u16 = [&](size_t at) { return static_cast<uint64_t>(data[at]) << 8 | data[at + 1]; };
    auto u32 = [&](size_t at) { return u16(at) << 16 | u16(at + 2); };
    if (data.size() < 12 || data.size() < 12 + u16(4) * 16) {
        return false;
    }
    for (size_t entry = 12, end = 12 + u16(4) * 16; entry < end; entry += 16) {
        const std::string_view tag(reinterpret_cast<const char*>(&data[entry]), 4);
        if (std::ranges::contains(used, tag) && u32(entry + 8) + u32(entry + 12) > data.size()) {
            return false;
        }
    }
    return true;
}

bool FontManager::init(const fs::path& font_path) {
    std::scoped_lock lock(font_mutex);
    generation = next_font_generation.fetch_add(1, std::memory_order_relaxed);
    if (!exists(font_path)) {
        throw std::runtime_error("Failed to load font: " + font_path.string());
    }
    std::error_code no_size, no_time;
    const uintmax_t size_on_disk = fs::file_size(font_path, no_size);
    const fs::file_time_type time = fs::last_write_time(font_path, no_time);
    const bool same = font_data && !no_size && !no_time && this->font_path == font_path &&
                      font_size_on_disk == size_on_disk && font_time == time;
    this->font_path = font_path;
    for (auto& [size, entry] : fonts) {
        release_font(entry);
        release_cache(entry);
    }
    fonts.clear();
    metrics.clear();
    metrics_count = 0;
    if (!same) {
        font_data.reset(); // the old one goes first: there may be no room for both
        label_glyphs = std::make_shared<LabelGlyphs>(nullptr);
        std::vector<unsigned char> bytes = load_file_bytes(font_path.string().c_str());
        font_data = bytes.empty() ? nullptr : std::make_shared<const std::vector<unsigned char>>(std::move(bytes));
        font_size_on_disk = no_size ? 0 : size_on_disk;
        font_time = no_time ? fs::file_time_type{} : time;
    }
    if (!font_data) {
        throw std::runtime_error("Failed to read font data: " + font_path.string());
    }
    if (!font_is_complete(*font_data)) {
        spdlog::error("Font {} is not complete", font_path.string());
        font_data.reset();
        return false;
    }
    label_glyphs = std::make_shared<LabelGlyphs>(font_data);
    return true;
}

static std::unordered_map<std::string, SkinInfo> text_entries;
static std::unordered_map<SC, SkinInfo> skin_config;

static double json_member(const rapidjson::Value& o, const char* key, double fallback) {
    return o.HasMember(key) && o[key].IsNumber() ? o[key].GetDouble() : fallback;
}

static void read_text_entries(const fs::path& file, float scale) {
    if (!fs::exists(file)) {
        return;
    }
    try {
        auto doc = read_json_file(file);
        if (!doc.IsObject()) {
            return;
        }
        for (auto& m : doc.GetObject()) {
            const auto& v = m.value;
            const std::string name = m.name.GetString();
            if (!v.IsObject() || name == "screen" || name == "chara_3d" || name == "nameplate") {
                continue;
            }
            std::map<std::string, std::string> labels;
            if (v.HasMember("text") && v["text"].IsObject()) {
                for (auto& t : v["text"].GetObject()) {
                    if (t.value.IsString()) {
                        labels[t.name.GetString()] = t.value.GetString();
                    }
                }
            }
            SkinInfo info(static_cast<float>(json_member(v, "x", 0.0)) * scale,
                          static_cast<float>(json_member(v, "y", 0.0)) * scale,
                          static_cast<int>(json_member(v, "font_size", 0) * scale),
                          static_cast<float>(json_member(v, "width", 0.0)) * scale,
                          static_cast<float>(json_member(v, "height", 0.0)) * scale, labels,
                          json_member(v, "outline", -1.0));
            info.json_path = file;
            info.json_scale = scale;
            text_entries[name] = std::move(info);
        }
    } catch (const std::exception& e) {
        spdlog::warn("text_config {}: {}", file.string(), e.what());
    }
}

void FontManager::load_text_config(const fs::path& skin_root) {
    text_entries.clear();
    std::vector<fs::path> roots = skin_ancestor_roots(); // nearest first
    roots.insert(roots.begin(), skin_root);
    for (size_t i = roots.size(); i-- > 0;) { // farthest first so nearer skins override
        float scale = 1.0f;
        if (i > 0) {
            float aw = 1280.0f;
            try {
                auto cfg = read_json_file(roots[i] / "Graphics" / "skin_config.json");
                if (cfg.HasMember("screen") && cfg["screen"].HasMember("width") && cfg["screen"]["width"].IsNumber()) {
                    aw = cfg["screen"]["width"].GetFloat();
                }
            } catch (const std::exception&) {
            }
            scale = static_cast<float>(tex.screen_width) / aw;
        }
        read_text_entries(roots[i] / "Graphics" / "skin_config.json", scale);
        read_text_entries(roots[i] / "text_config.json", scale);
    }

    skin_config.clear();
    for (unsigned int k = 0; k < static_cast<unsigned int>(SC::OPTIONAL_KEYS); k++) {
        skin_config.try_emplace(static_cast<SC>(k));
    }
    for (const auto& [name, key] : skin_config_map) {
        auto it = text_entries.find(name);
        if (it != text_entries.end()) {
            skin_config[key] = it->second;
        }
    }
}

const SkinInfo* FontManager::get_skin_config(SC key) const {
    auto it = skin_config.find(key);
    return it == skin_config.end() ? nullptr : &it->second;
}

const SkinInfo* FontManager::get_text_info(const std::string& key) {
    auto it = text_entries.find(key);
    return it == text_entries.end() ? nullptr : &it->second;
}

SkinInfo* FontManager::get_text_info_mut(const std::string& key) {
    auto it = text_entries.find(key);
    return it == text_entries.end() ? nullptr : &it->second;
}

bool save_text_position(const std::string& key) {
    SkinInfo* info = font_manager.get_text_info_mut(key);
    if (!info || info->json_path.empty()) {
        return false;
    }
    try {
        rapidjson::Document doc = read_json_file(info->json_path);
        if (!doc.IsObject() || !doc.HasMember(key.c_str()) || !doc[key.c_str()].IsObject()) {
            return false;
        }
        rapidjson::Value& entry = doc[key.c_str()];
        auto& alloc = doc.GetAllocator();
        const float values[2] = {info->x, info->y};
        const char* names[2] = {"x", "y"};
        for (int i = 0; i < 2; i++) {
            const double raw = values[i] / info->json_scale;
            rapidjson::Value v;
            if (raw == std::round(raw)) {
                v.SetInt(static_cast<int>(raw));
            } else {
                v.SetDouble(raw);
            }
            if (entry.HasMember(names[i])) {
                entry[names[i]] = v;
            } else {
                entry.AddMember(rapidjson::Value(names[i], alloc), v, alloc);
            }
        }
        return write_json_file(info->json_path, doc);
    } catch (const std::exception& e) {
        spdlog::error("Failed to save {}: {}", info->json_path.string(), e.what());
        return false;
    }
}

std::string FontManager::get_text_label(const std::string& key) {
    auto it = text_entries.find(key);
    if (it == text_entries.end()) {
        spdlog::warn("text_config: missing key '{}'", key);
        return "";
    }
    return localized_text(it->second.text, global_data.config->general.language,
                          LocalizedTextFallback::ENGLISH_OR_FIRST);
}

void FontManager::unload() {
    std::scoped_lock lock(font_mutex);
    generation = next_font_generation.fetch_add(1, std::memory_order_relaxed);
    for (auto& [size, entry] : fonts) {
        release_font(entry);
        release_cache(entry);
    }
    fonts.clear();
    metrics.clear();
    metrics_count = 0;
    label_glyphs = std::make_shared<LabelGlyphs>(font_data);
}

void FontManager::evict_lru(int keep_size) {
    while (fonts.size() > MAX_SIZED_FONTS) {
        auto victim = fonts.end();
        for (auto it = fonts.begin(); it != fonts.end(); ++it) {
            if (it->first == keep_size) {
                continue;
            }
            if (victim == fonts.end() || it->second.last_used < victim->second.last_used) {
                victim = it;
            }
        }
        if (victim == fonts.end()) {
            break;
        }
        spdlog::debug("font: evicting {}px atlas ({} codepoints), {} resident", victim->first,
                      victim->second.codepoints.size(), fonts.size());
        release_font(victim->second);
        release_cache(victim->second);
        fonts.erase(victim);
    }
}

// Rasterize only the codepoints not yet in the cache (stb_truetype via load_font_data).
bool FontManager::rasterize_new(SizedFont& entry, int font_size, const std::vector<int>& cps) {
    if (cps.empty()) {
        return true;
    }
    std::vector<GlyphInfo> glyphs = load_font_data(font_bytes(), font_size, cps);
    std::unordered_set<int> got;
    for (const GlyphInfo& g : glyphs) {
        entry.cache.push_back(g); // takes ownership of the glyph image
        got.insert(g.value);
        entry.atlas_dirty = true;
    }

    std::vector<int> missing, alts;
    for (int cp : cps) {
        if (got.contains(cp)) {
            continue;
        }
        int alt = static_cast<int>(han_fold_codepoint(static_cast<uint32_t>(cp)));
        if (alt != cp) {
            missing.push_back(cp);
            alts.push_back(alt);
        }
    }
    if (missing.empty()) {
        return true;
    }
    std::vector<GlyphInfo> ag = load_font_data(font_bytes(), font_size, alts);
    std::vector<bool> assigned(alts.size(), false);
    for (auto& i : ag) {
        bool used = false;
        for (size_t k = 0; k < alts.size(); k++) {
            if (assigned[k] || alts[k] != i.value) {
                continue;
            }
            GlyphInfo gi = i;
            gi.value = missing[k];
            if (used) {
                gi.image = image_copy(i.image); // two originals folding to one form
            }
            entry.cache.push_back(gi);
            entry.atlas_dirty = true;
            used = true;
            assigned[k] = true;
        }
        if (!used) {
            unload_image(i.image);
        }
    }
    return true;
}

// Pack the cached glyphs into a fresh atlas texture. The Font's glyph images alias
// the GRAYSCALE bitmaps owned by `cache` (text_coverage composites from them).
void FontManager::rebuild_atlas(SizedFont& entry, int font_size) {
    release_font(entry);
    const int n = static_cast<int>(entry.cache.size());
    Font f{};
    f.baseSize = font_size;
    f.glyphCount = n;
    f.glyphPadding = 4; // same as load_font
    if (n == 0) {
        entry.atlas_dirty = false;
        return;
    } // nothing to pack; keep loaded == false
    f.glyphs = static_cast<GlyphInfo*>(std::malloc(sizeof(GlyphInfo) * n));
    if (!f.glyphs) {
        return;
    }
    for (int i = 0; i < n; i++) {
        f.glyphs[i] = entry.cache[i];
    }
    Image atlas = gen_image_font_atlas(f.glyphs, &f.recs, n, font_size, f.glyphPadding);
    if (!atlas.data || !f.recs) {
        if (atlas.data) {
            unload_image(atlas);
        }
        if (f.recs) {
            std::free(f.recs);
        }
        std::free(f.glyphs);
        return;
    }
    f.texture = load_texture_from_image(atlas);
    unload_image(atlas);
    set_texture_filter(f.texture, texture_filter::BILINEAR);
    entry.font = f;
    entry.loaded = true;
    entry.atlas_dirty = false;
}

// Free texture/recs/glyph-struct array of a font built by rebuild_atlas. Never
// unload_font(): that would free the glyph images still owned by `cache`.
void FontManager::release_font(SizedFont& entry) {
    if (!entry.loaded) {
        return;
    }
    if (entry.font.texture.id != 0) {
        unload_texture(entry.font.texture);
    }
    if (entry.font.recs) {
        std::free(entry.font.recs);
    }
    if (entry.font.glyphs) {
        std::free(entry.font.glyphs);
    }
    entry.font = {};
    entry.loaded = false;
}

void FontManager::release_cache(SizedFont& entry) {
    for (auto& g : entry.cache) {
        unload_image(g.image);
    }
    entry.cache.clear();
    entry.codepoints.clear();
}

bool FontManager::register_codepoints(SizedFont& entry, int font_size, const std::string& text) {
    std::vector<int> fresh;
    if (entry.codepoints.empty()) {
        // "A" is what OutlinedText measures line height with; keep it (and '?') always present.
        for (int cp : {'A', '?', ' '}) {
            entry.codepoints.insert(cp);
            fresh.push_back(cp);
        }
    }
    const char* ptr = text.c_str();
    while (*ptr) {
        int cp_size = 0;
        int codepoint = get_codepoint_next(ptr, &cp_size);
        if (cp_size <= 0) {
            break;
        }
        if (codepoint > 0 && entry.codepoints.insert(codepoint).second) {
            fresh.push_back(codepoint);
        }
        ptr += cp_size;
    }
    if (fresh.empty()) {
        return false;
    }
    if (!rasterize_new(entry, font_size, fresh)) {
        for (int cp : fresh) {
            entry.codepoints.erase(cp); // allow a later retry
        }
        spdlog::warn("font: failed to rasterize {} codepoints at {}px", fresh.size(), font_size);
        return false;
    }
    return true;
}

static int raster_font_size(int font_size, float raster_scale) {
    return std::max(1, static_cast<int>(std::lround(static_cast<float>(font_size) * raster_scale)));
}

void FontManager::register_text(const std::string& text, int font_size) {
    Font font = metrics_font(text, raster_font_size(font_size, platform_text_raster_scale()));
    glyphs_for_labels()->fill(font);
    unload_font(font);
}

std::shared_ptr<LabelGlyphs> FontManager::glyphs_for_labels() const {
    std::scoped_lock lock(font_mutex);
    return label_glyphs;
}

FontManager::SizedFont& FontManager::acquire(const std::string& text, int font_size) {
    font_size = std::max(font_size, 1);

    SizedFont& entry = fonts[font_size];
    register_codepoints(entry, font_size, text);
    if (!entry.loaded || entry.atlas_dirty) {
        rebuild_atlas(entry, font_size);
    }

    entry.last_used = ++use_clock;
    evict_lru(font_size); // never evicts `font_size` itself, so `entry` stays valid
    return entry;
}

static Color clear_of(Color c) {
    return Color{c.r, c.g, c.b, 0};
}

// Both images are RGBA8 (every canvas here comes from gen_image_color).
static void blit_over(Image* dst, const Image& src, int x0, int y0) {
    if (!dst->data || !src.data) {
        return;
    }
    auto* d = static_cast<unsigned char*>(dst->data);
    const auto* sp = static_cast<const unsigned char*>(src.data);
    for (int y = 0; y < src.height; y++) {
        int dy = y0 + y;
        if (dy < 0 || dy >= dst->height) {
            continue;
        }
        for (int x = 0; x < src.width; x++) {
            int dx = x0 + x;
            if (dx < 0 || dx >= dst->width) {
                continue;
            }
            const unsigned char* s = sp + (y * src.width + x) * 4;
            unsigned char* o = d + (dy * dst->width + dx) * 4;
            const int sa = s[3];
            if (sa == 0) {
                continue;
            }
            if (sa == 255) {
                o[0] = s[0];
                o[1] = s[1];
                o[2] = s[2];
                o[3] = 255;
                continue;
            }
            // The last case holds for every alpha. The other two are what it comes to without a division by a variable.
            const int da = o[3];
            if (da == 0) {
                std::memcpy(o, s, 4);
                continue;
            }
            if (da == 255) {
                for (int c = 0; c < 3; c++) {
                    o[c] = static_cast<unsigned char>((s[c] * sa + o[c] * (255 - sa) + 127) / 255);
                }
                continue;
            }
            const int oa = sa * 255 + da * (255 - sa); // out alpha * 255
            for (int c = 0; c < 3; c++) {
                int v = (s[c] * sa * 255 + o[c] * da * (255 - sa) + oa / 2) / (oa ? oa : 1);
                o[c] = static_cast<unsigned char>(v > 255 ? 255 : v);
            }
            o[3] = static_cast<unsigned char>((oa + 127) / 255);
        }
    }
}

static int text_margin(float font_size) {
    return static_cast<int>(std::ceil(font_size * 0.25f));
}

// Alpha-only rendering of a line: every caller recolors it, so only coverage is kept.
struct Coverage {
    std::vector<unsigned char> a;
    int w = 0, h = 0;
};

static int glyph_advance(const Font& font, int glyph_index, float spacing) {
    const GlyphInfo& g = font.glyphs[glyph_index];
    return g.advanceX == 0 ? static_cast<int>(font.recs[glyph_index].width + spacing)
                           : g.advanceX + static_cast<int>(spacing);
}

static Coverage text_coverage(const Font& font, const char* text, float font_size, float spacing, int margin) {
    Vec2 sz = measure_text_ex(font, text, font_size, spacing);
    Coverage c;
    c.w = static_cast<int>(sz.x);
    c.h = static_cast<int>(sz.y) + margin * 2;
    if (c.w <= 0 || c.h <= 0) {
        return {};
    }
    c.a.assign(static_cast<size_t>(c.w) * c.h, 0);
    int x = 0;
    for (const char* p = text; *p;) {
        int n = 0;
        int cp = get_codepoint_next(p, &n);
        if (n <= 0) {
            break;
        }
        p += n;
        int gi = get_glyph_index(font, cp);
        const GlyphInfo& g = font.glyphs[gi];
        const auto* px = static_cast<const unsigned char*>(g.image.data);
        if (px && cp != ' ' && cp != '\t') {
            const int ox = x + g.offsetX, oy = margin + g.offsetY;
            for (int y = 0; y < g.image.height; y++) {
                if (oy + y < 0 || oy + y >= c.h) {
                    continue;
                }
                for (int gx = 0; gx < g.image.width; gx++) {
                    if (ox + gx < 0 || ox + gx >= c.w) {
                        continue;
                    }
                    const unsigned s = px[y * g.image.width + gx];
                    unsigned char& d = c.a[(oy + y) * c.w + ox + gx];
                    if (s) { // alpha "over", same integer rounding as before (raylib's ColorAlphaBlend)
                        d = s == 255 ? 255 : static_cast<unsigned char>(((s + 1) * 256 + d * (255 - s)) >> 8);
                    }
                }
            }
        }
        x += glyph_advance(font, gi, spacing);
    }
    return c;
}

static void draw_text_clean(Image* dst, const Font& font, const char* text, Vec2 pos, float font_size, float spacing,
                            Color tint) {
    const int m = text_margin(font_size);
    Coverage c = text_coverage(font, text, font_size, spacing, m);
    if (c.a.empty()) {
        return;
    }
    Image t = gen_image_color(c.w, c.h, tint);
    auto* px = static_cast<unsigned char*>(t.data);
    for (size_t i = 0; i < c.a.size(); i++) {
        px[i * 4 + 3] = c.a[i] * tint.a / 255;
    }
    blit_over(dst, t, static_cast<int>(pos.x), static_cast<int>(pos.y) - m);
    unload_image(t);
}

static void stamp_outline(Image* dst, const Font& font, const char* text, Vec2 pos, float font_size, float spacing,
                          Color outline_color, float radius) {
    const int m = text_margin(font_size);
    Coverage cov = text_coverage(font, text, font_size, spacing, m);
    if (cov.a.empty()) {
        return;
    }
    const std::vector<unsigned char>& a = cov.a;
    const int r = static_cast<int>(std::ceil(radius + 0.5f));
    const int W = cov.w, H = cov.h;
    const int OW = W + 2 * r, OH = H + 2 * r;
    std::vector<unsigned char> out(OW * OH, 0);
    // disk weights, 0..255, with the soft 1 px rim; rows carry their non-zero span
    const int D = 2 * r + 1;
    std::vector<unsigned char> wt(D * D, 0);
    std::vector<int> lo(D, D), hi(D, -1);
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            float d = std::sqrt(static_cast<float>(dx) * dx + static_cast<float>(dy) * dy);
            float w = radius + 0.5f - d;
            if (w <= 0.0f) {
                continue;
            }
            w = std::min(w, 1.0f);
            wt[(dy + r) * D + (dx + r)] = static_cast<unsigned char>(w * 255.0f + 0.5f);
            lo[dy + r] = std::min(lo[dy + r], dx + r);
            hi[dy + r] = std::max(hi[dy + r], dx + r);
        }
    }
    for (int y = 0; y < H; y++) {
        const unsigned char* src = &a[y * W];
        for (int x = 0; x < W; x++) {
            const unsigned v = src[x];
            if (!v) {
                continue;
            }
            // A neighbour at least as strong is nearer to everything on its side, so that side is covered already
            const int top = y > 0 && src[x - W] >= v ? 0 : -r;
            const int bottom = y + 1 < H && src[x + W] >= v ? 0 : r;
            const int left = x > 0 && src[x - 1] >= v ? r : 0;
            const int right = x + 1 < W && src[x + 1] >= v ? r : 2 * r;
            for (int dy = top; dy <= bottom; dy++) {
                const int row = dy + r;
                if (hi[row] < 0) {
                    continue;
                }
                unsigned char* orow = &out[(y + dy + r) * OW + x];
                const unsigned char* wrow = &wt[row * D];
                const int first = std::max(lo[row], left), last = std::min(hi[row], right);
                if (v == 255) {
                    for (int k = first; k <= last; k++) {
                        orow[k] = std::max(orow[k], wrow[k]);
                    }
                    continue;
                }
                for (int k = first; k <= last; k++) {
                    const unsigned char c = static_cast<unsigned char>((v * wrow[k] + 127) / 255);
                    unsigned char& o = orow[k]; // ox = x + (k - r) + r = x + k
                    o = std::max(o, c);
                }
            }
        }
    }
    Image o = gen_image_color(OW, OH, Color{outline_color.r, outline_color.g, outline_color.b, 0});
    auto* op = static_cast<unsigned char*>(o.data);
    for (int i = 0; i < OW * OH; i++) {
        op[i * 4 + 3] = out[i] * outline_color.a / 255;
    }
    blit_over(dst, o, static_cast<int>(pos.x) - r, static_cast<int>(pos.y) - m - r);
    unload_image(o);
}

// NOTE: the returned Font aliases manager-owned glyphs/recs/texture; it is only valid
// until the next acquire() call for any size.
Font FontManager::get_font(const std::string& text, int font_size) {
    std::scoped_lock lock(font_mutex);
    return acquire(text, font_size).font;
}

// "?" stands in for what the font lacks; the first glyph stands in where there is no "?".
static std::vector<int> label_codepoints(const std::string& text) {
    std::vector<int> cps{'A', '?', ' '};
    for (const char* ptr = text.c_str(); *ptr;) {
        int length = 0;
        const int codepoint = get_codepoint_next(ptr, &length);
        if (length <= 0) {
            break;
        }
        if (codepoint != 'A' && codepoint != '?' && codepoint != ' ') {
            cps.push_back(codepoint);
        }
        ptr += length;
    }
    std::sort(cps.begin() + 3, cps.end());
    cps.erase(std::unique(cps.begin() + 3, cps.end()), cps.end());
    return cps;
}

void FontManager::add_metrics(GlyphMetrics& known, const std::vector<int>& cps, int font_size, float layout_font_size,
                              float layout_spacing) {
    std::vector<GlyphInfo> glyphs = load_font_metrics(font_bytes(), font_size, cps);
    for (const int cp : cps) {
        const int folded = static_cast<int>(han_fold_codepoint(static_cast<uint32_t>(cp)));
        if (folded != cp && std::ranges::find(glyphs, cp, &GlyphInfo::value) == glyphs.end()) {
            for (GlyphInfo glyph : load_font_metrics(font_bytes(), font_size, {{folded}})) {
                glyph.value = cp;
                glyphs.push_back(glyph);
            }
        }
    }
    Font made;
    made.baseSize = font_size;
    made.glyphCount = static_cast<int>(glyphs.size());
    made.glyphs = glyphs.data();
    platform_adjust_label_font(made, font_bytes(), layout_font_size, layout_spacing);
    for (const int cp : cps) {
        known.try_emplace(cp);
    }
    for (const GlyphInfo& glyph : glyphs) {
        known[glyph.value] = glyph;
    }
    metrics_count += cps.size();
}

Font FontManager::metrics_font(const std::string& text, int font_size, float layout_font_size, float layout_spacing) {
    std::scoped_lock lock(font_mutex);
    font_size = std::max(font_size, 1);
    if (metrics_count > MAX_METRICS) {
        metrics.clear();
        metrics_count = 0;
    }
    GlyphMetrics& known = metrics[{font_size, layout_font_size, layout_spacing}];
    const std::vector<int> cps = label_codepoints(text);
    std::vector<int> fresh;
    std::ranges::copy_if(cps, std::back_inserter(fresh), [&](int cp) { return !known.contains(cp); });
    if (!fresh.empty()) {
        add_metrics(known, fresh, font_size, layout_font_size, layout_spacing);
    }

    Font font;
    font.baseSize = font_size;
    font.glyphPadding = 4;
    font.glyphs = static_cast<GlyphInfo*>(std::malloc(cps.size() * sizeof(GlyphInfo)));
    font.recs = static_cast<Rect*>(std::malloc(cps.size() * sizeof(Rect)));
    if (!font.glyphs || !font.recs) {
        unload_font(font);
        throw std::bad_alloc();
    }
    for (const int cp : cps) {
        if (const std::optional<GlyphInfo>& glyph = known.find(cp)->second) {
            font.glyphs[font.glyphCount] = *glyph;
            font.recs[font.glyphCount] = {0, 0, static_cast<float>(glyph->image.width),
                                          static_cast<float>(glyph->image.height)};
            font.glyphCount++;
        }
    }
    return font;
}

// Characters placed to the right of the preceding glyph at the same y,
// rather than stacked below it (terminal punctuation, etc.).
static bool is_beside_prev_char(const std::string& s) {
    static const std::unordered_set<std::string> beside_set = {
        ".",
        ",",
        "'",
        "\"",
        "\xe3\x80\x82", // 。
        "\xe3\x80\x81", // 、
    };
    return beside_set.contains(s);
}

// Extra downward draw offset for beside chars whose glyphs sit near the top
// of their cell (e.g. apostrophes), so they appear vertically centred.
static float beside_y_offset(const std::string& s, float char_height) {
    if (s == "'" || s == "\"") {
        return char_height * 0.7f;
    }
    return 0.0f;
}

static bool is_small_kana(const std::string& s) {
    static const std::unordered_set<std::string> sutegana = {
        // Small hiragana
        "ぁ",
        "ぃ",
        "ぅ",
        "ぇ",
        "ぉ",
        "っ",
        "ゃ",
        "ゅ",
        "ょ",
        "ゎ",
        "ゕ",
        "ゖ",
        // Small katakana
        "ァ",
        "ィ",
        "ゥ",
        "ェ",
        "ォ",
        "ッ",
        "ャ",
        "ュ",
        "ョ",
        "ヮ",
        "ヵ",
        "ヶ",
    };
    return sutegana.contains(s);
}

static bool needs_less_spacing_above(const std::string& s) {
    static const std::unordered_set<std::string> alphabet = {
        " ", "a", "c", "e", "g", "m", "n", "o", "p", "q", "r", "s", "u", "v", "w", "x", "y", "z",
    };
    return is_small_kana(s) || alphabet.contains(s);
}

// Consecutive runs of 2+ of these are drawn horizontally side-by-side.
static bool is_hgroup_char(const std::string& s) {
    static const std::unordered_set<std::string> hgroup_set = {
        "!",
        "?",
        "\xef\xbc\x81", // ！
        "\xef\xbc\x9f", // ？
        "\xe2\x80\xa0", // chaos time the dark
    };
    return hgroup_set.contains(s);
}

static std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    size_t start = 0, pos;
    while ((pos = text.find('\n', start)) != std::string::npos) {
        lines.push_back(text.substr(start, pos - start));
        start = pos + 1;
    }
    lines.push_back(text.substr(start));
    return lines;
}

static bool in_rotate_set(const std::string& s) {
    static const std::unordered_set<std::string> rotate_set = {
        "-",
        "\xe2\x80\x90",
        "|",
        "/",
        "\\",
        "\xe3\x83\xbc",
        "\xef\xbd\x9e",
        "~",
        "\xef\xbc\x88",
        "\xef\xbc\x89",
        "(",
        ")",
        "\xe3\x80\x8c",
        "\xe3\x80\x8d",
        "[",
        "]",
        "\xef\xbc\xb3",
        "\xef\xbc\xb4",
        "\xe3\x80\x90",
        "\xe3\x80\x91",
        "\xe2\x80\xa6",
        "\xe2\x86\x92",
        ":",
        "\xef\xbc\x9a",
    };
    return rotate_set.contains(s);
}

static std::string parse_color_markup(const std::string& text, std::vector<TextColorSpan>& spans) {
    if (!text.contains("<c=#")) {
        return text;
    }
    static const std::regex tag("<c=(#(?:[0-9a-fA-F]{3}){1,2})>([\\s\\S]*?)</c>");
    std::string plain;
    size_t copied = 0;
    for (std::sregex_iterator it(text.begin(), text.end(), tag), end; it != end; ++it) {
        const std::smatch& m = *it;
        plain.append(text, copied, static_cast<size_t>(m.position()) - copied);
        const size_t begin = plain.size();
        plain += m[2].str();
        spans.push_back({begin, plain.size(), parse_hex_color(m[1].str())});
        copied = static_cast<size_t>(m.position() + m.length());
    }
    plain.append(text, copied);
    return plain;
}

std::string strip_text_markup(const std::string& text) {
    std::vector<TextColorSpan> spans;
    return parse_color_markup(text, spans);
}

Color TextBuildJob::fill_at(size_t offset, Color base) const {
    for (const TextColorSpan& span : color_spans) {
        if (offset >= span.begin && offset < span.end) {
            return span.color;
        }
    }
    return base;
}

OutlinedText::OutlinedText(std::string text, int font_size, Color color, Color outline_color, bool is_vertical,
                           float outline_thickness, float spacing, float v_advance, const std::string& font_name) {
    std::vector<TextColorSpan> color_spans;
    this->text = parse_color_markup(text, color_spans);
    auto& manager = named_font_manager(font_name);
    if (platform_traits().label_budget > 0) {
        source = std::make_unique<Source>(Source{manager.cache_generation(), font_size, color, outline_color,
                                                 is_vertical, outline_thickness, spacing, v_advance, font_name, text});
    }
    outline_thickness *= global_tex.screen_scale;
    raster_scale = platform_text_raster_scale();
    if (raster_scale != 1.0f) {
        const float layout_pad = static_cast<float>(static_cast<int>(outline_thickness) + 2);
        const float raster_pad = static_cast<float>(static_cast<int>(outline_thickness * raster_scale) + 2);
        raster_inset = raster_pad / raster_scale - layout_pad;
    }
    if (outlined_text_cache().enabled()) {
        const auto rgba = [](Color c) {
            return static_cast<uint32_t>(c.r) | (static_cast<uint32_t>(c.g) << 8) | (static_cast<uint32_t>(c.b) << 16) |
                   (static_cast<uint32_t>(c.a) << 24);
        };
        cache_key = std::format("{}/{}/{}/{}/{}/{}/{}/{}/{}", manager.cache_generation(), font_size, rgba(color),
                                rgba(outline_color), is_vertical, outline_thickness, spacing, v_advance, text);
        if (auto cached = outlined_text_cache().get(cache_key)) {
            cached_texture = std::move(cached);
            texture = cached_texture->texture;
            width = cached_texture->width;
            height = cached_texture->height;
            top_extra = cached_texture->top_extra;
            return;
        }
    }
    float layout_font_size = 0.0f, layout_spacing = 0.0f;
    if (raster_scale != 1.0f) {
        layout_font_size = static_cast<float>(font_size);
        font_size = raster_font_size(font_size, raster_scale);
        outline_thickness *= raster_scale;
        if (is_vertical) {
            spacing *= raster_scale;
        } else {
            // Part of a pixel between glyphs cannot be placed: the platform puts the spacing into the advances.
            // (Horizontal text takes a negative spacing as none.)
            layout_spacing = std::max(spacing, 0.0f);
            spacing = 0.0f;
        }
    }
    build_job = std::make_shared<TextBuildJob>();
    build_job->font = manager.metrics_font(this->text, font_size, layout_font_size, layout_spacing);
    const Font& font = build_job->font;

    if (is_vertical) {
        float char_height = measure_text_ex(font, "A", font_size, spacing).y;
        float max_char_width = 0.0f;
        int char_count = 0;
        const char* ptr = this->text.c_str();
        while (*ptr) {
            int cp_size = 0;
            get_codepoint_next(ptr, &cp_size);
            if (cp_size <= 0) {
                break;
            }
            std::string s(ptr, cp_size);
            float w = measure_text_ex(font, s.c_str(), font_size, spacing).x;
            max_char_width = std::max(max_char_width, w);
            ++char_count;
            ptr += cp_size;
        }
        int pad = static_cast<int>(outline_thickness) + 2;
        width = max_char_width + pad * 2;
        height = char_height * (1.0f + (char_count - 1) * v_advance) + pad * 2;
    } else {
        float sp = (spacing < 0) ? 0.0f : spacing;
        int pad = static_cast<int>(outline_thickness) + 2;
        auto lines = split_lines(this->text);
        float line_h = measure_text_ex(font, "A", font_size, sp).y;
        float line_advance = line_h + outline_thickness * 2;
        float max_w = 0.0f;
        for (const auto& line : lines) {
            float lw = measure_text_ex(font, line.c_str(), font_size, sp).x;
            max_w = std::max(max_w, lw);
        }
        width = max_w + pad * 2;
        height = line_advance * (lines.size() - 1) + line_h + pad * 2;
    }
    width = width / raster_scale - 2.0f * raster_inset;
    height = height / raster_scale - 2.0f * raster_inset;

    if (source && take_same_texture()) {
        build_job.reset();
        return;
    }
    build_job->text = this->text;
    build_job->color_spans = std::move(color_spans);
    build_job->font_size = static_cast<float>(font_size);
    build_job->outline_thickness = outline_thickness;
    build_job->v_advance = v_advance;
    build_job->raster_scale = raster_scale;
    build_job->color = color;
    build_job->outline_color = outline_color;
    build_job->spacing = spacing;
    build_job->vertical = is_vertical;
    build_job->glyphs = manager.glyphs_for_labels();
#ifndef __EMSCRIPTEN__
    if (platform_async_text_build()) {
        if (source) {
            count_texture(static_cast<size_t>(std::max(width * height * raster_scale * raster_scale, 1.0f)) * 4);
        }
        text_build_pool().submit(build_job);
        return;
    }
#endif
    build_job->run();
}

static std::vector<OutlinedText*> counted_labels;
static size_t counted_bytes = 0;

void OutlinedText::count_texture(size_t bytes) {
    if (texture_bytes == 0) {
        last_drawn_ms = get_current_ms();
        counted_labels.push_back(this);
    }
    counted_bytes += bytes - texture_bytes;
    texture_bytes = bytes;
}

void OutlinedText::discount_texture() {
    if (texture_bytes == 0) {
        return;
    }
    counted_bytes -= texture_bytes;
    texture_bytes = 0;
    std::erase(counted_labels, this);
}

bool OutlinedText::take_same_texture() {
    const auto same = std::ranges::find_if(
        counted_labels, [&](const OutlinedText* label) { return label->cached_texture && *label->source == *source; });
    if (same == counted_labels.end()) {
        return false;
    }
    cached_texture = (*same)->cached_texture;
    count_texture((*same)->texture_bytes);
    return true;
}

void OutlinedText::abandon_build() {
    if (!build_job) {
        return;
    }
    if (!build_job->done.load(std::memory_order_acquire)) {
        build_job->unwanted.store(true, std::memory_order_relaxed);
        text_build_pool().withdraw(build_job);
    }
    build_job.reset();
}

void OutlinedText::drop_idle_labels() {
    constexpr double IDLE_MS = 2000.0;
    static double last_look_ms = 0.0;
    const size_t budget = platform_traits().label_budget;
    const double now = get_frame_ms();
    if (counted_bytes <= budget || now == last_look_ms) {
        return;
    }
    const double previous_look_ms = std::exchange(last_look_ms, now);
    for (int looks = 0; looks < 4 && counted_bytes > budget; looks++) {
        const auto oldest = std::ranges::min_element(counted_labels, {}, &OutlinedText::last_drawn_ms);
        OutlinedText* label = *oldest;
        // The second: a frame may take longer than that, a load for example, and what it drew is still on the screen.
        if (now - label->last_drawn_ms < IDLE_MS || label->last_drawn_ms >= previous_look_ms) {
            return;
        }
        label->texture.reset();
        label->cached_texture.reset();
        label->rebuilt.reset();
        label->abandon_build();
        label->dropped = true;
        counted_bytes -= label->texture_bytes;
        label->texture_bytes = 0;
        counted_labels.erase(oldest);
    }
}

void OutlinedText::rebuild_texture() {
    if (!rebuilt) {
        rebuilt = std::make_unique<OutlinedText>(source->text, source->font_size, source->color, source->outline_color,
                                                 source->is_vertical, source->outline_thickness, source->spacing,
                                                 source->v_advance, source->font_name);
        const size_t bytes = rebuilt->texture_bytes;
        rebuilt->discount_texture();
        rebuilt->source.reset();
        count_texture(std::max<size_t>(bytes, 4));
    }
    if (!rebuilt->upload_pending()) {
        return;
    }
    texture = rebuilt->texture;
    cached_texture = rebuilt->cached_texture;
    width = rebuilt->width;
    height = rebuilt->height;
    top_extra = rebuilt->top_extra;
    rebuilt.reset();
    if (texture->id == 0) {
        discount_texture();
        return;
    }
}

OutlinedText::~OutlinedText() {
    discount_texture();
    abandon_build();
}

Image TextBuildJob::build_horizontal_text() {
    float sp = (spacing < 0) ? 0.0f : spacing;
    auto lines = split_lines(text);
    float line_h = measure_text_ex(font, "A", font_size, sp).y;
    float line_advance = line_h + outline_thickness * 2;
    float max_w = 0.0f;
    for (const auto& line : lines) {
        float lw = measure_text_ex(font, line.c_str(), font_size, sp).x;
        max_w = std::max(max_w, lw);
    }

    int pad = static_cast<int>(outline_thickness) + 2;

    top_extra = std::max(0, text_margin(font_size) - pad);
    Image img = gen_image_color(static_cast<int>(max_w) + pad * 2,
                                static_cast<int>(line_advance * (lines.size() - 1) + line_h) + pad * 2 + top_extra,
                                clear_of(outline_thickness > 0 ? outline_color : color));

    size_t line_start = 0;
    for (size_t li = 0; li < lines.size(); li++) {
        float y = pad + top_extra + li * line_advance;
        if (outline_thickness > 0) {
            stamp_outline(&img, font, lines[li].c_str(), {static_cast<float>(pad), y}, font_size, sp, outline_color,
                          outline_thickness);
        }
        if (color_spans.empty()) {
            draw_text_clean(&img, font, lines[li].c_str(), {static_cast<float>(pad), y}, font_size, sp, color);
        } else {
            int x = pad;
            for (size_t i = 0; i < lines[li].size();) {
                int n = 0;
                const int cp = get_codepoint_next(lines[li].c_str() + i, &n);
                if (n <= 0) {
                    break;
                }
                draw_text_clean(&img, font, lines[li].substr(i, n).c_str(), {static_cast<float>(x), y}, font_size, sp,
                                fill_at(line_start + i, color));
                x += glyph_advance(font, get_glyph_index(font, cp), sp);
                i += n;
            }
        }
        line_start += lines[li].size() + 1;
    }

    return img;
}

Image TextBuildJob::build_vertical_text() {
    float char_height = measure_text_ex(font, "A", font_size, spacing).y;

    // Parse the text into items. Consecutive runs of 2+ hgroup chars (!, ?)
    // become a single item drawn horizontally; everything else is one item.
    struct TextItem {
        std::vector<std::string> chars;
        bool is_hgroup;
        float width;   // total render width
        size_t offset; // of the first char, in `text`
    };

    std::vector<std::string> raw_chars;
    {
        const char* ptr = text.c_str();
        while (*ptr) {
            int cp_size = 0;
            get_codepoint_next(ptr, &cp_size);
            if (cp_size <= 0) {
                break;
            }
            raw_chars.emplace_back(ptr, cp_size);
            ptr += cp_size;
        }
    }

    std::vector<TextItem> items;
    size_t next_offset = 0;
    for (size_t i = 0; i < raw_chars.size();) {
        if (is_hgroup_char(raw_chars[i])) {
            size_t j = i;
            while (j < raw_chars.size() && is_hgroup_char(raw_chars[j])) {
                j++;
            }
            TextItem item;
            item.is_hgroup = (j - i >= 2);
            item.chars.assign(raw_chars.begin() + i, raw_chars.begin() + j);
            item.width = 0.0f;
            item.offset = next_offset;
            for (const auto& s : item.chars) {
                item.width += measure_text_ex(font, s.c_str(), font_size, spacing).x;
                next_offset += s.size();
            }
            items.push_back(std::move(item));
            i = j;
        } else {
            TextItem item;
            item.is_hgroup = false;
            item.chars = {raw_chars[i]};
            item.width = measure_text_ex(font, raw_chars[i].c_str(), font_size, spacing).x;
            item.offset = next_offset;
            next_offset += raw_chars[i].size();
            items.push_back(std::move(item));
            ++i;
        }
    }

    float max_item_width = 0.0f;
    for (const auto& item : items) {
        max_item_width = std::max(max_item_width, item.width);
    }

    int pad = static_cast<int>(outline_thickness) + 2;
    int img_w = static_cast<int>(max_item_width + pad * 2);

    // Pre-compute y position for each item.
    static constexpr float small_char_advance_factor = 0.8f;
    static constexpr float beside_advance_factor = 0.3f;
    std::vector<float> y_positions(items.size(), pad);
    float current_y = pad;
    for (size_t i = 1; i < items.size(); i++) {
        float advance;
        const auto& first = items[i].chars[0];
        if (items[i].is_hgroup) {
            advance = char_height;
        } else if (is_beside_prev_char(first)) {
            advance = char_height * beside_advance_factor;
        } else if (needs_less_spacing_above(first)) {
            advance = char_height * small_char_advance_factor;
        } else {
            advance = char_height;
        }
        current_y += advance * v_advance;
        y_positions[i] = current_y;
    }
    int img_h = items.empty() ? pad * 2 : static_cast<int>(y_positions.back() + char_height + pad);

    Image img = gen_image_color(img_w, img_h, clear_of(color));
    Image outline_img = gen_image_color(img_w, img_h, clear_of(outline_color));

    // Two passes: 0 = outlines onto outline_img, 1 = fills onto img.
    for (int pass = 0; pass < 2; pass++) {
        Image* target = (pass == 0) ? &outline_img : &img;

        for (size_t i = 0; i < items.size(); i++) {
            const auto& item = items[i];
            float y = y_positions[i];

            if (item.is_hgroup) {
                // Chars drawn left-to-right, group centred in max_item_width.
                float cx = pad + (max_item_width - item.width) / 2.0f;
                size_t char_offset = item.offset;
                for (const auto& s : item.chars) {
                    float cw = measure_text_ex(font, s.c_str(), font_size, spacing).x;
                    if (pass == 0) {
                        if (outline_thickness > 0) {
                            stamp_outline(target, font, s.c_str(), {cx, y}, font_size, spacing, outline_color,
                                          outline_thickness);
                        }
                    } else {
                        draw_text_clean(target, font, s.c_str(), {cx, y}, font_size, spacing,
                                        fill_at(char_offset, color));
                    }
                    cx += cw;
                    char_offset += s.size();
                }
            } else {
                const auto& s = item.chars[0];
                float char_width = item.width;
                float x = is_beside_prev_char(s) ? pad + (max_item_width - char_width)
                                                 : pad + (max_item_width - char_width) / 2.0f;
                float draw_y = y + beside_y_offset(s, char_height);

                if (!is_beside_prev_char(s) && in_rotate_set(s)) {
                    int tmp_w = static_cast<int>(char_width) + pad * 2;
                    int tmp_h = static_cast<int>(char_height) + pad * 2;
                    Image tmp = gen_image_color(tmp_w, tmp_h, clear_of(outline_thickness > 0 ? outline_color : color));

                    if (pass == 0) {
                        if (outline_thickness > 0) {
                            stamp_outline(&tmp, font, s.c_str(), {static_cast<float>(pad), static_cast<float>(pad)},
                                          font_size, spacing, outline_color, outline_thickness);
                        }
                    } else {
                        draw_text_clean(&tmp, font, s.c_str(), {static_cast<float>(pad), static_cast<float>(pad)},
                                        font_size, spacing, fill_at(item.offset, color));
                    }
                    image_rotate_cw(&tmp);

                    float dx = x + (char_width - tmp.width) / 2.0f;
                    float dy = draw_y + (char_height - tmp.height) / 2.0f;
                    Rect dst = {dx, dy, static_cast<float>(tmp.width), static_cast<float>(tmp.height)};
                    blit_over(target, tmp, static_cast<int>(dst.x), static_cast<int>(dst.y));
                    unload_image(tmp);
                } else {
                    if (pass == 0) {
                        if (outline_thickness > 0) {
                            stamp_outline(target, font, s.c_str(), {x, draw_y}, font_size, spacing, outline_color,
                                          outline_thickness);
                        }
                    } else {
                        draw_text_clean(target, font, s.c_str(), {x, draw_y}, font_size, spacing,
                                        fill_at(item.offset, color));
                    }
                }
            }
        }

        if (pass == 0) {
            blit_over(&img, outline_img, 0, 0);
            unload_image(outline_img);
        }
    }

    return img;
}

bool OutlinedText::upload_pending() {
    if (cached_texture) {
        texture = cached_texture->texture;
        width = cached_texture->width;
        height = cached_texture->height;
        top_extra = cached_texture->top_extra;
        return true;
    }
    if (!build_job) {
        return false;
    }
    if (!build_job->done.load(std::memory_order_acquire)) {
        text_build_pool().ask(*build_job);
        return false;
    }
    if (!build_job->image && !build_job->texture) {
        return false;
    }
    const std::shared_ptr<TextBuildJob> job = std::exchange(build_job, nullptr);
    Texture tex = job->texture ? *std::exchange(job->texture, std::nullopt) : label_texture(*job->image, raster_scale);
    set_texture_filter(tex, texture_filter::BILINEAR);
    top_extra = job->top_extra;

    texture = tex;
    width = static_cast<float>(tex.width) - 2.0f * raster_inset;
    height = static_cast<float>(tex.height) - top_extra / raster_scale - 2.0f * raster_inset;
    if (tex.id != 0) {
        cached_texture = std::make_shared<CachedOutlinedText>();
        cached_texture->texture = tex;
        cached_texture->width = width;
        cached_texture->height = height;
        cached_texture->top_extra = top_extra;
    }
    if (!cache_key.empty() && tex.id != 0) {
        outlined_text_cache().put(cache_key, cached_texture, static_cast<size_t>(tex.width) * tex.height * 4);
    } else if (source && tex.id != 0) {
        count_texture(job->image_bytes);
    } else if (source) { // no memory for it
        discount_texture();
    }
    return true;
}

void OutlinedText::draw(const DrawTextureParams& params) {
    if (source) {
        last_drawn_ms = get_frame_ms();
        drop_idle_labels();
    }
    if (!texture.has_value()) {
        platform_label_unfinished();
        if (dropped) {
            rebuild_texture();
        } else {
            upload_pending();
        }
    }

    if (!texture.has_value()) {
        return;
    }

    Rect src = params.src.value_or(Rect{0, 0, static_cast<float>(texture->width), static_cast<float>(texture->height)});
    const SkinInfo* pos = position_key.empty() ? nullptr : font_manager.get_text_info(position_key);
    float dx = params.x + (pos ? pos->x : x_offset) - raster_inset;
    float dy = params.y + (pos ? pos->y : y_offset) - top_extra / raster_scale - raster_inset;

    if (params.x2 == 0.0f && params.y2 == 0.0f) {
        platform_label_rounded(dx, dy);
        dx = roundf(dx);
        dy = roundf(dy);
    }

    // dst is sized off src (not the full texture) so a caller can pass a
    // shorter/narrower src to hard-crop the text instead of stretching it.
    float dst_w = src.width * params.scale + params.x2;
    float dst_h = src.height * params.scale + params.y2;
    Rect dst;
    if (params.center) {
        dst = {dx + (src.width - src.width * params.scale) * 0.5f, dy + (src.height - src.height * params.scale) * 0.5f,
               dst_w, dst_h};
    } else {
        dst = {dx, dy, dst_w, dst_h};
    }
    if (debug_log_draws) {
        std::string label = text.size() > 40 ? text.substr(0, 40) + "..." : text;
        debug_draw_log.push_back({"\"" + label + "\"", dst});
        debug_draw_log.back().position_key = position_key;
        log_lua_site(debug_draw_log.back(), script_lua_state());
    }

    draw_texture_pro(*texture, src, dst, {0, 0}, 0.0f, fade(Color::WHITE, params.fade));
}

FontManager font_manager;

static std::unordered_map<std::string, std::unique_ptr<FontManager>> named_fonts;

FontManager& named_font_manager(const std::string& name) {
    if (name.empty()) {
        return font_manager;
    }
    auto it = named_fonts.find(name);
    if (it == named_fonts.end()) {
        std::unique_ptr<FontManager> fm;
        if (name.find_first_of("/\\") == std::string::npos) {
            fs::path p = resolve_skin_path("Fonts/" + (fs::path(name).has_extension() ? name : name + ".ttf"));
            try {
                fm = std::make_unique<FontManager>();
                if (!fm->init(p) || fm->get_font("A?", 16).glyphCount <= 0) {
                    throw std::runtime_error("no usable glyphs in " + p.string());
                }
            } catch (const std::exception& e) {
                spdlog::warn("font '{}' failed to load, using default: {}", name, e.what());
                fm.reset();
            }
        } else {
            spdlog::warn("invalid font name '{}', using default", name);
        }
        it = named_fonts.emplace(name, std::move(fm)).first; // null entry caches failure
    }
    return it->second ? *it->second : font_manager;
}

void unload_named_fonts() {
    for (auto& [n, fm] : named_fonts) {
        if (fm) {
            fm->unload();
        }
    }
    named_fonts.clear();
}
