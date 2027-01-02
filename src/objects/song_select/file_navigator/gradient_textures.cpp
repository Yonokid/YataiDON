#include "gradient_textures.h"

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <optional>
#include <spdlog/spdlog.h>
#include <thread>

#include "../../../libs/asset_cache.h"
#include "../../../libs/gfx.h"
#include "../../../platform/platform.h"

namespace {
    // Never destroyed: that would come after the renderer is gone.
    AssetCache<TextureObject>& kept() {
        static auto* cache = new AssetCache<TextureObject>(1u << 20);
        return *cache;
    }

    std::map<std::string, std::weak_ptr<TextureObject>>& made() {
        static std::map<std::string, std::weak_ptr<TextureObject>> pictures;
        return pictures;
    }

    struct Coloured {
        Texture texture;
        bool visible = false;
    };

    Coloured colour(const Texture& source, const std::vector<Color>& stops) {
        constexpr float base_luma = 0.299f * 142 + 0.587f * 212 + 0.114f * 30;
        Image img = load_image_from_texture(source);
        image_format(&img, pixel_format::RGBA8);
        retain_texture_pixels(source, img);
        auto* px = static_cast<unsigned char*>(img.data);
        if (px == nullptr) {
            return {};
        }
        const float last = static_cast<float>(stops.size() - 1);
        unsigned char visible = 0;
        for (int y = 0; y < img.height; y++) {
            const float pos = std::clamp((y + 0.5f) / img.height, 0.0f, 1.0f) * last;
            const size_t i = std::min(static_cast<size_t>(pos), stops.size() - 2);
            const float t = pos - i;
            const Color& a = stops[i];
            const Color& b = stops[i + 1];
            const float r = a.r + (b.r - a.r) * t;
            const float g = a.g + (b.g - a.g) * t;
            const float bl = a.b + (b.b - a.b) * t;
            unsigned char before[4];
            for (int x = 0; x < img.width; x++) {
                unsigned char* p = px + (static_cast<size_t>(y) * img.width + x) * 4;
                if (x > 0 && std::memcmp(p, before, 4) == 0) {
                    std::memcpy(p, p - 4, 4);
                    continue;
                }
                std::memcpy(before, p, 4);
                const float shade = (0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2]) / base_luma;
                p[0] = static_cast<unsigned char>(std::clamp(r * shade, 0.0f, 255.0f));
                p[1] = static_cast<unsigned char>(std::clamp(g * shade, 0.0f, 255.0f));
                p[2] = static_cast<unsigned char>(std::clamp(bl * shade, 0.0f, 255.0f));
                visible |= p[3];
            }
        }
        const Coloured made{load_texture_from_image(img), visible != 0};
        unload_image(img);
        return made;
    }

    std::shared_ptr<TextureObject> share(const std::string& key, const TextureObject& source,
                                         const Coloured& made_now) {
        auto texture = std::shared_ptr<Texture>(new Texture(made_now.texture), [](Texture* t) {
            unload_texture(*t);
            delete t;
        });
        auto obj = std::make_shared<SingleTexture>(source.name, std::move(texture));
        obj->x = source.x;
        obj->y = source.y;
        obj->x2 = source.x2;
        obj->y2 = source.y2;
        obj->crop_data = source.crop_data;
        obj->opaque_right = source.opaque_right;
        made()[key] = obj;
        if (made_now.visible) {
            kept().put(key, obj, static_cast<size_t>(obj->width) * obj->height * 4);
        }
        return obj;
    }

    struct Order {
        std::string name;
        std::shared_ptr<TextureObject> source;
        std::vector<Color> stops;
        Coloured result;
    };

    class Maker {
    public:
        bool submit(Order* order) {
            std::scoped_lock lock(mutex);
            if (stopped) {
                return false;
            }
            waiting.push_back(order);
            if (running) {
                return true;
            }
            if (thread.joinable()) {
                thread.join();
            }
            try {
                thread = std::thread([this] { run(); });
            } catch (const std::exception&) {
                waiting.pop_back();
                return false;
            }
            running = true;
            return true;
        }

        bool take_back(const Order* order) {
            std::unique_lock lock(mutex);
            if (std::erase(waiting, order) > 0) {
                return true;
            }
            done.wait(lock, [&] { return busy != order; });
            return false;
        }

        bool finished(const Order* order) {
            std::scoped_lock lock(mutex);
            return busy != order && !std::ranges::contains(waiting, order);
        }

        void stop() {
            {
                std::scoped_lock lock(mutex);
                stopped = true;
                waiting.clear();
            }
            if (thread.joinable()) {
                thread.join();
            }
        }

    private:
        void run() {
            std::unique_lock lock(mutex);
            while (!waiting.empty()) {
                Order* const order = waiting.front();
                waiting.pop_front();
                busy = order;
                lock.unlock();
                try { // an exception that leaves a thread ends the program
                    order->result = colour(*order->source->frame_texture(0), order->stops);
                } catch (const std::exception& e) {
                    spdlog::warn("Box picture not made ahead: {}", e.what());
                }
                lock.lock();
                busy = nullptr;
                done.notify_all();
            }
            running = false;
        }

        std::mutex mutex;
        std::condition_variable done;
        std::deque<Order*> waiting;
        const Order* busy = nullptr;
        bool running = false, stopped = false;
        std::thread thread; // the main thread's
    };

    // Leaked on purpose, as the pictures' and labels' threads: stop_preparing() ends the thread.
    Maker& maker() {
        static Maker* const instance = new Maker();
        return *instance;
    }

    std::map<std::string, std::unique_ptr<Order>>& orders() {
        static std::map<std::string, std::unique_ptr<Order>> all;
        return all;
    }

    TextureObject* source_of(const std::string& name) {
        return tex.get_texture("box/" + name);
    }

    // Not one whose source is no longer the skin's picture, and not a blank one: get() tries again.
    void deliver(const std::string& key, const Order& order) {
        if (order.result.visible && tex.has_texture("box/" + order.name) &&
            source_of(order.name) == order.source.get()) {
            share(key, *order.source, order.result);
        } else {
            unload_texture(order.result.texture);
        }
    }

    void collect() {
        std::erase_if(orders(), [](const auto& entry) {
            const auto& [key, order] = entry;
            if (!maker().finished(order.get())) {
                return false;
            }
            deliver(key, *order);
            return true;
        });
    }
} // namespace

GradientTextures::GradientTextures(std::vector<Color> stops) : stops_(std::move(stops)) {
    if (active()) {
        for (const Color& c : stops_) {
            stops_key += std::format(" {:02x}{:02x}{:02x}{:02x}", c.r, c.g, c.b, c.a);
        }
    }
}

std::string GradientTextures::key_of(const TextureObject* source, const std::string& name) const {
    return (source ? source->json_path.string() : "") + "/" + name + stops_key;
}

std::shared_ptr<TextureObject> GradientTextures::made_before(const std::string& key, const std::string& name,
                                                             const TextureObject* source) {
    const auto it = made().find(key);
    if (it == made().end()) {
        return nullptr;
    }
    if (auto shared = it->second.lock(); shared && shared->name == (source ? source->name : "")) {
        kept().get(key);
        return cache[name] = std::move(shared);
    }
    made().erase(it);
    return nullptr;
}

std::shared_ptr<TextureObject> GradientTextures::get(const std::string& name) {
    if (!active()) {
        return nullptr;
    }
    if (auto it = cache.find(name); it != cache.end()) {
        return it->second;
    }
    const TextureObject* const source = source_of(name);
    const std::string key = key_of(source, name);
    if (const auto order = orders().find(key); order != orders().end()) {
        if (!maker().take_back(order->second.get())) {
            deliver(key, *order->second);
        }
        orders().erase(order);
    }
    if (auto shared = made_before(key, name, source)) {
        return shared;
    }
    const Texture* const texture = source ? source->frame_texture(0) : nullptr;
    return cache[name] = texture ? share(key, *source, colour(*texture, stops_)) : nullptr;
}

bool GradientTextures::prepare(std::span<const char* const> names) {
    if (!active() || !platform_traits().textures_off_main_thread) {
        return true;
    }
    collect();
    bool ready = true;
    for (const char* const name : names) {
        const std::string path = std::string("box/") + name;
        if (cache.contains(name) || !tex.has_texture(path)) {
            continue;
        }
        std::shared_ptr<TextureObject> source = tex.get_texture_shared(path);
        const std::string key = key_of(source.get(), name);
        if (made_before(key, name, source.get())) {
            continue;
        }
        if (orders().contains(key)) {
            ready = false;
            continue;
        }
        if (std::ranges::contains(asked, name) || !source->frame_texture(0)) {
            continue;
        }
        asked.emplace_back(name);
        auto order = std::make_unique<Order>(name, std::move(source), stops_);
        if (maker().submit(order.get())) {
            orders()[key] = std::move(order);
            ready = false;
        }
    }
    return ready;
}

void GradientTextures::cancel_prepared() {
    std::erase_if(orders(), [](const auto& entry) { return maker().take_back(entry.second.get()); });
    collect();
}

void GradientTextures::stop_preparing() {
    maker().stop();
    for (const auto& [key, order] : orders()) {
        unload_texture(order->result.texture);
    }
    orders().clear();
}
