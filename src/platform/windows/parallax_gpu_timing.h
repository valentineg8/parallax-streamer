/**
 * @file src/platform/windows/parallax_gpu_timing.h
 * @brief Parallax Streamer: when the GPU ran the encoder's convert draws, for the stream statistics.
 *
 * Author: Lorenzo Araujo
 * Created: 2026-11-23
 *
 * Two D3D11 timestamp queries around the convert's draws, inside a disjoint query, on the encoder's own device
 * context (used only by the session's encode thread, which calls convert). They are read back at a later frame's
 * convert with D3D11_ASYNC_GETDATA_DONOTFLUSH and never waited on: a query that is not ready is tried again at the
 * next frame, and while every query of the ring is still in flight a frame is not timed (`gpu_unread`). Nothing is
 * flushed here: the draws and the queries reach the GPU as before, when the runtime submits the context's commands.
 * The CPU time each frame's GPU start is held against is taken just after its draws were recorded. Only with the
 * session's statistics lines on (`parallax_stream_stats`); off, no query is made and no D3D11 call added.
 */
#pragma once

// standard includes
#include <array>
#include <chrono>
#include <cstddef>

// local includes
#include "display.h"
#include "src/parallax_stream_stats.h"

namespace parallax_gpu_timing {
  /**
   * @brief Times a session's convert draws on the GPU, one frame at a time.
   */
  class convert_timer_t {
  public:
    /**
     * @brief Just before the convert's draws: read back what is ready, then begin this frame's queries.
     * @param device The encoder's device (the queries are made at the first call).
     * @param context The encoder's device context.
     */
    void before_draws(ID3D11Device *device, ID3D11DeviceContext *context) noexcept {
      auto &stats = parallax_stream_stats::thread_session();
      if (!stats.enabled() || failed) {
        return;
      }
      if (!created && !create(device)) {
        failed = true;
        return;
      }

      read_back(context, stats);

      auto &slot = slots[next];
      if (slot.in_flight) {
        // Every query is still in flight: this frame is not timed
        stats.gpu_convert_unread(false);
        return;
      }
      context->Begin(slot.disjoint.get());
      context->End(slot.start.get());
      open = &slot;
    }

    /**
     * @brief Just after the convert's draws: end this frame's queries.
     * @param context The encoder's device context.
     */
    void after_draws(ID3D11DeviceContext *context) noexcept {
      if (!open) {
        return;
      }
      context->End(open->end.get());
      context->End(open->disjoint.get());
      open->submitted = std::chrono::steady_clock::now();
      open->in_flight = true;
      open = nullptr;
      next = (next + 1) % slots.size();
    }

  private:
    using query_t = util::safe_ptr<ID3D11Query, platf::dxgi::Release<ID3D11Query>>;

    struct slot_t {
      query_t disjoint;
      query_t start;
      query_t end;
      std::chrono::steady_clock::time_point submitted;
      bool in_flight = false;
    };

    bool create(ID3D11Device *device) noexcept {
      D3D11_QUERY_DESC disjoint_desc {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
      D3D11_QUERY_DESC timestamp_desc {D3D11_QUERY_TIMESTAMP, 0};
      for (auto &slot : slots) {
        if (FAILED(device->CreateQuery(&disjoint_desc, &slot.disjoint)) ||
            FAILED(device->CreateQuery(&timestamp_desc, &slot.start)) ||
            FAILED(device->CreateQuery(&timestamp_desc, &slot.end))) {
          BOOST_LOG(warning) << "Stream statistics: no GPU timestamp queries, the convert's GPU times are left out";
          return false;
        }
      }
      created = true;
      return true;
    }

    // The frames whose queries are done, oldest first; stops at the first one that is not
    void read_back(ID3D11DeviceContext *context, parallax_stream_stats::session_stats_t &stats) noexcept {
      while (slots[oldest].in_flight) {
        auto &slot = slots[oldest];

        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint {};
        UINT64 start = 0;
        UINT64 end = 0;
        auto status = context->GetData(slot.disjoint.get(), &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (status == S_OK) {
          status = context->GetData(slot.start.get(), &start, sizeof(start), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        }
        if (status == S_OK) {
          status = context->GetData(slot.end.get(), &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        }
        if (status == S_FALSE) {
          // Not done yet: the next frame tries again
          return;
        }

        if (status == S_OK && !disjoint.Disjoint) {
          stats.gpu_convert(slot.submitted, start, end, disjoint.Frequency);
        } else {
          stats.gpu_convert_unread(true);
        }
        slot.in_flight = false;
        oldest = (oldest + 1) % slots.size();
      }
    }

    std::array<slot_t, 8> slots;
    std::size_t next = 0;  ///< The slot the next frame's queries go into.
    std::size_t oldest = 0;  ///< The slot to read back first.
    slot_t *open = nullptr;  ///< Between before_draws() and after_draws().
    bool created = false;
    bool failed = false;
  };
}  // namespace parallax_gpu_timing
