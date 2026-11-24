/**
 * @file src/parallax_stream_stats.h
 * @brief Parallax Streamer: counts what capture, the encode loop and the send path did, for one log line per session.
 *
 * Author: Lorenzo Araujo
 * Created: 2026-11-19
 *
 * Every streaming session gets one `Stream statistics:` line in the log every 20 seconds (info level) and one
 * `Stream statistics, session total:` line when it ends. The pipeline threads only add to atomic counters (no
 * lock, no allocation, no log call per frame); the control thread reads them at the interval and writes the line
 * (under a lock of its own, which no pipeline thread takes). Nothing here changes what is captured, encoded or
 * sent. Config key: `parallax_stream_stats` (`disabled` = no lines; the counters still count).
 *
 * The encode loop has two timing rules (`parallax_frame_timing`), and each has its own counts: `early_drop`,
 * `snapped`, `snap_ms` and `resets` are upstream's rule, `slot_drop`, `regrid` and `offset_ms` the capture rule's.
 * A line says which one ran (`timing=`); the other one's counts stay at zero.
 *
 * The send path's counts `spread`, `spread_cut` and `spread_fallback` belong to `parallax_send_spread`; a line
 * says the share it ran with (`spread_pct=`), and at 0 the three stay at zero.
 *
 * The capture thread is shared by the sessions of a process, so the capture counters are the process's: with more
 * than one session, each session's line carries the same capture numbers (`shared_by` says how many sessions).
 *
 * The host's frame time (`host_ms`) is split into the four stages a frame passes on its way to the send thread
 * (`split:`): capture, the one-image slot to the encode loop, convert and encode, the send queue. Each stage's end
 * is stamped once per frame where it happens: capture stamps the image, the encode loop copies the stamps into the
 * frame's packet, and the send thread reads them with the time it took the packet. With the lines off no stamp is
 * taken (no clock read), and the frames count as `unstamped`.
 *
 * The encode stage is split once more (`encode_split:`): the convert's CPU side, NVENC's `nvEncEncodePicture`, the
 * wait for NVENC's completion event, the lock and copy of the bitstream, and the rest, from six more stamps the
 * encode thread takes for a frame from a new image. Beside them, when the GPU ran the convert's draws (D3D11
 * timestamp queries read back a frame or more later, never waited on), and for each slow frame how long after its
 * present the display presented the next frame.
 */
#pragma once

// standard includes
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

// local includes
#include "logging.h"

namespace parallax_stream_stats {
  using time_point = std::chrono::steady_clock::time_point;

  /// How often a session's line is written.
  constexpr std::chrono::seconds interval {20};

  /// A host frame time from which on a frame is slow (`slow=` in the line), in 1/10 ms: 20 ms.
  constexpr std::uint16_t slow_frame_tenths_of_ms = 200;

  /// The stages of the host's frame time, in the order a frame passes them.
  enum stage_e : std::size_t {
    stage_capture,  ///< The frame's own time (the display's present) to capture handing the image on.
    stage_slot,  ///< Handed on to the encode loop taking the image (the one-image slot).
    stage_encode,  ///< Taken to the encoded frame put on the send queue (convert and encode).
    stage_queue,  ///< On the send queue to the send thread taking it.
    stage_n
  };

  /// Points inside the encode stage, in the order a frame from a new image passes them (NVENC's encoder).
  enum encode_point_e : std::size_t {
    point_convert_start,  ///< Before `convert` (the image's keyed mutex, then the draws' submission).
    point_convert_end,  ///< `convert` returned.
    point_submit_start,  ///< Before `nvEncEncodePicture`.
    point_submit_end,  ///< `nvEncEncodePicture` returned.
    point_wait_end,  ///< The wait for NVENC's completion event ended.
    point_encoded,  ///< `encode_frame` returned: the bitstream locked, copied out and unlocked.
    point_n
  };

  /// The parts of the encode stage, from those points; together they are the encode stage.
  enum encode_part_e : std::size_t {
    part_convert,  ///< The convert's CPU side: the keyed mutex and the draws' submission.
    part_submit,  ///< `nvEncEncodePicture`.
    part_wait,  ///< The wait for NVENC's completion event (up to 100 ms).
    part_lock,  ///< `nvEncLockBitstream`, the copy out, `nvEncUnlockBitstream`.
    part_other,  ///< The rest: before the convert, between the convert and `nvEncEncodePicture`, after `encode_frame`.
    part_n
  };

  /**
   * @brief When one frame passed each point on its way to the send thread. A zero time point is a stamp not taken.
   */
  struct frame_stamps_t {
    time_point present;  ///< The frame's own time from capture (the display's present), before the encode loop's timing.
    time_point captured;  ///< Capture handed the image on to the encode loops.
    time_point taken;  ///< The encode loop took the image.
    time_point queued;  ///< The encoded frame was put on the send queue.
    std::array<time_point, point_n> encode {};  ///< Inside the encode stage, in the order of encode_point_e.

    /// Every stamp of the four stages was taken.
    bool complete() const noexcept {
      return present != time_point {} && captured != time_point {} && taken != time_point {} && queued != time_point {};
    }
  };

  /**
   * @brief The encode stage's parts of a frame, in nanoseconds and in the order of encode_part_e.
   * @return Nothing when a point inside the stage was not stamped or the points are out of order.
   */
  std::optional<std::array<std::int64_t, part_n>> encode_parts(const frame_stamps_t &stamps) noexcept;

  /**
   * @brief A count that a pipeline thread adds to. Never reset: a reader remembers the value it saw last.
   */
  class alignas(64) counter_t {
  public:
    void add(std::uint64_t n = 1) noexcept {
      value.fetch_add(n, std::memory_order_relaxed);
    }

    std::uint64_t get() const noexcept {
      return value.load(std::memory_order_relaxed);
    }

  private:
    std::atomic<std::uint64_t> value {0};
  };

  /**
   * @brief What a spread_t collected over a span of time.
   */
  struct spread_value_t {
    std::uint64_t count = 0;
    std::int64_t sum = 0;
    std::int64_t min = 0;  ///< Only meaningful when count is not 0.
    std::int64_t max = 0;  ///< Only meaningful when count is not 0.

    double mean() const {
      return count ? (double) sum / (double) count : 0.0;
    }

    void merge(const spread_value_t &other);
  };

  /**
   * @brief Minimum, mean and maximum of a value that a pipeline thread adds.
   *
   * Count and sum are never reset (a reader remembers what it saw last, so any number of readers get exact
   * counts and means). Minimum and maximum are reset by the reader that takes them, so they are exact for one
   * reader. A value added while a reader takes the spread may be counted in one interval and show in the
   * extremes of the next.
   */
  class alignas(64) spread_t {
  public:
    /// A reader's memory of the count and the sum at its last take().
    struct seen_t {
      std::uint64_t count = 0;
      std::int64_t sum = 0;
    };

    void add(std::int64_t value) noexcept {
      count.fetch_add(1, std::memory_order_relaxed);
      sum.fetch_add(value, std::memory_order_relaxed);

      auto low = min.load(std::memory_order_relaxed);
      while (value < low && !min.compare_exchange_weak(low, value, std::memory_order_relaxed)) {}

      auto high = max.load(std::memory_order_relaxed);
      while (value > high && !max.compare_exchange_weak(high, value, std::memory_order_relaxed)) {}
    }

    /**
     * @brief The values added since this reader's last take(); resets minimum and maximum.
     */
    spread_value_t take(seen_t &seen) noexcept;

    /// The count and the sum as they are now, for a reader that starts while another one reads.
    seen_t peek() const noexcept {
      return {count.load(std::memory_order_relaxed), sum.load(std::memory_order_relaxed)};
    }

  private:
    std::atomic<std::uint64_t> count {0};
    std::atomic<std::int64_t> sum {0};
    std::atomic<std::int64_t> min {std::numeric_limits<std::int64_t>::max()};
    std::atomic<std::int64_t> max {std::numeric_limits<std::int64_t>::min()};
  };

  /// Capture counts (the process's capture thread).
  enum capture_count_e : std::size_t {
    cap_paced,  ///< Frames a pacing group's own grab took: there by their due time (the grab waits for them up to 2 ms before it).
    cap_groups,  ///< Pacing groups started (each start is one more frame).
    cap_late,  ///< Groups started by a frame less than half a frame interval after a due time without a frame.
    cap_skipped,  ///< Groups started about one frame interval after such a due time (one slot had no frame).
    cap_paused,  ///< Groups started later than that (nothing changed on the screen, or capture stalled).
    cap_behind,  ///< Groups ended because the capture loop itself was past the due time.
    cap_idle_timeouts,  ///< Waits for a first frame that ended without one.
    cap_count_n
  };

  /// Capture spreads, in nanoseconds.
  enum capture_spread_e : std::size_t {
    cap_late_ns,  ///< For cap_late: the frame's time minus the due time that had no frame.
    cap_overshoot_ns,  ///< When the sleep before a paced grab ended, minus the grab's due time (the sleep aims 2 ms before it, so about -2 ms).
    cap_spread_n
  };

  /// A session's counts.
  enum count_e : std::size_t {
    // encode loop
    enc_starts,  ///< Encoders started (the session's first, and one after every capture restart).
    enc_new,  ///< Frames encoded from a new image.
    enc_repeat,  ///< Frames encoded again because no image came within the minimum-rate wait.
    enc_on_request,  ///< Frames encoded at once from the last image because a keyframe was requested.
    enc_dropped_early,  ///< Images dropped because they came more than a quarter frame early.
    enc_snapped,  ///< Timestamps replaced by the expected (grid) time.
    enc_resets,  ///< Timestamps that restarted the grid (a quarter frame late or more; each encoder start has one).
    enc_rfi_fallbacks,  ///< Invalidation requests answered with a keyframe.
    enc_slot_drops,  ///< Capture timing: images dropped as a second frame for a slot that was already used.
    enc_regrids,  ///< Capture timing: frames the grid was set from (the first, and each one a whole interval or more late).
    // send
    snd_frames,  ///< Frames sent.
    snd_rfi,  ///< Frames sent as the answer to an invalidation request (frame type 5).
    snd_packets,  ///< Packets sent, parity included.
    snd_video_bytes,  ///< Encoded bytes sent.
    snd_wire_bytes,  ///< Bytes sent as packet payload (headers, padding and parity included; no UDP/IP headers).
    snd_fec_skipped,  ///< Frames sent without parity because they needed more than 4 FEC blocks.
    snd_spread,  ///< Send spread: frames whose sends were spread over their share of the interval, to the end.
    snd_spread_cut,  ///< Send spread: frames whose spread ended early because the next frame was already waiting.
    snd_spread_fallback,  ///< Send spread: frames too large for their share, sent at the send thread's own pace.
    // control stream, from the client
    cli_idr_requests,  ///< Keyframe requests.
    cli_rfi_requests,  ///< Reference frame invalidation requests.
    cli_loss_stats,  ///< Loss statistics messages (0x0201).
    cli_loss_stats_lost,  ///< The loss counts those messages carried.
    cli_fec_reports,  ///< FEC blocks the client reported as recovered with parity or lost.
    cli_fec_unrecoverable,  ///< Of those: lost (fewer packets received than data packets).
    cli_lost_packets,  ///< Packets missing in the reported blocks.
    // the host's frame time, split (frames with a host time)
    spl_unstamped,  ///< Frames whose stages could not be split: a stamp was not taken.
    spl_slow,  ///< Split frames whose host time was slow_frame_tenths_of_ms or more.
    spl_slow_capture,  ///< Of those: the capture stage was the largest (then, in the order of stage_e, the others).
    spl_slow_slot,
    spl_slow_encode,
    spl_slow_queue,
    // the encode stage, split (split frames)
    spl_untimed,  ///< Split frames whose encode stage could not be split: a point inside it was not stamped.
    spl_slow_convert,  ///< Slow frames held most in the encode stage: its part that was the largest (in the order of encode_part_e).
    spl_slow_submit,
    spl_slow_wait,
    spl_slow_lock,
    spl_slow_other,
    gpu_unread,  ///< Frames whose convert draws were not timed on the GPU: no free query, a disjoint interval, an error.
    count_n
  };

  /// A session's spreads.
  enum spread_e : std::size_t {
    spr_snap_ns,  ///< For enc_snapped: the image's time minus the grid time it was replaced by.
    spr_offset_ns,  ///< Capture timing: a kept image's time minus the time of the slot it took.
    spr_frame_bytes,  ///< Encoded size of each frame sent.
    spr_idr_bytes,  ///< Encoded size of each keyframe sent (its count is the keyframes sent).
    spr_send_ns,  ///< From the send thread taking a frame to its last packet handed to the socket.
    spr_gap_ns,  ///< Between one frame's send start and the next one's.
    spr_host_tenth_ms,  ///< The host's frame time put in the frame header, in 1/10 ms (frames with a timestamp).
    spr_block_loss_permille,  ///< For cli_fec_reports: the block's missing packets per thousand sent.
    spr_stage_capture_ns,  ///< Split frames: each stage's time, in the order of stage_e.
    spr_stage_slot_ns,
    spr_stage_encode_ns,
    spr_stage_queue_ns,
    spr_part_convert_ns,  ///< Split frames: each part of the encode stage, in the order of encode_part_e.
    spr_part_submit_ns,
    spr_part_wait_ns,
    spr_part_lock_ns,
    spr_part_other_ns,
    spr_slow_next_ns,  ///< Slow frames: the next split frame's present minus the slow frame's.
    spr_gpu_delay_ns,  ///< When the GPU began a frame's convert draws, later than the quickest frame of the last seconds.
    spr_gpu_draw_ns,  ///< How long the GPU took for a frame's convert draws.
    spread_n
  };

  static_assert(spl_slow_queue - spl_slow_capture == stage_queue, "one slow count per stage, in the order of stage_e");
  static_assert(spr_stage_queue_ns - spr_stage_capture_ns == stage_queue, "one spread per stage, in the order of stage_e");
  static_assert(spl_slow_other - spl_slow_convert == part_other, "one slow count per part, in the order of encode_part_e");
  static_assert(spr_part_other_ns - spr_part_convert_ns == part_other, "one spread per part, in the order of encode_part_e");

  /**
   * @brief The numbers of one line: an interval, or a whole session.
   */
  struct report_t {
    std::uint32_t session = 0;  ///< The session's number in this process, from 1.
    double seconds = 0;
    int width = 0;
    int height = 0;
    int framerate_mfps = 0;  ///< The stream's rate in 1/1000 frames per second.
    int bitrate_kbps = 0;  ///< The encoder's bitrate.
    bool capture_timing = false;  ///< The encode loop runs the capture timing rule (`parallax_frame_timing = capture`).
    int send_spread_percent = 0;  ///< `parallax_send_spread` when the session began.
    std::uint32_t shared_by = 0;  ///< Sessions of this process alive when the report was taken.

    std::array<std::uint64_t, cap_count_n> capture {};
    std::array<spread_value_t, cap_spread_n> capture_spread {};
    std::array<std::uint64_t, count_n> count {};
    std::array<spread_value_t, spread_n> spread {};

    /// Add an interval to a session's total (`seconds` is left alone).
    void merge(const report_t &other);
  };

  /**
   * @brief The line for a report, without addresses or names.
   * @param report The numbers.
   * @param session_total `true` for the line written when the session ends.
   */
  std::string format(const report_t &report, bool session_total);

  /// The process's capture counters.
  struct capture_counters_t {
    std::array<counter_t, cap_count_n> count;
    std::array<spread_t, cap_spread_n> spread;
  };

  inline capture_counters_t capture_counters;

  /**
   * @brief Follows the frame pacing groups of one run of the capture loop.
   */
  class capture_pacing_t {
  public:
    /**
     * @param numerator Capture rate, frames.
     * @param denominator Capture rate, seconds.
     */
    capture_pacing_t(std::uint32_t numerator, std::uint32_t denominator) noexcept:
        frame_interval {numerator ? std::chrono::nanoseconds {std::chrono::seconds {1}} * denominator / numerator : std::chrono::nanoseconds {0}} {
    }

    /// The frame of a pacing group was there by its due time (the group's own grab took it).
    void paced_frame() noexcept {
      capture_counters.count[cap_paced].add();
    }

    /**
     * @brief A pacing group ended.
     * @param due The due time that passed without a frame.
     * @param behind `true` when the capture loop was already past it; `false` when the grab found no frame.
     */
    void group_ended(time_point due, bool behind) noexcept {
      missed_due = due;
      ended_behind = behind;
      if (behind) {
        capture_counters.count[cap_behind].add();
      }
    }

    /**
     * @brief A pacing group started.
     * @param first_frame The time of its first frame.
     */
    void group_started(time_point first_frame) noexcept {
      capture_counters.count[cap_groups].add();
      if (missed_due && !ended_behind) {
        const auto late_by = std::chrono::duration_cast<std::chrono::nanoseconds>(first_frame - *missed_due);
        if (late_by < frame_interval / 2) {
          capture_counters.count[cap_late].add();
          capture_counters.spread[cap_late_ns].add(late_by.count());
        } else if (late_by < frame_interval * 3 / 2) {
          capture_counters.count[cap_skipped].add();
        } else {
          capture_counters.count[cap_paused].add();
        }
      }
      missed_due.reset();
    }

    /// The wait for a first frame ended without one.
    void idle_timeout() noexcept {
      capture_counters.count[cap_idle_timeouts].add();
    }

  private:
    std::chrono::nanoseconds frame_interval;
    std::optional<time_point> missed_due;
    bool ended_behind = false;
  };

  /**
   * @brief The capture loop's sleep logger (debug level, as before), which also counts the overshoot.
   *
   * It takes the calls of logging::time_delta_periodic_logger that the capture loops make.
   */
  class capture_sleep_logger_t {
  public:
    capture_sleep_logger_t(boost::log::sources::severity_logger<int> &severity, std::string_view message):
        periodic_logger(severity, message) {
    }

    void reset() {
      periodic_logger.reset();
    }

    void first_point(const time_point &point) {
      due = point;
      periodic_logger.first_point(point);
    }

    void second_point_now_and_log() {
      const auto now = std::chrono::steady_clock::now();
      capture_counters.spread[cap_overshoot_ns].add(std::chrono::duration_cast<std::chrono::nanoseconds>(now - due).count());
      periodic_logger.second_point_and_log(now);
    }

  private:
    logging::time_delta_periodic_logger periodic_logger;
    time_point due = std::chrono::steady_clock::now();
  };

  /**
   * @brief What the client reported about one FEC block (Moonlight's SS_FRAME_FEC_STATUS, control type 0x5502).
   */
  struct fec_report_t {
    std::uint32_t frame_index;
    std::uint16_t missing_before_highest;
    std::uint16_t data_packets;
    std::uint16_t parity_packets;
    std::uint16_t received_data_packets;
    std::uint16_t received_parity_packets;

    /// Fewer packets arrived than the block has data packets.
    bool unrecoverable() const {
      return (std::uint32_t) received_data_packets + received_parity_packets < data_packets;
    }

    /// Missing packets: for a lost block all that had not arrived, otherwise the gaps before the last one received.
    std::uint32_t lost_packets() const;

    /// lost_packets() per thousand packets of the block.
    std::uint32_t loss_permille() const;
  };

  /**
   * @brief Read the client's FEC report from a control message's payload (big-endian fields, 21 bytes).
   * @return The report, or nothing when the payload is too short.
   */
  std::optional<fec_report_t> parse_fec_report(std::string_view payload) noexcept;

  /**
   * @brief How much later than usual the GPU began a frame's convert draws.
   *
   * D3D11 gives the GPU's timestamps no clock in common with the CPU's. So each frame's GPU start is held against
   * its submission on the CPU clock: their difference is the two clocks' offset plus the frame's delay. The
   * smallest difference of the last one to two seconds stands for the offset (windows of a second; an older
   * window's smallest counts for up to ten seconds after it began, so that frames far apart still have one), and a
   * frame's delay is how much later than the quickest recent frame the GPU began it. Not an absolute time: a delay
   * every frame has (the driver's submission) is in the offset, and the first frame after a restart reads 0.
   */
  class gpu_start_delay_t {
  public:
    static constexpr std::chrono::seconds window {1};  ///< A new window of the smallest difference begins this often.
    static constexpr std::chrono::seconds keep {10};  ///< The window before counts until this long after it began.
    static constexpr std::chrono::seconds jump {1};  ///< A delay this large is a jump of the GPU's clock: start again.

    /**
     * @brief The frame's delay in nanoseconds.
     * @param submitted When the frame's draws were submitted, on the CPU clock.
     * @param start_ticks The GPU's timestamp before the draws.
     * @param frequency The GPU's timestamp ticks per second (from the disjoint query).
     * @return Nothing when the GPU's clock jumped or has no frequency (the reference then starts again).
     */
    std::optional<std::int64_t> delay_ns(time_point submitted, std::uint64_t start_ticks, std::uint64_t frequency) noexcept;

    /// Forget the reference (after a disjoint interval: the GPU's clock may have changed).
    void restart() noexcept {
      reference.reset();
      previous_start.reset();
    }

  private:
    struct reference_t {
      time_point cpu;
      std::uint64_t ticks;
      std::uint64_t frequency;
    };

    std::optional<reference_t> reference;
    time_point window_start;
    std::int64_t window_min = 0;
    std::optional<time_point> previous_start;
    std::int64_t previous_min = 0;
  };

  /**
   * @brief One session's counters and its line.
   */
  class session_stats_t {
  public:
    session_stats_t() = default;
    ~session_stats_t();
    session_stats_t(const session_stats_t &) = delete;
    session_stats_t &operator=(const session_stats_t &) = delete;

    /**
     * @brief Set the session up, before its threads run.
     * @param enabled Whether lines are written (`parallax_stream_stats`).
     * @param width Stream width in pixels.
     * @param height Stream height in pixels.
     * @param framerate_mfps Stream rate in 1/1000 frames per second.
     * @param bitrate_kbps The encoder's bitrate.
     * @param capture_timing The encode loop runs the capture timing rule (`parallax_frame_timing = capture`).
     * @param send_spread_percent `parallax_send_spread`.
     */
    void begin(bool enabled, int width, int height, int framerate_mfps, int bitrate_kbps, bool capture_timing = false, int send_spread_percent = 0) noexcept;

    // The encode loop (the session's video thread).

    void encoder_started() noexcept {
      count[enc_starts].add();
    }

    void frame_dropped_early() noexcept {
      count[enc_dropped_early].add();
    }

    /**
     * @brief The encode loop compared an image's time with the expected time.
     * @param diff The image's time minus the expected time.
     * @param threshold Below it the timestamp is replaced by the expected time; from it on the grid restarts.
     */
    void timestamp(std::chrono::nanoseconds diff, std::chrono::nanoseconds threshold) noexcept {
      if (diff < threshold) {
        count[enc_snapped].add();
        spread[spr_snap_ns].add(diff.count());
      } else {
        count[enc_resets].add();
      }
    }

    /**
     * @brief The capture timing rule decided about an image (`parallax_frame_timing = capture`).
     * @param encode The image is encoded; otherwise it was a second frame for a used slot and is dropped.
     * @param grid_set The grid was set from this image.
     * @param offset The image's time minus its slot's time.
     */
    void capture_timing(bool encode, bool grid_set, std::chrono::nanoseconds offset) noexcept {
      if (!encode) {
        count[enc_slot_drops].add();
      } else if (grid_set) {
        count[enc_regrids].add();
      } else {
        spread[spr_offset_ns].add(offset.count());
      }
    }

    /**
     * @brief A frame was encoded.
     * @param new_image From a new image; otherwise the last one again.
     * @param on_request A keyframe had been requested.
     */
    void frame_encoded(bool new_image, bool on_request) noexcept {
      if (new_image) {
        count[enc_new].add();
      } else if (on_request) {
        count[enc_on_request].add();
      } else {
        count[enc_repeat].add();
      }
    }

    void rfi_fell_back_to_idr() noexcept {
      count[enc_rfi_fallbacks].add();
    }

    /**
     * @brief The encode loop took an image: the frame's stamps so far, kept for its packet (lines on only).
     * @param present The image's own time, if capture gave it one.
     * @param captured When capture handed the image on (zero: not stamped).
     */
    void image_taken(const std::optional<time_point> &present, time_point captured) noexcept {
      if (enabled()) {
        image_taken(present, captured, std::chrono::steady_clock::now());
      }
    }

    /// image_taken() at a given time.
    void image_taken(const std::optional<time_point> &present, time_point captured, time_point taken) noexcept {
      if (enabled()) {
        pending = {present.value_or(time_point {}), captured, taken, {}, {}};
      }
    }

    /**
     * @brief A point inside the encode stage of the image the loop took last (lines on only). Nothing for a repeat:
     * its frame has no image taken, so no clock is read.
     */
    void encode_point(encode_point_e point) noexcept {
      if (enabled() && pending.taken != time_point {}) {
        pending.encode[point] = std::chrono::steady_clock::now();
      }
    }

    /// encode_point() at a given time.
    void encode_point(encode_point_e point, time_point at) noexcept {
      if (enabled() && pending.taken != time_point {}) {
        pending.encode[point] = at;
      }
    }

    /**
     * @brief The GPU's timestamps around a frame's convert draws, read back a frame or more later (lines on only).
     * @param submitted When the draws were submitted, on the CPU clock.
     * @param start_ticks The GPU's timestamp before the draws.
     * @param end_ticks The GPU's timestamp after them.
     * @param frequency The GPU's timestamp ticks per second.
     */
    void gpu_convert(time_point submitted, std::uint64_t start_ticks, std::uint64_t end_ticks, std::uint64_t frequency) noexcept;

    /**
     * @brief A frame's convert draws could not be timed on the GPU.
     * @param restart The GPU's clock can't be trusted across it (a disjoint interval, an error): start the reference again.
     */
    void gpu_convert_unread(bool restart) noexcept {
      count[gpu_unread].add();
      if (restart) {
        gpu_start.restart();
      }
    }

    /**
     * @brief The encoder puts a frame's packet on the send queue (lines on only). A frame from a new image gets
     * the stamps of the image the loop took last; a repeat gets none. Either way they are used up.
     * @param stamps The packet's.
     * @param new_image The frame was encoded from a new image (it carries a timestamp).
     */
    void frame_queued(frame_stamps_t &stamps, bool new_image) noexcept {
      if (enabled()) {
        frame_queued(stamps, new_image, std::chrono::steady_clock::now());
      }
    }

    /// frame_queued() at a given time.
    void frame_queued(frame_stamps_t &stamps, bool new_image, time_point queued) noexcept {
      if (enabled()) {
        if (new_image && pending.taken != time_point {}) {
          stamps = pending;
          stamps.queued = queued;
        }
        pending = {};
      }
    }

    // The send path (the broadcast's video thread).

    /**
     * @brief The host's frame time put in a frame's header, in 1/10 ms, its split into stages and the encode
     * stage's parts.
     * @param tenths_of_ms The host's frame time.
     * @param stamps The frame's stamps, from its packet.
     * @param taken_by_send When the send thread took the packet (the end of the queue stage).
     */
    void host_frame_time(std::uint16_t tenths_of_ms, const frame_stamps_t &stamps = {}, time_point taken_by_send = {}) noexcept;

    void fec_skipped() noexcept {
      count[snd_fec_skipped].add();
    }

    /**
     * @brief What `parallax_send_spread` did with a frame that was not sent at once (not called at 0).
     * @param too_large The frame did not fit its share and went at the send thread's own pace.
     * @param cut The spread ended early because the next frame was already waiting.
     */
    void frame_spread(bool too_large, bool cut) noexcept {
      count[too_large ? snd_spread_fallback : cut ? snd_spread_cut : snd_spread].add();
    }

    /**
     * @brief A frame's packets were handed to the socket.
     * @param started When the send thread took the frame.
     * @param finished When the last packet was handed over.
     * @param video_bytes The frame's encoded size.
     * @param packets Packets sent for it, parity included.
     * @param packet_bytes Payload bytes of each packet.
     * @param idr The frame is a keyframe.
     * @param after_rfi The frame answers an invalidation request.
     */
    void frame_sent(time_point started, time_point finished, std::size_t video_bytes, std::size_t packets, std::size_t packet_bytes, bool idr, bool after_rfi) noexcept {
      if (last_send_start) {
        spread[spr_gap_ns].add(std::chrono::duration_cast<std::chrono::nanoseconds>(started - *last_send_start).count());
      } else {
        first_send_ns.store(to_ns(started), std::memory_order_relaxed);
      }
      last_send_start = started;
      last_send_end_ns.store(to_ns(finished), std::memory_order_relaxed);

      count[snd_frames].add();
      count[snd_packets].add(packets);
      count[snd_video_bytes].add(video_bytes);
      count[snd_wire_bytes].add(packets * packet_bytes);
      spread[spr_frame_bytes].add((std::int64_t) video_bytes);
      spread[spr_send_ns].add(std::chrono::duration_cast<std::chrono::nanoseconds>(finished - started).count());
      if (idr) {
        spread[spr_idr_bytes].add((std::int64_t) video_bytes);
      } else if (after_rfi) {
        count[snd_rfi].add();
      }
    }

    // The control stream (the broadcast's control thread).

    void client_idr_request() noexcept {
      count[cli_idr_requests].add();
    }

    void client_rfi_request() noexcept {
      count[cli_rfi_requests].add();
    }

    /// A loss statistics message (0x0201) with its loss count.
    void client_loss_stats(std::int64_t lost) noexcept {
      count[cli_loss_stats].add();
      if (lost > 0) {
        count[cli_loss_stats_lost].add((std::uint64_t) lost);
      }
    }

    /// The payload of a frame FEC status message (0x5502).
    void client_fec_report(std::string_view payload) noexcept;

    // The line (the control thread while the session runs; then whoever ends the session).

    /**
     * @brief The interval's numbers, once the interval has passed since the first frame sent or the last report.
     * @return Nothing when lines are off, no frame was sent yet, or the interval has not passed.
     */
    std::optional<report_t> due(time_point now);

    /**
     * @brief The whole session's numbers, up to the last frame sent. For the end of the session; a later call
     * includes what came since.
     */
    report_t total();

    /// due(), written to the log at info level.
    void log_if_due(time_point now);

    /// total(), written to the log at info level. Does nothing when lines are off.
    void log_total();

    bool enabled() const {
      return lines.load(std::memory_order_relaxed);
    }

    /// The session's number in this process, from 1 (0 before begin()).
    std::uint32_t number() const {
      return totals.session;
    }

  private:
    static std::int64_t to_ns(time_point point) noexcept {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(point.time_since_epoch()).count();
    }

    static time_point from_ns(std::int64_t ns) noexcept {
      return time_point {std::chrono::duration_cast<time_point::duration>(std::chrono::nanoseconds {ns})};
    }

    bool start_clock() noexcept;
    report_t take(time_point now);

    // Written by the pipeline threads.
    std::array<counter_t, count_n> count;
    std::array<spread_t, spread_n> spread;
    std::atomic<std::int64_t> first_send_ns {0};
    std::atomic<std::int64_t> last_send_end_ns {0};
    std::optional<time_point> last_send_start;  // send thread only
    std::optional<time_point> slow_present;  // send thread only: the present of a slow frame whose next frame is to come
    frame_stamps_t pending;  // encode loop only: the stamps of the image it took last
    gpu_start_delay_t gpu_start;  // encode loop only

    // The reader's (under reader_mutex once the session's threads run).
    std::atomic<bool> lines {false};
    std::atomic<std::int64_t> next_due_ns {0};  // due() returns at once before this time
    std::mutex reader_mutex;
    bool registered = false;
    bool clock_started = false;
    time_point session_start;
    time_point interval_start;
    report_t totals;
    std::array<std::uint64_t, count_n> seen_count {};
    std::array<spread_t::seen_t, spread_n> seen_spread {};
    std::array<std::uint64_t, cap_count_n> seen_capture {};
    std::array<spread_t::seen_t, cap_spread_n> seen_capture_spread {};
  };

  /**
   * @brief Make a session the one that this thread's encode loop counts into (`nullptr`: none).
   */
  void bind_thread(session_stats_t *stats) noexcept;

  /**
   * @brief The session bound to this thread, or a spare one that is never reported.
   */
  session_stats_t &thread_session() noexcept;
}  // namespace parallax_stream_stats
