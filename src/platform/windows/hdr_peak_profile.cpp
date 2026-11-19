/**
 * @file src/platform/windows/hdr_peak_profile.cpp
 * @brief Parallax Streamer: the client's HDR peak as the virtual display's Windows HDR calibration profile.
 *
 * Author: Lorenzo Araujo
 * Created: 2026-11-19
 *
 * Written from:
 * - ICC.1:2022 (profile version 4.4, compatible with 4.3) and ICC.1:2010 (4.3): header, tag table, `mluc`, `XYZ `,
 *   `curv`, `sf32` types, `chad`, `lumi`, the profile ID (MD5) and Annex E (the Bradford adaptation);
 * - Microsoft, "Windows hardware display color calibration pipeline" (learn.microsoft.com): the MHC2 tag (min and
 *   peak luminance, 3x4 matrix, three regamma LUTs) and which tags Windows needs to accept an HDR profile;
 * - Microsoft's icm.h reference (Windows 10 2004+): ColorProfileAddDisplayAssociation,
 *   ColorProfileRemoveDisplayAssociation, ColorProfileGetDisplayDefault, ColorProfileGetDisplayUserScope,
 *   InstallColorProfileW, GetColorDirectoryW. They are loaded from mscms.dll at run time: MinGW-w64's icm.h and
 *   libmscms.a don't have the display ones, and an older Windows then only loses this feature.
 */
// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>

// platform includes
// clang-format off
#include <winsock2.h>
#include <windows.h>
#include <icm.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
// clang-format on

// lib includes
#include <openssl/evp.h>

// local includes
#include "hdr_peak_profile.h"
#include "misc.h"
#include "src/logging.h"

using namespace std::literals;

namespace hdr_peak_profile {
  namespace {
    // ---- the profile's bytes (ICC: big-endian) ----
    using matrix_t = std::array<std::array<double, 3>, 3>;
    using vector_t = std::array<double, 3>;

    constexpr vector_t d50 {0.9642, 1.0, 0.8249};  // the PCS illuminant
    constexpr int lut_entries = 1024;  // per MHC2 regamma LUT
    constexpr std::uint32_t sig(const char (&s)[5]) {
      return (std::uint32_t(std::uint8_t(s[0])) << 24) | (std::uint32_t(std::uint8_t(s[1])) << 16) |
             (std::uint32_t(std::uint8_t(s[2])) << 8) | std::uint32_t(std::uint8_t(s[3]));
    }

    struct writer_t {
      std::vector<std::uint8_t> bytes;

      void u16(std::uint16_t v) {
        bytes.push_back(std::uint8_t(v >> 8));
        bytes.push_back(std::uint8_t(v));
      }

      void u32(std::uint32_t v) {
        for (int shift = 24; shift >= 0; shift -= 8) {
          bytes.push_back(std::uint8_t(v >> shift));
        }
      }

      void s15f16(double v) {
        u32(std::uint32_t(std::int32_t(std::lround(v * 65536.0))));
      }

      void append(const std::vector<std::uint8_t> &v) {
        bytes.insert(bytes.end(), v.begin(), v.end());
      }

      void align4() {
        while (bytes.size() % 4) {
          bytes.push_back(0);
        }
      }
    };

    std::uint32_t read_u32(const std::vector<std::uint8_t> &b, std::size_t at) {
      return (std::uint32_t(b[at]) << 24) | (std::uint32_t(b[at + 1]) << 16) | (std::uint32_t(b[at + 2]) << 8) | b[at + 3];
    }

    double read_s15f16(const std::vector<std::uint8_t> &b, std::size_t at) {
      return std::int32_t(read_u32(b, at)) / 65536.0;
    }

    // multiLocalizedUnicodeType with one en-US record.
    std::vector<std::uint8_t> mluc(const std::string &ascii) {
      writer_t w;
      w.u32(sig("mluc"));
      w.u32(0);
      w.u32(1);  // records
      w.u32(12);  // record size
      w.u16(('e' << 8) | 'n');
      w.u16(('U' << 8) | 'S');
      w.u32(std::uint32_t(ascii.size() * 2));  // UTF-16BE length in bytes
      w.u32(28);  // offset from the tag's start
      for (char c : ascii) {
        w.u16(std::uint8_t(c));
      }
      return w.bytes;
    }

    // XYZType with one XYZNumber.
    std::vector<std::uint8_t> xyz(double x, double y, double z) {
      writer_t w;
      w.u32(sig("XYZ "));
      w.u32(0);
      w.s15f16(x);
      w.s15f16(y);
      w.s15f16(z);
      return w.bytes;
    }

    // curveType with no entries: the identity.
    std::vector<std::uint8_t> identity_curve() {
      writer_t w;
      w.u32(sig("curv"));
      w.u32(0);
      w.u32(0);
      return w.bytes;
    }

    // s15Fixed16ArrayType, row by row (`chad`: a 3x3 matrix).
    std::vector<std::uint8_t> sf32(const matrix_t &m) {
      writer_t w;
      w.u32(sig("sf32"));
      w.u32(0);
      for (const auto &row : m) {
        for (double v : row) {
          w.s15f16(v);
        }
      }
      return w.bytes;
    }

    // Microsoft's MHC2 tag: signature, reserved, LUT size, min and peak luminance (s15Fixed16, nits), offsets from
    // the tag's start to the 3x4 matrix and the red, green and blue LUTs; then the matrix (s15Fixed16, row by row)
    // and each LUT as an `sf32` array. Identity matrix and identity LUTs: only the luminance changes.
    std::vector<std::uint8_t> mhc2(double min_nits, double peak_nits) {
      constexpr std::uint32_t header = 36;
      constexpr std::uint32_t matrix_size = 12 * 4;
      constexpr std::uint32_t lut_size = 8 + 4 * lut_entries;
      writer_t w;
      w.u32(sig("MHC2"));
      w.u32(0);
      w.u32(lut_entries);
      w.s15f16(min_nits);
      w.s15f16(peak_nits);
      w.u32(header);
      w.u32(header + matrix_size);
      w.u32(header + matrix_size + lut_size);
      w.u32(header + matrix_size + 2 * lut_size);
      for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 4; ++col) {
          w.s15f16(row == col ? 1.0 : 0.0);
        }
      }
      for (int channel = 0; channel < 3; ++channel) {
        w.u32(sig("sf32"));
        w.u32(0);
        for (int i = 0; i < lut_entries; ++i) {
          w.s15f16(double(i) / (lut_entries - 1));
        }
      }
      return w.bytes;
    }

    matrix_t mul(const matrix_t &a, const matrix_t &b) {
      matrix_t r {};
      for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
          for (int k = 0; k < 3; ++k) {
            r[i][j] += a[i][k] * b[k][j];
          }
        }
      }
      return r;
    }

    vector_t mul(const matrix_t &a, const vector_t &v) {
      vector_t r {};
      for (int i = 0; i < 3; ++i) {
        for (int k = 0; k < 3; ++k) {
          r[i] += a[i][k] * v[k];
        }
      }
      return r;
    }

    std::optional<matrix_t> inverse(const matrix_t &m) {
      double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
                   m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                   m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
      if (!std::isfinite(det) || std::abs(det) < 1e-9) {
        return std::nullopt;
      }
      matrix_t r;
      r[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) / det;
      r[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) / det;
      r[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) / det;
      r[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) / det;
      r[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) / det;
      r[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) / det;
      r[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) / det;
      r[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) / det;
      r[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) / det;
      return r;
    }

    std::optional<vector_t> xyz_of(const double xy[2]) {
      if (!(xy[1] > 0.0) || !(xy[0] >= 0.0) || xy[0] + xy[1] > 1.0) {
        return std::nullopt;
      }
      return vector_t {xy[0] / xy[1], 1.0, (1.0 - xy[0] - xy[1]) / xy[1]};
    }

    // ---- Windows: mscms's display profile calls (Windows 10 2004+), loaded at run time ----
    constexpr auto scope_system = WCS_PROFILE_MANAGEMENT_SCOPE_SYSTEM_WIDE;
    constexpr auto subtype_hdr = COLORPROFILESUBTYPE(8);  // CPST_EXTENDED_DISPLAY_COLOR_MODE

    using add_association_fn = HRESULT(WINAPI *)(WCS_PROFILE_MANAGEMENT_SCOPE, PCWSTR, LUID, UINT32, BOOL, BOOL);
    using remove_association_fn = HRESULT(WINAPI *)(WCS_PROFILE_MANAGEMENT_SCOPE, PCWSTR, LUID, UINT32, BOOL);
    using get_default_fn = HRESULT(WINAPI *)(WCS_PROFILE_MANAGEMENT_SCOPE, LUID, UINT32, COLORPROFILETYPE, COLORPROFILESUBTYPE, LPWSTR *);
    using get_user_scope_fn = HRESULT(WINAPI *)(LUID, UINT32, WCS_PROFILE_MANAGEMENT_SCOPE *);
    using install_fn = BOOL(WINAPI *)(PCWSTR, PCWSTR);
    using color_directory_fn = BOOL(WINAPI *)(PCWSTR, PWSTR, PDWORD);

    struct mscms_t {
      add_association_fn add_association = nullptr;
      remove_association_fn remove_association = nullptr;
      get_default_fn get_default = nullptr;
      get_user_scope_fn get_user_scope = nullptr;
      install_fn install = nullptr;
      color_directory_fn color_directory = nullptr;

      bool ok() const {
        return add_association && remove_association && get_default && install && color_directory;
      }
    };

    template<class T>
    T proc(HMODULE dll, const char *name) {
      return reinterpret_cast<T>(reinterpret_cast<void *>(GetProcAddress(dll, name)));
    }

    const mscms_t &mscms() {
      static const mscms_t calls = [] {
        mscms_t m;
        HMODULE dll = LoadLibraryExW(L"mscms.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) {
          return m;
        }
        m.add_association = proc<add_association_fn>(dll, "ColorProfileAddDisplayAssociation");
        m.remove_association = proc<remove_association_fn>(dll, "ColorProfileRemoveDisplayAssociation");
        m.get_default = proc<get_default_fn>(dll, "ColorProfileGetDisplayDefault");
        m.get_user_scope = proc<get_user_scope_fn>(dll, "ColorProfileGetDisplayUserScope");
        m.install = proc<install_fn>(dll, "InstallColorProfileW");
        m.color_directory = proc<color_directory_fn>(dll, "GetColorDirectoryW");
        return m;
      }();
      return calls;
    }

    // The display's adapter and source, as the colour profile calls want them: the active path whose source has
    // this GDI name (the way virtual_display.cpp's findDisplayIds finds a display, but with the source ID).
    bool find_source(const std::wstring &display_name, LUID &adapter, UINT32 &source_id) {
      UINT32 path_count = 0;
      UINT32 mode_count = 0;
      if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
        return false;
      }
      std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
      std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
      if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr) != ERROR_SUCCESS) {
        return false;
      }
      for (UINT32 i = 0; i < path_count; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source_name = {};
        source_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source_name.header.size = sizeof(source_name);
        source_name.header.adapterId = paths[i].sourceInfo.adapterId;
        source_name.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source_name.header) != ERROR_SUCCESS) {
          continue;
        }
        if (display_name == source_name.viewGdiDeviceName) {
          adapter = paths[i].targetInfo.adapterId;
          source_id = paths[i].sourceInfo.id;
          return true;
        }
      }
      return false;
    }

    // IDXGIOutput6::GetDesc1 of the output with this GDI name, on any adapter (the call display_base.cpp makes).
    std::optional<DXGI_OUTPUT_DESC1> output_desc1(const std::wstring &display_name) {
      Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
      if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return std::nullopt;
      }
      Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
      for (UINT a = 0; factory->EnumAdapters1(a, adapter.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++a) {
        Microsoft::WRL::ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, output.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++o) {
          Microsoft::WRL::ComPtr<IDXGIOutput6> output6;
          if (FAILED(output.As(&output6))) {
            continue;
          }
          DXGI_OUTPUT_DESC1 desc1;
          if (SUCCEEDED(output6->GetDesc1(&desc1)) && display_name == desc1.DeviceName) {
            return desc1;
          }
        }
      }
      return std::nullopt;
    }

    bool process_elevated() {
      HANDLE token = nullptr;
      if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
      }
      TOKEN_ELEVATION elevation {};
      DWORD size = 0;
      bool elevated = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size) && elevation.TokenIsElevated;
      CloseHandle(token);
      return elevated;
    }

    std::string hex(HRESULT hr) {
      char buffer[16];
      std::snprintf(buffer, sizeof(buffer), "0x%08lX", static_cast<unsigned long>(hr));
      return buffer;
    }

    // The display's HDR default in the system scope: its name, or "(none: <HRESULT>)".
    std::wstring hdr_default(LUID adapter, UINT32 source_id) {
      LPWSTR name = nullptr;
      HRESULT hr = mscms().get_default(scope_system, adapter, source_id, CPT_ICC, subtype_hdr, &name);
      if (FAILED(hr) || !name) {
        return platf::from_utf8("(none: " + hex(hr) + ")");
      }
      std::wstring result {name};
      LocalFree(name);
      return result;
    }

    bool same_name(const std::wstring &a, const std::wstring &b) {
      return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](wchar_t x, wchar_t y) {
               return std::towlower(x) == std::towlower(y);
             });
    }

    const std::wstring name_prefix = L"Parallax Streamer HDR peak ";

    std::vector<std::uint8_t> read_file(const std::filesystem::path &path) {
      std::ifstream in(path, std::ios::binary);
      return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }

    // Make sure the colour folder holds this peak's profile: reused when its MHC2 peak already matches, else
    // installed (InstallColorProfile copies the file into the colour folder; needs administrator rights).
    bool ensure_installed(int peak_nits, const std::vector<std::uint8_t> &profile, std::string &error) {
      auto name = file_name(peak_nits);
      wchar_t folder[MAX_PATH] {};
      DWORD size = sizeof(folder);
      if (!mscms().color_directory(nullptr, folder, &size)) {
        error = "GetColorDirectory failed: " + std::to_string(GetLastError());
        return false;
      }
      auto installed = std::filesystem::path(folder) / name;
      auto matches = [&] {
        auto luminance = read_mhc2(read_file(installed));
        return luminance && std::lround(luminance->peak_nits) == peak_nits;
      };

      std::error_code ec;
      if (std::filesystem::exists(installed, ec) && matches()) {
        return true;
      }

      auto temp = std::filesystem::temp_directory_path(ec) / name;
      if (ec) {
        error = "no temporary folder: " + ec.message();
        return false;
      }
      {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(profile.data()), std::streamsize(profile.size()));
        if (!out) {
          error = "cannot write " + platf::to_utf8(temp.wstring());
          return false;
        }
      }
      BOOL ok = mscms().install(nullptr, temp.c_str());
      DWORD install_error = GetLastError();
      std::filesystem::remove(temp, ec);
      if (!ok) {
        error = "InstallColorProfile failed: " + std::to_string(install_error);
        return false;
      }
      if (!matches()) {
        error = "the installed file holds another peak";
        return false;
      }
      return true;
    }

    struct association_t {
      std::wstring display;
      std::wstring profile;
      LUID adapter;
      UINT32 source_id;
    };

    std::mutex association_mutex;
    std::optional<association_t> association;

    // Log, once, when Windows reports the peak through GetDesc1 (or that it didn't within 5 s): what capture reads.
    void watch_desc1(std::wstring display, int peak_nits) {
      std::thread([display = std::move(display), peak_nits] {
        auto start = std::chrono::steady_clock::now();
        float max = 0;
        while (std::chrono::steady_clock::now() - start < 5s) {
          if (auto desc1 = output_desc1(display)) {
            max = desc1->MaxLuminance;
            if (std::abs(max - peak_nits) < 1.0f) {
              auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
              BOOST_LOG(info) << "HDR peak from client: Windows reports Max Luminance "sv << max << " nits for "sv
                              << platf::to_utf8(display) << " after "sv << ms << " ms"sv;
              return;
            }
          }
          std::this_thread::sleep_for(250ms);
        }
        BOOST_LOG(warning) << "HDR peak from client: Windows still reports Max Luminance "sv << max << " nits for "sv
                           << platf::to_utf8(display) << " 5 s after the association (asked for "sv << peak_nits << ')';
      }).detach();
    }
  }  // namespace

  std::wstring file_name(int peak_nits) {
    return name_prefix + std::to_wstring(peak_nits) + L" nits.icm";
  }

  std::vector<std::uint8_t> make(int peak_nits, double min_nits, const primaries_t &primaries) {
    // RGB to XYZ for the display's primaries and white (white Y = 1), then Bradford-adapted to D50 (ICC.1, Annex E).
    auto r = xyz_of(primaries.red);
    auto g = xyz_of(primaries.green);
    auto b = xyz_of(primaries.blue);
    auto white = xyz_of(primaries.white);
    if (!r || !g || !b || !white) {
      return {};
    }
    matrix_t p;
    for (int i = 0; i < 3; ++i) {
      p[i] = {(*r)[i], (*g)[i], (*b)[i]};
    }
    auto p_inverse = inverse(p);
    if (!p_inverse) {
      return {};
    }
    auto scale = mul(*p_inverse, *white);
    matrix_t rgb_to_xyz;
    for (int i = 0; i < 3; ++i) {
      for (int j = 0; j < 3; ++j) {
        rgb_to_xyz[i][j] = p[i][j] * scale[j];
      }
    }
    constexpr matrix_t bradford {{{0.8951, 0.2664, -0.1614}, {-0.7502, 1.7135, 0.0367}, {0.0389, -0.0685, 1.0296}}};
    auto bradford_inverse = inverse(bradford);
    auto cone_source = mul(bradford, *white);
    auto cone_d50 = mul(bradford, d50);
    matrix_t cone_scale {};
    for (int i = 0; i < 3; ++i) {
      cone_scale[i][i] = cone_d50[i] / cone_source[i];
    }
    auto chad = mul(*bradford_inverse, mul(cone_scale, bradford));
    auto adapted = mul(chad, rgb_to_xyz);

    std::string description = "Parallax Streamer HDR peak " + std::to_string(peak_nits) + " nits";
    std::vector<std::pair<std::uint32_t, std::vector<std::uint8_t>>> tags {
      {sig("desc"), mluc(description)},
      {sig("cprt"), mluc("No copyright, use freely")},
      {sig("wtpt"), xyz(d50[0], d50[1], d50[2])},  // v4 display profiles: the PCS illuminant
      {sig("chad"), sf32(chad)},
      {sig("rXYZ"), xyz(adapted[0][0], adapted[1][0], adapted[2][0])},
      {sig("gXYZ"), xyz(adapted[0][1], adapted[1][1], adapted[2][1])},
      {sig("bXYZ"), xyz(adapted[0][2], adapted[1][2], adapted[2][2])},
      {sig("rTRC"), identity_curve()},
      {sig("gTRC"), identity_curve()},
      {sig("bTRC"), identity_curve()},
      {sig("lumi"), xyz(0, peak_nits, 0)},  // luminanceTag: Y in cd/m2
      {sig("MHC2"), mhc2(min_nits, peak_nits)},
    };

    // Layout: the 128-byte header, the tag count and table, then each tag's data on a 4-byte boundary.
    std::uint32_t data_start = std::uint32_t(128 + 4 + 12 * tags.size());
    writer_t data;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> places;
    for (const auto &[tag, bytes] : tags) {
      places.emplace_back(data_start + std::uint32_t(data.bytes.size()), std::uint32_t(bytes.size()));
      data.append(bytes);
      data.align4();
    }

    writer_t w;
    w.u32(data_start + std::uint32_t(data.bytes.size()));  // profile size
    w.u32(0);  // preferred CMM
    w.u32(0x04300000);  // version 4.3
    w.u32(sig("mntr"));
    w.u32(sig("RGB "));
    w.u32(sig("XYZ "));
    // creation date, fixed so that the same peak and primaries give the same bytes (the installed file is reused)
    for (std::uint16_t v : {2026, 11, 19, 0, 0, 0}) {
      w.u16(v);
    }
    w.u32(sig("acsp"));
    w.u32(sig("MSFT"));  // primary platform
    w.u32(0);  // flags
    w.u32(0);  // device manufacturer
    w.u32(0);  // device model
    w.u32(0);  // device attributes (8 bytes)
    w.u32(0);
    w.u32(0);  // rendering intent: perceptual
    w.s15f16(d50[0]);  // PCS illuminant
    w.s15f16(d50[1]);
    w.s15f16(d50[2]);
    w.u32(0);  // creator
    w.bytes.resize(w.bytes.size() + 16 + 28, 0);  // profile ID (below), reserved
    w.u32(std::uint32_t(tags.size()));
    for (std::size_t i = 0; i < tags.size(); ++i) {
      w.u32(tags[i].first);
      w.u32(places[i].first);
      w.u32(places[i].second);
    }
    w.append(data.bytes);

    // Profile ID: MD5 of the whole profile with the flags (44), the rendering intent (64) and the ID (84) at zero,
    // which they are here.
    unsigned char md5[EVP_MAX_MD_SIZE];
    unsigned int md5_size = 0;
    if (EVP_Digest(w.bytes.data(), w.bytes.size(), md5, &md5_size, EVP_md5(), nullptr) == 1 && md5_size == 16) {
      std::copy(md5, md5 + 16, w.bytes.begin() + 84);
    }
    return w.bytes;
  }

  std::optional<mhc2_luminance_t> read_mhc2(const std::vector<std::uint8_t> &profile) {
    if (profile.size() < 132) {
      return std::nullopt;
    }
    std::uint32_t count = read_u32(profile, 128);
    for (std::uint32_t i = 0; i < count && 132 + 12 * std::size_t(i) + 12 <= profile.size(); ++i) {
      std::size_t entry = 132 + 12 * std::size_t(i);
      std::size_t offset = read_u32(profile, entry + 4);
      std::size_t size = read_u32(profile, entry + 8);
      if (read_u32(profile, entry) != sig("MHC2") || size < 20 || offset + size > profile.size() ||
          read_u32(profile, offset) != sig("MHC2")) {
        continue;
      }
      return mhc2_luminance_t {read_s15f16(profile, offset + 12), read_s15f16(profile, offset + 16)};
    }
    return std::nullopt;
  }

  void on_display_created(const std::string &display_name, int peak_nits) {
    const auto &calls = mscms();
    if (!calls.ok()) {
      if (peak_nits) {
        BOOST_LOG(warning) << "HDR peak from client: not set, Windows has no display colour profile calls (Windows 10 2004 or later needed)"sv;
      }
      return;
    }

    auto display = platf::from_utf8(display_name);
    LUID adapter {};
    UINT32 source_id = 0;
    bool found = false;
    for (int attempt = 0; attempt < 10 && !(found = find_source(display, adapter, source_id)); ++attempt) {
      std::this_thread::sleep_for(100ms);
    }
    if (!found) {
      if (peak_nits) {
        BOOST_LOG(warning) << "HDR peak from client: not set, no active display path for "sv << display_name;
      }
      return;
    }

    // A default of ours left from an earlier session (a crash, or a monitor device that SudoVDA reuses) would
    // otherwise stay in force: remove it unless it is the one this session wants.
    auto wanted = peak_nits ? file_name(peak_nits) : std::wstring {};
    for (int round = 0; round < 8; ++round) {
      auto current = hdr_default(adapter, source_id);
      if (current.rfind(name_prefix, 0) != 0 || same_name(current, wanted)) {
        break;
      }
      HRESULT hr = calls.remove_association(scope_system, current.c_str(), adapter, source_id, TRUE);
      BOOST_LOG(info) << "HDR peak from client: removed a stale default ["sv << platf::to_utf8(current) << "] from "sv
                      << display_name << ": "sv << hex(hr);
      if (FAILED(hr)) {
        break;
      }
    }

    if (!peak_nits) {
      return;
    }

    std::optional<DXGI_OUTPUT_DESC1> desc1;
    for (int attempt = 0; attempt < 10 && !(desc1 = output_desc1(display)); ++attempt) {
      std::this_thread::sleep_for(100ms);
    }
    if (!desc1) {
      BOOST_LOG(warning) << "HDR peak from client: not set, no DXGI output for "sv << display_name << " (its primaries are needed)"sv;
      return;
    }
    primaries_t primaries {
      {desc1->RedPrimary[0], desc1->RedPrimary[1]},
      {desc1->GreenPrimary[0], desc1->GreenPrimary[1]},
      {desc1->BluePrimary[0], desc1->BluePrimary[1]},
      {desc1->WhitePoint[0], desc1->WhitePoint[1]},
    };
    double min_nits = desc1->MinLuminance >= 0.0f && desc1->MinLuminance < 1.0f ? desc1->MinLuminance : 0.0;
    auto profile = make(peak_nits, min_nits, primaries);
    auto name = file_name(peak_nits);
    auto name_utf8 = platf::to_utf8(name);
    bool elevated = process_elevated();
    auto not_elevated = elevated ? ""s : " (not elevated: the system scope stores nothing)"s;
    if (profile.empty()) {
      BOOST_LOG(warning) << "HDR peak from client: not set, the primaries of "sv << display_name << " form no profile"sv;
      return;
    }

    std::string error;
    if (!ensure_installed(peak_nits, profile, error)) {
      BOOST_LOG(warning) << "HDR peak from client: profile ["sv << name_utf8 << "] not installed: "sv << error << not_elevated;
      return;
    }

    HRESULT hr = calls.add_association(scope_system, name.c_str(), adapter, source_id, TRUE, TRUE);
    auto now_default = hdr_default(adapter, source_id);
    bool in_force = SUCCEEDED(hr) && same_name(now_default, name);

    std::string scope_note;
    WCS_PROFILE_MANAGEMENT_SCOPE scope = scope_system;
    if (calls.get_user_scope && SUCCEEDED(calls.get_user_scope(adapter, source_id, &scope)) && scope != scope_system) {
      scope_note = " (the display uses a user's list: the system default may not apply)";
    }

    if (SUCCEEDED(hr)) {
      std::lock_guard lock {association_mutex};
      association = association_t {display, name, adapter, source_id};
    }

    if (in_force) {
      BOOST_LOG(info) << "HDR peak from client: profile ["sv << name_utf8 << "] peak "sv << peak_nits << " nits, min "sv
                      << min_nits << ", display "sv << display_name << ", HDR default = "sv << platf::to_utf8(now_default) << scope_note;
      watch_desc1(display, peak_nits);
    } else {
      BOOST_LOG(warning) << "HDR peak from client: profile ["sv << name_utf8 << "] peak "sv << peak_nits << " nits, display "sv
                         << display_name << ": association "sv << hex(hr) << ", HDR default = "sv
                         << platf::to_utf8(now_default) << not_elevated << scope_note;
    }
  }

  void on_display_removing() {
    std::optional<association_t> made;
    {
      std::lock_guard lock {association_mutex};
      made.swap(association);
    }
    if (!made || !mscms().ok()) {
      return;
    }
    // The source may have moved since: look the display up again, else use what it was.
    LUID adapter = made->adapter;
    UINT32 source_id = made->source_id;
    find_source(made->display, adapter, source_id);
    HRESULT hr = mscms().remove_association(scope_system, made->profile.c_str(), adapter, source_id, TRUE);
    BOOST_LOG(info) << "HDR peak from client: association of ["sv << platf::to_utf8(made->profile) << "] removed from "sv
                    << platf::to_utf8(made->display) << ": "sv << hex(hr) << ", HDR default = "sv
                    << platf::to_utf8(hdr_default(adapter, source_id));
  }
}  // namespace hdr_peak_profile
