#pragma once

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

// No lock that others need is held while a folder is read: that takes up to seconds.
class CardNames {
public:
    using Names = std::unordered_set<std::string>;

    // `read` returns nothing when the card could not say, which this passes on. Names in folded form.
    template<typename Read>
    std::optional<bool> has(const std::string& folder, const std::string& name, Read read) {
        int read_in_vain = 0;
        std::unique_lock lock(mutex);
        for (;;) {
            if (const auto found = folders.find(folder); found != folders.end()) {
                return found->second.contains(name);
            }
            if (const auto other = being_read.find(folder); other != being_read.end()) {
                const std::shared_ptr<std::mutex> reader = other->second;
                lock.unlock();
                {
                    const std::scoped_lock wait(*reader);
                }
                lock.lock();
                continue;
            }
            const auto reading = std::make_shared<std::mutex>();
            const std::scoped_lock hold(*reading);
            being_read.emplace(folder, reading);
            const unsigned before = changes;
            lock.unlock();
            std::optional<Names> names;
            try {
                names = read(folder);
            } catch (...) {
                lock.lock();
                being_read.erase(folder);
                throw;
            }
            lock.lock();
            being_read.erase(folder);
            if (!names) {
                return std::nullopt;
            }
            // Something was created or removed meanwhile: the listing may have it or not. Once more then, and after a
            // few times the card is asked about the file itself.
            if (before == changes) {
                folders.emplace(folder, std::move(*names));
            } else if (++read_in_vain >= 3) {
                return std::nullopt;
            }
        }
    }

    // `name` has been created in `folder`: call after the card has done it.
    void add(const std::string& folder, const std::string& name) {
        const std::scoped_lock lock(mutex);
        changes++;
        if (const auto found = folders.find(folder); found != folders.end()) {
            found->second.insert(name);
        }
    }

    // `name` in `folder` is gone, and with it all that was in it. Call after the card has done it.
    void remove(const std::string& folder, const std::string& name) {
        const std::string gone = folder + "/" + name;
        const std::scoped_lock lock(mutex);
        changes++;
        if (const auto found = folders.find(folder); found != folders.end()) {
            found->second.erase(name);
        }
        std::erase_if(folders,
                      [&](const auto& entry) { return entry.first == gone || entry.first.starts_with(gone + "/"); });
    }

private:
    std::mutex mutex; // never held while the card is asked
    std::unordered_map<std::string, Names> folders;
    std::unordered_map<std::string, std::shared_ptr<std::mutex>> being_read; // locked by who reads the folder
    unsigned changes = 0;
};
