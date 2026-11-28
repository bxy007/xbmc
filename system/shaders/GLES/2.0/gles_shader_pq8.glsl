/*
 *  Copyright (C) 2005-2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#if defined(KODI_COMPOSITE_CONVERT) || defined(KODI_TRANSFER_PQ) || defined(KODI_HDR_PGS_PQ_OUTPUT)
highp float guiAlpha8(highp float alpha)
{
  return floor(clamp(alpha, 0.0, 1.0) * 255.0 + 0.5);
}
#endif

#if defined(KODI_TRANSFER_PQ) || defined(KODI_HDR_PGS_PQ_OUTPUT)
highp float guiPqDitherWidth(highp float dither8)
{
  return dither8 > 0.5 ? 1.0 : 255.0 / 1024.0;
}

highp vec3 scaleGuiPqCode(highp vec3 pq, highp float scale)
{
#if defined(KODI_LIMITED_RANGE)
  return (vec3(16.0) + 219.0 * pq) * scale / 255.0;
#else
  return pq * scale;
#endif
}

highp vec3 guiPqCodeCeiling(highp vec3 pq, highp vec3 scaled, highp float alpha8)
{
#if defined(KODI_LIMITED_RANGE)
  highp float peak = 235.0 * alpha8 / 255.0;
  highp float belowPeak = floor((235.0 * alpha8 - 1.0) / 255.0);
#else
  highp float peak = alpha8;
  highp float belowPeak = alpha8 - 1.0;
#endif
  // Allow one wire-code step at A=128. Below that, the next code can be
  // too bright after OSD un-premultiplication. Reserve full scale for PQ 1.
  highp vec3 ceiling = floor(min(scaled + vec3(alpha8 / 128.0), vec3(peak)));
  return min(ceiling, mix(vec3(belowPeak), vec3(peak), step(vec3(1.0), pq)));
}

highp vec4 quantizeGuiPq8(highp vec3 pq, highp float alpha8, highp float noise, highp float width)
{
  if (alpha8 < 0.5)
    return vec4(0.0);

  pq = clamp(pq, vec3(0.0), vec3(1.0));
  highp vec3 scaled = scaleGuiPqCode(pq, alpha8);
  highp float rounding = 0.5 + (noise - 0.5) * width;
  highp vec3 code = min(floor(scaled + vec3(rounding)), guiPqCodeCeiling(pq, scaled, alpha8));
  return vec4(code, alpha8) / 255.0;
}

highp vec4 boundGuiPqGlyph(highp vec3 pq, highp float alpha, highp float dither)
{
  highp float alpha8 = guiAlpha8(alpha);
  if (alpha8 < 0.5)
    return vec4(0.0);

  pq = clamp(pq, vec3(0.0), vec3(1.0));
  highp vec3 ceiling = guiPqCodeCeiling(pq, scaleGuiPqCode(pq, alpha8), alpha8);
  highp vec3 rgb = scaleGuiPqCode(clamp(pq + vec3(dither), vec3(0.0), vec3(1.0)), 1.0);
  highp float coverage = alpha * 255.0;

  // Skip an unrepresentable bright fringe if black is the only safe color.
  // Keep coverage for dark shadows and let GL blend the straight RGB as usual.
  if (alpha8 == 1.0 && all(equal(ceiling, vec3(0.0))) &&
      any(greaterThanEqual(rgb * coverage, vec3(0.5))))
    return vec4(0.0);

  return vec4(min(rgb, ceiling / coverage), alpha);
}
#endif
