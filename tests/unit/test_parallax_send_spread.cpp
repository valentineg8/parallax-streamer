/**
 * @file tests/unit/test_parallax_send_spread.cpp
 * @brief Parallax Streamer: tests for the schedule of a spread frame's sends (`parallax_send_spread`).
 *
 * Author: Lorenzo Araujo
 * Created: 2026-11-19
 *
 * The numbers are those of a 90 fps stream with packets of 1392 bytes: the send thread's block is 1408 bytes, its
 * own limit 71 packets per millisecond (80 % of 1 Gbps) and its largest send 46 packets (under 64 KiB). A frame
 * of the mean size at 79 Mb/s is 80 data packets and 16 of parity.
 */
#include "../tests_common.h"

#include <chrono>
#include <cstddef>
#include <utility>
#include <vector>

#include <src/parallax_send_spread.h>

using namespace std::chrono_literals;
namespace spread = parallax_send_spread;

namespace {
  using ns = std::chrono::nanoseconds;

  constexpr std::size_t blocksize = 1408;
  constexpr std::size_t pace_packets_per_ms = 71;
  constexpr std::size_t pace_batch_packets = 46;
  constexpr ns interval = 11111111ns;

  spread::schedule_t plan(std::size_t packets, int share) {
    return spread::plan(packets, interval, share, pace_packets_per_ms, pace_batch_packets);
  }

  // The sends of a frame as the send thread makes them: one whenever `batch` packets of a FEC block are ready, and
  // one at each block's end; each with the packets sent before it and its due time
  struct send_t {
    std::size_t sent_before;
    std::size_t packets;
    ns due;
  };

  std::vector<send_t> sends(const spread::schedule_t &schedule, const std::vector<std::size_t> &blocks, std::size_t batch) {
    std::vector<send_t> result;
    std::size_t sent = 0;
    for (const auto block : blocks) {
      std::size_t next = 0;
      for (std::size_t x = 0; x < block; ++x) {
        if (x - next + 1 >= batch || x + 1 == block) {
          const auto count = x - next + 1;
          result.push_back({sent, count, schedule.due(sent)});
          sent += count;
          next = x + 1;
        }
      }
    }
    return result;
  }

  // When the send thread's own limit lets a send go: a millisecond for every 71 packets sent before it
  ns own_pace(std::size_t sent_before) {
    return ns {1ms} * (std::int64_t) sent_before / (std::int64_t) pace_packets_per_ms;
  }
}  // namespace

TEST(ParallaxSendSpreadTest, APacketCountIsTheFecStepsCount) {
  // 80 packets of data, 20 % parity: 16
  EXPECT_EQ(spread::block_packets(80 * blocksize, blocksize, 20, 0), 96u);
  // A last packet that is not full is a packet
  EXPECT_EQ(spread::block_packets(79 * blocksize + 1, blocksize, 20, 0), 96u);
  // Parity is rounded up: 81 packets, 16.2 of parity
  EXPECT_EQ(spread::block_packets(81 * blocksize, blocksize, 20, 0), 81u + 17u);
  // The client's minimum of parity packets
  EXPECT_EQ(spread::block_packets(5 * blocksize, blocksize, 20, 4), 5u + 4u);
  EXPECT_EQ(spread::block_packets(80 * blocksize, blocksize, 20, 4), 96u);
  // FEC switched off for a frame (more than four blocks): no parity, the minimum does not apply
  EXPECT_EQ(spread::block_packets(900 * blocksize, blocksize, 0, 4), 900u);
  // Nothing to divide by
  EXPECT_EQ(spread::block_packets(1000, 0, 20, 0), 0u);
}

TEST(ParallaxSendSpreadTest, TheFrameInterval) {
  EXPECT_EQ(spread::frame_interval(90000), 11111111ns);
  EXPECT_EQ(spread::frame_interval(60000), 16666666ns);
  EXPECT_EQ(spread::frame_interval(59940), 16683350ns);
  EXPECT_EQ(spread::frame_interval(0), 0ns);
  EXPECT_EQ(spread::frame_interval(-1), 0ns);
}

TEST(ParallaxSendSpreadTest, ZeroIsNotUsed) {
  const auto schedule = plan(96, 0);
  EXPECT_EQ(schedule.kind, spread::kind_e::off);
  EXPECT_FALSE(schedule.spread());
  EXPECT_EQ(schedule.batch_packets, 0u);
  EXPECT_EQ(schedule.due(0), 0ns);
  EXPECT_EQ(schedule.due(50), 0ns);

  // A schedule nobody planned is the same
  const spread::schedule_t none;
  EXPECT_EQ(none.kind, spread::kind_e::off);
  EXPECT_FALSE(none.spread());
  EXPECT_EQ(none.due(10), 0ns);

  // So are a negative share, no interval, no packets and no limits
  EXPECT_EQ(plan(96, -5).kind, spread::kind_e::off);
  EXPECT_EQ(spread::plan(96, 0ns, 25, pace_packets_per_ms, pace_batch_packets).kind, spread::kind_e::off);
  EXPECT_EQ(plan(0, 25).kind, spread::kind_e::off);
  EXPECT_EQ(spread::plan(96, interval, 25, 0, pace_batch_packets).kind, spread::kind_e::off);
  EXPECT_EQ(spread::plan(96, interval, 25, pace_packets_per_ms, 0).kind, spread::kind_e::off);
}

TEST(ParallaxSendSpreadTest, AMeanFrameOverAQuarterOfTheInterval) {
  // 96 packets over 25 % of 11.1 ms = 2.78 ms; five steps of at least half a millisecond fit: 20 packets each
  const auto schedule = plan(96, 25);
  ASSERT_TRUE(schedule.spread());
  EXPECT_EQ(schedule.packets, 96u);
  EXPECT_EQ(schedule.window, 2777777ns);
  EXPECT_EQ(schedule.batch_packets, 20u);

  const auto frame = sends(schedule, {96}, schedule.batch_packets);
  ASSERT_EQ(frame.size(), 5u);
  const std::vector<std::pair<std::size_t, ns>> expected = {{20, 0ns}, {20, 578703ns}, {20, 1157407ns}, {20, 1736110ns}, {16, 2314814ns}};
  for (std::size_t x = 0; x < frame.size(); ++x) {
    EXPECT_EQ(frame[x].packets, expected[x].first) << "send " << x;
    EXPECT_EQ(frame[x].due, expected[x].second) << "send " << x;
  }

  // Without the option the same frame is two sends of 46 at once and one of 4 after 1.3 ms
  const auto as_before = sends(plan(96, 0), {96}, pace_batch_packets);
  ASSERT_EQ(as_before.size(), 3u);
  EXPECT_EQ(as_before[0].packets, 46u);
  EXPECT_EQ(as_before[1].packets, 46u);
  EXPECT_EQ(as_before[2].packets, 4u);
  EXPECT_EQ(own_pace(as_before[2].sent_before), 1295774ns);
}

TEST(ParallaxSendSpreadTest, AMeanFrameOverHalfAndOverTheWholeInterval) {
  // 50 %: 5.56 ms, eleven steps, 9 packets each
  auto schedule = plan(96, 50);
  ASSERT_TRUE(schedule.spread());
  EXPECT_EQ(schedule.window, 5555555ns);
  EXPECT_EQ(schedule.batch_packets, 9u);
  auto frame = sends(schedule, {96}, schedule.batch_packets);
  ASSERT_EQ(frame.size(), 11u);
  EXPECT_EQ(frame[1].due, 520833ns);
  EXPECT_EQ(frame.back().packets, 6u);
  EXPECT_EQ(frame.back().due, 5208332ns);

  // 100 %: 22 steps would be 5 packets each; a send is at least 8
  schedule = plan(96, 100);
  ASSERT_TRUE(schedule.spread());
  EXPECT_EQ(schedule.window, interval);
  EXPECT_EQ(schedule.batch_packets, spread::min_batch_packets);
  frame = sends(schedule, {96}, schedule.batch_packets);
  ASSERT_EQ(frame.size(), 12u);
  EXPECT_EQ(frame.back().due, 10185185ns);

  // More than 100 is 100
  EXPECT_EQ(plan(96, 250).window, interval);
}

TEST(ParallaxSendSpreadTest, AFrameTooLargeForItsShareIsNotSpread) {
  // A keyframe of 264 packets takes 3.7 ms at the send thread's own limit: more than 25 % of the interval
  auto schedule = plan(264, 25);
  EXPECT_EQ(schedule.kind, spread::kind_e::too_large);
  EXPECT_FALSE(schedule.spread());
  EXPECT_EQ(schedule.due(100), 0ns);

  // It fits 50 %
  schedule = plan(264, 50);
  ASSERT_TRUE(schedule.spread());
  EXPECT_EQ(schedule.batch_packets, 24u);

  // The largest frame that fits 25 % is 197 packets (2.775 ms at 71 a millisecond)
  EXPECT_TRUE(plan(197, 25).spread());
  EXPECT_EQ(plan(198, 25).kind, spread::kind_e::too_large);

  // A share too small for the mean frame spreads nothing of that size: 10 % is 1.1 ms, the frame needs 1.35 ms
  EXPECT_EQ(plan(96, 10).kind, spread::kind_e::too_large);
  EXPECT_TRUE(plan(96, 13).spread());

  // Even the whole interval does not hold a frame of 800 packets (11.3 ms)
  EXPECT_EQ(plan(800, 100).kind, spread::kind_e::too_large);
  EXPECT_TRUE(plan(788, 100).spread());
}

TEST(ParallaxSendSpreadTest, AFrameOfAFewPacketsIsSentAtOnce) {
  // A repeated frame is a packet or two and its parity
  for (const std::size_t packets : {1u, 3u, 8u, 16u}) {
    const auto schedule = plan(packets, 50);
    EXPECT_EQ(schedule.kind, spread::kind_e::small) << packets;
    EXPECT_FALSE(schedule.spread());
    EXPECT_EQ(schedule.due(packets - 1), 0ns);
  }
  EXPECT_TRUE(plan(17, 50).spread());

  // A share so short that it has one step: a frame that one send holds is sent at once too
  const auto schedule = plan(30, 4);  // 0.44 ms; 30 packets need 0.42 ms
  EXPECT_EQ(schedule.kind, spread::kind_e::small);
}

TEST(ParallaxSendSpreadTest, ASendIsNeverLargerThanTheSendThreadsOwn) {
  // 700 packets over the whole interval: 22 steps would be 32 packets each; with a send thread whose largest
  // send is 20 packets, 20
  const auto schedule = spread::plan(700, interval, 100, pace_packets_per_ms, 20);
  ASSERT_TRUE(schedule.spread());
  EXPECT_EQ(schedule.batch_packets, 20u);

  // And a limit under the smallest planned send wins over it
  EXPECT_EQ(spread::plan(96, interval, 100, pace_packets_per_ms, 4).batch_packets, 4u);
}

TEST(ParallaxSendSpreadTest, SeveralFecBlocksAreOneSchedule) {
  // A frame of two FEC blocks (132 packets each): a block's last send is smaller, the due times go on by the
  // frame's packets
  const auto schedule = plan(264, 50);
  ASSERT_TRUE(schedule.spread());
  const auto frame = sends(schedule, {132, 132}, schedule.batch_packets);
  ASSERT_EQ(frame.size(), 12u);
  EXPECT_EQ(frame[5].packets, 12u);  // 5 x 24 and the block's last 12
  EXPECT_EQ(frame[6].sent_before, 132u);
  EXPECT_EQ(frame[6].due, schedule.window * 132 / 264);
  EXPECT_EQ(frame.back().sent_before, 252u);
  EXPECT_LT(frame.back().due, schedule.window);
}

TEST(ParallaxSendSpreadTest, MorePacketsThanPlannedAreDueWithTheLast) {
  const auto schedule = plan(96, 25);
  EXPECT_EQ(schedule.due(95), 2748841ns);
  EXPECT_EQ(schedule.due(96), schedule.due(95));
  EXPECT_EQ(schedule.due(500), schedule.due(95));
  EXPECT_LT(schedule.due(500), schedule.window);
}

TEST(ParallaxSendSpreadTest, ASpreadFrameIsNeverFasterThanTheSendThreadsOwnLimitAndNeverLaterThanItsShare) {
  // Frames of 1 to 1200 packets (every seventh size) and every share, at 90 and at 60 fps
  int spread_frames = 0;
  int spread_sends = 0;
  for (const auto frame_interval : {11111111ns, 16666666ns}) {
    for (int share = 1; share <= 100; ++share) {
      for (std::size_t packets = 1; packets <= 1200; packets += 7) {
        const auto schedule = spread::plan(packets, frame_interval, share, pace_packets_per_ms, pace_batch_packets);
        if (!schedule.spread()) {
          EXPECT_EQ(schedule.due(packets - 1), 0ns);
          continue;
        }

        ASSERT_GE(schedule.batch_packets, spread::min_batch_packets);
        ASSERT_LE(schedule.batch_packets, pace_batch_packets);
        ASSERT_LT(schedule.batch_packets, packets);
        ASSERT_EQ(schedule.window, frame_interval * share / 100);

        ns before {-1};
        for (const auto &send : sends(schedule, {packets}, schedule.batch_packets)) {
          // After the send before it, within the share, and not before the send thread's own limit allows it
          ASSERT_GT(send.due, before) << packets << " packets, " << share << " %";
          ASSERT_LT(send.due, schedule.window) << packets << " packets, " << share << " %";
          ASSERT_GE(send.due, own_pace(send.sent_before)) << packets << " packets, " << share << " %";
          before = send.due;
          ++spread_sends;
        }
        ++spread_frames;
      }
    }
  }

  // The loops did look at spread frames
  EXPECT_GT(spread_frames, 10000);
  EXPECT_GT(spread_sends, 10 * spread_frames);
}

TEST(ParallaxSendSpreadTest, HowLongAFrameHoldsTheSendThread) {
  // The frame's last send is due this long after its first: the longest the next frame can wait behind it when
  // nothing ends the spread early. Under the share of the interval, by one step.
  auto frame = sends(plan(96, 25), {96}, plan(96, 25).batch_packets);
  EXPECT_EQ(frame.back().due, 2314814ns);
  frame = sends(plan(96, 50), {96}, plan(96, 50).batch_packets);
  EXPECT_EQ(frame.back().due, 5208332ns);
  frame = sends(plan(96, 100), {96}, plan(96, 100).batch_packets);
  EXPECT_EQ(frame.back().due, 10185185ns);

  // Between two sends of a spread frame (the wait the send thread is in when the next frame arrives): for the mean
  // frame 0.58 ms at 25 %, 0.52 ms at 50 %, 0.93 ms at 100 %
  EXPECT_EQ(plan(96, 25).due(20) - plan(96, 25).due(0), 578703ns);
  EXPECT_EQ(plan(96, 50).due(9) - plan(96, 50).due(0), 520833ns);
  EXPECT_EQ(plan(96, 100).due(8) - plan(96, 100).due(0), 925925ns);
}
