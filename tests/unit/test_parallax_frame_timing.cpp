/**
 * @file tests/unit/test_parallax_frame_timing.cpp
 * @brief Parallax Streamer: tests for the `capture` frame timing rule, beside a model of the encode loop's own rule.
 *
 * Author: Lorenzo Araujo
 * Created: 2026-11-19
 *
 * Every case is a list of capture times. It is run through the `capture` rule (src/parallax_frame_timing.h) and
 * through a model of what encode_run() in src/video.cpp does with the same times when `parallax_frame_timing` is
 * `upstream`, so that a case says what each rule does with it. Frames the encode loop encodes without an image
 * (the minimum-rate repeats, a keyframe on request) carry no timestamp and reach neither rule.
 */
#include "../tests_common.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <random>
#include <vector>

#include <src/parallax_frame_timing.h>

using namespace std::chrono_literals;
namespace timing = parallax_frame_timing;

namespace {
  using ns = std::chrono::nanoseconds;

  // The frame interval of a 90 fps stream as encode_run() computes it (the rate is in 1/1000 fps)
  constexpr ns interval = ns {1000ms} * 1000 / 90000;

  // A fixed point in time well away from zero, as a running clock is
  timing::time_point at(ns offset) {
    return timing::time_point {std::chrono::duration_cast<timing::time_point::duration>(1000s + offset)};
  }

  ns percent(int value) {
    return interval * value / 100;
  }

  // What a rule did with a run of captured frames
  struct outcome_t {
    std::vector<std::optional<ns>> timestamps;  // per frame: the timestamp it was encoded with, or nothing when dropped
    int encoded = 0;
    int dropped = 0;
    int grid_set = 0;  // upstream: resets; capture: grid set
    int snapped = 0;  // upstream only: timestamps replaced by the grid's
    ns largest_shift {0};  // the largest distance between a frame's timestamp and its capture time
    ns smallest_offset {ns::max()};  // capture only: offsets of the frames that took a slot
    ns largest_offset {ns::min()};
    ns last_offset {0};
  };

  // encode_run()'s own timing (src/video.cpp): the grid starts at the clock's zero, a frame within a quarter
  // interval of the grid gets the grid's time, a later one moves the grid, an earlier one is dropped
  outcome_t upstream_rule(const std::vector<ns> &frames, ns frame_interval = interval) {
    outcome_t outcome;
    timing::time_point grid;
    const auto threshold = frame_interval / 4;

    for (const auto frame : frames) {
      const auto captured = at(frame);
      const auto diff = captured - grid;

      if (diff < -threshold) {
        ++outcome.dropped;
        outcome.timestamps.emplace_back(std::nullopt);
        continue;
      }

      auto timestamp = captured;
      if (diff < threshold) {
        timestamp = grid;
        ++outcome.snapped;
      } else {
        grid = captured;
        ++outcome.grid_set;
      }
      grid += frame_interval;

      ++outcome.encoded;
      outcome.timestamps.emplace_back(timestamp - at(0ns));
      outcome.largest_shift = std::max(outcome.largest_shift, std::chrono::abs(std::chrono::duration_cast<ns>(timestamp - captured)));
    }
    return outcome;
  }

  outcome_t capture_rule(const std::vector<ns> &frames, ns frame_interval = interval) {
    outcome_t outcome;
    timing::capture_timing_t rule {frame_interval};

    for (const auto frame : frames) {
      const auto captured = at(frame);
      const auto decision = rule.frame(captured);

      if (!decision.encode) {
        ++outcome.dropped;
        outcome.timestamps.emplace_back(std::nullopt);
        continue;
      }

      ++outcome.encoded;
      outcome.timestamps.emplace_back(decision.timestamp - at(0ns));
      outcome.largest_shift = std::max(outcome.largest_shift, std::chrono::abs(std::chrono::duration_cast<ns>(decision.timestamp - captured)));
      if (decision.grid_set) {
        ++outcome.grid_set;
      } else {
        outcome.smallest_offset = std::min(outcome.smallest_offset, decision.offset);
        outcome.largest_offset = std::max(outcome.largest_offset, decision.offset);
        outcome.last_offset = decision.offset;
      }
    }
    return outcome;
  }

  // Frames on the cadence of `period`, from `first` on
  std::vector<ns> cadence(int count, ns period = interval, ns first = 0ns) {
    std::vector<ns> frames;
    frames.reserve(count);
    for (int x = 0; x < count; ++x) {
      frames.push_back(first + period * x);
    }
    return frames;
  }

  // 40 frames on the cadence, the one of slot 10 late by `late_percent` of an interval. A frame that is late by
  // a whole interval or more means that nothing was captured for the slot after it either.
  std::vector<ns> one_late_frame(int late_percent) {
    std::vector<ns> frames = cadence(10);
    frames.push_back(interval * 10 + percent(late_percent));
    for (int slot = 11 + late_percent / 100; slot < 40; ++slot) {
      frames.push_back(interval * slot);
    }
    return frames;
  }

  // What capture hands on when it takes, once per frame interval, the newest picture of a source that changes
  // every `period` (a display faster than the stream, or a pointer that moves over a still screen): the
  // picture's own time, and nothing when there is no new one
  std::vector<ns> newest_at_each_grab(int grabs, ns period, ns first_grab) {
    std::vector<ns> frames;
    std::optional<ns> last;
    for (int x = 0; x < grabs; ++x) {
      const auto grab = first_grab + interval * x;
      const auto newest = period * (grab / period);
      if (!last || newest != *last) {
        frames.push_back(newest);
        last = newest;
      }
    }
    return frames;
  }

  // A frame's time, when it was encoded
  ns stamp(const outcome_t &outcome, std::size_t frame) {
    EXPECT_TRUE(outcome.timestamps.at(frame).has_value());
    return outcome.timestamps.at(frame).value_or(ns::min());
  }
}  // namespace

TEST(ParallaxFrameTimingTest, TheIntervalIsTheEncodeLoops) {
  EXPECT_EQ(interval, 11111111ns);
}

TEST(ParallaxFrameTimingTest, ASteadyCadenceIsKeptWithItsOwnTimes) {
  const auto frames = cadence(900);

  const auto capture = capture_rule(frames);
  EXPECT_EQ(capture.encoded, 900);
  EXPECT_EQ(capture.dropped, 0);
  EXPECT_EQ(capture.grid_set, 1);  // the first frame
  EXPECT_EQ(capture.largest_shift, 0ns);
  EXPECT_EQ(capture.smallest_offset, 0ns);
  EXPECT_EQ(capture.largest_offset, 0ns);

  // Upstream's rule keeps them all too, each on its grid time (which is its own time here)
  const auto upstream = upstream_rule(frames);
  EXPECT_EQ(upstream.encoded, 900);
  EXPECT_EQ(upstream.dropped, 0);
  EXPECT_EQ(upstream.grid_set, 1);
  EXPECT_EQ(upstream.snapped, 899);
  EXPECT_EQ(upstream.largest_shift, 0ns);
}

TEST(ParallaxFrameTimingTest, TheFirstFrameSetsTheGrid) {
  timing::capture_timing_t rule {interval};
  EXPECT_FALSE(rule.next_slot());

  const auto decision = rule.frame(at(3ms));
  EXPECT_TRUE(decision.encode);
  EXPECT_TRUE(decision.grid_set);
  EXPECT_EQ(decision.offset, 0ns);
  EXPECT_EQ(decision.timestamp, at(3ms));
  ASSERT_TRUE(rule.next_slot());
  EXPECT_EQ(*rule.next_slot(), at(3ms + interval));
}

TEST(ParallaxFrameTimingTest, AKeptFrameAlwaysHasItsOwnCaptureTime) {
  // Whatever the rule decides, it never hands out another time than the frame's
  std::mt19937 random {7};
  std::vector<ns> frames;
  ns time {0};
  for (int x = 0; x < 2000; ++x) {
    time += ns {(std::int64_t) (random() % 30000000)};  // 0 to 30 ms after the frame before
    frames.push_back(time);
  }

  const auto capture = capture_rule(frames);
  EXPECT_EQ(capture.largest_shift, 0ns);
  EXPECT_GT(capture.dropped, 0);
  EXPECT_GT(capture.grid_set, 1);
  for (std::size_t x = 0; x < frames.size(); ++x) {
    if (capture.timestamps[x]) {
      EXPECT_EQ(*capture.timestamps[x], frames[x]);
    }
  }
}

TEST(ParallaxFrameTimingTest, JitterOfFortyPercentDropsNothingOnceTheGridHasSettled) {
  // 20 runs of 60 seconds at 90 fps, every frame up to 40 % of an interval early or late (the first one too, so
  // the grid starts up to 40 % off the frames' middle)
  constexpr int settle = 64;
  int capture_dropped_at_start = 0;
  int capture_runs_with_a_drop = 0;
  int upstream_dropped = 0;
  int upstream_resets = 0;

  for (std::uint32_t run = 0; run < 20; ++run) {
    std::mt19937 random {20261119 + run};
    std::vector<ns> frames;
    for (int x = 0; x < 5400; ++x) {
      const auto jitter_percent_x100 = (std::int64_t) (random() % 8001) - 4000;
      frames.push_back(interval * x + interval * jitter_percent_x100 / 10000);
    }

    const auto capture = capture_rule(frames);
    EXPECT_EQ(capture.largest_shift, 0ns) << "run " << run;
    int at_start = 0;
    for (int x = 0; x < 5400; ++x) {
      if (!capture.timestamps[x]) {
        // A drop can only be one of the first frames, before the grid has found the frames' middle
        EXPECT_LT(x, settle) << "run " << run;
        ++at_start;
      }
    }
    capture_dropped_at_start += at_start;
    capture_runs_with_a_drop += at_start ? 1 : 0;
    // The frame after a dropped one can be a whole interval after the slot that stayed free: the grid is then set again
    EXPECT_LE(capture.grid_set, 1 + at_start) << "run " << run;

    // Upstream's rule on the same frames: it drops some all the way through, moves its grid often, and the rest
    // carry a grid time up to a quarter interval from their own
    const auto upstream = upstream_rule(frames);
    EXPECT_GT(upstream.dropped, 100) << "run " << run;
    EXPECT_LE(upstream.largest_shift, interval / 4) << "run " << run;
    upstream_dropped += upstream.dropped;
    upstream_resets += upstream.grid_set;
  }

  EXPECT_LE(capture_dropped_at_start, 20);
  std::cout << "      jitter of 40 %, 20 runs of 5400 frames: capture dropped " << capture_dropped_at_start << " (all in a run's first " << settle << " frames, in "
            << capture_runs_with_a_drop << " runs); upstream dropped " << upstream_dropped << ", moved its grid " << upstream_resets << " times" << std::endl;
}

TEST(ParallaxFrameTimingTest, OneFrameLateByThirtyPercentCostsNoFrame) {
  const auto frames = one_late_frame(30);
  ASSERT_EQ(frames.size(), 40u);

  const auto capture = capture_rule(frames);
  EXPECT_EQ(capture.encoded, 40);
  EXPECT_EQ(capture.dropped, 0);
  EXPECT_EQ(capture.grid_set, 1);  // the grid was not moved to the late frame
  EXPECT_EQ(capture.largest_shift, 0ns);
  EXPECT_EQ(capture.largest_offset, percent(30));
  // The frames after it are on their slots but for the small share the grid followed the late one by
  EXPECT_GE(capture.smallest_offset, -percent(30) / 11);

  // Upstream's rule: the late frame moves the grid, the next frame (on time) is then early and dropped, and the
  // one after it moves the grid back
  const auto upstream = upstream_rule(frames);
  EXPECT_EQ(upstream.encoded, 39);
  EXPECT_EQ(upstream.dropped, 1);
  EXPECT_FALSE(upstream.timestamps[11].has_value());
  EXPECT_EQ(upstream.grid_set, 3);  // the first frame, the late one, the one after the dropped one
  EXPECT_EQ(upstream.snapped, 36);
}

TEST(ParallaxFrameTimingTest, OneFrameLateBySixtyPercentCostsNoFrame) {
  const auto frames = one_late_frame(60);

  const auto capture = capture_rule(frames);
  EXPECT_EQ(capture.encoded, 40);
  EXPECT_EQ(capture.dropped, 0);
  EXPECT_EQ(capture.grid_set, 1);
  EXPECT_EQ(capture.largest_shift, 0ns);
  EXPECT_EQ(capture.largest_offset, percent(60));

  const auto upstream = upstream_rule(frames);
  EXPECT_EQ(upstream.encoded, 39);
  EXPECT_EQ(upstream.dropped, 1);
  EXPECT_FALSE(upstream.timestamps[11].has_value());
  EXPECT_EQ(upstream.grid_set, 3);
}

TEST(ParallaxFrameTimingTest, AnyLatenessUnderAWholeIntervalCostsNoFrame) {
  for (const int late : {1, 10, 24, 25, 26, 40, 50, 74, 75, 76, 90, 99}) {
    const auto frames = one_late_frame(late);
    const auto capture = capture_rule(frames);
    EXPECT_EQ(capture.dropped, 0) << late << " %";
    EXPECT_EQ(capture.grid_set, 1) << late << " %";
    EXPECT_EQ(capture.largest_shift, 0ns) << late << " %";

    // Upstream's rule drops the frame after the late one from just over a quarter interval on
    const auto upstream = upstream_rule(frames);
    EXPECT_EQ(upstream.dropped, late > 25 ? 1 : 0) << late << " %";
  }
}

TEST(ParallaxFrameTimingTest, UpstreamsGridStaysShiftedAfterSomeLateFrames) {
  // Exactly a quarter interval late: nothing is dropped, but the grid has moved by it and every later
  // timestamp is the grid's, a quarter interval after the frame's capture time
  auto upstream = upstream_rule(one_late_frame(25));
  EXPECT_EQ(upstream.dropped, 0);
  EXPECT_EQ(upstream.grid_set, 2);
  EXPECT_EQ(stamp(upstream, 39) - interval * 39, percent(25));

  // Over three quarters late: the next frame is dropped and the grid stays where the late frame put it
  upstream = upstream_rule(one_late_frame(90));
  EXPECT_EQ(upstream.dropped, 1);
  EXPECT_EQ(upstream.grid_set, 2);
  EXPECT_EQ(stamp(upstream, 39) - interval * 39, -(interval - percent(90)));

  // The capture rule in both cases: every frame with its own time
  EXPECT_EQ(capture_rule(one_late_frame(25)).largest_shift, 0ns);
  EXPECT_EQ(capture_rule(one_late_frame(90)).largest_shift, 0ns);
}

TEST(ParallaxFrameTimingTest, AFrameLateByMoreThanAnIntervalSetsTheGridAgain) {
  // Slot 10's frame comes 120 % late: nothing was captured for slot 11 either
  const auto frames = one_late_frame(120);
  ASSERT_EQ(frames.size(), 39u);

  const auto capture = capture_rule(frames);
  EXPECT_EQ(capture.encoded, 39);
  EXPECT_EQ(capture.dropped, 0);
  EXPECT_EQ(capture.grid_set, 2);  // the first frame and the late one
  EXPECT_EQ(capture.largest_shift, 0ns);
  // The frames after it are on the display's cadence, 20 % of an interval before the new grid; the grid
  // comes back to them
  EXPECT_EQ(capture.smallest_offset, -percent(20));
  EXPECT_GT(capture.last_offset, -percent(1));

  // Upstream's rule drops nothing here either, but every later frame carries a time 20 % of an interval late
  const auto upstream = upstream_rule(frames);
  EXPECT_EQ(upstream.dropped, 0);
  EXPECT_EQ(upstream.grid_set, 2);
  EXPECT_EQ(stamp(upstream, 38) - interval * 39, percent(20));
}

TEST(ParallaxFrameTimingTest, ASecondFrameForAUsedSlotIsDropped) {
  // One more frame 30 % of an interval after slot 10's
  auto frames = cadence(40);
  frames.insert(frames.begin() + 11, interval * 10 + percent(30));

  auto capture = capture_rule(frames);
  EXPECT_EQ(capture.encoded, 40);
  EXPECT_EQ(capture.dropped, 1);
  EXPECT_FALSE(capture.timestamps[11].has_value());
  EXPECT_EQ(capture.grid_set, 1);
  EXPECT_EQ(capture.largest_offset, 0ns);  // the grid did not move

  auto upstream = upstream_rule(frames);
  EXPECT_EQ(upstream.encoded, 40);
  EXPECT_EQ(upstream.dropped, 1);
  EXPECT_FALSE(upstream.timestamps[11].has_value());

  // 60 % after: it is nearer to slot 11, takes it, and slot 11's own frame is the second one
  frames = cadence(40);
  frames.insert(frames.begin() + 11, interval * 10 + percent(60));

  capture = capture_rule(frames);
  EXPECT_EQ(capture.encoded, 40);
  EXPECT_EQ(capture.dropped, 1);
  EXPECT_TRUE(capture.timestamps[11].has_value());
  EXPECT_FALSE(capture.timestamps[12].has_value());
  EXPECT_EQ(capture.grid_set, 1);
}

TEST(ParallaxFrameTimingTest, TwiceTheRateIsCutToTheRate) {
  // 20 seconds of frames half an interval apart
  const auto frames = cadence(3600, interval / 2);

  const auto capture = capture_rule(frames);
  EXPECT_EQ(capture.encoded, 1800);
  EXPECT_EQ(capture.dropped, 1800);
  EXPECT_EQ(capture.largest_shift, 0ns);

  const auto upstream = upstream_rule(frames);
  EXPECT_EQ(upstream.encoded, 1800);
  EXPECT_EQ(upstream.dropped, 1800);
}

TEST(ParallaxFrameTimingTest, ADisplaySlightlySlowerThanTheNominalRateDropsNothing) {
  // 60 seconds of a display at 89.9 Hz for a 90 fps stream
  const auto frames = cadence(5394, ns {1s} * 10 / 899);

  const auto capture = capture_rule(frames);
  EXPECT_EQ(capture.encoded, 5394);
  EXPECT_EQ(capture.dropped, 0);
  EXPECT_EQ(capture.grid_set, 1);
  // The grid follows: each frame ends up a steady 64 x the display's drift per frame after its slot (0.79 ms)
  EXPECT_GT(capture.last_offset, 780us);
  EXPECT_LT(capture.last_offset, 800us);
  EXPECT_GT(capture.smallest_offset, 0ns);
  EXPECT_LT(capture.largest_offset, 800us);

  // Upstream's rule drops nothing either, but restarts its grid each time the drift reaches a quarter interval
  // (every 225 frames or so), and until then the timestamps run up to a quarter interval off
  const auto upstream = upstream_rule(frames);
  EXPECT_EQ(upstream.dropped, 0);
  EXPECT_EQ(upstream.grid_set, 24);
  EXPECT_GT(upstream.largest_shift, percent(24));
}

TEST(ParallaxFrameTimingTest, ADisplaySlightlyFasterThanTheNominalRateDropsNothing) {
  // 60 seconds of a display at 90.1 Hz for a 90 fps stream
  const auto frames = cadence(5406, ns {1s} * 10 / 901);

  const auto capture = capture_rule(frames);
  EXPECT_EQ(capture.encoded, 5406);
  EXPECT_EQ(capture.dropped, 0);
  EXPECT_EQ(capture.grid_set, 1);
  EXPECT_LT(capture.last_offset, -780us);
  EXPECT_GT(capture.last_offset, -800us);
  EXPECT_LT(capture.largest_offset, 0ns);
  EXPECT_GT(capture.smallest_offset, -800us);

  // Upstream's rule drops a frame each time the drift reaches a quarter interval, and restarts its grid from the
  // next one: 23 frames in the minute, where the display has only 6 more than the nominal rate
  const auto upstream = upstream_rule(frames);
  EXPECT_EQ(upstream.dropped, 23);
  EXPECT_EQ(upstream.grid_set, 24);
  EXPECT_EQ(upstream.encoded, 5383);
}

TEST(ParallaxFrameTimingTest, TheRateIsCappedForASourceThatIsClearlyFaster) {
  // The grid follows a source up to 1 / 128 (0.78 %) faster than the nominal rate without a drop: 90.7 Hz
  auto capture = capture_rule(cadence(5442, ns {1s} * 10 / 907));
  EXPECT_EQ(capture.dropped, 0);
  EXPECT_GT(capture.smallest_offset, -interval / 2);

  // Beyond that it does not: of 91 Hz (60 frames a minute over the nominal 5400) it keeps about the nominal count
  capture = capture_rule(cadence(5460, ns {1s} / 91));
  EXPECT_EQ(capture.dropped, 48);
  EXPECT_EQ(capture.encoded, 5412);
  EXPECT_LE(capture.encoded, 5400 + 5400 / 128);
  EXPECT_EQ(capture.largest_shift, 0ns);

  // Upstream's rule on the same 91 Hz: 227 dropped, far more than the 60 the rate asks for
  const auto upstream = upstream_rule(cadence(5460, ns {1s} / 91));
  EXPECT_EQ(upstream.dropped, 227);
}

TEST(ParallaxFrameTimingTest, SixtyFramesASecondOnANinetyHertzDisplay) {
  // A frame every 1.5 intervals: every other one is half an interval after a slot, the next a whole one
  const auto frames = cadence(600, ns {1s} / 60);

  const auto capture = capture_rule(frames);
  EXPECT_EQ(capture.encoded, 600);
  EXPECT_EQ(capture.dropped, 0);
  EXPECT_EQ(capture.largest_shift, 0ns);
  EXPECT_EQ(capture.grid_set, 200);

  const auto upstream = upstream_rule(frames);
  EXPECT_EQ(upstream.encoded, 600);
  EXPECT_EQ(upstream.dropped, 0);
  EXPECT_EQ(upstream.grid_set, 600);  // every frame moves its grid
}

TEST(ParallaxFrameTimingTest, TheNewestPictureOfAFasterDisplayAtEachGrab) {
  // A 120 Hz display captured for a 90 fps stream: capture takes the newest picture once per interval, so the
  // pictures' own times are 8.3, 8.3 and 16.7 ms apart, 90 a second. From several starting points:
  for (const auto first_grab : {0ms, 1ms, 3ms, 5ms, 7ms}) {
    const auto frames = newest_at_each_grab(900, ns {1s} / 120, first_grab);
    ASSERT_EQ(frames.size(), 900u);

    const auto capture = capture_rule(frames);
    EXPECT_EQ(capture.dropped, 0) << first_grab.count() << " ms";
    EXPECT_EQ(capture.encoded, 900) << first_grab.count() << " ms";
    EXPECT_EQ(capture.largest_shift, 0ns);

    // Upstream's rule drops every third of them
    const auto upstream = upstream_rule(frames);
    EXPECT_EQ(upstream.dropped, 300) << first_grab.count() << " ms";
    EXPECT_EQ(upstream.snapped, 0);
  }
}

TEST(ParallaxFrameTimingTest, APointerThatMovesOverAStillScreen) {
  // A pointer reported every 8 ms (125 a second) is a frame of its own each time capture looks: times 8 or
  // 16 ms apart, 90 a second
  for (const auto first_grab : {0ms, 1ms, 3ms, 5ms, 7ms}) {
    const auto frames = newest_at_each_grab(900, 8ms, first_grab);
    ASSERT_EQ(frames.size(), 900u);

    const auto capture = capture_rule(frames);
    EXPECT_EQ(capture.dropped, 0) << first_grab.count() << " ms";
    EXPECT_EQ(capture.largest_shift, 0ns);

    // Upstream's rule drops more than a third of them
    const auto upstream = upstream_rule(frames);
    EXPECT_GE(upstream.dropped, 349) << first_grab.count() << " ms";
    EXPECT_LE(upstream.dropped, 350) << first_grab.count() << " ms";
  }

  // A pointer reported every millisecond: both rules keep every frame
  const auto frames = newest_at_each_grab(900, 1ms, 300us);
  EXPECT_EQ(capture_rule(frames).dropped, 0);
  EXPECT_EQ(upstream_rule(frames).dropped, 0);
}

TEST(ParallaxFrameTimingTest, AfterAPauseTheGridStartsAtTheNextFrame) {
  // Ten frames, then nothing new for 170 ms: the encode loop encodes the last picture again at its minimum rate
  // (three repeats here, none of which reaches the rule), then frames come again on another phase
  auto frames = cadence(10);
  const auto resumed = interval * 9 + 170ms + 3ms;
  for (int x = 0; x < 20; ++x) {
    frames.push_back(resumed + interval * x);
  }

  const auto capture = capture_rule(frames);
  EXPECT_EQ(capture.encoded, 30);
  EXPECT_EQ(capture.dropped, 0);
  EXPECT_EQ(capture.grid_set, 2);  // the first frame, and the first after the pause
  EXPECT_EQ(capture.largest_shift, 0ns);
  EXPECT_EQ(capture.smallest_offset, 0ns);
  EXPECT_EQ(capture.largest_offset, 0ns);

  const auto upstream = upstream_rule(frames);
  EXPECT_EQ(upstream.encoded, 30);
  EXPECT_EQ(upstream.grid_set, 2);
}

TEST(ParallaxFrameTimingTest, FramesWithoutAnImageDoNotUseASlot) {
  // A keyframe on request with no new image waiting, and the minimum-rate repeats, are encoded from the last
  // image without a timestamp: encode_run() does not ask the rule about them, so the rule's grid is where it
  // was and the next captured frame is judged as if they had not been
  timing::capture_timing_t rule {interval};
  for (int x = 0; x < 5; ++x) {
    EXPECT_TRUE(rule.frame(at(interval * x)).encode);
  }
  const auto before = rule.next_slot();

  // (a keyframe is encoded here from the last image, 3 ms after frame 4: no call)

  EXPECT_EQ(rule.next_slot(), before);
  const auto next = rule.frame(at(interval * 5));
  EXPECT_TRUE(next.encode);
  EXPECT_FALSE(next.grid_set);
  EXPECT_EQ(next.offset, 0ns);
  EXPECT_EQ(next.timestamp, at(interval * 5));
}

TEST(ParallaxFrameTimingTest, ADroppedFrameLeavesTheGridWhereItWas) {
  // A requested keyframe is not lost with a dropped frame (the encoder keeps the request until it encodes); the
  // rule's part is that the drop changes nothing for the frame that follows
  timing::capture_timing_t rule {interval};
  EXPECT_TRUE(rule.frame(at(0ns)).encode);
  const auto before = rule.next_slot();

  const auto second = rule.frame(at(percent(30)));
  EXPECT_FALSE(second.encode);
  EXPECT_EQ(second.offset, percent(30) - interval);
  EXPECT_EQ(second.timestamp, at(percent(30)));
  EXPECT_EQ(rule.next_slot(), before);

  const auto next = rule.frame(at(interval));
  EXPECT_TRUE(next.encode);
  EXPECT_EQ(next.offset, 0ns);
}

TEST(ParallaxFrameTimingTest, TheEdgesOfASlot) {
  // Exactly half an interval early still belongs to the next free slot; one nanosecond more does not
  timing::capture_timing_t rule {interval};
  rule.frame(at(0ns));
  EXPECT_TRUE(rule.frame(at(interval - interval / 2)).encode);

  timing::capture_timing_t other {interval};
  other.frame(at(0ns));
  EXPECT_FALSE(other.frame(at(interval - interval / 2 - 1ns)).encode);

  // One nanosecond under a whole interval late takes the slot; a whole interval sets the grid again
  timing::capture_timing_t late {interval};
  late.frame(at(0ns));
  auto decision = late.frame(at(interval * 2 - 1ns));
  EXPECT_TRUE(decision.encode);
  EXPECT_FALSE(decision.grid_set);
  EXPECT_EQ(decision.offset, interval - 1ns);

  timing::capture_timing_t gap {interval};
  gap.frame(at(0ns));
  decision = gap.frame(at(interval * 2));
  EXPECT_TRUE(decision.encode);
  EXPECT_TRUE(decision.grid_set);
  EXPECT_EQ(*gap.next_slot(), at(interval * 3));
}

TEST(ParallaxFrameTimingTest, TheGridFollowsByTheMeanAtFirstAndThenByASixtyFourth) {
  timing::capture_timing_t rule {interval};
  rule.frame(at(0ns));

  // The first frame after the grid was set: half of its offset
  auto decision = rule.frame(at(interval + 640us));
  EXPECT_EQ(decision.offset, 640us);
  EXPECT_EQ(*rule.next_slot(), at(interval * 2 + 320us));

  // The second: a third
  decision = rule.frame(at(interval * 2 + 320us + 300us));
  EXPECT_EQ(decision.offset, 300us);
  EXPECT_EQ(*rule.next_slot(), at(interval * 3 + 320us + 100us));

  // Long after: a sixty-fourth, so one late frame hardly moves it
  timing::capture_timing_t settled {interval};
  for (int x = 0; x < 200; ++x) {
    settled.frame(at(interval * x));
  }
  decision = settled.frame(at(interval * 200 + 6400us));
  EXPECT_EQ(decision.offset, 6400us);
  EXPECT_EQ(*settled.next_slot(), at(interval * 201 + 100us));
}

TEST(ParallaxFrameTimingTest, AnIntervalOfZeroKeepsEveryFrame) {
  timing::capture_timing_t rule {0ns};
  for (const auto time : {0ms, 1ms, 1ms, 500ms}) {
    const auto decision = rule.frame(at(time));
    EXPECT_TRUE(decision.encode);
    EXPECT_FALSE(decision.grid_set);
    EXPECT_EQ(decision.timestamp, at(time));
  }
}

TEST(ParallaxFrameTimingTest, TheConfigValues) {
  EXPECT_EQ(timing::parse_mode("upstream"), timing::mode_e::upstream);
  EXPECT_EQ(timing::parse_mode("capture"), timing::mode_e::capture);
  EXPECT_FALSE(timing::parse_mode(""));
  EXPECT_FALSE(timing::parse_mode("Capture"));
  EXPECT_FALSE(timing::parse_mode("capture "));
  EXPECT_FALSE(timing::parse_mode("enabled"));

  EXPECT_EQ(timing::mode_from_view("capture"), timing::mode_e::capture);
  EXPECT_EQ(timing::mode_from_view("upstream"), timing::mode_e::upstream);
  // Anything else is upstream's timing
  EXPECT_EQ(timing::mode_from_view("something"), timing::mode_e::upstream);

  EXPECT_EQ(timing::to_view(timing::mode_e::upstream), "upstream");
  EXPECT_EQ(timing::to_view(timing::mode_e::capture), "capture");
}
