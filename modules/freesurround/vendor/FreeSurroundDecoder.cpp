/*
 *      Copyright (C) 2014-2015 Team KODI
 *      Copyright (C) 2007-2010 Christian Kothe
 *      http://kodi.tv
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>
 *
 */

/*
 * passed upon fsurround available under
 * http://www.hydrogenaud.io/forums/index.php?showtopic=52235
 * written by pro_optimizer
 */

#include <cmath>
#include <vector>

#if defined(TARGET_WINDOWS)
  #include <algorithm>
#endif

#include "FreeSurroundDecoder.h"

const double pi      = 3.14159265358979323846;
const double epsilon = 0.000001;

#ifndef TARGET_WINDOWS
  #undef min
  #undef max
#endif // !TARGET_WINDOWS

// implementation of the shell class
CFreeSurroundDecoder::CFreeSurroundDecoder(channel_setup setup, unsigned blocksize, unsigned int samplerate)
  : m_ChannelSetup(setup),
    m_Channels((unsigned)chn_alloc[setup].size()),
    m_Samplerate(samplerate),
    m_BufferSize(blocksize),
    m_BufferSizeHalf(blocksize/2),
    m_FFTForward(kiss_fftr_alloc(blocksize,0,0,0)),
    m_FFTInverse(kiss_fftr_alloc(blocksize,1,0,0)),
    m_BufferEmpty(true),
    m_ActiveChannels((m_Channels > 1 && m_Channels <= 17) ? (m_Channels - 1) : 0),
    m_IdxFL(-1),
    m_IdxFC(-1),
    m_IdxFR(-1),
    m_ApplyCenterImage(false)
{
  // allocate per-channel buffers
  m_InputBuffer[0] = (float*)calloc(2*m_BufferSize, sizeof(float));
  m_InputBuffer[1] = (float*)calloc(2*m_BufferSize, sizeof(float));

  memset(m_OutputBuffer, 0, sizeof(m_OutputBuffer));
  for (unsigned i = 0; i < m_Channels; ++i)
  {
    m_OutputBuffer[i] = (float*)calloc(2 * m_BufferSize, sizeof(float));
    m_Signal[i]       = (cplx*)calloc(m_BufferSize, sizeof(cplx));
  }

  for (unsigned c = 0; c < 17; ++c)
    m_SideIdx[c] = 1;
  const std::vector<AE_DSP_CHANNEL_PRESENT> &ids = chn_id[m_ChannelSetup];
  const std::vector<float> &xsf = chn_xsf[m_ChannelSetup];
  for (unsigned c = 0; c < m_ActiveChannels; ++c)
  {
    if (c < ids.size())
    {
      if (ids[c] == AE_DSP_PRSNT_CH_FL)
        m_IdxFL = static_cast<int>(c);
      else if (ids[c] == AE_DSP_PRSNT_CH_FC)
        m_IdxFC = static_cast<int>(c);
      else if (ids[c] == AE_DSP_PRSNT_CH_FR)
        m_IdxFR = static_cast<int>(c);
    }
    m_SideIdx[c] = (c < xsf.size()) ? (1 + static_cast<int>(sign(xsf[c]))) : 1;
  }
  m_ApplyCenterImage = (m_IdxFL >= 0 && m_IdxFC >= 0 && m_IdxFR >= 0);

  // init the window function
  m_Window = (double*)malloc(m_BufferSize * sizeof(double));
  for (unsigned k=0; k < m_BufferSize; ++k)
    m_Window[k] = sqrt(0.5 * (1 - cos(2 * pi * k / m_BufferSize)) / m_BufferSize);

  m_Destination = (float*)calloc(m_BufferSize, sizeof(float));
  m_TotalLeft   = (float*)calloc(m_BufferSize, sizeof(float));
  m_TotalRight  = (float*)calloc(m_BufferSize, sizeof(float));
  m_FreqLeft    = (cplx*)calloc(m_BufferSize / 2 + 1, sizeof(cplx));
  m_FreqRight   = (cplx*)calloc(m_BufferSize / 2 + 1, sizeof(cplx));

  // set default parameters
  m_CircularWrap    = 90.0;
  m_Shift           = 0.0;
  m_Depth           = 1.0;
  m_Focus           = 0.0;
  m_CenterImage     = 1.0;
  m_FrontSeparation = 1.0;
  m_RearSeparation  = 1.0;
  m_LowCutoff       = 40.0 / m_Samplerate / 2.0 * m_BufferSizeHalf;
  m_HighCutoff      = 90.0 / m_Samplerate / 2.0 * m_BufferSizeHalf;
  m_UseLFE          = true;
  RebuildLfeTable();
}

CFreeSurroundDecoder::~CFreeSurroundDecoder()
{
  free(m_FFTForward);
  free(m_FFTInverse);

  free(m_InputBuffer[0]);
  free(m_InputBuffer[1]);
  free(m_Window);
  free(m_Destination);
  free(m_TotalLeft);
  free(m_TotalRight);
  free(m_FreqLeft);
  free(m_FreqRight);

  for (unsigned i = 0; i < m_Channels; ++i)
  {
    free(m_OutputBuffer[i]);
    free(m_Signal[i]);
  }
}

float **CFreeSurroundDecoder::getOutputBuffers()
{
  return m_OutputBuffer;
}

void CFreeSurroundDecoder::Decode(float **inputs)
{
  //! append incoming data to the end of the input buffer
  memcpy(&m_InputBuffer[0][m_BufferSizeHalf], &inputs[0][0], m_BufferSize*sizeof(float));
  memcpy(&m_InputBuffer[1][m_BufferSizeHalf], &inputs[1][0], m_BufferSize*sizeof(float));

  //! process first and second half, overlapped
  BufferedDecode(m_InputBuffer, 0);
  BufferedDecode(m_InputBuffer, m_BufferSizeHalf);

  //! shift last half of the input to the beginning (for overlapping with a future block)
  memcpy(&m_InputBuffer[0][0], &m_InputBuffer[0][m_BufferSize], m_BufferSizeHalf*sizeof(float));
  memcpy(&m_InputBuffer[1][0], &m_InputBuffer[1][m_BufferSize], m_BufferSizeHalf*sizeof(float));

  m_BufferEmpty = false;
}

void CFreeSurroundDecoder::DecodeHalf(float **inputs)
{
  memcpy(m_InputBuffer[0]+m_BufferSizeHalf, inputs[0], m_BufferSizeHalf*sizeof(float));
  memcpy(m_InputBuffer[1]+m_BufferSizeHalf, inputs[1], m_BufferSizeHalf*sizeof(float));
  BufferedDecode(m_InputBuffer, 0);
  memmove(m_InputBuffer[0], m_InputBuffer[0]+m_BufferSizeHalf, m_BufferSizeHalf*sizeof(float));
  memmove(m_InputBuffer[1], m_InputBuffer[1]+m_BufferSizeHalf, m_BufferSizeHalf*sizeof(float));
  m_BufferEmpty = false;
}

void CFreeSurroundDecoder::Flush()
{
  for (unsigned i = 0; i < m_Channels; ++i)
    memset(m_OutputBuffer[i], 0, 2 * m_BufferSize*sizeof(float));

  for(unsigned c=0;c<2;++c) memset(m_InputBuffer[c],0,2*m_BufferSize*sizeof(float));
  for(unsigned c=0;c<m_Channels;++c) memset(m_Signal[c],0,m_BufferSize*sizeof(cplx));
  m_BufferEmpty = true;
}

inline double CFreeSurroundDecoder::sqr(double x)
{
  return x * x;
}

inline double CFreeSurroundDecoder::amplitude(const cplx &x)
{
  return sqrt(sqr(x.real()) + sqr(x.imag()));
}

inline double CFreeSurroundDecoder::phase(const cplx &x)
{
  return atan2(x.imag(), x.real());
}

inline cplx CFreeSurroundDecoder::polar(double a, double p)
{
  return cplx(a * cos(p), a * sin(p));
}

inline double CFreeSurroundDecoder::Min(double a, double b)
{
  return a < b ? a : b;
}

inline double CFreeSurroundDecoder::Max(double a, double b)
{
  return a > b ? a : b;
}

inline double CFreeSurroundDecoder::clamp(double x)
{
  return Max(-1, Min(1, x));
}

inline double CFreeSurroundDecoder::sign(double x)
{
  return x < 0 ? -1 : (x > 0 ? 1 : 0);
}

inline double CFreeSurroundDecoder::EdgeDistance(double a)
{
  return Min(sqrt(1 + sqr(tan(a))), sqrt(1 + sqr(1 / tan(a))));
}

void CFreeSurroundDecoder::BufferedDecode(float *input[2], int ptr)
{
  //! demultiplex and apply window function
  for (unsigned k = 0; k < m_BufferSize; ++k)
  {
    m_TotalLeft[k]  = m_Window[k] * input[0][k+ptr];
    m_TotalRight[k] = m_Window[k] * input[1][k+ptr];
  }

  //! map into spectral domain
  kiss_fftr(m_FFTForward, m_TotalLeft,  (kiss_fft_cpx*)m_FreqLeft);
  kiss_fftr(m_FFTForward, m_TotalRight, (kiss_fft_cpx*)m_FreqRight);

  const int idxFL = m_IdxFL;
  const int idxFC = m_IdxFC;
  const int idxFR = m_IdxFR;
  const bool applyCenterImage = m_ApplyCenterImage;
  const float centerGain = m_CenterImage;
  const alloc_lut &alloc = chn_alloc[m_ChannelSetup];
  const std::vector<float> &xsf = chn_xsf[m_ChannelSetup];
  const std::vector<float> &ysf = chn_ysf[m_ChannelSetup];
  const unsigned activeChannels = m_ActiveChannels;

  //! compute multichannel output signal in the spectral domain
  for (unsigned int f = 0; f <= m_BufferSizeHalf; ++f)
  {
    //! get Lt/Rt amplitudes & unit phasors
    const double lRe = static_cast<double>(m_FreqLeft[f].real());
    const double lIm = static_cast<double>(m_FreqLeft[f].imag());
    const double rRe = static_cast<double>(m_FreqRight[f].real());
    const double rIm = static_cast<double>(m_FreqRight[f].imag());
    const double ampLSq = lRe * lRe + lIm * lIm;
    const double ampRSq = rRe * rRe + rIm * rIm;
    const double ampL = sqrt(ampLSq);
    const double ampR = sqrt(ampRSq);

    double uLre = 1.0, uLim = 0.0;
    if (ampL > 0.0)
    {
      const double invAmpL = 1.0 / ampL;
      uLre = lRe * invAmpL;
      uLim = lIm * invAmpL;
    }

    double uRre = 1.0, uRim = 0.0;
    if (ampR > 0.0)
    {
      const double invAmpR = 1.0 / ampR;
      uRre = rRe * invAmpR;
      uRim = rIm * invAmpR;
    }

    const double cRe = lRe + rRe;
    const double cIm = lIm + rIm;
    const double ampCSq = cRe * cRe + cIm * cIm;
    double uCre = 1.0, uCim = 0.0;
    if (ampCSq > 0.0)
    {
      const double invAmpC = 1.0 / sqrt(ampCSq);
      uCre = cRe * invAmpC;
      uCim = cIm * invAmpC;
    }

    //! calculate the amplitude & phase differences
    const double ampSum = ampL + ampR;
    double ampDiff   = clamp((ampSum < epsilon) ? 0.0 : (ampR - ampL) / ampSum);
    double phaseDiff = acos(clamp(uLre * uRre + uLim * uRim));

    double x, y;
    TransformDecode(ampDiff, phaseDiff, x, y);                              //!< decode into x/y soundfield position
    TransformCircularWrap(x, y, m_CircularWrap);                            //!< add wrap control
    y = clamp(y - m_Shift);                                                 //!< add shift control
    y = clamp(1 - (1-y)*m_Depth);                                           //!< add depth control
    TransformFocus(x,y,m_Focus);                                            //!< add focus control
    x = clamp(x * (m_FrontSeparation*(1+y)/2 + m_RearSeparation*(1-y)/2));  //!< add crossfeed control
    const double amp_total = sqrt(ampLSq + ampRSq);                         //!< get total signal amplitude
    const double maxInputAmp = Max(ampL, ampR);

    //! shared L/C/R unit phasors
    const double uRe[3] = { uLre, uCre, uRre };
    const double uIm[3] = { uLim, uCim, uRim };

    int p = MapToGrid(x), q=MapToGrid(y);                                   //!< compute 2d channel map indexes p/q and update x/y to fractional offsets in the map grid

    //! map position to channel volumes with constant-power weight normalization
    const double oneMinusX = 1.0 - x;
    const double oneMinusY = 1.0 - y;
    const double w00 = oneMinusX * oneMinusY;
    const double w10 = x * oneMinusY;
    const double w01 = oneMinusX * y;
    const double w11 = x * y;

    double weights[17];
    double weightEnergy = 0.0;
    for (unsigned c = 0; c < activeChannels; ++c)
    {
      const std::vector<float*> &a = alloc[c];
      const double w = w00 * a[q][p] + w10 * a[q][p+1] + w01 * a[q+1][p] + w11 * a[q+1][p+1];
      weights[c] = w;
      weightEnergy += w * w;
    }

    const double invWeightNorm = (weightEnergy > epsilon) ? (1.0 / sqrt(weightEnergy)) : 1.0;
    const double ampScale = amp_total * invWeightNorm;
    double amps[17];
    for (unsigned c = 0; c < activeChannels; ++c)
    {
      amps[c] = ampScale * weights[c];
    }

    const double maxSurroundCeiling = maxInputAmp * (1.0 - 1e-5);
    const double maxSurroundCeilingSq = maxSurroundCeiling * maxSurroundCeiling;
    const double energyEps = Max(1e-30, maxSurroundCeilingSq * 1e-12);
    double excessBySide[3] = {0.0, 0.0, 0.0};
    for (unsigned c = 0; c < activeChannels; ++c)
    {
      if (c < ysf.size() && ysf[c] <= 0.0f && amps[c] > maxSurroundCeiling)
      {
        const int sideIdx = m_SideIdx[c];
        excessBySide[sideIdx] += Max(0.0, amps[c] * amps[c] - maxSurroundCeilingSq);
        amps[c] = maxSurroundCeiling;
      }
    }

    auto redistributeExcess = [&](double &excess, auto isEligible)
    {
      while (excess > energyEps)
      {
        unsigned eligibleCount = 0;
        double totalHeadroom = 0.0;
        for (unsigned c = 0; c < activeChannels; ++c)
        {
          if (!isEligible(c))
            continue;
          const double headroom = maxSurroundCeilingSq - amps[c] * amps[c];
          if (headroom > energyEps)
          {
            ++eligibleCount;
            totalHeadroom += headroom;
          }
        }
        if (eligibleCount == 0 || totalHeadroom <= energyEps)
          break;

        if (excess >= totalHeadroom)
        {
          for (unsigned c = 0; c < activeChannels; ++c)
          {
            if (!isEligible(c))
              continue;
            const double headroom = maxSurroundCeilingSq - amps[c] * amps[c];
            if (headroom > energyEps)
              amps[c] = maxSurroundCeiling;
          }
          excess = Max(0.0, excess - totalHeadroom);
          break;
        }

        const double share = excess / static_cast<double>(eligibleCount);
        double distributed = 0.0;
        for (unsigned c = 0; c < activeChannels; ++c)
        {
          if (!isEligible(c))
            continue;
          const double currentSq = amps[c] * amps[c];
          const double headroom = maxSurroundCeilingSq - currentSq;
          if (headroom > energyEps)
          {
            const double add = Min(share, headroom);
            amps[c] = Min(maxSurroundCeiling, sqrt(currentSq + add));
            distributed += add;
          }
        }
        if (distributed <= energyEps)
          break;
        excess = Max(0.0, excess - distributed);
      }
    };

    for (int sideIdx = 0; sideIdx < 3; ++sideIdx)
    {
      if (excessBySide[sideIdx] <= energyEps)
        continue;
      redistributeExcess(excessBySide[sideIdx], [&](unsigned c) {
        return c < ysf.size() && ysf[c] <= 0.0f &&
               c < xsf.size() && m_SideIdx[c] == sideIdx;
      });
      redistributeExcess(excessBySide[sideIdx], [&](unsigned c) {
        return c < ysf.size() && ysf[c] > 0.0f &&
               c < xsf.size() && m_SideIdx[c] == sideIdx;
      });
      redistributeExcess(excessBySide[sideIdx], [&](unsigned c) {
        return c < ysf.size() && ysf[c] <= 0.0f;
      });
    }

    for (unsigned c = 0; c < activeChannels; ++c)
    {
      const int sIdx = m_SideIdx[c];
      m_Signal[c][f] = cplx(static_cast<kiss_fft_scalar>(amps[c] * uRe[sIdx]),
                            static_cast<kiss_fft_scalar>(amps[c] * uIm[sIdx]));
    }

    //! apply center image redistribution and FC headroom clamping before LFE redirection
    if (applyCenterImage)
    {
      const cplx flBefore = m_Signal[idxFL][f];
      const cplx centerBin = m_Signal[idxFC][f];
      const cplx frBefore = m_Signal[idxFR][f];
      const double flBeforeEnergy = sqr(static_cast<double>(flBefore.real())) + sqr(static_cast<double>(flBefore.imag()));
      const double frBeforeEnergy = sqr(static_cast<double>(frBefore.real())) + sqr(static_cast<double>(frBefore.imag()));
      const double centerEnergy = sqr(static_cast<double>(centerBin.real())) + sqr(static_cast<double>(centerBin.imag()));
      const double maxFrontCeiling = maxInputAmp * (1.0 - 1e-4);

      cplx fcSignal = centerBin * centerGain;
      const double fcBeforeClampEnergy = sqr(static_cast<double>(fcSignal.real())) + sqr(static_cast<double>(fcSignal.imag()));
      const double fcAmp = sqrt(fcBeforeClampEnergy);
      double clippedCenterEnergy = 0.0;
      if (fcAmp > maxFrontCeiling && fcAmp > 0.0)
      {
        const double fcClampScale = maxFrontCeiling / fcAmp;
        fcSignal *= static_cast<float>(fcClampScale);
        clippedCenterEnergy = Max(0.0, fcBeforeClampEnergy - sqr(maxFrontCeiling));
      }
      m_Signal[idxFC][f] = fcSignal;

      const double routedCenterEnergy =
          Max(0.0, 1.0 - sqr(static_cast<double>(centerGain))) * centerEnergy + clippedCenterEnergy;
      const double targetSideEnergy = flBeforeEnergy + frBeforeEnergy + routedCenterEnergy;

      if (routedCenterEnergy > 0.0 && centerEnergy > 0.0)
      {
        const float totalSideGain = static_cast<float>(sqrt(0.5 * routedCenterEnergy / centerEnergy));
        m_Signal[idxFL][f] += centerBin * totalSideGain;
        m_Signal[idxFR][f] += centerBin * totalSideGain;
      }

      const double flEnergy = sqr(static_cast<double>(m_Signal[idxFL][f].real())) + sqr(static_cast<double>(m_Signal[idxFL][f].imag()));
      const double frEnergy = sqr(static_cast<double>(m_Signal[idxFR][f].real())) + sqr(static_cast<double>(m_Signal[idxFR][f].imag()));
      const double actualSideEnergy = flEnergy + frEnergy;
      // Allow a 1.05x (+0.21 dB) cap to offset STFT overlap-add decorrelation on broadband
      // uncorrelated signals while keeping steady-state 2D stereo energy swing within +-0.2 dB.
      const double maxSideEnergy = targetSideEnergy * 1.05;
      double sideScale = 1.0;
      if (actualSideEnergy > maxSideEnergy && actualSideEnergy > 0.0)
        sideScale = sqrt(maxSideEnergy / actualSideEnergy);

      if (centerEnergy > epsilon * epsilon)
      {
        const double maxSideAmp = sqrt(Max(flEnergy, frEnergy)) * sideScale;
        if (maxSideAmp > maxFrontCeiling && maxSideAmp > 0.0)
          sideScale *= maxFrontCeiling / maxSideAmp;
      }

      if (sideScale < 1.0)
      {
        const float s = static_cast<float>(sideScale);
        m_Signal[idxFL][f] *= s;
        m_Signal[idxFR][f] *= s;
      }
    }

    //! optionally redirect bass
    if (m_UseLFE && f < m_HighCutoff)
    {
      //! level of LFE channel according to normalized frequency
      const float lfe_level = m_LfeLevels[f];
      //! assign LFE channel
      const double lfeAmp = static_cast<double>(lfe_level) * amp_total;
      m_Signal[m_Channels-1][f] = cplx(static_cast<kiss_fft_scalar>(lfeAmp * uRe[1]),
                                       static_cast<kiss_fft_scalar>(lfeAmp * uIm[1]));
      //! subtract the signal from the other channels
      const float dryScale = 1.0f - lfe_level;
      for (unsigned c = 0; c < activeChannels; ++c)
        m_Signal[c][f] *= dryScale;
    }

    //! kiss_fftri expects purely real DC and Nyquist bins
    if (f == 0 || f == m_BufferSizeHalf)
    {
      for (unsigned c = 0; c < m_Channels; ++c)
        m_Signal[c][f] = cplx(m_Signal[c][f].real(), 0);
    }
  }

  for (unsigned channel = 0; channel < m_Channels; ++channel)
  {
    //! shift the last 2/3 to the first 2/3 of the output buffer
    memmove(&m_OutputBuffer[channel][0], &m_OutputBuffer[channel][m_BufferSizeHalf], m_BufferSize*sizeof(float));
    //! and clear the rest
    memset(&m_OutputBuffer[channel][m_BufferSize], 0, m_BufferSizeHalf*sizeof(float));

    kiss_fftri(m_FFTInverse, (kiss_fft_cpx*)m_Signal[channel], &m_Destination[0]);

    //! add the result to the last 2/3 of the output buffer, windowed (and remultiplex)
    for (unsigned k = 0; k < m_BufferSize; ++k)
      m_OutputBuffer[channel][k+m_BufferSizeHalf] += m_Window[k]*m_Destination[k];
  }
}

int CFreeSurroundDecoder::MapToGrid(double &x)
{
  double gp = ((x+1)*0.5)*(grid_res-1);
  double i  = Min(grid_res-2,floor(gp));
  x = gp-i;
  return i;
}

void CFreeSurroundDecoder::TransformDecode(double a, double p, double &x, double &y)
{
  const double a2 = a * a;
  const double a4 = a2 * a2;
  const double p2 = p * p;
  const double p3 = p2 * p;
  const double p4 = p2 * p2;
  const double p5 = p3 * p2;
  const double p7 = p4 * p3;
  const double p9 = p7 * p2;
  const double p10 = p5 * p5;

  const double x1 = 1.0047 + p3 * (0.46804 - 0.2042 * p + p4 * (0.0080586 - 0.0001526 * p3));
  const double x3 = p * (-0.073512 + p3 * (-0.2499 + p3 * (0.016932 - 0.00027707 * p3)));
  const double x5 = p7 * (0.048105 + p3 * (-0.0065947 + 0.0016006 * p));
  const double x7 = p9 * (-0.0071132 + p2 * (0.0022336 - 0.0004804 * p));
  x = clamp(a * (x1 + a2 * (x3 + a2 * (x5 + a2 * x7))));

  const double y0 = 0.98592 + p * (-0.62237 + p * (0.077875 - 0.0026929 * p3));
  const double y2 = p * (0.4971 - 0.00032124 * p5);
  const double y4 = 9.2491e-006 * p10;
  const double y8 = 0.051549 + 1.0727e-014 * a2;
  y = clamp(y0 + a2 * (y2 + a2 * (y4 + a4 * y8)));
}

void CFreeSurroundDecoder::TransformCircularWrap(double &x, double &y, double refangle)
{
  if (refangle == 90)
    return;

  refangle = refangle * pi / 180.0;
  const double baseangle = 90.0 * pi / 180.0;
  // translate into edge-normalized polar coordinates
  double ang = atan2(x, y);
  const double len = Max(fabs(x), fabs(y));
  // apply circular_wrap transform
  if (fabs(ang) < baseangle * 0.5)
    // angle falls within the front region (to be enlarged)
    ang *= refangle / baseangle;
  else
    // angle falls within the rear region (to be shrunken)
    ang = pi - (-(((refangle - 2.0 * pi) * (pi - fabs(ang)) * sign(ang)) / (2.0 * pi - baseangle)));
  // translate back into soundfield position
  const double s = sin(ang);
  const double c = cos(ang);
  const double edgeDen = Max(fabs(s), fabs(c));
  if (edgeDen <= 0.0)
    return;
  const double scale = len / edgeDen;
  x = clamp(s * scale);
  y = clamp(c * scale);
}

void CFreeSurroundDecoder::TransformFocus(double &x, double &y, double focus)
{
  if (focus == 0)
    return;
  const double linf = Max(fabs(x), fabs(y));
  if (linf <= 0.0)
    return;
  const double len = clamp(linf);
  // apply focus
  const double newLen = focus > 0 ? 1.0 - pow(1.0 - len, 1.0 + focus * 20.0) : pow(len, 1.0 - focus * 20.0);
  // back-transform into euclidian soundfield position
  const double scale = newLen / linf;
  x = clamp(x * scale);
  y = clamp(y * scale);
}

void CFreeSurroundDecoder::RebuildLfeTable()
{
  m_LfeLevels.assign(m_BufferSizeHalf + 1, 0.0f);
  for (unsigned int f = 0; f <= m_BufferSizeHalf; ++f)
  {
    if (f < m_HighCutoff)
    {
      m_LfeLevels[f] = (f < m_LowCutoff)
          ? 1.0f
          : static_cast<float>(0.5 * (1.0 + cos(pi * (f - m_LowCutoff) / (m_HighCutoff - m_LowCutoff))));
    }
  }
}

void CFreeSurroundDecoder::SetCircularWrap(float v)
{
  m_CircularWrap = v;
}

void CFreeSurroundDecoder::SetShift(float v)
{
  m_Shift = v;
}

void CFreeSurroundDecoder::SetDepth(float v)
{
  m_Depth = v;
}

void CFreeSurroundDecoder::SetFocus(float v)
{
  m_Focus = v;
}

void CFreeSurroundDecoder::SetCenterImage(float v)
{
  m_CenterImage = static_cast<float>(Max(0.0, Min(1.0, static_cast<double>(v))));
}

void CFreeSurroundDecoder::SetFrontSeparation(float v)
{
  m_FrontSeparation = v;
}

void CFreeSurroundDecoder::SetRearSeparation(float v)
{
  m_RearSeparation = v;
}

void CFreeSurroundDecoder::SetLowCutoff(float v)
{
  m_LowCutoff = v/m_Samplerate/2.0*m_BufferSizeHalf;
  RebuildLfeTable();
}

void CFreeSurroundDecoder::SetHighCutoff(float v)
{
  m_HighCutoff = v/m_Samplerate/2.0*m_BufferSizeHalf;
  RebuildLfeTable();
}

void CFreeSurroundDecoder::SetBassRedirection(bool v)
{
  m_UseLFE = v;
}

unsigned CFreeSurroundDecoder::buffered()
{
  return m_BufferEmpty ? 0 : m_BufferSizeHalf;
}

unsigned CFreeSurroundDecoder::num_channels(channel_setup s)
{
  return chn_id[s].size();
}

AE_DSP_CHANNEL_PRESENT CFreeSurroundDecoder::channel_at(channel_setup s, unsigned i)
{
  return i < chn_id[s].size() ? chn_id[s][i] : AE_DSP_PRSNT_CH_UNDEFINED;
}
