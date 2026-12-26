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

struct TextBuildJob {
    std::mutex mutex;
    OutlinedText* text = nullptr;
    Color color;
    Color outline_color;
    float spacing = 0;
    bool vertical = false;
    std::optional<Image> image;

    void run() {
        std::scoped_lock lock(mutex);
        if (!text) {
            return;
        }
        auto data = vertical ? text->build_vertical_text(color, outline_color, spacing)
                             : text->build_horizontal_text(color, outline_color, spacing);
        image = data.img;
    }
};

namespace {
    class TextBuildPool {
    public:
        TextBuildPool() {
            const unsigned n = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u);
            try {
                for (unsigned i = 0; i < n; ++i) {
                    workers.emplace_back([this] { run(); });
                }
            } catch (const std::system_error& e) {
                spdlog::warn("Text labels: only {} of {} threads started: {}", workers.size(), n, e.what());
            }
        }

        void submit(const std::shared_ptr<TextBuildJob>& job) {
            if (workers.empty()) {
                job->run();
                return;
            }
            {
                std::scoped_lock lock(mutex);
                queue.push_back(job);
            }
            cv.notify_one();
        }

    private:
        void run() {
            for (;;) {
                std::shared_ptr<TextBuildJob> job;
                {
                    std::unique_lock lock(mutex);
                    cv.wait(lock, [this] { return !queue.empty(); });
                    job = std::move(queue.front());
                    queue.pop_front();
                }
                job->run();
            }
        }

        std::mutex mutex;
        std::condition_variable cv;
        std::deque<std::shared_ptr<TextBuildJob>> queue;
        std::vector<std::thread> workers;
    };

    // Leaked on purpose: the workers run for the life of the process and must not be joined
    // during static destruction
    TextBuildPool& text_build_pool() {
        static TextBuildPool* pool = new TextBuildPool();
        return *pool;
    }
} // namespace

FontManager::FontManager() : generation(next_font_generation.fetch_add(1, std::memory_order_relaxed)) {}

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
    this->font_path = font_path;
    for (auto& [size, entry] : fonts) {
        release_font(entry);
        release_cache(entry);
    }
    fonts.clear();
    font_data = load_file_bytes(font_path.string().c_str());
    if (font_data.empty()) {
        throw std::runtime_error("Failed to read font data: " + font_path.string());
    }
    if (!font_is_complete(font_data)) {
        spdlog::error("Font {} is not complete", font_path.string());
        font_data.clear();
        return false;
    }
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

void FontManager::register_text(const std::string& text, int font_size) {
    std::scoped_lock lock(font_mutex);
    font_size = std::max(font_size, 1);
    register_codepoints(fonts[font_size], font_size, text);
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

static Font deep_copy_font(const Font& src, const std::string& text) {
    Font dst = src;
    dst.glyphs = nullptr;
    dst.recs = nullptr;
    dst.glyphCount = 0;
    if (src.glyphCount > 0 && src.glyphs) {
        std::unordered_set<int> required{'A', '?', ' '};
        for (const char* ptr = text.c_str(); *ptr;) {
            int length = 0;
            const int codepoint = get_codepoint_next(ptr, &length);
            if (length <= 0) {
                break;
            }
            required.insert(codepoint);
            ptr += length;
        }
        std::vector<int> kept;
        for (int i = 0; i < src.glyphCount; ++i) {
            if (i == 0 || required.contains(src.glyphs[i].value)) {
                kept.push_back(i);
            }
        }
        dst.glyphCount = static_cast<int>(kept.size());
        dst.glyphs = static_cast<GlyphInfo*>(std::malloc(kept.size() * sizeof(GlyphInfo)));
        dst.recs = static_cast<Rect*>(std::malloc(kept.size() * sizeof(Rect)));
        for (size_t copied = 0; copied < kept.size(); ++copied) {
            const int i = kept[copied];
            dst.glyphs[copied] = src.glyphs[i];
            const Image& si = src.glyphs[i].image;
            dst.recs[copied] =
                src.recs ? src.recs[i] : Rect{0, 0, static_cast<float>(si.width), static_cast<float>(si.height)};
            Image& di = dst.glyphs[copied].image;
            if (si.data && si.width > 0 && si.height > 0) {
                int dataSize = get_pixel_data_size(si.width, si.height, si.format);
                di.data = std::malloc(dataSize);
                memcpy(di.data, si.data, dataSize);
            } else {
                di.data = nullptr;
            }
        }
    }
    return dst;
}

// NOTE: the returned Font aliases manager-owned glyphs/recs/texture; it is only valid
// until the next acquire()/register_text() call for any size. Use copy_font() to keep it.
Font FontManager::get_font(const std::string& text, int font_size) {
    std::scoped_lock lock(font_mutex);
    return acquire(text, font_size).font;
}

Font FontManager::copy_font(const std::string& text, int font_size) {
    std::scoped_lock lock(font_mutex);
    font_size = std::max(font_size, 1);
    auto& entry = fonts[font_size];
    register_codepoints(entry, font_size, text);
    // Outlined labels composite the cached bitmaps; packing/uploading an atlas would be unused work.
    Font source;
    source.baseSize = font_size;
    source.glyphPadding = 4;
    source.glyphCount = static_cast<int>(entry.cache.size());
    source.glyphs = entry.cache.data();
    Font copy = deep_copy_font(source, text);
    entry.last_used = ++use_clock;
    evict_lru(font_size);
    return copy;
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

Color OutlinedText::fill_at(size_t offset, Color base) const {
    for (const TextColorSpan& span : color_spans) {
        if (offset >= span.begin && offset < span.end) {
            return span.color;
        }
    }
    return base;
}

OutlinedText::OutlinedText(std::string text, int font_size, Color color, Color outline_color, bool is_vertical,
                           float outline_thickness, float spacing, float v_advance, const std::string& font_name)
    : font_size(static_cast<float>(font_size)), outline_thickness(outline_thickness * global_tex.screen_scale),
      v_advance(v_advance) {
    this->text = parse_color_markup(text, color_spans);
    auto& manager = named_font_manager(font_name);
    if (outlined_text_cache().enabled()) {
        const auto rgba = [](Color c) {
            return static_cast<uint32_t>(c.r) | (static_cast<uint32_t>(c.g) << 8) | (static_cast<uint32_t>(c.b) << 16) |
                   (static_cast<uint32_t>(c.a) << 24);
        };
        cache_key = std::format("{}/{}/{}/{}/{}/{}/{}/{}/{}", manager.cache_generation(), font_size, rgba(color),
                                rgba(outline_color), is_vertical, this->outline_thickness, spacing, v_advance, text);
        if (auto cached = outlined_text_cache().get(cache_key)) {
            cached_texture = std::move(cached);
            texture = cached_texture->texture;
            width = cached_texture->width;
            height = cached_texture->height;
            top_extra = cached_texture->top_extra;
            return;
        }
    }
    worker_font = manager.copy_font(this->text, font_size);

    if (is_vertical) {
        float char_height = measure_text_ex(worker_font, "A", font_size, spacing).y;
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
            float w = measure_text_ex(worker_font, s.c_str(), font_size, spacing).x;
            max_char_width = std::max(max_char_width, w);
            ++char_count;
            ptr += cp_size;
        }
        int pad = static_cast<int>(this->outline_thickness) + 2;
        width = max_char_width + pad * 2;
        height = char_height * (1.0f + (char_count - 1) * v_advance) + pad * 2;
    } else {
        float sp = (spacing < 0) ? 0.0f : spacing;
        int pad = static_cast<int>(this->outline_thickness) + 2;
        auto lines = split_lines(this->text);
        float line_h = measure_text_ex(worker_font, "A", font_size, sp).y;
        float line_advance = line_h + this->outline_thickness * 2;
        float max_w = 0.0f;
        for (const auto& line : lines) {
            float lw = measure_text_ex(worker_font, line.c_str(), font_size, sp).x;
            max_w = std::max(max_w, lw);
        }
        width = max_w + pad * 2;
        height = line_advance * (lines.size() - 1) + line_h + pad * 2;
    }

#ifdef __EMSCRIPTEN__
    {
        auto data = is_vertical ? build_vertical_text(color, outline_color, spacing)
                                : build_horizontal_text(color, outline_color, spacing);
        pending_image = std::move(data.img);
    }
#else
    if (!platform_async_text_build()) {
        auto data = is_vertical ? build_vertical_text(color, outline_color, spacing)
                                : build_horizontal_text(color, outline_color, spacing);
        pending_image = data.img;
        return;
    }
    build_job = std::make_shared<TextBuildJob>();
    build_job->text = this;
    build_job->color = color;
    build_job->outline_color = outline_color;
    build_job->spacing = spacing;
    build_job->vertical = is_vertical;
    text_build_pool().submit(build_job);
#endif
}

OutlinedText::~OutlinedText() {
    if (build_job) {
        std::scoped_lock lock(build_job->mutex);
        build_job->text = nullptr;
        if (build_job->image.has_value()) {
            unload_image(build_job->image.value());
            build_job->image.reset();
        }
    }
    if (pending_image.has_value()) {
        unload_image(pending_image.value());
        pending_image.reset();
    }
    if (worker_font.glyphCount > 0) {
        worker_font.texture = {};
        unload_font(worker_font);
    }
    if (texture.has_value() && !cached_texture) {
        unload_texture(texture.value());
    }
}

OutlinedText::BuildData OutlinedText::build_horizontal_text(Color color, Color outline_color, float spacing) {
    float sp = (spacing < 0) ? 0.0f : spacing;
    auto lines = split_lines(text);
    float line_h = measure_text_ex(worker_font, "A", font_size, sp).y;
    float line_advance = line_h + outline_thickness * 2;
    float max_w = 0.0f;
    for (const auto& line : lines) {
        float lw = measure_text_ex(worker_font, line.c_str(), font_size, sp).x;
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
            stamp_outline(&img, worker_font, lines[li].c_str(), {static_cast<float>(pad), y}, font_size, sp,
                          outline_color, outline_thickness);
        }
        if (color_spans.empty()) {
            draw_text_clean(&img, worker_font, lines[li].c_str(), {static_cast<float>(pad), y}, font_size, sp, color);
        } else {
            int x = pad;
            for (size_t i = 0; i < lines[li].size();) {
                int n = 0;
                const int cp = get_codepoint_next(lines[li].c_str() + i, &n);
                if (n <= 0) {
                    break;
                }
                draw_text_clean(&img, worker_font, lines[li].substr(i, n).c_str(), {static_cast<float>(x), y},
                                font_size, sp, fill_at(line_start + i, color));
                x += glyph_advance(worker_font, get_glyph_index(worker_font, cp), sp);
                i += n;
            }
        }
        line_start += lines[li].size() + 1;
    }

    return {img};
}

OutlinedText::BuildData OutlinedText::build_vertical_text(Color color, Color outline_color, float spacing) {
    float char_height = measure_text_ex(worker_font, "A", font_size, spacing).y;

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
                item.width += measure_text_ex(worker_font, s.c_str(), font_size, spacing).x;
                next_offset += s.size();
            }
            items.push_back(std::move(item));
            i = j;
        } else {
            TextItem item;
            item.is_hgroup = false;
            item.chars = {raw_chars[i]};
            item.width = measure_text_ex(worker_font, raw_chars[i].c_str(), font_size, spacing).x;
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
                    float cw = measure_text_ex(worker_font, s.c_str(), font_size, spacing).x;
                    if (pass == 0) {
                        if (outline_thickness > 0) {
                            stamp_outline(target, worker_font, s.c_str(), {cx, y}, font_size, spacing, outline_color,
                                          outline_thickness);
                        }
                    } else {
                        draw_text_clean(target, worker_font, s.c_str(), {cx, y}, font_size, spacing,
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
                            stamp_outline(&tmp, worker_font, s.c_str(),
                                          {static_cast<float>(pad), static_cast<float>(pad)}, font_size, spacing,
                                          outline_color, outline_thickness);
                        }
                    } else {
                        draw_text_clean(&tmp, worker_font, s.c_str(),
                                        {static_cast<float>(pad), static_cast<float>(pad)}, font_size, spacing,
                                        fill_at(item.offset, color));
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
                            stamp_outline(target, worker_font, s.c_str(), {x, draw_y}, font_size, spacing,
                                          outline_color, outline_thickness);
                        }
                    } else {
                        draw_text_clean(target, worker_font, s.c_str(), {x, draw_y}, font_size, spacing,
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

    return {img};
}

bool OutlinedText::upload_pending() {
    std::optional<Image> img;
    std::unique_lock<std::mutex> build_lock;
    if (build_job) {
        build_lock = std::unique_lock<std::mutex>(build_job->mutex, std::try_to_lock);
        if (!build_lock.owns_lock() || !build_job->image.has_value()) {
            return false;
        }
        img = build_job->image;
        build_job->image.reset();
        build_lock.unlock();
    } else {
        if (!pending_image.has_value()) {
            return false;
        }
        img = pending_image;
        pending_image.reset();
    }

    // the build task still reads worker_font; only release it once the task has finished
    worker_font.texture = {};
    unload_font(worker_font);
    worker_font = {};

    Texture tex = load_texture_from_image(*img);
    set_texture_filter(tex, texture_filter::BILINEAR);
    unload_image(*img);

    texture = tex;
    width = tex.width;
    height = static_cast<float>(tex.height) - top_extra;
    if (!cache_key.empty() && tex.id != 0) {
        cached_texture = std::make_shared<CachedOutlinedText>();
        cached_texture->texture = tex;
        cached_texture->width = width;
        cached_texture->height = height;
        cached_texture->top_extra = top_extra;
        outlined_text_cache().put(cache_key, cached_texture, static_cast<size_t>(tex.width) * tex.height * 4);
    }
    return true;
}

void OutlinedText::draw(const DrawTextureParams& params) {
    if (!texture.has_value()) {
        upload_pending();
    }

    if (!texture.has_value()) {
        return;
    }

    Rect src = params.src.value_or(Rect{0, 0, static_cast<float>(texture->width), static_cast<float>(texture->height)});
    const SkinInfo* pos = position_key.empty() ? nullptr : font_manager.get_text_info(position_key);
    float dx = params.x + (pos ? pos->x : x_offset);
    float dy = params.y + (pos ? pos->y : y_offset) - top_extra;

    if (params.x2 == 0.0f && params.y2 == 0.0f) {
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
