#pragma once

#include <mln/util/logging.hpp>

#include <cstddef>
#include <cstdlib>
#include <string>

namespace mln {

/// Viatrail debug aid for the select flash hunt: when the environment variable MLN_LOG_DRAWABLE_COUNTS is set
/// (to a layer id prefix, or "*" for every layer), a line or fill layer logs one line each time its drawable
/// count changes between frames, with the reasons tiles drew nothing. Off by default; costs one getenv per
/// layer per renderer. Logged as a warning so the platforms' default log levels show it.
struct DrawableCountLog {
    std::size_t noRenderData = 0;
    std::size_t emptyBucket = 0;

    static bool enabledFor(const std::string& layerID) {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): read once, at first use
        static const char* filter = std::getenv("MLN_LOG_DRAWABLE_COUNTS");
        if (!filter || !*filter) {
            return false;
        }
        const std::string prefix(filter);
        return prefix == "*" || layerID.starts_with(prefix);
    }

    /// Logs when `drawables` differs from `last`, then remembers it.
    void report(const std::string& layerID,
                std::size_t renderTiles,
                std::size_t drawables,
                int renderPass,
                std::size_t& last) const {
        if (drawables == last || !enabledFor(layerID)) {
            last = drawables;
            return;
        }
        Log::Warning(Event::Render,
                     "drawables " + layerID + " " + std::to_string(last) + "->" + std::to_string(drawables) +
                         " tiles=" + std::to_string(renderTiles) + " noRenderData=" + std::to_string(noRenderData) +
                         " emptyBucket=" + std::to_string(emptyBucket) + " pass=" + std::to_string(renderPass));
        last = drawables;
    }
};

} // namespace mln
