/*
 *      Copyright (C) 2010-2013 Team XBMC
 *      http://xbmc.org
 *
 *  This Program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2, or (at your option)
 *  any later version.
 *
 *  This Program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with XBMC; see the file COPYING.  If not, see
 *  <http://www.gnu.org/licenses/>.
 *
 */

#version 100

#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#define KODI_FRAGMENT_PRECISION highp
#else
precision mediump float;
#define KODI_FRAGMENT_PRECISION mediump
#endif
#if defined(KODI_HDR_PGS_SDR_OUTPUT)
uniform KODI_FRAGMENT_PRECISION sampler2D m_samp0;
#elif defined(KODI_PREMULTIPLIED_ALPHA) && (defined(KODI_TRANSFER_PQ) || defined(KODI_HDR_PGS_PQ_OUTPUT))
uniform highp sampler2D m_samp0;
#else
uniform sampler2D m_samp0;
#endif
varying vec4 m_cord0;
uniform float m_sdrPeak;
uniform float m_sdrSaturation;
#if defined(KODI_HDR_PGS_PQ_OUTPUT)
uniform float m_hdrPgsPeak;
uniform float m_hdrPgsSaturation;
#endif
#if defined(KODI_SDR_IMAGE_SUBS)
uniform float m_sdrPgsPeak;
uniform float m_sdrPgsSaturation;
#endif

KODI_FRAGMENT_PRECISION float interleavedGradientNoise(KODI_FRAGMENT_PRECISION vec2 co)
{
  // Stable screen-space noise for dithering with lower ALU cost than sin-based hashing.
  return fract(52.9829189 * fract(0.06711056 * co.x + 0.00583715 * co.y));
}

uniform float m_guiSrgbDecode;
uniform float m_guiDither8;
uniform float m_guiTransferBypass;

vec3 guiSrgbToLinear(vec3 x)
{
  vec3 lo = x / 12.92;
  vec3 hi = pow(max((x + vec3(0.055)) / 1.055, vec3(1e-10)), vec3(2.4));
  return mix(lo, hi, step(vec3(0.04045), x));
}

vec3 adjustGuiForHdrOutput(vec3 x)
{
  x = pow(max(x, vec3(1e-10)), vec3(1.0 / 0.45));

  vec3 luma = vec3(dot(x, vec3(0.2126, 0.7152, 0.0722)));
  x = mix(luma, x, m_sdrSaturation);
  x = max(x, vec3(0.0));

  float gain = max(m_sdrPeak, 0.0);
  vec3 boosted = x * gain;

  if (gain > 1.0)
    x = boosted / (vec3(1.0) + x * (gain - 1.0));
  else
    x = boosted;

  x = pow(max(x, vec3(1e-10)), vec3(0.45));
  float dither = (interleavedGradientNoise(gl_FragCoord.xy) - 0.5) * mix(1.0 / 1024.0, 1.0 / 255.0, step(0.5, m_guiDither8));
  return clamp(x + vec3(dither), vec3(0.0), vec3(1.0));
}

vec3 convertGuiForPqOutput(vec3 x)
{
  const float ST2084_m1 = 2610.0 / (4096.0 * 4.0);
  const float ST2084_m2 = (2523.0 / 4096.0) * 128.0;
  const float ST2084_c1 = 3424.0 / 4096.0;
  const float ST2084_c2 = (2413.0 / 4096.0) * 32.0;
  const float ST2084_c3 = (2392.0 / 4096.0) * 32.0;

  const mat3 matx = mat3(
      0.627402, 0.069095, 0.016394,
      0.329292, 0.919544, 0.088028,
      0.043306, 0.011360, 0.895578);

  // REC.709 to linear (approximation)
  if (m_guiSrgbDecode > 0.5)
    x = guiSrgbToLinear(x);
  else
    x = pow(max(x, vec3(1e-10)), vec3(1.0 / 0.45));

  // REC.709 to BT.2020
  x = matx * x;
  x = max(x, vec3(0.0));

  // Optional saturation adjustment for SDR GUI when rendering into HDR PQ output.
  // Apply in linear BT.2020 and clamp to avoid out-of-gamut hue shifts.
  vec3 luma = vec3(dot(x, vec3(0.2627, 0.6780, 0.0593)));
  x = mix(luma, x, m_sdrSaturation);
  x = max(x, vec3(0.0));

  // Scale SDR peak (m_sdrPeak is nits/100)
  float peakNits = 100.0 * m_sdrPeak;

  // Linear (nits) normalized to 10,000 nits, then PQ encode
  x = pow(max(x * (peakNits / 10000.0), vec3(1e-10)), vec3(ST2084_m1));
  x = (ST2084_c1 + ST2084_c2 * x) / (1.0 + ST2084_c3 * x);
  x = pow(x, vec3(ST2084_m2));

  // Dither PQ output to reduce visible banding/stepping in gradients.
#if !defined(KODI_PREMULTIPLIED_ALPHA)
  float dither = (interleavedGradientNoise(gl_FragCoord.xy) - 0.5) * mix(1.0 / 1024.0, 1.0 / 255.0, step(0.5, m_guiDither8));
  x += vec3(dither);
#endif
  return clamp(x, vec3(0.0), vec3(1.0));
}

#if defined(KODI_HDR_PGS_PQ_OUTPUT)
vec3 decodePQ(vec3 x)
{
  const float ST2084_m1 = 2610.0 / (4096.0 * 4.0);
  const float ST2084_m2 = (2523.0 / 4096.0) * 128.0;
  const float ST2084_c1 = 3424.0 / 4096.0;
  const float ST2084_c2 = (2413.0 / 4096.0) * 32.0;
  const float ST2084_c3 = (2392.0 / 4096.0) * 32.0;

  x = clamp(x, vec3(0.0), vec3(1.0));
  vec3 p = pow(max(x, vec3(1e-10)), vec3(1.0 / ST2084_m2));
  vec3 num = max(p - vec3(ST2084_c1), vec3(0.0));
  vec3 den = max(vec3(ST2084_c2) - vec3(ST2084_c3) * p, vec3(1e-6));
  return pow(max(num / den, vec3(1e-10)), vec3(1.0 / ST2084_m1));
}

vec3 encodePQ(vec3 x)
{
  const float ST2084_m1 = 2610.0 / (4096.0 * 4.0);
  const float ST2084_m2 = (2523.0 / 4096.0) * 128.0;
  const float ST2084_c1 = 3424.0 / 4096.0;
  const float ST2084_c2 = (2413.0 / 4096.0) * 32.0;
  const float ST2084_c3 = (2392.0 / 4096.0) * 32.0;

  vec3 p = pow(max(x, vec3(1e-10)), vec3(ST2084_m1));
  vec3 y = (vec3(ST2084_c1) + vec3(ST2084_c2) * p) / (vec3(1.0) + vec3(ST2084_c3) * p);
  y = pow(y, vec3(ST2084_m2));
  return clamp(y, vec3(0.0), vec3(1.0));
}

vec3 convertHdrPgsForPqOutput(vec3 pq)
{
  vec3 linear = decodePQ(pq);

  vec3 luma = vec3(dot(linear, vec3(0.2627, 0.6780, 0.0593)));
  linear = mix(luma, linear, m_hdrPgsSaturation);

  linear = max(linear, vec3(0.0));

  float targetNorm = 0.05 * m_hdrPgsPeak;
  float maxC = max(max(linear.r, linear.g), linear.b);
  if (maxC > targetNorm)
    linear *= targetNorm / maxC;

  return encodePQ(linear);
}
#endif

#if defined(KODI_SDR_IMAGE_SUBS)
vec3 convertSdrImageSubsForPqOutput(vec3 x)
{
  const float ST2084_m1 = 2610.0 / (4096.0 * 4.0);
  const float ST2084_m2 = (2523.0 / 4096.0) * 128.0;
  const float ST2084_c1 = 3424.0 / 4096.0;
  const float ST2084_c2 = (2413.0 / 4096.0) * 32.0;
  const float ST2084_c3 = (2392.0 / 4096.0) * 32.0;

  const mat3 matx = mat3(
      0.627402, 0.069095, 0.016394,
      0.329292, 0.919544, 0.088028,
      0.043306, 0.011360, 0.895578);

  if (m_guiSrgbDecode > 0.5)
    x = guiSrgbToLinear(x);
  else
    x = pow(max(x, vec3(1e-10)), vec3(1.0 / 0.45));
  x = matx * x;
  x = max(x, vec3(0.0));

  vec3 luma = vec3(dot(x, vec3(0.2627, 0.6780, 0.0593)));
  x = mix(luma, x, m_sdrPgsSaturation);
  x = max(x, vec3(0.0));

  float peakNits = 100.0 * pow(max(m_sdrPgsPeak, 1e-10), 3.3219281);
  if (peakNits < 0.001)
    return vec3(0.0);
  vec3 x_pq = max(x * (peakNits / 10000.0), vec3(1e-10));
  x_pq = pow(x_pq, vec3(ST2084_m1));
  x = (ST2084_c1 + ST2084_c2 * x_pq) / (1.0 + ST2084_c3 * x_pq);
  x = pow(x, vec3(ST2084_m2));

#if !defined(KODI_PREMULTIPLIED_ALPHA)
  float dither = (interleavedGradientNoise(gl_FragCoord.xy) - 0.5) * mix(1.0 / 1024.0, 1.0 / 255.0, step(0.5, m_guiDither8));
  x += vec3(dither);
#endif
  return clamp(x, vec3(0.0), vec3(1.0));
}
#endif

#if defined(KODI_HDR_PGS_SDR_OUTPUT)
uniform bool m_hdrPgsSdrGamma24;

#ifdef GL_FRAGMENT_PRECISION_HIGH
const highp float kPowEps = 1e-10;
#else
// Keep the pow floor above the FP16 minimum normal.
const mediump float kPowEps = 6.2e-5;
#endif

KODI_FRAGMENT_PRECISION vec3 decodePQForSdrOutput(KODI_FRAGMENT_PRECISION vec3 pq)
{
  const KODI_FRAGMENT_PRECISION float m1 = 2610.0 / 16384.0;
  const KODI_FRAGMENT_PRECISION float m2 = 2523.0 / 32.0;
  const KODI_FRAGMENT_PRECISION float c1 = 3424.0 / 4096.0;
  const KODI_FRAGMENT_PRECISION float c2 = 2413.0 / 128.0;
  const KODI_FRAGMENT_PRECISION float c3 = 2392.0 / 128.0;

#ifdef GL_FRAGMENT_PRECISION_HIGH
  // Evaluate 1 - p as 1 - exp(-t), with t bounded by -log(c1) at PQ black.
  highp vec3 t = -log(clamp(pq, 7.309559e-7, 1.0)) * (1.0 / m2);
  highp vec3 tail = 1.0 / 6.0 + t * (-1.0 / 24.0 + t * (1.0 / 120.0 - t / 720.0));
  highp vec3 delta = t * (1.0 + t * (-0.5 + t * tail));
#else
  mediump vec3 clampedPq = clamp(pq, 0.0, 1.0);
  mediump vec3 delta = vec3(1.0) - pow(max(clampedPq, vec3(kPowEps)), vec3(1.0 / m2)) *
      step(vec3(kPowEps), clampedPq);
#endif
  KODI_FRAGMENT_PRECISION vec3 num = max(vec3(1.0 - c1) - delta, vec3(0.0));
  KODI_FRAGMENT_PRECISION vec3 den = vec3(c2 - c3) + c3 * delta;
  KODI_FRAGMENT_PRECISION vec3 ratio = num / den;
  return pow(max(ratio, vec3(kPowEps)), vec3(1.0 / m1)) * step(vec3(kPowEps), ratio);
}

KODI_FRAGMENT_PRECISION vec3 convertHdrPgsForSdrOutput(KODI_FRAGMENT_PRECISION vec3 pq)
{
  const KODI_FRAGMENT_PRECISION mat3 bt2020ToBt709 = mat3(
      1.6605, -0.1246, -0.0182,
     -0.5876,  1.1329, -0.1006,
     -0.0728, -0.0083,  1.1187);

  KODI_FRAGMENT_PRECISION vec3 linear = decodePQForSdrOutput(pq) * (10000.0 / 203.0);
  linear = max(bt2020ToBt709 * linear, vec3(0.0));
  const KODI_FRAGMENT_PRECISION float k = 0.60;
  const KODI_FRAGMENT_PRECISION float w = 0.40;
  KODI_FRAGMENT_PRECISION float x = max(linear.r, max(linear.g, linear.b));
  if (x > k)
  {
    KODI_FRAGMENT_PRECISION float d = x - k;
    linear *= (k * w + d) / (x * (w + d));
  }

  KODI_FRAGMENT_PRECISION vec3 encoded =
      mix(vec3(0.0), pow(max(linear, vec3(kPowEps)), vec3(1.0 / 2.4)),
          step(vec3(kPowEps), linear));
  if (!m_hdrPgsSdrGamma24)
    encoded = mix(1.055 * encoded - 0.055, 12.92 * linear, step(linear, vec3(0.0031308)));

  KODI_FRAGMENT_PRECISION float dither = (interleavedGradientNoise(gl_FragCoord.xy) - 0.5) *
      mix(1.0 / 1024.0, 1.0 / 255.0, step(0.5, m_guiDither8));
  return clamp(encoded + vec3(dither), vec3(0.0), vec3(1.0));
}
#endif

// GUI PQ quantization helpers

void main ()
{
  vec4 rgb;

  rgb = texture2D(m_samp0, m_cord0.xy);

#if defined(KODI_RAW_PASSTHROUGH)
  if (rgb.a <= 0.001)
    discard;
  gl_FragColor = rgb;
#else
#if defined(KODI_PREMULTIPLIED_ALPHA)
  KODI_FRAGMENT_PRECISION float pmaAlpha = rgb.a;
#if defined(KODI_HDR_PGS_PQ_OUTPUT) || (defined(KODI_SDR_IMAGE_SUBS) && defined(KODI_TRANSFER_PQ))
  const bool quantizePq = true;
#elif defined(KODI_TRANSFER_PQ)
  bool quantizePq = m_guiTransferBypass < 0.5;
#endif
#if defined(KODI_TRANSFER_PQ) || defined(KODI_HDR_PGS_PQ_OUTPUT)
  highp float alpha8 = guiAlpha8(pmaAlpha);
  if (quantizePq && alpha8 < 0.5)
  {
    gl_FragColor = vec4(0.0);
    return;
  }
#endif
  if (pmaAlpha <= 0.001)
    discard;
  rgb.rgb /= pmaAlpha;
#endif

#if defined(KODI_SDR_IMAGE_SUBS) && defined(KODI_TRANSFER_PQ)
  rgb.rgb = convertSdrImageSubsForPqOutput(rgb.rgb);
#elif defined(KODI_TRANSFER_PQ)
  if (m_guiTransferBypass < 0.5)
    rgb.rgb = convertGuiForPqOutput(rgb.rgb);
#elif defined(KODI_TRANSFER_HDR)
  if (m_guiTransferBypass < 0.5)
    rgb.rgb = adjustGuiForHdrOutput(rgb.rgb);
#elif defined(KODI_HDR_PGS_PQ_OUTPUT)
  rgb.rgb = convertHdrPgsForPqOutput(rgb.rgb);
#elif defined(KODI_HDR_PGS_SDR_OUTPUT)
  rgb.rgb = convertHdrPgsForSdrOutput(rgb.rgb);
#endif

#if defined(KODI_PREMULTIPLIED_ALPHA) && (defined(KODI_TRANSFER_PQ) || defined(KODI_HDR_PGS_PQ_OUTPUT))
  if (quantizePq)
  {
    gl_FragColor = quantizeGuiPq8(rgb.rgb, alpha8, interleavedGradientNoise(gl_FragCoord.xy),
                           guiPqDitherWidth(m_guiDither8));
    return;
  }
#endif

#if defined(KODI_LIMITED_RANGE)
#if defined(KODI_TRANSFER_PQ) || defined(KODI_TRANSFER_HDR)
  if (m_guiTransferBypass < 0.5)
#endif
  {
    rgb.rgb *= (235.0 - 16.0) / 255.0;
    rgb.rgb += 16.0 / 255.0;
  }
#endif

#if defined(KODI_PREMULTIPLIED_ALPHA)
  rgb.rgb *= pmaAlpha;
#endif

  gl_FragColor = rgb;
#endif
}
