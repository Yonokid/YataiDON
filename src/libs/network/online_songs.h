#pragma once

#include <array>
#include <atomic>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace online_songs {

    using Manifests = std::vector<std::pair<std::string, std::filesystem::path>>;

    bool is_manifest_url(const std::string& tja_path_entry);

    std::filesystem::path mirror_dir(const std::string& url);

    void sync(const Manifests& manifests, std::atomic<float>& progress);

    std::optional<std::array<std::string, 5>> chart_hashes(const std::filesystem::path& chart);

    bool fetch_song(const std::filesystem::path& chart, const std::stop_token& stop);

    struct Progress {
        std::atomic<size_t> done{0};
        std::atomic<size_t> total{0}; // 0 while there is nothing to count
    };

    std::string title(const std::filesystem::path& mirror);

    bool fetch_all(const std::string& url, const std::filesystem::path& mirror, Progress& progress,
                   const std::stop_token& stop);

    std::string install_archive(const std::string& url, const std::filesystem::path& target,
                                const std::stop_token& stop);

} // namespace online_songs
