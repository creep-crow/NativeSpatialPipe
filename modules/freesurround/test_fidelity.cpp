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

double run_mono_peak_direct(channel_setup setup,
                            float center_image,
                            unsigned channel_index,
                            double amplitude = 1.0,
                            bool set_center_image = true) {
  CFreeSurroundDecoder dec(setup, kWindow, kSampleRate);
  dec.SetBassRedirection(false);
  if (set_center_image) {
    dec.SetCenterImage(center_image);
  }

  std::array<float, kHop> left{};
  std::array<float, kHop> right{};
  float* inputs[2] = {left.data(), right.data()};

  double peak = 0.0;
  constexpr unsigned kTotalHops = 40;
  constexpr unsigned kWarmupHops = 10;

  for (unsigned h = 0; h < kTotalHops; ++h) {
    for (unsigned i = 0; i < kHop; ++i) {
      const double t = static_cast<double>(h * kHop + i) / static_cast<double>(kSampleRate);
      const float s = static_cast<float>(amplitude * std::sin(2.0 * kPi * 1000.0 * t));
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

  const double fc_035 = run_mono_peak_direct(cs_7point1, 0.35f, 1);

  const double fc_07 = run_mono_peak_direct(cs_7point1, 0.7f, 1);
  const double fl_07 = run_mono_peak_direct(cs_7point1, 0.7f, 0);
  const double fr_07 = run_mono_peak_direct(cs_7point1, 0.7f, 2);

  const double fc_075 = run_mono_peak_direct(cs_7point1, 0.75f, 1);
  const double fl_075 = run_mono_peak_direct(cs_7point1, 0.75f, 0);
  const double fr_075 = run_mono_peak_direct(cs_7point1, 0.75f, 2);

  const double fc_080 = run_mono_peak_direct(cs_7point1, 0.80f, 1);
  const double fl_080 = run_mono_peak_direct(cs_7point1, 0.80f, 0);
  const double fr_080 = run_mono_peak_direct(cs_7point1, 0.80f, 2);

  const double fc_10 = run_mono_peak_direct(cs_7point1, 1.0f, 1);
  const double fl_10 = run_mono_peak_direct(cs_7point1, 1.0f, 0);
  const double fr_10 = run_mono_peak_direct(cs_7point1, 1.0f, 2);

  const double fc_def = run_mono_peak_direct(cs_7point1, 1.0f, 1, 1.0, false);
  const double fl_def = run_mono_peak_direct(cs_7point1, 1.0f, 0, 1.0, false);
  const double fr_def = run_mono_peak_direct(cs_7point1, 1.0f, 2, 1.0, false);

  // -6 dBFS mono (amplitude = 0.5) unclamped linearity & scale-invariance check.
  const double fc_035_m6 = run_mono_peak_direct(cs_7point1, 0.35f, 1, 0.5);
  const double fc_07_m6 = run_mono_peak_direct(cs_7point1, 0.7f, 1, 0.5);

  // Out-of-range clamping checks.
  const double fc_neg = run_mono_peak_direct(cs_7point1, -0.5f, 1);
  const double fl_neg = run_mono_peak_direct(cs_7point1, -0.5f, 0);
  const double fc_hi = run_mono_peak_direct(cs_7point1, 2.5f, 1);

  std::printf(
      "CenterImage sweep (1 kHz 0 dBFS mono, cs_7point1):\n"
      "  0.00: FL=%.4f FC=%.4f FR=%.4f\n"
      "  0.35: FC=%.4f (-6 dBFS FC=%.4f)\n"
      "  0.70: FL=%.4f FC=%.4f FR=%.4f (-6 dBFS FC=%.4f)\n"
      "  0.75: FL=%.4f FC=%.4f FR=%.4f\n"
      "  0.80: FL=%.4f FC=%.4f FR=%.4f\n"
      "  1.00: FL=%.4f FC=%.4f FR=%.4f\n"
      "  dflt: FL=%.4f FC=%.4f FR=%.4f\n",
      fl_00, fc_00, fr_00,
      fc_035, fc_035_m6,
      fl_07, fc_07, fr_07, fc_07_m6,
      fl_075, fc_075, fr_075,
      fl_080, fc_080, fr_080,
      fl_10, fc_10, fr_10,
      fl_def, fc_def, fr_def);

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
  if (fc_075 >= 1.0 || fl_075 >= 1.0 || fr_075 >= 1.0) {
    std::fprintf(stderr, "FAIL: CenterImage=0.75 exceeded 0 dBFS: FL=%.4f FC=%.4f FR=%.4f\n",
                 fl_075, fc_075, fr_075);
    ok = false;
  }
  if (fc_080 >= 1.0 || fl_080 >= 1.0 || fr_080 >= 1.0) {
    std::fprintf(stderr, "FAIL: CenterImage=0.80 exceeded 0 dBFS: FL=%.4f FC=%.4f FR=%.4f\n",
                 fl_080, fc_080, fr_080);
    ok = false;
  }
  if (fc_10 >= 1.0 || fl_10 >= 1.0 || fr_10 >= 1.0) {
    std::fprintf(stderr, "FAIL: CenterImage=1.0 exceeded 0 dBFS: FL=%.4f FC=%.4f FR=%.4f\n",
                 fl_10, fc_10, fr_10);
    ok = false;
  }
  if (fc_def >= 1.0 || fl_def >= 1.0 || fr_def >= 1.0) {
    std::fprintf(stderr, "FAIL: Constructor default exceeded 0 dBFS: FL=%.4f FC=%.4f FR=%.4f\n",
                 fl_def, fc_def, fr_def);
    ok = false;
  }
  if (std::fabs(fc_035 - 0.5 * fc_07) > 1e-3) {
    std::fprintf(stderr, "FAIL: Unclamped CenterImage=0.35 FC=%.4f != 0.5 * %.4f\n",
                 fc_035, fc_07);
    ok = false;
  }
  if (std::fabs(fc_035_m6 - 0.5 * fc_07_m6) > 1e-3 ||
      std::fabs(fc_07_m6 - 0.5 * fc_07) > 1e-3) {
    std::fprintf(stderr,
                 "FAIL: -6 dBFS mono unclamped FC linearity violated: fc_035=%.4f fc_07=%.4f (0 dBFS fc_07=%.4f)\n",
                 fc_035_m6, fc_07_m6, fc_07);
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

struct StereoMetrics {
  double energy_error_db = 0.0;
  double max_peak = 0.0;
  std::array<double, 12> channel_peaks{};
};

StereoMetrics measure_stereo_via_legacy_abi(const std::vector<float>& src_l,
                                            const std::vector<float>& src_r,
                                            unsigned warmup,
                                            unsigned analyze) {
  void* st = nsp_fs_open();
  if (!st) {
    std::fprintf(stderr, "FAIL: nsp_fs_open() returned null\n");
    std::exit(1);
  }
  const unsigned delay = nsp_fs_delay();
  const unsigned total = warmup + analyze;
  std::vector<float> in(2 * kHop, 0.0f);
  std::vector<float> out(12 * kHop, 0.0f);

  double out_energy = 0.0;
  double in_energy = 0.0;
  StereoMetrics m;

  for (unsigned pos = 0; pos < total; pos += kHop) {
    std::copy_n(src_l.data() + pos, kHop, in.data());
    std::copy_n(src_r.data() + pos, kHop, in.data() + kHop);
    if (!nsp_fs_process(st, in.data(), out.data(), kHop)) {
      std::fprintf(stderr, "FAIL: nsp_fs_process() failed\n");
      nsp_fs_close(st);
      std::exit(1);
    }
    if (pos >= warmup) {
      for (unsigned i = 0; i < kHop; ++i) {
        const unsigned src_idx = pos + i - delay;
        const double l = static_cast<double>(src_l[src_idx]);
        const double r = static_cast<double>(src_r[src_idx]);
        in_energy += l * l + r * r;
      }
      for (unsigned c = 0; c < 12; ++c) {
        for (unsigned i = 0; i < kHop; ++i) {
          const double v = static_cast<double>(out[c * kHop + i]);
          const double av = std::fabs(v);
          if (av > m.channel_peaks[c]) {
            m.channel_peaks[c] = av;
          }
          if (av > m.max_peak) {
            m.max_peak = av;
          }
          out_energy += v * v;
        }
      }
    }
  }
  nsp_fs_close(st);
  m.energy_error_db = 10.0 * std::log10(std::max(out_energy, 1e-30) / std::max(in_energy, 1e-30));
  return m;
}

StereoMetrics measure_stereo_via_mature_abi(const std::vector<float>& src_l,
                                            const std::vector<float>& src_r,
                                            unsigned warmup,
                                            unsigned analyze) {
  void* st = nsp_fs_mature_open();
  if (!st) {
    std::fprintf(stderr, "FAIL: nsp_fs_mature_open() returned null\n");
    std::exit(1);
  }
  const unsigned delay = nsp_fs_delay();
  const unsigned total = warmup + analyze;
  const unsigned src_start = warmup - delay;
  const unsigned src_end = src_start + analyze;

  std::vector<float> in(2 * kHop, 0.0f);
  std::vector<float> out(12 * kHop, 0.0f);

  double out_energy = 0.0;
  double in_energy = 0.0;
  unsigned analyzed_frames = 0;
  StereoMetrics m;

  for (unsigned pos = 0; pos < total; pos += kHop) {
    std::copy_n(src_l.data() + pos, kHop, in.data());
    std::copy_n(src_r.data() + pos, kHop, in.data() + kHop);
    if (nsp_fs_mature_push(st, in.data(), kHop) != 0) {
      std::fprintf(stderr, "FAIL: nsp_fs_mature_push() failed\n");
      nsp_fs_mature_close(st);
      std::exit(1);
    }
    uint64_t first = 0;
    unsigned frames = 0;
    while (nsp_fs_mature_pull(st, out.data(), kHop, &first, &frames) == 1) {
      for (unsigned i = 0; i < frames; ++i) {
        const uint64_t idx = first + i;
        if (idx >= src_start && idx < src_end) {
          ++analyzed_frames;
          const double l = static_cast<double>(src_l[idx]);
          const double r = static_cast<double>(src_r[idx]);
          in_energy += l * l + r * r;
          for (unsigned c = 0; c < 12; ++c) {
            const double v = static_cast<double>(out[c * frames + i]);
            const double av = std::fabs(v);
            if (av > m.channel_peaks[c]) {
              m.channel_peaks[c] = av;
            }
            if (av > m.max_peak) {
              m.max_peak = av;
            }
            out_energy += v * v;
          }
        }
      }
    }
  }
  nsp_fs_mature_close(st);
  if (analyzed_frames != analyze) {
    std::fprintf(stderr, "FAIL: mature ABI analyzed %u frames, expected %u\n",
                 analyzed_frames, analyze);
    std::exit(1);
  }
  m.energy_error_db = 10.0 * std::log10(std::max(out_energy, 1e-30) / std::max(in_energy, 1e-30));
  return m;
}

bool test_stereo_phase_energy_and_hard_pan() {
  constexpr unsigned kWarmup = 4800;
  constexpr unsigned kAnalyze = 24000;
  constexpr unsigned kTotal = kWarmup + kAnalyze;
  constexpr double kFreq = 1000.0;

  bool ok = true;
  std::printf("Stereo phase energy sweep (1 kHz, N=480, H=240, CenterImage=0.7):\n");
  for (double deg : {0.0, 60.0, 90.0, 120.0, 180.0}) {
    const double phase_rad = deg * kPi / 180.0;
    std::vector<float> src_l(kTotal);
    std::vector<float> src_r(kTotal);
    for (unsigned i = 0; i < kTotal; ++i) {
      const double t = static_cast<double>(i) / static_cast<double>(kSampleRate);
      src_l[i] = static_cast<float>(std::sin(2.0 * kPi * kFreq * t));
      src_r[i] = static_cast<float>(std::sin(2.0 * kPi * kFreq * t + phase_rad));
    }

    const StereoMetrics leg = measure_stereo_via_legacy_abi(src_l, src_r, kWarmup, kAnalyze);
    const StereoMetrics mat = measure_stereo_via_mature_abi(src_l, src_r, kWarmup, kAnalyze);

    std::printf("  %5.1f deg: legacy=%+.3f dB (peak=%.4f), mature=%+.3f dB (peak=%.4f)\n",
                deg, leg.energy_error_db, leg.max_peak, mat.energy_error_db, mat.max_peak);

    if (std::fabs(leg.energy_error_db) > 0.5) {
      std::fprintf(stderr, "FAIL: legacy %.1f deg energy error %+.3f dB exceeds +-0.5 dB\n",
                   deg, leg.energy_error_db);
      ok = false;
    }
    if (std::fabs(mat.energy_error_db) > 0.5) {
      std::fprintf(stderr, "FAIL: mature %.1f deg energy error %+.3f dB exceeds +-0.5 dB\n",
                   deg, mat.energy_error_db);
      ok = false;
    }
  }

  // Off-center front points: verify energy stays flat and peaks stay below 0 dBFS.
  struct OffCenterCase {
    const char* label;
    double amp_l;
    double amp_r;
    double deg;
  };
  const std::array<OffCenterCase, 2> off_center_cases = {{
      {"L=1.0, R=0.10, 40 deg", 1.0, 0.10, 40.0},
      {"L=1.0, R=0.50, 0 deg", 1.0, 0.50, 0.0},
  }};
  for (const auto& tc : off_center_cases) {
    const double phase_rad = tc.deg * kPi / 180.0;
    std::vector<float> src_l(kTotal);
    std::vector<float> src_r(kTotal);
    for (unsigned i = 0; i < kTotal; ++i) {
      const double t = static_cast<double>(i) / static_cast<double>(kSampleRate);
      src_l[i] = static_cast<float>(tc.amp_l * std::sin(2.0 * kPi * kFreq * t));
      src_r[i] = static_cast<float>(tc.amp_r * std::sin(2.0 * kPi * kFreq * t + phase_rad));
    }

    const StereoMetrics leg = measure_stereo_via_legacy_abi(src_l, src_r, kWarmup, kAnalyze);
    const StereoMetrics mat = measure_stereo_via_mature_abi(src_l, src_r, kWarmup, kAnalyze);

    std::printf("  %s: legacy=%+.3f dB (peak=%.4f), mature=%+.3f dB (peak=%.4f)\n",
                tc.label, leg.energy_error_db, leg.max_peak, mat.energy_error_db, mat.max_peak);

    for (const auto& [name, m] : std::array<std::pair<const char*, StereoMetrics>, 2>{
             {{"legacy", leg}, {"mature", mat}}}) {
      if (std::fabs(m.energy_error_db) > 0.5) {
        std::fprintf(stderr, "FAIL: %s %s energy error %+.3f dB exceeds +-0.5 dB\n",
                     name, tc.label, m.energy_error_db);
        ok = false;
      }
      if (m.max_peak >= 1.0) {
        std::fprintf(stderr, "FAIL: %s %s peak %.4f >= 1.0000\n",
                     name, tc.label, m.max_peak);
        ok = false;
      }
    }
  }

  // Hard-left 1 kHz stereo (L=1.0, R=0.0): 0.00 dB energy error and 0.00 dBFS peak on FL.
  {
    std::vector<float> src_l(kTotal);
    std::vector<float> src_r(kTotal, 0.0f);
    for (unsigned i = 0; i < kTotal; ++i) {
      const double t = static_cast<double>(i) / static_cast<double>(kSampleRate);
      src_l[i] = static_cast<float>(std::sin(2.0 * kPi * kFreq * t));
    }
    const StereoMetrics leg = measure_stereo_via_legacy_abi(src_l, src_r, kWarmup, kAnalyze);
    const StereoMetrics mat = measure_stereo_via_mature_abi(src_l, src_r, kWarmup, kAnalyze);

    std::printf("Hard-left (L=1.0, R=0.0): legacy=%+.3f dB (FL=%.4f), mature=%+.3f dB (FL=%.4f)\n",
                leg.energy_error_db, leg.channel_peaks[0],
                mat.energy_error_db, mat.channel_peaks[0]);

    for (const auto& [name, m] : std::array<std::pair<const char*, StereoMetrics>, 2>{
             {{"legacy", leg}, {"mature", mat}}}) {
      if (std::fabs(m.energy_error_db) > 0.05) {
        std::fprintf(stderr, "FAIL: %s hard-left energy error %+.3f dB != 0.00 dB\n",
                     name, m.energy_error_db);
        ok = false;
      }
      if (std::fabs(m.channel_peaks[0] - 1.0) > 1e-3) {
        std::fprintf(stderr, "FAIL: %s hard-left FL peak %.4f != 1.0000\n",
                     name, m.channel_peaks[0]);
        ok = false;
      }
    }
  }

  return ok;
}

bool test_uncorrelated_white_noise_energy() {
  constexpr unsigned kWarmup = 4800;
  constexpr unsigned kAnalyze = 48000;
  constexpr unsigned kTotal = kWarmup + kAnalyze;

  auto next_uniform = [](uint64_t& state) -> float {
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    const uint64_t x = state * 2685821657736338717ULL;
    const double u = static_cast<double>(x >> 11) * (1.0 / 9007199254740992.0);
    return static_cast<float>((2.0 * u - 1.0) * 0.25);
  };

  uint64_t seed_l = 0x123456789abcdef1ULL;
  uint64_t seed_r = 0xfedcba9876543217ULL;
  std::vector<float> src_l(kTotal);
  std::vector<float> src_r(kTotal);
  for (unsigned i = 0; i < kTotal; ++i) {
    src_l[i] = next_uniform(seed_l);
    src_r[i] = next_uniform(seed_r);
  }

  const StereoMetrics leg = measure_stereo_via_legacy_abi(src_l, src_r, kWarmup, kAnalyze);
  const StereoMetrics mat = measure_stereo_via_mature_abi(src_l, src_r, kWarmup, kAnalyze);

  std::printf("Uncorrelated white noise energy: legacy=%+.3f dB, mature=%+.3f dB\n",
              leg.energy_error_db, mat.energy_error_db);

  bool ok = true;
  if (std::fabs(leg.energy_error_db) > 0.5) {
    std::fprintf(stderr, "FAIL: legacy white noise energy error %+.3f dB exceeds +-0.5 dB\n",
                 leg.energy_error_db);
    ok = false;
  }
  if (std::fabs(mat.energy_error_db) > 0.5) {
    std::fprintf(stderr, "FAIL: mature white noise energy error %+.3f dB exceeds +-0.5 dB\n",
                 mat.energy_error_db);
    ok = false;
  }
  return ok;
}

bool test_off_center_antiphase_rear_headroom() {
  constexpr unsigned kWarmup = 4800;
  constexpr unsigned kAnalyze = 24000;
  constexpr unsigned kTotal = kWarmup + kAnalyze;
  constexpr double kFreq = 1000.0;

  struct Case {
    const char* label;
    double amp_l;
    double amp_r;
    unsigned dom_ch;
    unsigned sub_ch;
  };
  // NSp channel order: 6=BL, 7=BR.
  const std::array<Case, 2> cases = {{
      {"L=1.0, R=0.8 (180 deg)", 1.0, 0.8, 6, 7},
      {"L=0.8, R=1.0 (180 deg)", 0.8, 1.0, 7, 6},
  }};

  bool ok = true;
  std::printf("Off-center anti-phase rear headroom (1 kHz, 180 deg):\n");
  for (const auto& tc : cases) {
    std::vector<float> src_l(kTotal);
    std::vector<float> src_r(kTotal);
    for (unsigned i = 0; i < kTotal; ++i) {
      const double t = static_cast<double>(i) / static_cast<double>(kSampleRate);
      const double s = std::sin(2.0 * kPi * kFreq * t);
      src_l[i] = static_cast<float>(tc.amp_l * s);
      src_r[i] = static_cast<float>(-tc.amp_r * s);
    }

    const StereoMetrics leg = measure_stereo_via_legacy_abi(src_l, src_r, kWarmup, kAnalyze);
    const StereoMetrics mat = measure_stereo_via_mature_abi(src_l, src_r, kWarmup, kAnalyze);

    std::printf("  %s: legacy=%+.3f dB [BL=%.6f, BR=%.6f], mature=%+.3f dB [BL=%.6f, BR=%.6f]\n",
                tc.label,
                leg.energy_error_db, leg.channel_peaks[6], leg.channel_peaks[7],
                mat.energy_error_db, mat.channel_peaks[6], mat.channel_peaks[7]);

    for (const auto& [name, m] : std::array<std::pair<const char*, StereoMetrics>, 2>{
             {{"legacy", leg}, {"mature", mat}}}) {
      if (std::fabs(m.energy_error_db) > 0.5) {
        std::fprintf(stderr, "FAIL: %s %s energy error %+.3f dB exceeds +-0.5 dB\n",
                     name, tc.label, m.energy_error_db);
        ok = false;
      }
      if (m.channel_peaks[6] > 1.0 || m.channel_peaks[7] > 1.0) {
        std::fprintf(stderr, "FAIL: %s %s rear peak exceeded 1.0000 (BL=%.6f, BR=%.6f)\n",
                     name, tc.label, m.channel_peaks[6], m.channel_peaks[7]);
        ok = false;
      }
      if (m.channel_peaks[tc.dom_ch] <= 2.0 * m.channel_peaks[tc.sub_ch] ||
          m.channel_peaks[tc.dom_ch] < 0.9) {
        std::fprintf(stderr, "FAIL: %s %s lost rear directional dominance (dom=%.4f, sub=%.4f)\n",
                     name, tc.label, m.channel_peaks[tc.dom_ch], m.channel_peaks[tc.sub_ch]);
        ok = false;
      }
    }
  }
  return ok;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= test_subbass_and_sidebands();
  ok &= test_center_image_behavior_and_edge_cases();
  ok &= test_legacy_to_mature_parity();
  ok &= test_stereo_phase_energy_and_hard_pan();
  ok &= test_uncorrelated_white_noise_energy();
  ok &= test_off_center_antiphase_rear_headroom();
  if (!ok) {
    std::fprintf(stderr, "FreeSurround fidelity regression test FAILED.\n");
    return 1;
  }
  std::printf("FreeSurround fidelity regression test PASSED.\n");
  return 0;
}
