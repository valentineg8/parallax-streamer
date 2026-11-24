/**
 * @file src/parallax_stream_stats.cpp
 * @brief Parallax Streamer: the stream statistics' reader side (interval, session total, the line's text).
 *
 * Author: Lorenzo Araujo
 * Created: 2026-11-19
 */
// standard includes
#include <algorithm>
#include <cstdio>

// local includes
#include "parallax_stream_stats.h"

namespace parallax_stream_stats {
  namespace {
    std::atomic<std::uint32_t> sessions_begun {0};
    std::atomic<std::uint32_t> sessions_alive {0};
    thread_local session_stats_t *bound_session = nullptr;

    // Layout of Moonlight's SS_FRAME_FEC_STATUS (third-party/moonlight-common-c/src/Video.h), packed, big-endian:
    // frameIndex u32, highestReceivedSequenceNumber u16, nextContiguousSequenceNumber u16,
    // missingPacketsBeforeHighestReceived u16, totalDataPackets u16, totalParityPackets u16,
    // receivedDataPackets u16, receivedParityPackets u16, fecPercentage u8, multiFecBlockIndex u8,
    // multiFecBlockCount u8.
    constexpr std::size_t fec_report_size = 21;

    std::uint16_t big16(std::string_view bytes, std::size_t offset) {
      return (std::uint16_t) (((std::uint8_t) bytes[offset] << 8) | (std::uint8_t) bytes[offset + 1]);
    }

    std::uint32_t big32(std::string_view bytes, std::size_t offset) {
      return ((std::uint32_t) big16(bytes, offset) << 16) | big16(bytes, offset + 2);
    }

    std::string number(double value, int decimals) {
      char text[48];
      std::snprintf(text, sizeof(text), "%.*f", decimals, value);

      // "-0.00" reads as a value; it is zero
      std::string result {text};
      if (result.find_first_not_of("-0.") == std::string::npos && !result.empty() && result[0] == '-') {
        result.erase(0, 1);
      }
      return result;
    }

    // A value with up to three decimals and no trailing zeros: 90, 59.94, 119.88
    std::string trimmed(double value) {
      auto result = number(value, 3);
      result.erase(result.find_last_not_of('0') + 1);
      if (!result.empty() && result.back() == '.') {
        result.pop_back();
      }
      return result;
    }

    // Ticks of a clock with `frequency` ticks a second, in nanoseconds: exact up to 9.2 GHz (no 64-bit overflow)
    std::int64_t ticks_to_ns(std::int64_t ticks, std::uint64_t frequency) noexcept {
      constexpr std::int64_t ns_per_second = 1000000000;
      if (frequency == 0 || frequency > (std::uint64_t) (std::numeric_limits<std::int64_t>::max() / ns_per_second)) {
        return frequency ? (std::int64_t) ((double) ticks * 1e9 / (double) frequency) : 0;
      }
      const auto per_second = (std::int64_t) frequency;
      return ticks / per_second * ns_per_second + ticks % per_second * ns_per_second / per_second;
    }

    // min/mean/max, or "-" when nothing was counted
    std::string triple(const spread_value_t &value, double divisor, int decimals) {
      if (!value.count) {
        return "-";
      }
      return number((double) value.min / divisor, decimals) + '/' + number(value.mean() / divisor, decimals) + '/' + number((double) value.max / divisor, decimals);
    }
  }  // namespace

  void spread_value_t::merge(const spread_value_t &other) {
    if (!other.count) {
      return;
    }
    if (!count) {
      *this = other;
      return;
    }
    count += other.count;
    sum += other.sum;
    min = std::min(min, other.min);
    max = std::max(max, other.max);
  }

  spread_value_t spread_t::take(seen_t &seen) noexcept {
    const auto count_now = count.load(std::memory_order_relaxed);
    const auto sum_now = sum.load(std::memory_order_relaxed);
    const auto low = min.exchange(std::numeric_limits<std::int64_t>::max(), std::memory_order_relaxed);
    const auto high = max.exchange(std::numeric_limits<std::int64_t>::min(), std::memory_order_relaxed);

    spread_value_t value;
    value.count = count_now - seen.count;
    value.sum = sum_now - seen.sum;
    seen = {count_now, sum_now};

    if (!value.count) {
      return {};
    }

    if (low > high) {
      // Another reader took the extremes: the mean is what is left to say
      value.min = value.max = value.sum / (std::int64_t) value.count;
    } else {
      value.min = low;
      value.max = high;
    }
    return value;
  }

  void report_t::merge(const report_t &other) {
    shared_by = std::max(shared_by, other.shared_by);
    for (std::size_t i = 0; i < capture.size(); ++i) {
      capture[i] += other.capture[i];
    }
    for (std::size_t i = 0; i < capture_spread.size(); ++i) {
      capture_spread[i].merge(other.capture_spread[i]);
    }
    for (std::size_t i = 0; i < count.size(); ++i) {
      count[i] += other.count[i];
    }
    for (std::size_t i = 0; i < spread.size(); ++i) {
      spread[i].merge(other.spread[i]);
    }
  }

  std::string format(const report_t &report, bool session_total) {
    const auto megabits = [&](std::uint64_t bytes) {
      return report.seconds > 0 ? (double) bytes * 8 / 1e6 / report.seconds : 0.0;
    };
    const auto per_second = [&](std::uint64_t n) {
      return report.seconds > 0 ? (double) n / report.seconds : 0.0;
    };

    std::string line;
    line.reserve(1024);
    line += session_total ? "Stream statistics, session total:" : "Stream statistics:";

    const auto put = [&](std::string_view key, const std::string &value) {
      line += ' ';
      line += key;
      line += '=';
      line += value;
    };
    const auto put_count = [&](std::string_view key, std::uint64_t value) {
      put(key, std::to_string(value));
    };

    put_count("session", report.session);
    put("secs", number(report.seconds, 1));
    put("mode", std::to_string(report.width) + 'x' + std::to_string(report.height) + '@' + trimmed(report.framerate_mfps / 1000.0));
    put("target_mbps", number(report.bitrate_kbps / 1000.0, 1));
    put("timing", report.capture_timing ? "capture" : "upstream");
    put_count("spread_pct", (std::uint64_t) std::max(report.send_spread_percent, 0));

    const auto capture_frames = report.capture[cap_paced] + report.capture[cap_groups];
    line += " | capture:";
    put_count("frames", capture_frames);
    put("fps", number(per_second(capture_frames), 1));
    put_count("paced", report.capture[cap_paced]);
    put_count("groups", report.capture[cap_groups]);
    put_count("late", report.capture[cap_late]);
    put("late_ms", triple(report.capture_spread[cap_late_ns], 1e6, 2));
    put_count("skipped", report.capture[cap_skipped]);
    put_count("paused", report.capture[cap_paused]);
    put_count("behind", report.capture[cap_behind]);
    put_count("idle", report.capture[cap_idle_timeouts]);
    put("overshoot_ms", triple(report.capture_spread[cap_overshoot_ns], 1e6, 2));
    put_count("shared_by", report.shared_by);

    line += " | encode:";
    put_count("frames", report.count[enc_new] + report.count[enc_repeat] + report.count[enc_on_request]);
    put_count("new", report.count[enc_new]);
    put_count("repeat", report.count[enc_repeat]);
    put_count("on_request", report.count[enc_on_request]);
    put_count("early_drop", report.count[enc_dropped_early]);
    put_count("snapped", report.count[enc_snapped]);
    put("snap_ms", triple(report.spread[spr_snap_ns], 1e6, 2));
    put_count("resets", report.count[enc_resets]);
    put_count("starts", report.count[enc_starts]);
    put_count("slot_drop", report.count[enc_slot_drops]);
    put_count("regrid", report.count[enc_regrids]);
    put("offset_ms", triple(report.spread[spr_offset_ns], 1e6, 2));

    line += " | send:";
    put_count("frames", report.count[snd_frames]);
    put("fps", number(per_second(report.count[snd_frames]), 1));
    put("video_mbps", number(megabits(report.count[snd_video_bytes]), 1));
    put("wire_mbps", number(megabits(report.count[snd_wire_bytes]), 1));
    put("frame_kb", triple(report.spread[spr_frame_bytes], 1e3, 1));
    put_count("packets", report.count[snd_packets]);
    put_count("idr", report.spread[spr_idr_bytes].count);
    put("idr_kb", triple(report.spread[spr_idr_bytes], 1e3, 1));
    put_count("rfi", report.count[snd_rfi]);
    put_count("fec_skipped", report.count[snd_fec_skipped]);
    put("send_ms", triple(report.spread[spr_send_ns], 1e6, 2));
    put("gap_ms", triple(report.spread[spr_gap_ns], 1e6, 2));
    put("host_ms", triple(report.spread[spr_host_tenth_ms], 10, 1));
    put_count("spread", report.count[snd_spread]);
    put_count("spread_cut", report.count[snd_spread_cut]);
    put_count("spread_fallback", report.count[snd_spread_fallback]);

    line += " | split:";
    put_count("stamped", report.spread[spr_stage_capture_ns].count);
    put_count("unstamped", report.count[spl_unstamped]);
    put("capture_ms", triple(report.spread[spr_stage_capture_ns], 1e6, 2));
    put("slot_ms", triple(report.spread[spr_stage_slot_ns], 1e6, 2));
    put("encode_ms", triple(report.spread[spr_stage_encode_ns], 1e6, 2));
    put("queue_ms", triple(report.spread[spr_stage_queue_ns], 1e6, 2));
    put_count("slow", report.count[spl_slow]);
    put_count("slow_capture", report.count[spl_slow_capture]);
    put_count("slow_slot", report.count[spl_slow_slot]);
    put_count("slow_encode", report.count[spl_slow_encode]);
    put_count("slow_queue", report.count[spl_slow_queue]);

    line += " | encode_split:";
    put_count("timed", report.spread[spr_part_convert_ns].count);
    put_count("untimed", report.count[spl_untimed]);
    put("convert_ms", triple(report.spread[spr_part_convert_ns], 1e6, 2));
    put("submit_ms", triple(report.spread[spr_part_submit_ns], 1e6, 2));
    put("wait_ms", triple(report.spread[spr_part_wait_ns], 1e6, 2));
    put("lock_ms", triple(report.spread[spr_part_lock_ns], 1e6, 2));
    put("other_ms", triple(report.spread[spr_part_other_ns], 1e6, 2));
    put_count("slow_convert", report.count[spl_slow_convert]);
    put_count("slow_submit", report.count[spl_slow_submit]);
    put_count("slow_wait", report.count[spl_slow_wait]);
    put_count("slow_lock", report.count[spl_slow_lock]);
    put_count("slow_other", report.count[spl_slow_other]);
    put("slow_next_ms", triple(report.spread[spr_slow_next_ns], 1e6, 2));
    put_count("gpu_read", report.spread[spr_gpu_draw_ns].count);
    put_count("gpu_unread", report.count[gpu_unread]);
    put("gpu_delay_ms", triple(report.spread[spr_gpu_delay_ns], 1e6, 2));
    put("gpu_draw_ms", triple(report.spread[spr_gpu_draw_ns], 1e6, 2));

    line += " | client:";
    put_count("idr_requests", report.count[cli_idr_requests]);
    put_count("rfi_requests", report.count[cli_rfi_requests]);
    put_count("rfi_fallbacks", report.count[enc_rfi_fallbacks]);
    put_count("fec_reports", report.count[cli_fec_reports]);
    put_count("unrecoverable", report.count[cli_fec_unrecoverable]);
    put_count("lost_packets", report.count[cli_lost_packets]);
    put("worst_loss_pct", report.spread[spr_block_loss_permille].count ? number((double) report.spread[spr_block_loss_permille].max / 10, 1) : "-");
    put_count("loss_stats", report.count[cli_loss_stats]);
    put_count("loss_stats_lost", report.count[cli_loss_stats_lost]);

    return line;
  }

  std::uint32_t fec_report_t::lost_packets() const {
    const std::uint32_t total = (std::uint32_t) data_packets + parity_packets;
    const std::uint32_t received = (std::uint32_t) received_data_packets + received_parity_packets;
    if (unrecoverable()) {
      return total > received ? total - received : 0;
    }
    return std::min<std::uint32_t>(missing_before_highest, total);
  }

  std::uint32_t fec_report_t::loss_permille() const {
    const std::uint32_t total = (std::uint32_t) data_packets + parity_packets;
    return total ? lost_packets() * 1000 / total : 0;
  }

  std::optional<fec_report_t> parse_fec_report(std::string_view payload) noexcept {
    if (payload.size() < fec_report_size) {
      return std::nullopt;
    }

    fec_report_t report;
    report.frame_index = big32(payload, 0);
    report.missing_before_highest = big16(payload, 8);
    report.data_packets = big16(payload, 10);
    report.parity_packets = big16(payload, 12);
    report.received_data_packets = big16(payload, 14);
    report.received_parity_packets = big16(payload, 16);
    return report;
  }

  std::optional<std::array<std::int64_t, part_n>> encode_parts(const frame_stamps_t &stamps) noexcept {
    if (stamps.taken == time_point {} || stamps.queued == time_point {}) {
      return std::nullopt;
    }

    // Every point stamped, each at or after the one before, from the take to the queue
    auto previous = stamps.taken;
    for (const auto &point : stamps.encode) {
      if (point == time_point {} || point < previous) {
        return std::nullopt;
      }
      previous = point;
    }
    if (stamps.queued < previous) {
      return std::nullopt;
    }

    const auto ns = [](time_point from, time_point to) {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count();
    };
    const auto &point = stamps.encode;
    return std::array<std::int64_t, part_n> {
      ns(point[point_convert_start], point[point_convert_end]),
      ns(point[point_submit_start], point[point_submit_end]),
      ns(point[point_submit_end], point[point_wait_end]),
      ns(point[point_wait_end], point[point_encoded]),
      ns(stamps.taken, point[point_convert_start]) + ns(point[point_convert_end], point[point_submit_start]) + ns(point[point_encoded], stamps.queued),
    };
  }

  std::optional<std::int64_t> gpu_start_delay_t::delay_ns(time_point submitted, std::uint64_t start_ticks, std::uint64_t frequency) noexcept {
    if (!frequency) {
      restart();
      return std::nullopt;
    }

    const auto begin_at = [&]() {
      restart();
      reference = reference_t {submitted, start_ticks, frequency};
      window_start = submitted;
      window_min = 0;
    };

    if (!reference || reference->frequency != frequency) {
      // The first frame is the reference: its difference is 0, and so is its delay
      begin_at();
      return 0;
    }

    // The GPU's start since the reference's, minus the submission since the reference's
    const auto gpu_ns = ticks_to_ns((std::int64_t) (start_ticks - reference->ticks), frequency);
    const auto difference = gpu_ns - std::chrono::duration_cast<std::chrono::nanoseconds>(submitted - reference->cpu).count();

    if (submitted - window_start >= window) {
      previous_start = window_start;
      previous_min = window_min;
      window_start = submitted;
      window_min = difference;
    } else {
      window_min = std::min(window_min, difference);
    }

    auto smallest = window_min;
    if (previous_start && submitted - *previous_start < keep) {
      smallest = std::min(smallest, previous_min);
    }

    const auto delay = difference - smallest;
    if (delay >= std::chrono::duration_cast<std::chrono::nanoseconds>(jump).count()) {
      begin_at();
      return std::nullopt;
    }
    return delay;
  }

  session_stats_t::~session_stats_t() {
    if (registered) {
      sessions_alive.fetch_sub(1, std::memory_order_relaxed);
    }
  }

  void session_stats_t::begin(bool enabled, int width, int height, int framerate_mfps, int bitrate_kbps, bool capture_timing, int send_spread_percent) noexcept {
    lines.store(enabled, std::memory_order_relaxed);
    totals.session = sessions_begun.fetch_add(1, std::memory_order_relaxed) + 1;
    totals.width = width;
    totals.height = height;
    totals.framerate_mfps = framerate_mfps;
    totals.bitrate_kbps = bitrate_kbps;
    totals.capture_timing = capture_timing;
    totals.send_spread_percent = send_spread_percent;

    bool alone = false;
    if (!registered) {
      registered = true;
      alone = sessions_alive.fetch_add(1, std::memory_order_relaxed) == 0;
    }

    // The capture counters are the process's: this session's numbers start from what they hold now
    for (std::size_t i = 0; i < seen_capture.size(); ++i) {
      seen_capture[i] = capture_counters.count[i].get();
    }
    for (std::size_t i = 0; i < seen_capture_spread.size(); ++i) {
      if (alone) {
        // Also drop the extremes an earlier session left behind
        capture_counters.spread[i].take(seen_capture_spread[i]);
      } else {
        seen_capture_spread[i] = capture_counters.spread[i].peek();
      }
    }
  }

  void session_stats_t::host_frame_time(std::uint16_t tenths_of_ms, const frame_stamps_t &stamps, time_point taken_by_send) noexcept {
    spread[spr_host_tenth_ms].add(tenths_of_ms);

    if (!stamps.complete() || taken_by_send == time_point {}) {
      count[spl_unstamped].add();
      return;
    }

    const std::array<std::int64_t, stage_n> stage_ns {
      to_ns(stamps.captured) - to_ns(stamps.present),
      to_ns(stamps.taken) - to_ns(stamps.captured),
      to_ns(stamps.queued) - to_ns(stamps.taken),
      to_ns(taken_by_send) - to_ns(stamps.queued),
    };

    // The largest stage; on a tie the earlier one
    std::size_t largest = 0;
    for (std::size_t stage = 0; stage < stage_n; ++stage) {
      spread[spr_stage_capture_ns + stage].add(stage_ns[stage]);
      if (stage_ns[stage] > stage_ns[largest]) {
        largest = stage;
      }
    }

    const bool slow = tenths_of_ms >= slow_frame_tenths_of_ms;
    if (slow) {
      count[spl_slow].add();
      count[spl_slow_capture + largest].add();
    }

    // The encode stage's parts; a slow frame held most in the encode stage counts for its largest part (on a tie
    // the earlier one)
    if (const auto parts = encode_parts(stamps)) {
      std::size_t largest_part = 0;
      for (std::size_t part = 0; part < part_n; ++part) {
        spread[spr_part_convert_ns + part].add((*parts)[part]);
        if ((*parts)[part] > (*parts)[largest_part]) {
          largest_part = part;
        }
      }
      if (slow && largest == stage_encode) {
        count[spl_slow_convert + largest_part].add();
      }
    } else {
      count[spl_untimed].add();
    }

    // The display after a slow frame: how long after its present the next split frame was presented
    if (slow_present) {
      spread[spr_slow_next_ns].add(to_ns(stamps.present) - to_ns(*slow_present));
      slow_present.reset();
    }
    if (slow) {
      slow_present = stamps.present;
    }
  }

  void session_stats_t::gpu_convert(time_point submitted, std::uint64_t start_ticks, std::uint64_t end_ticks, std::uint64_t frequency) noexcept {
    if (end_ticks < start_ticks) {
      gpu_convert_unread(true);
      return;
    }

    const auto delay = gpu_start.delay_ns(submitted, start_ticks, frequency);
    if (!delay) {
      count[gpu_unread].add();
      return;
    }
    spread[spr_gpu_delay_ns].add(*delay);
    spread[spr_gpu_draw_ns].add(ticks_to_ns((std::int64_t) (end_ticks - start_ticks), frequency));
  }

  void session_stats_t::client_fec_report(std::string_view payload) noexcept {
    if (const auto report = parse_fec_report(payload)) {
      count[cli_fec_reports].add();
      if (report->unrecoverable()) {
        count[cli_fec_unrecoverable].add();
      }
      count[cli_lost_packets].add(report->lost_packets());
      spread[spr_block_loss_permille].add(report->loss_permille());
    }
  }

  bool session_stats_t::start_clock() noexcept {
    if (clock_started) {
      return true;
    }

    const auto first = first_send_ns.load(std::memory_order_relaxed);
    if (first == 0) {
      return false;
    }

    clock_started = true;
    session_start = interval_start = from_ns(first);
    return true;
  }

  report_t session_stats_t::take(time_point now) {
    report_t report;
    report.session = totals.session;
    report.width = totals.width;
    report.height = totals.height;
    report.framerate_mfps = totals.framerate_mfps;
    report.bitrate_kbps = totals.bitrate_kbps;
    report.capture_timing = totals.capture_timing;
    report.send_spread_percent = totals.send_spread_percent;
    report.shared_by = sessions_alive.load(std::memory_order_relaxed);

    if (now > interval_start) {
      report.seconds = std::chrono::duration<double>(now - interval_start).count();
      interval_start = now;
    }

    for (std::size_t i = 0; i < seen_capture.size(); ++i) {
      const auto value = capture_counters.count[i].get();
      report.capture[i] = value - seen_capture[i];
      seen_capture[i] = value;
    }
    for (std::size_t i = 0; i < seen_capture_spread.size(); ++i) {
      report.capture_spread[i] = capture_counters.spread[i].take(seen_capture_spread[i]);
    }
    for (std::size_t i = 0; i < seen_count.size(); ++i) {
      const auto value = count[i].get();
      report.count[i] = value - seen_count[i];
      seen_count[i] = value;
    }
    for (std::size_t i = 0; i < seen_spread.size(); ++i) {
      report.spread[i] = spread[i].take(seen_spread[i]);
    }

    totals.merge(report);
    return report;
  }

  std::optional<report_t> session_stats_t::due(time_point now) {
    // The usual case, once per pass of the control thread: nothing to do, and no lock
    if (!lines.load(std::memory_order_relaxed) || to_ns(now) < next_due_ns.load(std::memory_order_relaxed)) {
      return std::nullopt;
    }

    std::lock_guard lock {reader_mutex};
    if (!lines.load(std::memory_order_relaxed) || !start_clock()) {
      return std::nullopt;
    }

    std::optional<report_t> report;
    if (now - interval_start >= interval) {
      report = take(now);
    }
    next_due_ns.store(to_ns(interval_start + interval), std::memory_order_relaxed);
    return report;
  }

  report_t session_stats_t::total() {
    std::lock_guard lock {reader_mutex};
    if (start_clock()) {
      // Up to the last frame sent, so that the session's teardown does not lower the rates
      const auto end = std::max(from_ns(last_send_end_ns.load(std::memory_order_relaxed)), interval_start);
      take(end);
      totals.seconds = std::chrono::duration<double>(end - session_start).count();
    } else {
      // No frame was sent: the counts, over no time
      take(interval_start);
      totals.seconds = 0;
    }
    return totals;
  }

  void session_stats_t::log_if_due(time_point now) {
    if (const auto report = due(now)) {
      BOOST_LOG(info) << format(*report, false);
    }
  }

  void session_stats_t::log_total() {
    if (!lines.exchange(false, std::memory_order_relaxed)) {
      return;
    }
    BOOST_LOG(info) << format(total(), true);
  }

  void bind_thread(session_stats_t *stats) noexcept {
    bound_session = stats;
  }

  session_stats_t &thread_session() noexcept {
    static session_stats_t spare;
    return bound_session ? *bound_session : spare;
  }
}  // namespace parallax_stream_stats
