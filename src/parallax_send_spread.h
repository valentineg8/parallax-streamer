/**
 * @file src/parallax_send_spread.h
 * @brief Parallax Streamer: when each send of a video frame's packets is due (`parallax_send_spread`).
 *
 * Author: Lorenzo Araujo
 * Created: 2026-11-19
 *
 * Config key `parallax_send_spread`, a whole number from 0 to 100: the share of the stream's frame interval, in
 * percent, over which a frame's packets (parity included) leave.
 * - 0: not used. The send thread paces a frame as upstream's does: sends of up to 64 KiB, held to 80 % of 1 Gbps
 *   in groups of a millisecond.
 * - above 0 (the default is 25): the packets leave in smaller sends, evenly over that share of the interval,
 *   counted from the start of the frame's send. A frame that could not leave within its share at the pace above is
 *   not spread (that pace applies to it as before), and a frame of a few packets is sent at once.
 *
 * This file only works out the schedule: packet counts and times in, due times out. It reads no clock, sends
 * nothing and keeps no state. The send thread does the waiting, with the timer it already has.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>

namespace parallax_send_spread {
  /// Two sends of a spread frame are planned at least this far apart.
  constexpr std::chrono::microseconds min_step {500};

  /// A send of a spread frame is planned with at least this many packets.
  constexpr std::size_t min_batch_packets = 8;

  /// A frame of up to this many packets is sent at once: there is no burst to spread.
  constexpr std::size_t small_frame_packets = 2 * min_batch_packets;

  /// What the schedule says about a frame.
  enum class kind_e {
    off,  ///< `parallax_send_spread` is 0: nothing is planned.
    small,  ///< A frame of a few packets, or one that a single send holds: sent at once.
    too_large,  ///< The frame cannot leave within its share at the send thread's own pace: that pace applies.
    spread  ///< The frame's sends are spread over its share of the interval.
  };

  /**
   * @brief The packets one FEC block of a frame is sent as, parity included.
   *
   * The count the send thread's FEC step arrives at: one packet per started `blocksize` of the block, parity of
   * `fec_percentage` percent of them rounded up and, when FEC is on, at least `min_parity_packets`.
   */
  std::size_t block_packets(std::size_t block_bytes, std::size_t blocksize, std::size_t fec_percentage, std::size_t min_parity_packets) noexcept;

  /**
   * @brief The frame interval of a stream.
   * @param framerate_mfps The stream's rate in 1/1000 frames per second. Not above zero: no interval.
   */
  std::chrono::nanoseconds frame_interval(int framerate_mfps) noexcept;

  /**
   * @brief One frame's schedule.
   */
  struct schedule_t {
    kind_e kind = kind_e::off;
    std::size_t packets = 0;  ///< The frame's packets, parity included.
    std::size_t batch_packets = 0;  ///< For kind_e::spread: the packets of one send (a block's last send can be smaller).
    std::chrono::nanoseconds window {0};  ///< The frame's share of the interval.

    /// The frame's sends are spread.
    bool spread() const noexcept {
      return kind == kind_e::spread;
    }

    /**
     * @brief When a send is due, counted from the start of the frame's send.
     * @param packets_sent The frame's packets sent before it.
     * @return Zero for the first send and for a frame that is not spread; always under `window`.
     */
    std::chrono::nanoseconds due(std::size_t packets_sent) const noexcept;
  };

  /**
   * @brief Plan a frame.
   * @param packets The frame's packets, parity included.
   * @param frame_interval The stream's frame interval.
   * @param share_percent `parallax_send_spread`: 0 is off, above 100 is 100.
   * @param pace_packets_per_ms The send thread's own limit, in packets per millisecond.
   * @param pace_batch_packets The largest send the send thread makes, in packets.
   *
   * A frame is spread when its packets, at the send thread's own limit, would leave in less than its share of the
   * interval: the spread is then always the slower of the two, and that limit never has to hold it back.
   */
  schedule_t plan(std::size_t packets, std::chrono::nanoseconds frame_interval, int share_percent, std::size_t pace_packets_per_ms, std::size_t pace_batch_packets) noexcept;
}  // namespace parallax_send_spread
