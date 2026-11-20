/**
 * @file src/parallax_send_spread.cpp
 * @brief Parallax Streamer: the schedule of a spread frame's sends.
 *
 * Author: Lorenzo Araujo
 * Created: 2026-11-19
 */
// standard includes
#include <algorithm>
#include <cstdint>

// local includes
#include "parallax_send_spread.h"

namespace parallax_send_spread {
  using namespace std::literals;

  std::size_t block_packets(std::size_t block_bytes, std::size_t blocksize, std::size_t fec_percentage, std::size_t min_parity_packets) noexcept {
    if (!blocksize) {
      return 0;
    }

    const auto data = (block_bytes + blocksize - 1) / blocksize;
    auto parity = (data * fec_percentage + 99) / 100;
    if (parity < min_parity_packets && fec_percentage != 0) {
      parity = min_parity_packets;
    }
    return data + parity;
  }

  std::chrono::nanoseconds frame_interval(int framerate_mfps) noexcept {
    if (framerate_mfps <= 0) {
      return 0ns;
    }
    return std::chrono::nanoseconds {1s} * 1000 / framerate_mfps;
  }

  std::chrono::nanoseconds schedule_t::due(std::size_t packets_sent) const noexcept {
    if (kind != kind_e::spread || !packets) {
      return 0ns;
    }
    // A frame with more packets than planned: the rest is due with the last planned packet
    const auto sent = std::min(packets_sent, packets - 1);
    return window * (std::int64_t) sent / (std::int64_t) packets;
  }

  schedule_t plan(std::size_t packets, std::chrono::nanoseconds frame_interval, int share_percent, std::size_t pace_packets_per_ms, std::size_t pace_batch_packets) noexcept {
    schedule_t schedule;
    if (share_percent <= 0 || frame_interval <= 0ns || !packets || !pace_packets_per_ms || !pace_batch_packets) {
      return schedule;
    }

    schedule.packets = packets;
    schedule.window = frame_interval * std::min(share_percent, 100) / 100;

    if (packets <= small_frame_packets) {
      schedule.kind = kind_e::small;
      return schedule;
    }

    // The time the frame takes at the send thread's own limit
    const auto at_own_pace = std::chrono::nanoseconds {1ms} * (std::int64_t) packets / (std::int64_t) pace_packets_per_ms;
    if (at_own_pace >= schedule.window) {
      schedule.kind = kind_e::too_large;
      return schedule;
    }

    const auto steps = (std::size_t) std::max<std::int64_t>(1, schedule.window / std::chrono::nanoseconds {min_step});
    auto batch = (packets + steps - 1) / steps;
    batch = std::max(batch, min_batch_packets);
    batch = std::min(batch, pace_batch_packets);

    if (batch >= packets) {
      // One send holds it all: nothing to spread
      schedule.kind = kind_e::small;
      return schedule;
    }

    schedule.batch_packets = batch;
    schedule.kind = kind_e::spread;
    return schedule;
  }
}  // namespace parallax_send_spread
