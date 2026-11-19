/**
 * @file tests/unit/test_hdr_peak.cpp
 * @brief Parallax Streamer: tests for the client's HDR peak (the launch field, the HDR calibration profile's bytes).
 *
 * Author: Lorenzo Araujo
 * Created: 2026-11-19
 */
#include "../tests_common.h"

#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <vector>

#include <openssl/evp.h>

#include <src/httpcommon.h>
#include <src/nvhttp.h>

#ifdef _WIN32
  #include <windows.h>
  #include <icm.h>

  #include <src/platform/windows/hdr_peak_profile.h>
#endif

struct HdrPeakLaunchFieldTest: testing::TestWithParam<std::tuple<std::string, int>> {};

TEST_P(HdrPeakLaunchFieldTest, Parse) {
  auto [value, expected] = GetParam();
  EXPECT_EQ(nvhttp::parse_hdr_peak_nits(value), expected);
}

INSTANTIATE_TEST_SUITE_P(
  HdrPeakLaunchFieldTests,
  HdrPeakLaunchFieldTest,
  testing::Values(
    std::make_tuple("", 0),
    std::make_tuple("812", 812),
    std::make_tuple("406", 406),
    std::make_tuple("1624", 1624),
    std::make_tuple("100", 100),
    std::make_tuple("10000", 10000),
    std::make_tuple("0812", 812),
    std::make_tuple("99", 0),
    std::make_tuple("0", 0),
    std::make_tuple("10001", 0),
    std::make_tuple("99999", 0),
    std::make_tuple("999999999999", 0),
    std::make_tuple("abc", 0),
    std::make_tuple("812.5", 0),
    std::make_tuple("-812", 0),
    std::make_tuple("+812", 0),
    std::make_tuple(" 812", 0),
    std::make_tuple("812 ", 0),
    std::make_tuple("1e3", 0),
    std::make_tuple("0x400", 0)
  )
);

namespace {
  std::shared_ptr<rtsp_stream::launch_session_t> launch_with(const nvhttp::args_t &args) {
    crypto::named_cert_t cert {};
    cert.name = "test";
    cert.uuid = http::unique_id;  // as for a launch from the web UI: no client keys needed
    return nvhttp::make_launch_session(false, false, args, &cert);
  }
}  // namespace

TEST(HdrPeakLaunchSessionTest, AbsentFieldGivesNoPeak) {
  nvhttp::args_t args;
  args.emplace("hdrMode", "1");
  EXPECT_EQ(launch_with(args)->hdr_peak_nits, 0);
}

TEST(HdrPeakLaunchSessionTest, ValidFieldIsKept) {
  nvhttp::args_t args;
  args.emplace("hdrMode", "1");
  args.emplace("parallaxHdrPeakNits", "812");
  auto session = launch_with(args);
  EXPECT_EQ(session->hdr_peak_nits, 812);
  EXPECT_TRUE(session->enable_hdr);
}

TEST(HdrPeakLaunchSessionTest, OutOfRangeAndGarbageAreIgnored) {
  for (auto value : {"50", "20000", "lots", "812nits"}) {
    nvhttp::args_t args;
    args.emplace("parallaxHdrPeakNits", value);
    EXPECT_EQ(launch_with(args)->hdr_peak_nits, 0) << value;
  }
}

#ifdef _WIN32
namespace {
  std::uint32_t u32(const std::vector<std::uint8_t> &b, std::size_t at) {
    return (std::uint32_t(b[at]) << 24) | (std::uint32_t(b[at + 1]) << 16) | (std::uint32_t(b[at + 2]) << 8) | b[at + 3];
  }

  double s15f16(const std::vector<std::uint8_t> &b, std::size_t at) {
    return std::int32_t(u32(b, at)) / 65536.0;
  }

  std::string sig_at(const std::vector<std::uint8_t> &b, std::size_t at) {
    return std::string(reinterpret_cast<const char *>(&b[at]), 4);
  }

  struct tag_t {
    std::size_t offset;
    std::size_t size;
  };

  std::map<std::string, tag_t> tags_of(const std::vector<std::uint8_t> &b) {
    std::map<std::string, tag_t> tags;
    auto count = u32(b, 128);
    for (std::uint32_t i = 0; i < count; ++i) {
      std::size_t entry = 132 + 12 * i;
      tags[sig_at(b, entry)] = {u32(b, entry + 4), u32(b, entry + 8)};
    }
    return tags;
  }

  std::array<double, 3> xyz_tag(const std::vector<std::uint8_t> &b, const tag_t &tag) {
    return {s15f16(b, tag.offset + 8), s15f16(b, tag.offset + 12), s15f16(b, tag.offset + 16)};
  }

  // BT.709 primaries with D65 white, as GetDesc1 reports for SudoVDA's display (white 0.3125, 0.3291 on the PC).
  constexpr hdr_peak_profile::primaries_t bt709 {{0.640, 0.330}, {0.300, 0.600}, {0.150, 0.060}, {0.3127, 0.3290}};
  constexpr std::array<double, 3> d50 {0.9642, 1.0, 0.8249};
}  // namespace

TEST(HdrPeakProfileTest, FileName) {
  EXPECT_EQ(hdr_peak_profile::file_name(812), L"Parallax Streamer HDR peak 812 nits.icm");
}

TEST(HdrPeakProfileTest, Header) {
  auto p = hdr_peak_profile::make(812, 0.0, bt709);
  ASSERT_GE(p.size(), 132u);
  EXPECT_EQ(u32(p, 0), p.size());
  EXPECT_EQ(u32(p, 8), 0x04300000u);
  EXPECT_EQ(sig_at(p, 12), "mntr");
  EXPECT_EQ(sig_at(p, 16), "RGB ");
  EXPECT_EQ(sig_at(p, 20), "XYZ ");
  EXPECT_EQ(sig_at(p, 36), "acsp");
  EXPECT_EQ(sig_at(p, 40), "MSFT");
  EXPECT_EQ(u32(p, 68), 0x0000F6D6u);  // D50, as ICC.1 encodes the PCS illuminant
  EXPECT_EQ(u32(p, 72), 0x00010000u);
  EXPECT_EQ(u32(p, 76), 0x0000D32Du);
  EXPECT_EQ(p.size() % 4, 0u);
}

TEST(HdrPeakProfileTest, ProfileIdIsMd5) {
  auto p = hdr_peak_profile::make(812, 0.0, bt709);
  std::vector<std::uint8_t> id(p.begin() + 84, p.begin() + 100);
  auto zeroed = p;
  std::fill(zeroed.begin() + 84, zeroed.begin() + 100, 0);
  unsigned char md5[EVP_MAX_MD_SIZE];
  unsigned int size = 0;
  ASSERT_EQ(EVP_Digest(zeroed.data(), zeroed.size(), md5, &size, EVP_md5(), nullptr), 1);
  ASSERT_EQ(size, 16u);
  EXPECT_EQ(std::memcmp(id.data(), md5, 16), 0);
}

TEST(HdrPeakProfileTest, TagTable) {
  auto p = hdr_peak_profile::make(812, 0.0, bt709);
  auto tags = tags_of(p);
  std::size_t table_end = 132 + 12 * u32(p, 128);
  for (auto name : {"desc", "cprt", "wtpt", "chad", "rXYZ", "gXYZ", "bXYZ", "rTRC", "gTRC", "bTRC", "lumi", "MHC2"}) {
    ASSERT_TRUE(tags.count(name)) << name;
    const auto &tag = tags[name];
    EXPECT_GE(tag.offset, table_end) << name;
    EXPECT_EQ(tag.offset % 4, 0u) << name;
    EXPECT_LE(tag.offset + tag.size, p.size()) << name;
  }
  EXPECT_EQ(tags.size(), 12u);
  EXPECT_EQ(sig_at(p, tags["desc"].offset), "mluc");
  EXPECT_EQ(sig_at(p, tags["chad"].offset), "sf32");
  EXPECT_EQ(sig_at(p, tags["rTRC"].offset), "curv");
  EXPECT_EQ(u32(p, tags["rTRC"].offset + 8), 0u);  // no entries: the identity
}

TEST(HdrPeakProfileTest, Mhc2AndLuminance) {
  auto p = hdr_peak_profile::make(1624, 0.0, bt709);
  auto tags = tags_of(p);
  auto mhc2 = tags["MHC2"];
  ASSERT_EQ(sig_at(p, mhc2.offset), "MHC2");
  auto entries = u32(p, mhc2.offset + 8);
  EXPECT_EQ(entries, 1024u);
  EXPECT_DOUBLE_EQ(s15f16(p, mhc2.offset + 12), 0.0);
  EXPECT_DOUBLE_EQ(s15f16(p, mhc2.offset + 16), 1624.0);
  // the 3x4 matrix: identity
  std::size_t matrix = mhc2.offset + u32(p, mhc2.offset + 20);
  for (int row = 0; row < 3; ++row) {
    for (int col = 0; col < 4; ++col) {
      EXPECT_DOUBLE_EQ(s15f16(p, matrix + 4 * (4 * row + col)), row == col ? 1.0 : 0.0);
    }
  }
  // each LUT: sf32, from 0 to 1
  for (int channel = 0; channel < 3; ++channel) {
    std::size_t lut = mhc2.offset + u32(p, mhc2.offset + 24 + 4 * channel);
    ASSERT_LE(lut + 8 + 4 * entries, mhc2.offset + mhc2.size);
    EXPECT_EQ(sig_at(p, lut), "sf32");
    EXPECT_DOUBLE_EQ(s15f16(p, lut + 8), 0.0);
    EXPECT_DOUBLE_EQ(s15f16(p, lut + 8 + 4 * (entries - 1)), 1.0);
  }
  auto lumi = xyz_tag(p, tags["lumi"]);
  EXPECT_DOUBLE_EQ(lumi[1], 1624.0);

  auto read = hdr_peak_profile::read_mhc2(p);
  ASSERT_TRUE(read);
  EXPECT_DOUBLE_EQ(read->min_nits, 0.0);
  EXPECT_DOUBLE_EQ(read->peak_nits, 1624.0);

  auto with_min = hdr_peak_profile::read_mhc2(hdr_peak_profile::make(812, 0.5, bt709));
  ASSERT_TRUE(with_min);
  EXPECT_NEAR(with_min->min_nits, 0.5, 1.0 / 65536);
  EXPECT_DOUBLE_EQ(with_min->peak_nits, 812.0);
}

TEST(HdrPeakProfileTest, WhiteIsD50AfterBradford) {
  for (auto primaries : {bt709, hdr_peak_profile::primaries_t {{0.640, 0.330}, {0.300, 0.600}, {0.150, 0.060}, {0.3125, 0.3291}}}) {
    auto p = hdr_peak_profile::make(812, 0.0, primaries);
    auto tags = tags_of(p);
    auto wtpt = xyz_tag(p, tags["wtpt"]);
    auto r = xyz_tag(p, tags["rXYZ"]);
    auto g = xyz_tag(p, tags["gXYZ"]);
    auto b = xyz_tag(p, tags["bXYZ"]);
    for (int i = 0; i < 3; ++i) {
      EXPECT_NEAR(wtpt[i], d50[i], 1e-4);
      EXPECT_NEAR(r[i] + g[i] + b[i], d50[i], 1e-3);
    }
    // chad maps the display's white to D50
    std::size_t chad = tags["chad"].offset + 8;
    double wx = primaries.white[0], wy = primaries.white[1];
    std::array<double, 3> white {wx / wy, 1.0, (1.0 - wx - wy) / wy};
    for (int row = 0; row < 3; ++row) {
      double v = 0;
      for (int col = 0; col < 3; ++col) {
        v += s15f16(p, chad + 4 * (3 * row + col)) * white[col];
      }
      EXPECT_NEAR(v, d50[row], 1e-3);
    }
  }
  // Bradford D65 to D50, as published (ICC.1 Annex E's method; Lindbloom's table)
  auto p = hdr_peak_profile::make(812, 0.0, bt709);
  std::size_t chad = tags_of(p)["chad"].offset + 8;
  const double expected[9] {1.0478, 0.0229, -0.0501, 0.0295, 0.9905, -0.0171, -0.0092, 0.0150, 0.7521};
  for (int i = 0; i < 9; ++i) {
    EXPECT_NEAR(s15f16(p, chad + 4 * i), expected[i], 2e-3) << i;
  }
}

TEST(HdrPeakProfileTest, SameInputSameBytes) {
  EXPECT_EQ(hdr_peak_profile::make(812, 0.0, bt709), hdr_peak_profile::make(812, 0.0, bt709));
  EXPECT_NE(hdr_peak_profile::make(812, 0.0, bt709), hdr_peak_profile::make(406, 0.0, bt709));
}

// Windows' own check of a profile held in memory (read-only: nothing is installed or associated).
TEST(HdrPeakProfileTest, MscmsSaysValid) {
  using open_fn = HPROFILE(WINAPI *)(PPROFILE, DWORD, DWORD, DWORD);
  using valid_fn = BOOL(WINAPI *)(HPROFILE, PBOOL);
  using close_fn = BOOL(WINAPI *)(HPROFILE);
  HMODULE dll = LoadLibraryExW(L"mscms.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  ASSERT_NE(dll, nullptr);
  auto open = reinterpret_cast<open_fn>(reinterpret_cast<void *>(GetProcAddress(dll, "OpenColorProfileW")));
  auto valid = reinterpret_cast<valid_fn>(reinterpret_cast<void *>(GetProcAddress(dll, "IsColorProfileValid")));
  auto close = reinterpret_cast<close_fn>(reinterpret_cast<void *>(GetProcAddress(dll, "CloseColorProfile")));
  ASSERT_TRUE(open && valid && close);
  for (int peak : {406, 812, 1624}) {
    auto p = hdr_peak_profile::make(peak, 0.0, bt709);
    PROFILE in_memory {PROFILE_MEMBUFFER, p.data(), DWORD(p.size())};
    HPROFILE handle = open(&in_memory, PROFILE_READ, FILE_SHARE_READ, OPEN_EXISTING);
    ASSERT_NE(handle, nullptr) << GetLastError();
    BOOL is_valid = FALSE;
    EXPECT_TRUE(valid(handle, &is_valid)) << GetLastError();
    EXPECT_TRUE(is_valid) << peak;
    close(handle);
  }
  FreeLibrary(dll);
}

TEST(HdrPeakProfileTest, ImpossiblePrimariesGiveNoProfile) {
  hdr_peak_profile::primaries_t zero_y = bt709;
  zero_y.green[1] = 0.0;
  EXPECT_TRUE(hdr_peak_profile::make(812, 0.0, zero_y).empty());
  hdr_peak_profile::primaries_t colinear {{0.2, 0.2}, {0.3, 0.3}, {0.4, 0.4}, {0.3127, 0.3290}};
  EXPECT_TRUE(hdr_peak_profile::make(812, 0.0, colinear).empty());
  EXPECT_FALSE(hdr_peak_profile::read_mhc2({}));
}
#endif
