/**
 * @file tests/unit/test_parallax_stream_stats.cpp
 * @brief Parallax Streamer: tests for the stream statistics (the counters, the interval, the session total, the line).
 *
 * Author: Lorenzo Araujo
 * Created: 2026-11-19
 */
#include "../tests_common.h"
#include "../tests_log_checker.h"

#include <string>
#include <thread>
#include <vector>

#include <src/parallax_stream_stats.h>

using namespace std::chrono_literals;
namespace stats = parallax_stream_stats;

namespace {
  constexpr auto log_file = "test_sunshine.log";

  // A fixed point in time well away from zero, so that the tests do not depend on the clock
  stats::time_point at(std::chrono::nanoseconds offset) {
    return stats::time_point {std::chrono::duration_cast<stats::time_point::duration>(1000s + offset)};
  }

  // One sent frame: `send` long, 20 packets of 1408 bytes
  void send_frame(stats::session_stats_t &session, std::chrono::nanoseconds start, std::chrono::nanoseconds send, std::size_t bytes, bool idr = false, bool after_rfi = false) {
    session.frame_sent(at(start), at(start + send), bytes, 20, 1408, idr, after_rfi);
  }

  // One frame through the stages, each time from the frame's present: capture handed the image on, the encode loop
  // took it, the encoded frame was queued; then the send thread took it at `sent` with the host time `tenths_of_ms`
  void split_frame(stats::session_stats_t &session, std::chrono::nanoseconds present, std::chrono::nanoseconds captured, std::chrono::nanoseconds taken, std::chrono::nanoseconds queued, std::chrono::nanoseconds sent, std::uint16_t tenths_of_ms) {
    stats::frame_stamps_t stamps;
    session.image_taken(at(present), at(captured), at(taken));
    session.frame_queued(stamps, true, at(queued));
    session.host_frame_time(tenths_of_ms, stamps, at(sent));
  }

  // A frame FEC status message as the client sends it (big-endian, 21 bytes)
  std::string fec_report(std::uint32_t frame, std::uint16_t missing, std::uint16_t data, std::uint16_t parity, std::uint16_t received_data, std::uint16_t received_parity) {
    std::string bytes;
    const auto put16 = [&](std::uint16_t value) {
      bytes.push_back((char) (value >> 8));
      bytes.push_back((char) (value & 0xFF));
    };
    put16((std::uint16_t) (frame >> 16));
    put16((std::uint16_t) (frame & 0xFFFF));
    put16(0);  // highest received sequence number
    put16(0);  // next contiguous sequence number
    put16(missing);
    put16(data);
    put16(parity);
    put16(received_data);
    put16(received_parity);
    bytes.push_back((char) 20);  // FEC percentage
    bytes.push_back((char) 0);  // block index
    bytes.push_back((char) 1);  // block count
    return bytes;
  }
}  // namespace

TEST(ParallaxStreamStatsSpreadTest, MinMeanMax) {
  stats::spread_t spread;
  stats::spread_t::seen_t seen;

  spread.add(30);
  spread.add(-10);
  spread.add(40);

  const auto value = spread.take(seen);
  EXPECT_EQ(value.count, 3u);
  EXPECT_EQ(value.sum, 60);
  EXPECT_EQ(value.min, -10);
  EXPECT_EQ(value.max, 40);
  EXPECT_DOUBLE_EQ(value.mean(), 20.0);
}

TEST(ParallaxStreamStatsSpreadTest, TakeStartsANewInterval) {
  stats::spread_t spread;
  stats::spread_t::seen_t seen;

  spread.add(100);
  spread.add(300);
  spread.take(seen);

  const auto nothing = spread.take(seen);
  EXPECT_EQ(nothing.count, 0u);
  EXPECT_DOUBLE_EQ(nothing.mean(), 0.0);

  spread.add(7);
  const auto value = spread.take(seen);
  EXPECT_EQ(value.count, 1u);
  EXPECT_EQ(value.min, 7);
  EXPECT_EQ(value.max, 7);
  EXPECT_EQ(value.sum, 7);
}

TEST(ParallaxStreamStatsSpreadTest, TwoReadersGetTheSameCountAndMean) {
  stats::spread_t spread;
  stats::spread_t::seen_t first;
  stats::spread_t::seen_t second;

  spread.add(10);
  spread.add(30);

  const auto one = spread.take(first);
  const auto two = spread.take(second);
  EXPECT_EQ(one.count, 2u);
  EXPECT_EQ(one.min, 10);
  EXPECT_EQ(one.max, 30);

  // The second reader finds the extremes taken: it still has the count and the mean
  EXPECT_EQ(two.count, 2u);
  EXPECT_DOUBLE_EQ(two.mean(), 20.0);
  EXPECT_EQ(two.min, 20);
  EXPECT_EQ(two.max, 20);
}

TEST(ParallaxStreamStatsSpreadTest, MergeKeepsTheExtremes) {
  stats::spread_value_t total;
  total.merge({2, 30, 10, 20});
  total.merge({});
  total.merge({1, 5, 5, 5});
  total.merge({1, 90, 90, 90});

  EXPECT_EQ(total.count, 4u);
  EXPECT_EQ(total.sum, 125);
  EXPECT_EQ(total.min, 5);
  EXPECT_EQ(total.max, 90);
}

TEST(ParallaxStreamStatsSpreadTest, AddsFromSeveralThreadsAreAllCounted) {
  stats::spread_t spread;
  stats::counter_t counter;

  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t]() {
      for (int i = 1; i <= 10000; ++i) {
        spread.add(t * 10000 + i);
        counter.add();
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }

  stats::spread_t::seen_t seen;
  const auto value = spread.take(seen);
  EXPECT_EQ(counter.get(), 40000u);
  EXPECT_EQ(value.count, 40000u);
  EXPECT_EQ(value.min, 1);
  EXPECT_EQ(value.max, 40000);
  EXPECT_EQ(value.sum, 40000ll * 40001 / 2);
}

TEST(ParallaxStreamStatsSessionTest, NoLineBeforeTheFirstFrameOrTheInterval) {
  stats::session_stats_t session;
  session.begin(true, 3840, 2160, 90000, 79000);

  // Nothing was sent: the clock has not started
  EXPECT_FALSE(session.due(at(60s)));

  send_frame(session, 0ms, 1ms, 100000, true);
  EXPECT_FALSE(session.due(at(19999ms)));

  const auto report = session.due(at(20s));
  ASSERT_TRUE(report);
  EXPECT_DOUBLE_EQ(report->seconds, 20.0);
  EXPECT_EQ(report->count[stats::snd_frames], 1u);

  // The next interval starts at the report
  EXPECT_FALSE(session.due(at(39999ms)));
  EXPECT_TRUE(session.due(at(40s)));
}

TEST(ParallaxStreamStatsSessionTest, CountsAccumulateAndTheIntervalResets) {
  stats::session_stats_t session;
  session.begin(true, 3840, 2160, 90000, 79000);

  // Encode loop: one start, three new frames (the first restarts the grid), one repeat, one keyframe on request
  session.encoder_started();
  session.timestamp(5s, 2777777ns);
  session.frame_encoded(true, true);
  session.timestamp(-1ms, 2777777ns);
  session.frame_encoded(true, false);
  session.timestamp(2ms, 2777777ns);
  session.frame_encoded(true, false);
  session.frame_dropped_early();
  session.frame_encoded(false, false);
  session.frame_encoded(false, true);
  session.rfi_fell_back_to_idr();

  // Send: a keyframe and two frames, 11 ms apart
  send_frame(session, 0ms, 3ms, 400000, true);
  send_frame(session, 11ms, 1ms, 100000);
  send_frame(session, 22ms, 2ms, 130000, false, true);
  session.host_frame_time(30);
  session.host_frame_time(50);
  session.host_frame_time(100);
  session.fec_skipped();

  // Control stream
  session.client_idr_request();
  session.client_rfi_request();
  session.client_rfi_request();
  session.client_loss_stats(3);
  session.client_loss_stats(0);

  const auto first = session.due(at(20s));
  ASSERT_TRUE(first);
  EXPECT_EQ(first->session, session.number());
  EXPECT_GE(first->session, 1u);
  EXPECT_EQ(first->width, 3840);
  EXPECT_EQ(first->height, 2160);
  EXPECT_EQ(first->framerate_mfps, 90000);
  EXPECT_EQ(first->bitrate_kbps, 79000);

  EXPECT_EQ(first->count[stats::enc_starts], 1u);
  EXPECT_EQ(first->count[stats::enc_new], 3u);
  EXPECT_EQ(first->count[stats::enc_repeat], 1u);
  EXPECT_EQ(first->count[stats::enc_on_request], 1u);
  EXPECT_EQ(first->count[stats::enc_dropped_early], 1u);
  EXPECT_EQ(first->count[stats::enc_snapped], 2u);
  EXPECT_EQ(first->count[stats::enc_resets], 1u);
  EXPECT_EQ(first->count[stats::enc_rfi_fallbacks], 1u);
  EXPECT_EQ(first->spread[stats::spr_snap_ns].count, 2u);
  EXPECT_EQ(first->spread[stats::spr_snap_ns].min, -1000000);
  EXPECT_EQ(first->spread[stats::spr_snap_ns].max, 2000000);
  EXPECT_DOUBLE_EQ(first->spread[stats::spr_snap_ns].mean(), 500000.0);

  EXPECT_EQ(first->count[stats::snd_frames], 3u);
  EXPECT_EQ(first->count[stats::snd_packets], 60u);
  EXPECT_EQ(first->count[stats::snd_video_bytes], 630000u);
  EXPECT_EQ(first->count[stats::snd_wire_bytes], 60u * 1408u);
  EXPECT_EQ(first->count[stats::snd_rfi], 1u);
  EXPECT_EQ(first->count[stats::snd_fec_skipped], 1u);
  EXPECT_EQ(first->spread[stats::spr_frame_bytes].min, 100000);
  EXPECT_EQ(first->spread[stats::spr_frame_bytes].max, 400000);
  EXPECT_DOUBLE_EQ(first->spread[stats::spr_frame_bytes].mean(), 210000.0);
  EXPECT_EQ(first->spread[stats::spr_idr_bytes].count, 1u);
  EXPECT_EQ(first->spread[stats::spr_idr_bytes].max, 400000);
  EXPECT_EQ(first->spread[stats::spr_send_ns].min, 1000000);
  EXPECT_EQ(first->spread[stats::spr_send_ns].max, 3000000);
  EXPECT_DOUBLE_EQ(first->spread[stats::spr_send_ns].mean(), 2000000.0);
  EXPECT_EQ(first->spread[stats::spr_gap_ns].count, 2u);
  EXPECT_EQ(first->spread[stats::spr_gap_ns].min, 11000000);
  EXPECT_EQ(first->spread[stats::spr_gap_ns].max, 11000000);
  EXPECT_EQ(first->spread[stats::spr_host_tenth_ms].min, 30);
  EXPECT_EQ(first->spread[stats::spr_host_tenth_ms].max, 100);
  EXPECT_DOUBLE_EQ(first->spread[stats::spr_host_tenth_ms].mean(), 60.0);

  EXPECT_EQ(first->count[stats::cli_idr_requests], 1u);
  EXPECT_EQ(first->count[stats::cli_rfi_requests], 2u);
  EXPECT_EQ(first->count[stats::cli_loss_stats], 2u);
  EXPECT_EQ(first->count[stats::cli_loss_stats_lost], 3u);

  // Second interval: only what happened in it
  session.frame_encoded(false, false);
  send_frame(session, 20100ms, 4ms, 50000);
  session.host_frame_time(20);

  const auto second = session.due(at(40s));
  ASSERT_TRUE(second);
  EXPECT_DOUBLE_EQ(second->seconds, 20.0);
  EXPECT_EQ(second->count[stats::enc_starts], 0u);
  EXPECT_EQ(second->count[stats::enc_new], 0u);
  EXPECT_EQ(second->count[stats::enc_repeat], 1u);
  EXPECT_EQ(second->count[stats::snd_frames], 1u);
  EXPECT_EQ(second->count[stats::snd_video_bytes], 50000u);
  EXPECT_EQ(second->count[stats::cli_rfi_requests], 0u);
  EXPECT_EQ(second->spread[stats::spr_frame_bytes].min, 50000);
  EXPECT_EQ(second->spread[stats::spr_frame_bytes].max, 50000);
  EXPECT_EQ(second->spread[stats::spr_idr_bytes].count, 0u);
  EXPECT_EQ(second->spread[stats::spr_send_ns].max, 4000000);
  EXPECT_EQ(second->spread[stats::spr_host_tenth_ms].min, 20);
  EXPECT_EQ(second->spread[stats::spr_host_tenth_ms].max, 20);

  // Third interval, cut short by the session's end: the total runs to the last frame sent
  send_frame(session, 40500ms, 1500us, 70000);
  const auto total = session.total();
  EXPECT_DOUBLE_EQ(total.seconds, 40.5015);
  EXPECT_EQ(total.count[stats::enc_new], 3u);
  EXPECT_EQ(total.count[stats::enc_repeat], 2u);
  EXPECT_EQ(total.count[stats::snd_frames], 5u);
  EXPECT_EQ(total.count[stats::snd_video_bytes], 750000u);
  EXPECT_EQ(total.spread[stats::spr_frame_bytes].count, 5u);
  EXPECT_EQ(total.spread[stats::spr_frame_bytes].min, 50000);
  EXPECT_EQ(total.spread[stats::spr_frame_bytes].max, 400000);
  EXPECT_DOUBLE_EQ(total.spread[stats::spr_frame_bytes].mean(), 150000.0);
  EXPECT_EQ(total.spread[stats::spr_send_ns].min, 1000000);
  EXPECT_EQ(total.spread[stats::spr_send_ns].max, 4000000);
  EXPECT_EQ(total.spread[stats::spr_host_tenth_ms].min, 20);
  EXPECT_EQ(total.spread[stats::spr_host_tenth_ms].max, 100);
  EXPECT_EQ(total.spread[stats::spr_host_tenth_ms].count, 4u);
}

TEST(ParallaxStreamStatsSessionTest, TheCaptureTimingRuleHasItsOwnCounts) {
  stats::session_stats_t session;
  session.begin(true, 3840, 2160, 90000, 79000, true);

  // The first frame sets the grid, three take a slot, one is a second frame for a used slot, one comes after a gap
  session.capture_timing(true, true, 0ns);
  session.frame_encoded(true, true);
  session.capture_timing(true, false, -1ms);
  session.frame_encoded(true, false);
  session.capture_timing(true, false, 3ms);
  session.frame_encoded(true, false);
  session.capture_timing(false, false, -7ms);
  session.capture_timing(true, false, 1ms);
  session.frame_encoded(true, false);
  session.capture_timing(true, true, 0ns);
  session.frame_encoded(true, false);
  send_frame(session, 0ms, 1ms, 100000, true);

  const auto report = session.due(at(20s));
  ASSERT_TRUE(report);
  EXPECT_TRUE(report->capture_timing);
  EXPECT_EQ(report->count[stats::enc_new], 5u);
  EXPECT_EQ(report->count[stats::enc_slot_drops], 1u);
  EXPECT_EQ(report->count[stats::enc_regrids], 2u);
  EXPECT_EQ(report->spread[stats::spr_offset_ns].count, 3u);
  EXPECT_EQ(report->spread[stats::spr_offset_ns].min, -1000000);
  EXPECT_EQ(report->spread[stats::spr_offset_ns].max, 3000000);
  EXPECT_DOUBLE_EQ(report->spread[stats::spr_offset_ns].mean(), 1000000.0);

  // Upstream's rule did not run: its counts stay at zero
  EXPECT_EQ(report->count[stats::enc_dropped_early], 0u);
  EXPECT_EQ(report->count[stats::enc_snapped], 0u);
  EXPECT_EQ(report->count[stats::enc_resets], 0u);
  EXPECT_EQ(report->spread[stats::spr_snap_ns].count, 0u);

  const auto line = stats::format(*report, false);
  EXPECT_NE(line.find(" target_mbps=79.0 timing=capture spread_pct=0 | capture: "), std::string::npos);
  EXPECT_NE(line.find(" early_drop=0 snapped=0 snap_ms=- resets=0 starts=0 slot_drop=1 regrid=2 offset_ms=-1.00/1.00/3.00 | send: "), std::string::npos);

  // The session's total says it too
  EXPECT_TRUE(session.total().capture_timing);
}

TEST(ParallaxStreamStatsSessionTest, UpstreamTimingLeavesTheCaptureRulesCountsAtZero) {
  stats::session_stats_t session;
  session.begin(true, 3840, 2160, 90000, 79000);
  session.timestamp(5s, 2777777ns);
  session.frame_encoded(true, true);
  session.timestamp(1ms, 2777777ns);
  session.frame_encoded(true, false);
  session.frame_dropped_early();
  send_frame(session, 0ms, 1ms, 100000, true);

  const auto report = session.due(at(20s));
  ASSERT_TRUE(report);
  EXPECT_FALSE(report->capture_timing);
  EXPECT_EQ(report->count[stats::enc_dropped_early], 1u);
  EXPECT_EQ(report->count[stats::enc_snapped], 1u);
  EXPECT_EQ(report->count[stats::enc_resets], 1u);
  EXPECT_EQ(report->count[stats::enc_slot_drops], 0u);
  EXPECT_EQ(report->count[stats::enc_regrids], 0u);
  EXPECT_EQ(report->spread[stats::spr_offset_ns].count, 0u);
  EXPECT_NE(stats::format(*report, false).find(" resets=1 starts=0 slot_drop=0 regrid=0 offset_ms=- | send: "), std::string::npos);
}

TEST(ParallaxStreamStatsSessionTest, TheSendSpreadHasItsOwnCounts) {
  stats::session_stats_t session;
  session.begin(true, 3840, 2160, 90000, 79000, false, 25);

  // A keyframe too large for its share, three frames spread to the end, one whose spread was ended early, and
  // one small frame, which is sent at once and counted in none of the three
  send_frame(session, 0ms, 4ms, 400000, true);
  session.frame_spread(true, false);
  for (int x = 1; x <= 3; ++x) {
    send_frame(session, 11ms * x, 2300us, 110000);
    session.frame_spread(false, false);
  }
  send_frame(session, 44ms, 1ms, 110000);
  session.frame_spread(false, true);
  send_frame(session, 55ms, 100us, 1000);

  const auto report = session.due(at(20s));
  ASSERT_TRUE(report);
  EXPECT_EQ(report->send_spread_percent, 25);
  EXPECT_EQ(report->count[stats::snd_frames], 6u);
  EXPECT_EQ(report->count[stats::snd_spread], 3u);
  EXPECT_EQ(report->count[stats::snd_spread_cut], 1u);
  EXPECT_EQ(report->count[stats::snd_spread_fallback], 1u);

  const auto line = stats::format(*report, false);
  EXPECT_NE(line.find(" timing=upstream spread_pct=25 | capture: "), std::string::npos);
  EXPECT_NE(line.find(" send_ms=0.10/2.00/4.00 "), std::string::npos);
  EXPECT_NE(line.find(" spread=3 spread_cut=1 spread_fallback=1 | split: "), std::string::npos);

  EXPECT_EQ(session.total().send_spread_percent, 25);
}

TEST(ParallaxStreamStatsSessionTest, WithoutTheSendSpreadItsCountsStayAtZero) {
  stats::session_stats_t session;
  session.begin(true, 3840, 2160, 90000, 79000);
  send_frame(session, 0ms, 1300us, 110000, true);
  send_frame(session, 11ms, 1300us, 110000);

  const auto report = session.due(at(20s));
  ASSERT_TRUE(report);
  EXPECT_EQ(report->send_spread_percent, 0);
  EXPECT_EQ(report->count[stats::snd_spread], 0u);
  EXPECT_EQ(report->count[stats::snd_spread_cut], 0u);
  EXPECT_EQ(report->count[stats::snd_spread_fallback], 0u);
  const auto line = stats::format(*report, false);
  EXPECT_NE(line.find(" spread_pct=0 | capture: "), std::string::npos);
  EXPECT_NE(line.find(" spread=0 spread_cut=0 spread_fallback=0 | split: "), std::string::npos);
}

TEST(ParallaxStreamStatsSessionTest, DisabledWritesNoLine) {
  stats::session_stats_t session;
  session.begin(false, 1920, 1080, 60000, 20000);
  EXPECT_FALSE(session.enabled());

  send_frame(session, 0ms, 1ms, 1000);
  EXPECT_FALSE(session.due(at(60s)));

  // The counters still count: the total is there for whoever asks
  EXPECT_EQ(session.total().count[stats::snd_frames], 1u);
}

TEST(ParallaxStreamStatsSessionTest, ASessionWithoutFramesHasATotalOverNoTime) {
  stats::session_stats_t session;
  session.begin(true, 1920, 1080, 60000, 20000);
  session.encoder_started();

  const auto total = session.total();
  EXPECT_DOUBLE_EQ(total.seconds, 0.0);
  EXPECT_EQ(total.count[stats::enc_starts], 1u);
  EXPECT_EQ(total.count[stats::snd_frames], 0u);
}

TEST(ParallaxStreamStatsSessionTest, SessionsAreNumbered) {
  stats::session_stats_t first;
  stats::session_stats_t second;
  first.begin(true, 1920, 1080, 60000, 20000);
  second.begin(true, 1920, 1080, 60000, 20000);

  EXPECT_GE(first.number(), 1u);
  EXPECT_EQ(second.number(), first.number() + 1);
  EXPECT_EQ(first.total().session, first.number());
  EXPECT_EQ(second.total().shared_by, 2u);
}

TEST(ParallaxStreamStatsSessionTest, TheEncodeLoopCountsForItsThreadsSession) {
  stats::session_stats_t session;
  session.begin(true, 1920, 1080, 60000, 20000);

  // Unbound: a spare session takes the counts
  stats::thread_session().encoder_started();
  EXPECT_EQ(session.total().count[stats::enc_starts], 0u);

  stats::bind_thread(&session);
  stats::thread_session().encoder_started();
  stats::thread_session().rfi_fell_back_to_idr();
  stats::bind_thread(nullptr);
  stats::thread_session().encoder_started();

  const auto total = session.total();
  EXPECT_EQ(total.count[stats::enc_starts], 1u);
  EXPECT_EQ(total.count[stats::enc_rfi_fallbacks], 1u);

  // Another thread has no session bound either
  std::thread other {[&]() {
    EXPECT_NE(&stats::thread_session(), &session);
  }};
  other.join();
}

TEST(ParallaxStreamStatsCaptureTest, PacingGroupsAreCountedByWhatStartedThem) {
  stats::session_stats_t session;
  session.begin(true, 3840, 2160, 90000, 79000);
  send_frame(session, 0ms, 1ms, 1000);

  // 90 fps: a frame every 11.111 ms
  stats::capture_pacing_t pacing {90, 1};
  const auto frame = 11111111ns;

  // The first group: one start and three paced frames
  pacing.group_started(at(0ms));
  pacing.paced_frame();
  pacing.paced_frame();
  pacing.paced_frame();

  // No frame at the fifth due time; it comes 1.5 ms after it: late
  pacing.group_ended(at(4 * frame), false);
  pacing.group_started(at(4 * frame + 1500us));
  pacing.paced_frame();

  // It was already there before the due time, but the grab did not get it: late, by a negative time
  pacing.group_ended(at(6 * frame), false);
  pacing.group_started(at(6 * frame - 500us));

  // The next frame comes one interval after the empty due time: a slot without a frame
  pacing.group_ended(at(8 * frame), false);
  pacing.group_started(at(9 * frame));

  // Nothing for a while (two waits end without a frame), then a frame: a pause
  pacing.group_ended(at(10 * frame), false);
  pacing.idle_timeout();
  pacing.idle_timeout();
  pacing.group_started(at(10 * frame + 450ms));

  // The capture loop itself was past the due time: behind, whatever the next frame's time
  pacing.group_ended(at(60 * frame), true);
  pacing.group_started(at(60 * frame + 1ms));

  const auto report = session.due(at(20s));
  ASSERT_TRUE(report);
  EXPECT_EQ(report->capture[stats::cap_paced], 4u);
  EXPECT_EQ(report->capture[stats::cap_groups], 6u);
  EXPECT_EQ(report->capture[stats::cap_late], 2u);
  EXPECT_EQ(report->capture[stats::cap_skipped], 1u);
  EXPECT_EQ(report->capture[stats::cap_paused], 1u);
  EXPECT_EQ(report->capture[stats::cap_behind], 1u);
  EXPECT_EQ(report->capture[stats::cap_idle_timeouts], 2u);
  EXPECT_EQ(report->capture_spread[stats::cap_late_ns].count, 2u);
  EXPECT_EQ(report->capture_spread[stats::cap_late_ns].min, -500000);
  EXPECT_EQ(report->capture_spread[stats::cap_late_ns].max, 1500000);
  EXPECT_DOUBLE_EQ(report->capture_spread[stats::cap_late_ns].mean(), 500000.0);

  // The next interval has none of it
  const auto next = session.due(at(40s));
  ASSERT_TRUE(next);
  EXPECT_EQ(next->capture[stats::cap_paced], 0u);
  EXPECT_EQ(next->capture[stats::cap_groups], 0u);
  EXPECT_EQ(next->capture_spread[stats::cap_late_ns].count, 0u);
}

TEST(ParallaxStreamStatsCaptureTest, TwoSessionsOfAProcessSeeTheSameCapture) {
  stats::session_stats_t first;
  first.begin(true, 1920, 1080, 60000, 20000);
  send_frame(first, 0ms, 1ms, 1000);

  stats::capture_pacing_t pacing {60, 1};
  pacing.group_started(at(0ms));
  pacing.paced_frame();

  // The second session starts later: what was captured before is not its
  stats::session_stats_t second;
  second.begin(true, 1920, 1080, 60000, 20000);
  send_frame(second, 5s, 1ms, 1000);

  pacing.paced_frame();
  pacing.paced_frame();

  const auto one = first.due(at(20s));
  const auto two = second.due(at(25s));
  ASSERT_TRUE(one);
  ASSERT_TRUE(two);
  EXPECT_EQ(one->capture[stats::cap_paced], 3u);
  EXPECT_EQ(one->capture[stats::cap_groups], 1u);
  EXPECT_EQ(two->capture[stats::cap_paced], 2u);
  EXPECT_EQ(two->capture[stats::cap_groups], 0u);
  EXPECT_EQ(one->shared_by, 2u);
  EXPECT_EQ(two->shared_by, 2u);
}

TEST(ParallaxStreamStatsCaptureTest, TheSleepLoggerCountsTheOvershoot) {
  stats::session_stats_t session;
  session.begin(true, 1920, 1080, 60000, 20000);
  send_frame(session, 0ms, 1ms, 1000);

  stats::capture_sleep_logger_t logger = {debug, "Frame capture sleep overshoot"};
  logger.reset();

  // The sleep was due 2 ms ago, and 1 ms from now
  logger.first_point(std::chrono::steady_clock::now() - 2ms);
  logger.second_point_now_and_log();
  logger.first_point(std::chrono::steady_clock::now() + 1s);
  logger.second_point_now_and_log();

  const auto report = session.due(at(20s));
  ASSERT_TRUE(report);
  const auto &overshoot = report->capture_spread[stats::cap_overshoot_ns];
  EXPECT_EQ(overshoot.count, 2u);
  EXPECT_GE(overshoot.max, 2000000);
  EXPECT_LT(overshoot.max, 1000000000);
  EXPECT_LE(overshoot.min, -900000000);
  EXPECT_GT(overshoot.min, -1000000001);
}

TEST(ParallaxStreamStatsClientTest, FecReportIsRead) {
  // 100 data and 20 parity packets, 3 gaps before the last one received, recovered
  const auto recovered = stats::parse_fec_report(fec_report(70000, 3, 100, 20, 97, 3));
  ASSERT_TRUE(recovered);
  EXPECT_EQ(recovered->frame_index, 70000u);
  EXPECT_EQ(recovered->missing_before_highest, 3);
  EXPECT_EQ(recovered->data_packets, 100);
  EXPECT_EQ(recovered->parity_packets, 20);
  EXPECT_EQ(recovered->received_data_packets, 97);
  EXPECT_EQ(recovered->received_parity_packets, 3);
  EXPECT_FALSE(recovered->unrecoverable());
  EXPECT_EQ(recovered->lost_packets(), 3u);
  EXPECT_EQ(recovered->loss_permille(), 25u);

  // 60 + 10 = 70 of 120 arrived: fewer than the 100 data packets, so the block is lost
  const auto lost = stats::parse_fec_report(fec_report(70001, 12, 100, 20, 60, 10));
  ASSERT_TRUE(lost);
  EXPECT_TRUE(lost->unrecoverable());
  EXPECT_EQ(lost->lost_packets(), 50u);
  EXPECT_EQ(lost->loss_permille(), 416u);

  // A block without packets, and a count of gaps above the block's size
  const auto empty = stats::parse_fec_report(fec_report(1, 5, 0, 0, 0, 0));
  ASSERT_TRUE(empty);
  EXPECT_EQ(empty->lost_packets(), 0u);
  EXPECT_EQ(empty->loss_permille(), 0u);
}

TEST(ParallaxStreamStatsClientTest, ShortFecReportIsIgnored) {
  const auto bytes = fec_report(1, 1, 10, 2, 9, 2);
  EXPECT_FALSE(stats::parse_fec_report(""));
  EXPECT_FALSE(stats::parse_fec_report(std::string_view {bytes}.substr(0, 20)));
  EXPECT_TRUE(stats::parse_fec_report(bytes));
  EXPECT_TRUE(stats::parse_fec_report(bytes + "more"));

  stats::session_stats_t session;
  session.begin(true, 1920, 1080, 60000, 20000);
  session.client_fec_report("short");
  EXPECT_EQ(session.total().count[stats::cli_fec_reports], 0u);
}

TEST(ParallaxStreamStatsClientTest, FecReportsAreCounted) {
  stats::session_stats_t session;
  session.begin(true, 1920, 1080, 60000, 20000);
  session.client_fec_report(fec_report(70000, 3, 100, 20, 97, 3));
  session.client_fec_report(fec_report(70001, 12, 100, 20, 60, 10));

  const auto total = session.total();
  EXPECT_EQ(total.count[stats::cli_fec_reports], 2u);
  EXPECT_EQ(total.count[stats::cli_fec_unrecoverable], 1u);
  EXPECT_EQ(total.count[stats::cli_lost_packets], 53u);
  EXPECT_EQ(total.spread[stats::spr_block_loss_permille].max, 416);
}

TEST(ParallaxStreamStatsSplitTest, EachStageIsTimedFromTheFramesStamps) {
  stats::session_stats_t session;
  session.begin(true, 3840, 2160, 90000, 79000);
  send_frame(session, 0ms, 1ms, 1000);

  // Stages of 1.0 / 0.2 / 2.0 / 0.1 ms, 3.0 / 0.1 / 1.5 / 0.3 ms and 0.5 / 0.5 / 2.5 / 0.2 ms
  split_frame(session, 0ms, 1ms, 1200us, 3200us, 3300us, 33);
  split_frame(session, 11ms, 14ms, 14100us, 15600us, 15900us, 49);
  split_frame(session, 22ms, 22500us, 23ms, 25500us, 25700us, 37);

  const auto report = session.due(at(20s));
  ASSERT_TRUE(report);
  EXPECT_EQ(report->count[stats::spl_unstamped], 0u);
  EXPECT_EQ(report->spread[stats::spr_host_tenth_ms].count, 3u);

  const auto &capture = report->spread[stats::spr_stage_capture_ns];
  EXPECT_EQ(capture.count, 3u);
  EXPECT_EQ(capture.min, 500000);
  EXPECT_EQ(capture.max, 3000000);
  EXPECT_DOUBLE_EQ(capture.mean(), 1500000.0);
  const auto &slot = report->spread[stats::spr_stage_slot_ns];
  EXPECT_EQ(slot.min, 100000);
  EXPECT_EQ(slot.max, 500000);
  EXPECT_EQ(slot.sum, 800000);
  const auto &encode = report->spread[stats::spr_stage_encode_ns];
  EXPECT_EQ(encode.min, 1500000);
  EXPECT_EQ(encode.max, 2500000);
  EXPECT_DOUBLE_EQ(encode.mean(), 2000000.0);
  const auto &queue = report->spread[stats::spr_stage_queue_ns];
  EXPECT_EQ(queue.min, 100000);
  EXPECT_EQ(queue.max, 300000);
  EXPECT_DOUBLE_EQ(queue.mean(), 200000.0);

  // None of them was slow
  EXPECT_EQ(report->count[stats::spl_slow], 0u);

  const auto line = stats::format(*report, false);
  EXPECT_NE(line.find(" spread_fallback=0 | split: stamped=3 unstamped=0 capture_ms=0.50/1.50/3.00 slot_ms=0.10/0.27/0.50 encode_ms=1.50/2.00/2.50 queue_ms=0.10/0.20/0.30 slow=0 slow_capture=0 slow_slot=0 slow_encode=0 slow_queue=0 | client: "), std::string::npos);
}

TEST(ParallaxStreamStatsSplitTest, ASlowFrameCountsForItsLargestStage) {
  stats::session_stats_t session;
  session.begin(true, 3840, 2160, 90000, 79000);
  send_frame(session, 0ms, 1ms, 1000);

  // Host times of 20 ms or more, each with one stage holding most of it
  split_frame(session, 0ms, 30ms, 31ms, 33ms, 33100us, 331);  // capture
  split_frame(session, 0ms, 1ms, 26ms, 28ms, 28100us, 281);  // slot
  split_frame(session, 0ms, 1ms, 1500us, 41500us, 41700us, 417);  // encode
  split_frame(session, 0ms, 2ms, 2100us, 4100us, 54100us, 541);  // queue
  split_frame(session, 0ms, 1ms, 2ms, 3ms, 22ms, 220);  // queue
  split_frame(session, 0ms, 500us, 1ms, 2ms, 20ms, 200);  // queue, exactly at the limit
  split_frame(session, 0ms, 10ms, 20ms, 21ms, 21ms, 210);  // a tie of capture and slot: the earlier, capture

  // Just under the limit: not slow, whatever stage held it
  split_frame(session, 0ms, 1ms, 2ms, 3ms, 19900us, 199);

  const auto report = session.due(at(20s));
  ASSERT_TRUE(report);
  EXPECT_EQ(report->spread[stats::spr_stage_capture_ns].count, 8u);
  EXPECT_EQ(report->count[stats::spl_slow], 7u);
  EXPECT_EQ(report->count[stats::spl_slow_capture], 2u);
  EXPECT_EQ(report->count[stats::spl_slow_slot], 1u);
  EXPECT_EQ(report->count[stats::spl_slow_encode], 1u);
  EXPECT_EQ(report->count[stats::spl_slow_queue], 3u);
  EXPECT_EQ(report->spread[stats::spr_stage_encode_ns].max, 40000000);
  EXPECT_EQ(report->spread[stats::spr_stage_queue_ns].max, 50000000);
  EXPECT_NE(stats::format(*report, false).find(" slow=7 slow_capture=2 slow_slot=1 slow_encode=1 slow_queue=3 | client: "), std::string::npos);

  // The session's total holds both intervals
  split_frame(session, 20s, 20s + 1ms, 20s + 2ms, 20s + 25ms, 20s + 25100us, 251);  // encode
  const auto total = session.total();
  EXPECT_EQ(total.spread[stats::spr_stage_capture_ns].count, 9u);
  EXPECT_EQ(total.count[stats::spl_slow], 8u);
  EXPECT_EQ(total.count[stats::spl_slow_encode], 2u);
  EXPECT_EQ(total.spread[stats::spr_stage_queue_ns].max, 50000000);
}

TEST(ParallaxStreamStatsSplitTest, AFrameWithAMissingStampIsUnstamped) {
  stats::session_stats_t session;
  session.begin(true, 3840, 2160, 90000, 79000);
  send_frame(session, 0ms, 1ms, 1000);

  // Capture did not stamp the image: no split, and not slow although its host time is 25 ms
  stats::frame_stamps_t not_captured;
  session.image_taken(at(0ms), stats::time_point {}, at(2ms));
  session.frame_queued(not_captured, true, at(4ms));
  EXPECT_FALSE(not_captured.complete());
  session.host_frame_time(250, not_captured, at(25ms));

  // The image had no time of its own
  stats::frame_stamps_t no_present;
  session.image_taken(std::nullopt, at(1ms), at(2ms));
  session.frame_queued(no_present, true, at(4ms));
  EXPECT_FALSE(no_present.complete());
  session.host_frame_time(30, no_present, at(5ms));

  // No stamps at all, and complete stamps without the send thread's time
  session.host_frame_time(40);
  stats::frame_stamps_t complete;
  session.image_taken(at(0ms), at(1ms), at(2ms));
  session.frame_queued(complete, true, at(3ms));
  EXPECT_TRUE(complete.complete());
  session.host_frame_time(35, complete, stats::time_point {});

  // One frame with everything
  split_frame(session, 0ms, 1ms, 2ms, 3ms, 3500us, 35);

  const auto report = session.due(at(20s));
  ASSERT_TRUE(report);
  EXPECT_EQ(report->spread[stats::spr_host_tenth_ms].count, 5u);
  EXPECT_EQ(report->count[stats::spl_unstamped], 4u);
  EXPECT_EQ(report->spread[stats::spr_stage_capture_ns].count, 1u);
  EXPECT_EQ(report->spread[stats::spr_stage_queue_ns].max, 500000);
  EXPECT_EQ(report->count[stats::spl_slow], 0u);
  EXPECT_NE(stats::format(*report, false).find(" | split: stamped=1 unstamped=4 capture_ms=1.00/1.00/1.00 "), std::string::npos);
}

TEST(ParallaxStreamStatsSplitTest, ARepeatCarriesNoStampsAndADroppedImageLeavesNone) {
  stats::session_stats_t session;
  session.begin(true, 3840, 2160, 90000, 79000);

  // An image taken and then dropped (it is never encoded), then a repeat of the last one: the repeat gets nothing
  session.image_taken(at(0ms), at(1ms), at(2ms));
  stats::frame_stamps_t repeat;
  session.frame_queued(repeat, false, at(15ms));
  EXPECT_FALSE(repeat.complete());
  EXPECT_EQ(repeat.taken, stats::time_point {});

  // The next new image brings its own stamps
  session.image_taken(at(20ms), at(21ms), at(22ms));
  stats::frame_stamps_t next;
  session.frame_queued(next, true, at(24ms));
  EXPECT_TRUE(next.complete());
  EXPECT_EQ(next.present, at(20ms));
  EXPECT_EQ(next.captured, at(21ms));
  EXPECT_EQ(next.taken, at(22ms));
  EXPECT_EQ(next.queued, at(24ms));

  // They were used up: a frame encoded without a new image taken gets none
  stats::frame_stamps_t again;
  session.frame_queued(again, true, at(30ms));
  EXPECT_FALSE(again.complete());
}

TEST(ParallaxStreamStatsSplitTest, WithTheLinesOffNoStampIsTaken) {
  stats::session_stats_t session;
  session.begin(false, 3840, 2160, 90000, 79000);

  stats::frame_stamps_t stamps;
  session.image_taken(at(0ms), at(1ms), at(2ms));
  session.frame_queued(stamps, true, at(3ms));
  session.image_taken(at(0ms), at(1ms));
  session.frame_queued(stamps, true);
  EXPECT_FALSE(stamps.complete());
  EXPECT_EQ(stamps.taken, stats::time_point {});
  EXPECT_EQ(stamps.queued, stats::time_point {});

  // The counters still count: the frame is there, unstamped
  session.host_frame_time(30, stamps, at(4ms));
  const auto total = session.total();
  EXPECT_EQ(total.spread[stats::spr_host_tenth_ms].count, 1u);
  EXPECT_EQ(total.count[stats::spl_unstamped], 1u);
  EXPECT_EQ(total.spread[stats::spr_stage_capture_ns].count, 0u);
}

TEST(ParallaxStreamStatsSplitTest, TheEncoderFindsTheStampsThroughItsThread) {
  stats::session_stats_t session;
  session.begin(true, 3840, 2160, 90000, 79000);

  // As the encode loop does it: the loop takes the image, the encoder (the same thread) queues the frame, both
  // with the clock
  stats::bind_thread(&session);
  const auto now = std::chrono::steady_clock::now();
  session.image_taken(now - 5ms, now - 1ms);
  stats::frame_stamps_t stamps;
  stats::thread_session().frame_queued(stamps, true);
  stats::bind_thread(nullptr);

  EXPECT_TRUE(stamps.complete());
  EXPECT_EQ(stamps.present, now - 5ms);
  EXPECT_EQ(stamps.captured, now - 1ms);
  EXPECT_LE(now, stamps.taken);
  EXPECT_LE(stamps.taken, stamps.queued);

  // A thread without a session (the encoder probe) stamps nothing
  std::thread other {[&]() {
    stats::frame_stamps_t unbound;
    stats::thread_session().image_taken(now - 5ms, now - 1ms);
    stats::thread_session().frame_queued(unbound, true);
    EXPECT_FALSE(unbound.complete());
  }};
  other.join();
}

TEST(ParallaxStreamStatsLineTest, IntervalLine) {
  stats::report_t report;
  report.session = 1;
  report.seconds = 20.0;
  report.width = 3840;
  report.height = 2160;
  report.framerate_mfps = 90000;
  report.bitrate_kbps = 79044;
  report.shared_by = 1;

  report.capture[stats::cap_paced] = 1790;
  report.capture[stats::cap_groups] = 8;
  report.capture[stats::cap_late] = 5;
  report.capture[stats::cap_skipped] = 2;
  report.capture[stats::cap_paused] = 1;
  report.capture[stats::cap_behind] = 0;
  report.capture[stats::cap_idle_timeouts] = 3;
  report.capture_spread[stats::cap_late_ns] = {5, 3000000, -400000, 1900000};
  report.capture_spread[stats::cap_overshoot_ns] = {1790, 554900000, 20000, 1920000};

  report.count[stats::enc_starts] = 1;
  report.count[stats::enc_new] = 1795;
  report.count[stats::enc_repeat] = 4;
  report.count[stats::enc_on_request] = 1;
  report.count[stats::enc_dropped_early] = 3;
  report.count[stats::enc_snapped] = 1786;
  report.count[stats::enc_resets] = 9;
  report.count[stats::enc_rfi_fallbacks] = 1;
  report.spread[stats::spr_snap_ns] = {1786, 17860000, -1200000, 2100000};

  report.count[stats::snd_frames] = 1800;
  report.count[stats::snd_rfi] = 2;
  report.count[stats::snd_packets] = 216000;
  report.count[stats::snd_video_bytes] = 196000000;
  report.count[stats::snd_wire_bytes] = 236500000;
  report.count[stats::snd_fec_skipped] = 0;
  report.spread[stats::spr_frame_bytes] = {1800, 196000000, 12100, 412300};
  report.spread[stats::spr_idr_bytes] = {1, 412300, 412300, 412300};
  report.spread[stats::spr_send_ns] = {1800, 2556000000, 800000, 3800000};
  report.spread[stats::spr_gap_ns] = {1799, 19988888889, 9900000, 55600000};
  report.spread[stats::spr_host_tenth_ms] = {1795, 64620, 29, 98};
  report.spread[stats::spr_stage_capture_ns] = {1795, 2154000000, 100000, 4800000};
  report.spread[stats::spr_stage_slot_ns] = {1795, 89750000, 10000, 900000};
  report.spread[stats::spr_stage_encode_ns] = {1795, 3769500000, 1400000, 3900000};
  report.spread[stats::spr_stage_queue_ns] = {1795, 53850000, 10000, 400000};

  report.count[stats::cli_idr_requests] = 1;
  report.count[stats::cli_rfi_requests] = 3;
  report.count[stats::cli_fec_reports] = 4;
  report.count[stats::cli_fec_unrecoverable] = 1;
  report.count[stats::cli_lost_packets] = 57;
  report.spread[stats::spr_block_loss_permille] = {4, 500, 8, 416};

  EXPECT_EQ(
    stats::format(report, false),
    "Stream statistics: session=1 secs=20.0 mode=3840x2160@90 target_mbps=79.0 timing=upstream spread_pct=0"
    " | capture: frames=1798 fps=89.9 paced=1790 groups=8 late=5 late_ms=-0.40/0.60/1.90 skipped=2 paused=1 behind=0 idle=3 overshoot_ms=0.02/0.31/1.92 shared_by=1"
    " | encode: frames=1800 new=1795 repeat=4 on_request=1 early_drop=3 snapped=1786 snap_ms=-1.20/0.01/2.10 resets=9 starts=1 slot_drop=0 regrid=0 offset_ms=-"
    " | send: frames=1800 fps=90.0 video_mbps=78.4 wire_mbps=94.6 frame_kb=12.1/108.9/412.3 packets=216000 idr=1 idr_kb=412.3/412.3/412.3 rfi=2 fec_skipped=0 send_ms=0.80/1.42/3.80 gap_ms=9.90/11.11/55.60 host_ms=2.9/3.6/9.8 spread=0 spread_cut=0 spread_fallback=0"
    " | split: stamped=1795 unstamped=0 capture_ms=0.10/1.20/4.80 slot_ms=0.01/0.05/0.90 encode_ms=1.40/2.10/3.90 queue_ms=0.01/0.03/0.40 slow=0 slow_capture=0 slow_slot=0 slow_encode=0 slow_queue=0"
    " | client: idr_requests=1 rfi_requests=3 rfi_fallbacks=1 fec_reports=4 unrecoverable=1 lost_packets=57 worst_loss_pct=41.6 loss_stats=0 loss_stats_lost=0"
  );
}

TEST(ParallaxStreamStatsLineTest, SessionTotalLineOfAStillSession) {
  // Nothing moved: no keyframe after the first interval, no late frame, no report from the client
  stats::report_t report;
  report.session = 12;
  report.seconds = 183.26;
  report.width = 2560;
  report.height = 1440;
  report.framerate_mfps = 119880;
  report.bitrate_kbps = 39500;
  report.shared_by = 2;
  report.capture[stats::cap_idle_timeouts] = 870;
  report.count[stats::enc_repeat] = 4398;
  report.count[stats::snd_frames] = 4398;
  report.count[stats::snd_packets] = 8796;
  report.count[stats::snd_video_bytes] = 4398000;
  report.count[stats::snd_wire_bytes] = 12384768;
  report.spread[stats::spr_frame_bytes] = {4398, 4398000, 1000, 1000};
  report.spread[stats::spr_send_ns] = {4398, 439800000, 50000, 400000};
  report.spread[stats::spr_gap_ns] = {4397, 183250000000, 41000000, 42500000};

  EXPECT_EQ(
    stats::format(report, true),
    "Stream statistics, session total: session=12 secs=183.3 mode=2560x1440@119.88 target_mbps=39.5 timing=upstream spread_pct=0"
    " | capture: frames=0 fps=0.0 paced=0 groups=0 late=0 late_ms=- skipped=0 paused=0 behind=0 idle=870 overshoot_ms=- shared_by=2"
    " | encode: frames=4398 new=0 repeat=4398 on_request=0 early_drop=0 snapped=0 snap_ms=- resets=0 starts=0 slot_drop=0 regrid=0 offset_ms=-"
    " | send: frames=4398 fps=24.0 video_mbps=0.2 wire_mbps=0.5 frame_kb=1.0/1.0/1.0 packets=8796 idr=0 idr_kb=- rfi=0 fec_skipped=0 send_ms=0.05/0.10/0.40 gap_ms=41.00/41.68/42.50 host_ms=- spread=0 spread_cut=0 spread_fallback=0"
    " | split: stamped=0 unstamped=0 capture_ms=- slot_ms=- encode_ms=- queue_ms=- slow=0 slow_capture=0 slow_slot=0 slow_encode=0 slow_queue=0"
    " | client: idr_requests=0 rfi_requests=0 rfi_fallbacks=0 fec_reports=0 unrecoverable=0 lost_packets=0 worst_loss_pct=- loss_stats=0 loss_stats_lost=0"
  );
}

TEST(ParallaxStreamStatsLineTest, NoTimeGivesNoRates) {
  stats::report_t report;
  report.session = 3;
  report.count[stats::snd_frames] = 1;
  report.count[stats::snd_video_bytes] = 1000;

  const auto line = stats::format(report, true);
  EXPECT_NE(line.find(" secs=0.0 "), std::string::npos);
  EXPECT_NE(line.find(" send: frames=1 fps=0.0 video_mbps=0.0 wire_mbps=0.0 "), std::string::npos);
}

TEST(ParallaxStreamStatsLineTest, ATinyNegativeValueIsZero) {
  stats::report_t report;
  report.spread[stats::spr_snap_ns] = {2, -2000, -1500, -500};

  const auto line = stats::format(report, false);
  EXPECT_NE(line.find(" snap_ms=0.00/0.00/0.00 "), std::string::npos);
}

TEST(ParallaxStreamStatsLineTest, TheLinesReachTheLogAtInfo) {
  stats::session_stats_t session;
  session.begin(true, 1280, 720, 59940, 9500);
  send_frame(session, 0ms, 1ms, 5000, true);

  session.log_if_due(at(10s));
  session.log_if_due(at(20s));
  const auto number = std::to_string(session.number());
  const auto head = "session=" + number + " secs=20.0 mode=1280x720@59.94 target_mbps=9.5 timing=upstream spread_pct=0 | capture: ";
  EXPECT_TRUE(log_checker::line_starts_with(log_file, "Info: Stream statistics: " + head));

  send_frame(session, 21s, 1ms, 5000);
  session.log_total();
  EXPECT_TRUE(log_checker::line_starts_with(log_file, "Info: Stream statistics, session total: session=" + number + " secs=21.0 mode=1280x720@59.94 "));

  // Once only
  EXPECT_FALSE(session.enabled());
}

TEST(ParallaxStreamStatsLineTest, DisabledWritesNothingToTheLog) {
  stats::session_stats_t session;
  session.begin(false, 1281, 721, 59940, 9500);
  send_frame(session, 0ms, 1ms, 5000, true);

  session.log_if_due(at(20s));
  session.log_total();
  EXPECT_FALSE(log_checker::line_contains(log_file, "mode=1281x721@"));
}
