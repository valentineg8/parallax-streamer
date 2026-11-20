/**
 * @file src/parallax_frame_timing.h
 * @brief Parallax Streamer: which captured frames the encode loop encodes and with what timestamp (`parallax_frame_timing`).
 *
 * Author: Lorenzo Araujo
 * Created: 2026-11-19
 *
 * Config key `parallax_frame_timing`:
 * - `upstream` (the default): the encode loop's own timing, unchanged. It keeps a grid with one slot per frame
 *   interval, replaces the timestamp of a frame within a quarter interval of its slot by the slot's time, moves
 *   the grid to a frame that is a quarter interval late or more, and drops a frame that is more than a quarter
 *   interval early.
 * - `capture`: the rule in this file. A frame is encoded with its own capture time. The grid only decides whether
 *   a frame is a second one for a slot that is already used (then it is dropped, which keeps the stream at its
 *   rate), and it follows the frames slowly instead of jumping to one late frame.
 *
 * The rule is a function of the frames' capture times alone: it reads no clock and keeps no state outside its
 * object, so the encode loop of each session has its own.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

namespace parallax_frame_timing {
  using time_point = std::chrono::steady_clock::time_point;

  /// The values of `parallax_frame_timing`.
  enum class mode_e {
    upstream,  ///< The encode loop's own timing.
    capture  ///< capture_timing_t.
  };

  /**
   * @brief Read a value of `parallax_frame_timing`.
   * @return The mode, or nothing for a value that is not one.
   */
  std::optional<mode_e> parse_mode(std::string_view value) noexcept;

  /**
   * @brief Read a value of `parallax_frame_timing` for the config: an unknown value is logged and read as `upstream`.
   */
  mode_e mode_from_view(const std::string_view &value);

  /// The config value of a mode.
  std::string_view to_view(mode_e mode) noexcept;

  /**
   * @brief What to do with one captured frame.
   */
  struct decision_t {
    bool encode = true;  ///< `false`: drop the frame (a second frame for a slot that is already used).
    bool grid_set = false;  ///< The grid was set from this frame (the first frame, or one a whole interval or more late).
    std::chrono::nanoseconds offset {0};  ///< The frame's time minus the time of the slot it was held against (0 when grid_set).
    time_point timestamp;  ///< The timestamp to encode the frame with: its own capture time.
  };

  /**
   * @brief The `capture` rule for one encode loop.
   *
   * The grid is the time of the next free slot. For a frame captured at `t`, with `offset` = `t` minus that time
   * and `interval` the stream's frame interval:
   * - `offset` under minus half an interval: the frame is nearer to a slot that is already used. Dropped; the
   *   grid stays.
   * - from there up to one interval: the frame takes the next free slot, however late it is in it. The grid moves
   *   on by one interval plus a small share of `offset` (below), so one late frame does not move it and a display
   *   that runs a little slower or faster than the nominal rate does not walk off it.
   * - one interval or more: nothing was captured for a whole slot. The grid is set again from this frame.
   *
   * The share of `offset` the grid follows by is 1 / (n + 1) for the n-th frame after the grid was set (the mean
   * of the frames so far, which centres the grid quickly when the first frame was not a typical one) and never
   * under 1 / follow_divisor. A frame at most half an interval early therefore moves the grid on by at least
   * `interval` * (1 - 1 / (2 * follow_divisor)): over time the rule lets through at most 1 / 128 (0.8 %) more
   * frames than the nominal rate, and only when the frames really come that much faster.
   */
  class capture_timing_t {
  public:
    /// The smallest share of a frame's offset that the grid follows by is 1 / follow_divisor.
    static constexpr std::int64_t follow_divisor = 64;

    /**
     * @param frame_interval The stream's frame interval. Not above zero: every frame is encoded.
     */
    explicit capture_timing_t(std::chrono::nanoseconds frame_interval) noexcept:
        interval {frame_interval} {
    }

    /**
     * @brief Decide about a captured frame. Frames are given in the order they were captured.
     * @param captured The frame's capture time.
     */
    decision_t frame(time_point captured) noexcept;

    /// The time of the next free slot (nothing before the first frame).
    std::optional<time_point> next_slot() const noexcept {
      return slot;
    }

  private:
    std::chrono::nanoseconds interval;
    std::optional<time_point> slot;
    std::int64_t frames_on_grid = 0;  // frames that took a slot since the grid was set, the one that set it included
  };
}  // namespace parallax_frame_timing
