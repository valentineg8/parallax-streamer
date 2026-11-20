/**
 * @file src/parallax_frame_timing.cpp
 * @brief Parallax Streamer: the `capture` frame timing rule and the config value's reader.
 *
 * Author: Lorenzo Araujo
 * Created: 2026-11-19
 */
// standard includes
#include <algorithm>

// local includes
#include "logging.h"
#include "parallax_frame_timing.h"

namespace parallax_frame_timing {
  using namespace std::literals;

  std::optional<mode_e> parse_mode(std::string_view value) noexcept {
    if (value == "upstream"sv) {
      return mode_e::upstream;
    }
    if (value == "capture"sv) {
      return mode_e::capture;
    }
    return std::nullopt;
  }

  mode_e mode_from_view(const std::string_view &value) {
    if (const auto mode = parse_mode(value)) {
      return *mode;
    }
    BOOST_LOG(warning) << "config: unknown parallax_frame_timing value: "sv << value;
    return mode_e::upstream;
  }

  std::string_view to_view(mode_e mode) noexcept {
    return mode == mode_e::capture ? "capture"sv : "upstream"sv;
  }

  decision_t capture_timing_t::frame(time_point captured) noexcept {
    decision_t decision;
    decision.timestamp = captured;

    if (interval <= 0ns) {
      return decision;
    }

    if (slot) {
      const auto offset = std::chrono::duration_cast<std::chrono::nanoseconds>(captured - *slot);

      if (offset < -(interval / 2)) {
        // Nearer to the slot before, which is used
        decision.encode = false;
        decision.offset = offset;
        return decision;
      }

      if (offset < interval) {
        // The next free slot's frame, early or late
        const auto divisor = std::min(follow_divisor, frames_on_grid + 1);
        frames_on_grid = std::min(follow_divisor, frames_on_grid + 1);
        *slot += std::chrono::duration_cast<time_point::duration>(interval + offset / divisor);
        decision.offset = offset;
        return decision;
      }
    }

    // The first frame, or nothing was captured for a whole slot: the grid starts at this frame
    slot = captured + std::chrono::duration_cast<time_point::duration>(interval);
    frames_on_grid = 1;
    decision.grid_set = true;
    return decision;
  }
}  // namespace parallax_frame_timing
