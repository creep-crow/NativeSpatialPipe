// FreeSurround fidelity regression test (N=480, H=240, 48 kHz).
// Verifies DC/Nyquist bin handling, sub-bass flatness, 200 Hz sideband suppression,
// m_CenterImage redistribution & clamping, channel setups without FC, and
// legacy-to-mature ABI parity.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "vendor/FreeSurroundDecoder.h"

extern "C" {
void* nsp_fs_open();
void nsp_fs_close(void* p);
void nsp_fs_reset(void* p);
unsigned nsp_fs_delay();
int nsp_fs_process(void* p, const float* in, float* out, unsigned n);
void* nsp_fs_mature_open();
void nsp_fs_mature_close(void* p);
void nsp_fs_mature_reset(void* p);
int nsp_fs_mature_push(void* p, const float* in, unsigned n);
int nsp_fs_mature_pull(void* p, float* out, unsigned capacity, uint64_t* first, unsigned* frames);
}

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr unsigned kSampleRate = 48000;
constexpr unsigned kWindow = 480;
constexpr unsigned kHop = 240;

struct ToneMetrics {
  double fund_rms = 0.0;
  double total_rms = 0.0;
  double max_sideband_dbc = -200.0;
  double peak_all_channels = 0.0;
  std::array<double, 12> channel_peaks{};
};

double dft_magnitude(const std::vector<double>& x, double freq_hz) {
  const size_t n = x.size();
  double re = 0.0;
  double im = 0.0;
  const double step = 2.0 * kPi * freq_hz / static_cast<double>(kSampleRate);
  for (size_t i = 0; i < n; ++i) {
    const double angle = step * static_cast<double>(i);
    re += x[i] * std::cos(angle);
    im -= x[i] * std::sin(angle);
  }
  return 2.0 * std::hypot(re, im) / static_cast<double>(n);
}

// Run a mono sine wave through the C ABI (nsp_fs_process, N=480, H=240,
// SetBassRedirection(false), SetCenterImage(0.7f)) and measure steady-state
// combined-energy RMS, fundamental tone gain, 200 Hz modulation sidebands,
// and per-channel peak levels.
ToneMetrics measure_mono_tone_via_abi(double freq_hz, double amplitude = 1.0) {
  void* st = nsp_fs_open();
  if (!st) {
    std::fprintf(stderr, "FAIL: nsp_fs_open() returned null\n");
    std::exit(1);
  }

  // 0.6 s total (28800 samples = 120 hops); discard first 4800 samples (0.1 s),
  // analyze next 24000 samples (0.5 s = exact integer cycles for 30, 40, 160, 170, 230, 240, 1000 Hz).
  constexpr unsigned kWarmup = 4800;
  constexpr unsigned kAnalyze = 24000;
  constexpr unsigned kTotal = kWarmup + kAnalyze;

  std::vector<float> in(2 * kHop, 0.0f);
  std::vector<float> out(12 * kHop, 0.0f);

  std::array<std::vector<double>, 12> channels;
  for (auto& ch : channels) {
    ch.reserve(kAnalyze);
  }

  for (unsigned pos = 0; pos < kTotal; pos += kHop) {
    for (unsigned i = 0; i < kHop; ++i) {
      const double t = static_cast<double>(pos + i) / static_cast<double>(kSampleRate);
      const float s = static_cast<float>(amplitude * std::sin(2.0 * kPi * freq_hz * t));
      in[i] = s;
      in[kHop + i] = s;
    }
    if (!nsp_fs_process(st, in.data(), out.data(), kHop)) {
      std::fprintf(stderr, "FAIL: nsp_fs_process() failed\n");
      nsp_fs_close(st);
      std::exit(1);
    }
    if (pos >= kWarmup) {
      for (unsigned c = 0; c < 12; ++c) {
        for (unsigned i = 0; i < kHop; ++i) {
          channels[c].push_back(static_cast<double>(out[c * kHop + i]));
        }
      }
    }
  }
  nsp_fs_close(st);

  ToneMetrics m;
  double fund_power = 0.0;
  double total_power = 0.0;
  double max_sb_power = 0.0;

  // Check 200 Hz hop-rate modulation sidebands (200 - f, 200 + f).
  const double sb_low = std::fabs(200.0 - freq_hz);
  const double sb_high = 200.0 + freq_hz;

  for (unsigned c = 0; c < 12; ++c) {
    double ch_peak = 0.0;
    double ch_sq = 0.0;
    for (double v : channels[c]) {
      const double av = std::fabs(v);
      if (av > ch_peak) {
        ch_peak = av;
      }
      ch_sq += v * v;
    }
    m.channel_peaks[c] = ch_peak;
    if (ch_peak > m.peak_all_channels) {
      m.peak_all_channels = ch_peak;
    }
    total_power += ch_sq / static_cast<double>(kAnalyze);

    const double f_amp = dft_magnitude(channels[c], freq_hz);
    fund_power += 0.5 * f_amp * f_amp;

    if (freq_hz < 100.0) {
      const double sb_l = dft_magnitude(channels[c], sb_low);
      const double sb_h = dft_magnitude(channels[c], sb_high);
      max_sb_power += 0.5 * (sb_l * sb_l + sb_h * sb_h);
    }
  }

  m.fund_rms = std::sqrt(fund_power);
  m.total_rms = std::sqrt(total_power);
  if (freq_hz < 100.0 && fund_power > 0.0) {
    m.max_sideband_dbc = 10.0 * std::log10(std::max(max_sb_power, 1e-30) / fund_power);
  }
  return m;
}

double run_mono_peak_direct(channel_setup setup, float center_image, unsigned channel_index) {
  CFreeSurroundDecoder dec(setup, kWindow, kSampleRate);
  dec.SetBassRedirection(false);
  dec.SetCenterImage(center_image);

  std::array<float, kHop> left{};
  std::array<float, kHop> right{};
  float* inputs[2] = {left.data(), right.data()};

  double peak = 0.0;
  constexpr unsigned kTotalHops = 40;
  constexpr unsigned kWarmupHops = 10;

  for (unsigned h = 0; h < kTotalHops; ++h) {
    for (unsigned i = 0; i < kHop; ++i) {
      const double t = static_cast<double>(h * kHop + i) / static_cast<double>(kSampleRate);
      const float s = static_cast<float>(std::sin(2.0 * kPi * 1000.0 * t));
      left[i] = s;
      right[i] = s;
    }
    dec.DecodeHalf(inputs);
    if (h >= kWarmupHops) {
      float** out = dec.getOutputBuffers();
      for (unsigned i = 0; i < kHop; ++i) {
        const double av = std::fabs(static_cast<double>(out[channel_index][kHop + i]));
        if (av > peak) {
          peak = av;
        }
      }
    }
  }
  return peak;
}

bool test_subbass_and_sidebands() {
  const ToneMetrics m1k = measure_mono_tone_via_abi(1000.0, 1.0);
  const ToneMetrics m30 = measure_mono_tone_via_abi(30.0, 1.0);
  const ToneMetrics m40 = measure_mono_tone_via_abi(40.0, 1.0);

  const double gain30_db = 20.0 * std::log10(m30.fund_rms / m1k.fund_rms);
  const double gain40_db = 20.0 * std::log10(m40.fund_rms / m1k.fund_rms);
  const double peak1k_dbfs = 20.0 * std::log10(m1k.peak_all_channels);

  std::printf(
      "Sub-bass & peak metrics (N=480, H=240, CenterImage=0.7):\n"
      "  30 Hz gain vs 1 kHz: %+.3f dB (200 Hz sidebands: %.2f dBc)\n"
      "  40 Hz gain vs 1 kHz: %+.3f dB (200 Hz sidebands: %.2f dBc)\n"
      "  1 kHz 0 dBFS mono max peak: %.4f (%+.2f dBFS) [FL=%.4f, FR=%.4f, FC=%.4f]\n",
      gain30_db, m30.max_sideband_dbc,
      gain40_db, m40.max_sideband_dbc,
      m1k.peak_all_channels, peak1k_dbfs,
      m1k.channel_peaks[0], m1k.channel_peaks[1], m1k.channel_peaks[2]);

  bool ok = true;
  if (std::fabs(gain30_db) > 0.5) {
    std::fprintf(stderr, "FAIL: 30 Hz gain droop %.3f dB exceeds +-0.5 dB\n", gain30_db);
    ok = false;
  }
  if (std::fabs(gain40_db) > 0.5) {
    std::fprintf(stderr, "FAIL: 40 Hz gain droop %.3f dB exceeds +-0.5 dB\n", gain40_db);
    ok = false;
  }
  if (m30.max_sideband_dbc >= -45.0) {
    std::fprintf(stderr, "FAIL: 30 Hz sidebands %.2f dBc >= -45 dBc\n", m30.max_sideband_dbc);
    ok = false;
  }
  if (m40.max_sideband_dbc >= -45.0) {
    std::fprintf(stderr, "FAIL: 40 Hz sidebands %.2f dBc >= -45 dBc\n", m40.max_sideband_dbc);
    ok = false;
  }
  if (m1k.peak_all_channels >= 1.0) {
    std::fprintf(stderr, "FAIL: 0 dBFS mono peaked at %.4f (%+.2f dBFS) >= 0 dBFS\n",
                 m1k.peak_all_channels, peak1k_dbfs);
    ok = false;
  }
  return ok;
}

bool test_center_image_behavior_and_edge_cases() {
  bool ok = true;

  // In cs_7point1 upstream order: 0=FL, 1=FC, 2=FR.
  const double fc_00 = run_mono_peak_direct(cs_7point1, 0.0f, 1);
  const double fl_00 = run_mono_peak_direct(cs_7point1, 0.0f, 0);
  const double fr_00 = run_mono_peak_direct(cs_7point1, 0.0f, 2);

  const double fc_07 = run_mono_peak_direct(cs_7point1, 0.7f, 1);
  const double fl_07 = run_mono_peak_direct(cs_7point1, 0.7f, 0);
  const double fr_07 = run_mono_peak_direct(cs_7point1, 0.7f, 2);

  const double fc_10 = run_mono_peak_direct(cs_7point1, 1.0f, 1);

  // Out-of-range clamping checks.
  const double fc_neg = run_mono_peak_direct(cs_7point1, -0.5f, 1);
  const double fl_neg = run_mono_peak_direct(cs_7point1, -0.5f, 0);
  const double fc_hi = run_mono_peak_direct(cs_7point1, 2.5f, 1);

  std::printf(
      "CenterImage sweep (1 kHz 0 dBFS mono, cs_7point1):\n"
      "  0.0: FL=%.4f FC=%.4f FR=%.4f\n"
      "  0.7: FL=%.4f FC=%.4f FR=%.4f\n"
      "  1.0: FC=%.4f\n",
      fl_00, fc_00, fr_00, fl_07, fc_07, fr_07, fc_10);

  if (fc_00 > 1e-6) {
    std::fprintf(stderr, "FAIL: CenterImage=0.0 should silence FC, got %.6f\n", fc_00);
    ok = false;
  }
  if (fl_00 >= 1.0 || fr_00 >= 1.0) {
    std::fprintf(stderr, "FAIL: CenterImage=0.0 FL/FR exceeded 0 dBFS: %.4f / %.4f\n", fl_00, fr_00);
    ok = false;
  }
  if (fc_07 >= 1.0 || fl_07 >= 1.0 || fr_07 >= 1.0) {
    std::fprintf(stderr, "FAIL: CenterImage=0.7 exceeded 0 dBFS: FL=%.4f FC=%.4f FR=%.4f\n",
                 fl_07, fc_07, fr_07);
    ok = false;
  }
  if (std::fabs(fc_07 - 0.7 * fc_10) > 1e-3) {
    std::fprintf(stderr, "FAIL: CenterImage=0.7 FC=%.4f != 0.7 * %.4f\n", fc_07, fc_10);
    ok = false;
  }
  if (std::fabs(fc_neg - fc_00) > 1e-6 || std::fabs(fl_neg - fl_00) > 1e-6) {
    std::fprintf(stderr, "FAIL: SetCenterImage(-0.5f) was not clamped to 0.0f\n");
    ok = false;
  }
  if (std::fabs(fc_hi - fc_10) > 1e-6) {
    std::fprintf(stderr, "FAIL: SetCenterImage(2.5f) was not clamped to 1.0f\n");
    ok = false;
  }

  // Channel setups without FC must skip center-image redistribution cleanly.
  for (channel_setup setup : {cs_stereo, cs_4point1_Side}) {
    const double fl_a = run_mono_peak_direct(setup, 0.0f, 0);
    const double fl_b = run_mono_peak_direct(setup, 1.0f, 0);
    if (std::fabs(fl_a - fl_b) > 1e-6 || !std::isfinite(fl_a)) {
      std::fprintf(stderr, "FAIL: Setup without FC altered by SetCenterImage (%.6f vs %.6f)\n",
                   fl_a, fl_b);
      ok = false;
    }
  }

  // Nyquist bin (Fs/2 = alternating +1, -1) must not be zeroed out.
  {
    CFreeSurroundDecoder dec(cs_7point1, kWindow, kSampleRate);
    dec.SetBassRedirection(false);
    dec.SetCenterImage(0.7f);
    std::array<float, kHop> left{};
    std::array<float, kHop> right{};
    float* inputs[2] = {left.data(), right.data()};
    double nyq_peak = 0.0;
    for (unsigned h = 0; h < 20; ++h) {
      for (unsigned i = 0; i < kHop; ++i) {
        const float s = ((h * kHop + i) & 1u) ? -1.0f : 1.0f;
        left[i] = s;
        right[i] = s;
      }
      dec.DecodeHalf(inputs);
      if (h >= 8) {
        float** out = dec.getOutputBuffers();
        for (unsigned c = 0; c < 7; ++c) {
          for (unsigned i = 0; i < kHop; ++i) {
            const double av = std::fabs(static_cast<double>(out[c][kHop + i]));
            if (!std::isfinite(av)) {
              std::fprintf(stderr, "FAIL: Non-finite output on Nyquist tone\n");
              ok = false;
            }
            if (av > nyq_peak) {
              nyq_peak = av;
            }
          }
        }
      }
    }
    if (nyq_peak < 0.5) {
      std::fprintf(stderr, "FAIL: Nyquist tone attenuated/zeroed (peak=%.4f)\n", nyq_peak);
      ok = false;
    }
  }

  return ok;
}

bool test_legacy_to_mature_parity() {
  void* legacy = nsp_fs_open();
  void* mature = nsp_fs_mature_open();
  if (!legacy || !mature) {
    std::fprintf(stderr, "FAIL: could not open legacy/mature states\n");
    if (legacy) nsp_fs_close(legacy);
    if (mature) nsp_fs_mature_close(mature);
    return false;
  }

  constexpr unsigned kTotalFrames = kHop * 24;
  std::vector<float> src_l(kTotalFrames);
  std::vector<float> src_r(kTotalFrames);
  for (unsigned i = 0; i < kTotalFrames; ++i) {
    const double t = static_cast<double>(i) / static_cast<double>(kSampleRate);
    src_l[i] = static_cast<float>(0.4 * std::sin(2.0 * kPi * 30.0 * t) +
                                  0.3 * std::sin(2.0 * kPi * 440.0 * t) +
                                  0.2 * std::cos(2.0 * kPi * 2000.0 * t));
    src_r[i] = static_cast<float>(0.4 * std::sin(2.0 * kPi * 30.0 * t) +
                                  0.3 * std::sin(2.0 * kPi * 440.0 * t + 0.5) -
                                  0.15 * std::sin(2.0 * kPi * 3100.0 * t));
  }

  // Feed in mixed block sizes (120, 128, 240, 480) to exercise both paths.
  const unsigned delay = nsp_fs_delay();
  std::array<std::vector<float>, 12> legacy_out;
  for (auto& ch : legacy_out) {
    ch.resize(kTotalFrames, 0.0f);
  }
  std::array<std::vector<float>, 12> mature_out;
  for (auto& ch : mature_out) {
    ch.resize(kTotalFrames, 0.0f);
  }
  std::vector<bool> mature_written(kTotalFrames, false);

  const unsigned chunk_sizes[] = {120, 128, 240, 480};
  unsigned pos = 0;
  unsigned step = 0;
  while (pos < kTotalFrames) {
    const unsigned n = std::min(chunk_sizes[step++ % 4], kTotalFrames - pos);
    std::vector<float> in(2 * n);
    std::copy_n(src_l.data() + pos, n, in.data());
    std::copy_n(src_r.data() + pos, n, in.data() + n);

    std::vector<float> lout(12 * n, 0.0f);
    if (!nsp_fs_process(legacy, in.data(), lout.data(), n)) {
      std::fprintf(stderr, "FAIL: nsp_fs_process failed in parity test\n");
      nsp_fs_close(legacy);
      nsp_fs_mature_close(mature);
      return false;
    }
    for (unsigned c = 0; c < 12; ++c) {
      std::copy_n(lout.data() + c * n, n, legacy_out[c].data() + pos);
    }

    if (nsp_fs_mature_push(mature, in.data(), n) != 0) {
      std::fprintf(stderr, "FAIL: nsp_fs_mature_push failed in parity test\n");
      nsp_fs_close(legacy);
      nsp_fs_mature_close(mature);
      return false;
    }
    std::vector<float> mout(12 * kHop, 0.0f);
    uint64_t first = 0;
    unsigned frames = 0;
    while (nsp_fs_mature_pull(mature, mout.data(), kHop, &first, &frames) == 1) {
      if (frames != kHop) {
        std::fprintf(stderr, "FAIL: unexpected mature frame count %u\n", frames);
        nsp_fs_close(legacy);
        nsp_fs_mature_close(mature);
        return false;
      }
      for (unsigned i = 0; i < frames; ++i) {
        const uint64_t idx = first + i;
        if (idx < kTotalFrames) {
          for (unsigned c = 0; c < 12; ++c) {
            mature_out[c][idx] = mout[c * frames + i];
          }
          mature_written[idx] = true;
        }
      }
    }
    pos += n;
  }

  nsp_fs_close(legacy);
  nsp_fs_mature_close(mature);

  double max_diff = 0.0;
  unsigned compared = 0;
  for (unsigned idx = 0; idx + delay < kTotalFrames; ++idx) {
    if (!mature_written[idx]) {
      continue;
    }
    ++compared;
    for (unsigned c = 0; c < 12; ++c) {
      const double diff = std::fabs(static_cast<double>(mature_out[c][idx]) -
                                    static_cast<double>(legacy_out[c][idx + delay]));
      if (diff > max_diff) {
        max_diff = diff;
      }
    }
  }

  std::printf("Legacy-to-mature parity: compared %u frames (delay=%u), max_diff=%.3e\n",
              compared, delay, max_diff);
  if (compared < kHop * 16 || max_diff > 1e-6) {
    std::fprintf(stderr, "FAIL: legacy-to-mature parity violated (compared=%u, max_diff=%.3e)\n",
                 compared, max_diff);
    return false;
  }
  return true;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= test_subbass_and_sidebands();
  ok &= test_center_image_behavior_and_edge_cases();
  ok &= test_legacy_to_mature_parity();
  if (!ok) {
    std::fprintf(stderr, "FreeSurround fidelity regression test FAILED.\n");
    return 1;
  }
  std::printf("FreeSurround fidelity regression test PASSED.\n");
  return 0;
}
