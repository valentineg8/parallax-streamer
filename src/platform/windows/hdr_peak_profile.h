/**
 * @file src/platform/windows/hdr_peak_profile.h
 * @brief Parallax Streamer: gives a virtual display the client's HDR peak as its Windows HDR calibration profile.
 *
 * Author: Lorenzo Araujo
 * Created: 2026-11-19
 *
 * The client sends its HDR peak at launch (`parallaxHdrPeakNits`). When the session's virtual display is created
 * with HDR on, an ICC v4.3 display profile with Microsoft's MHC2 tag (the display's own primaries, identity curves,
 * identity matrix and LUTs, that peak) is installed and made the display's HDR default in the system scope. Windows
 * then reports the peak through IDXGIOutput6::GetDesc1, which the stream's HDR metadata already reads. The
 * association is removed when the display is removed. Config key: `hdr_peak_from_client`.
 */
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace hdr_peak_profile {
  /// The display's primaries and white point, CIE 1931 xy (as IDXGIOutput6::GetDesc1 reports them).
  struct primaries_t {
    double red[2];
    double green[2];
    double blue[2];
    double white[2];
  };

  /// MHC2 luminance read back from a profile, in nits.
  struct mhc2_luminance_t {
    double min_nits;
    double peak_nits;
  };

  /**
   * @brief The profile's file name for a peak, e.g. "Parallax Streamer HDR peak 812 nits.icm" (one file per peak).
   */
  std::wstring file_name(int peak_nits);

  /**
   * @brief Build the profile's bytes. Pure: no Windows call.
   * @param peak_nits MHC2 peak and the luminance tag, in nits.
   * @param min_nits MHC2 min luminance, in nits.
   * @param primaries The display's primaries and white (white Bradford-adapted to D50 with a `chad` tag).
   * @return The profile, or empty when the primaries can't form a matrix (a y of 0, or colinear primaries).
   */
  std::vector<std::uint8_t> make(int peak_nits, double min_nits, const primaries_t &primaries);

  /**
   * @brief Read the MHC2 tag's min and peak from a profile's bytes.
   * @return The luminance, or nothing when the bytes hold no well-formed MHC2 tag.
   */
  std::optional<mhc2_luminance_t> read_mhc2(const std::vector<std::uint8_t> &profile);

  /**
   * @brief Called once the session's virtual display exists (Windows has its monitor device and source).
   * Removes a stale HDR default of this program from the display; then, when `peak_nits` is not 0, installs the
   * profile and makes it the display's HDR default (system scope), reads the default back and logs the outcome.
   * @param display_name The display's GDI name (`\\.\DISPLAYn`), UTF-8.
   * @param peak_nits The client's peak, or 0 for none (no HDR, or no peak sent).
   */
  void on_display_created(const std::string &display_name, int peak_nits);

  /**
   * @brief Called before the virtual display is removed: removes the association made by on_display_created.
   */
  void on_display_removing();
}  // namespace hdr_peak_profile
