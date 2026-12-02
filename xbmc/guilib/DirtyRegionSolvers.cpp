/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DirtyRegionSolvers.h"

#include "windowing/GraphicContext.h"

#include <cmath>
#include <cstdint>
#include <stdio.h>
#include <vector>

namespace
{
bool IsPositiveFiniteRect(const CRect& r)
{
  return std::isfinite(r.x1) && std::isfinite(r.y1) && std::isfinite(r.x2) &&
         std::isfinite(r.y2) && r.x1 < r.x2 && r.y1 < r.y2;
}

bool ContributesNonEmptyDamage(const CRect& region, const CRect& viewWindow, float padding)
{
  if (!IsPositiveFiniteRect(region) || !IsPositiveFiniteRect(viewWindow))
    return false;
  CRect padded(region.x1 - padding, region.y1 - padding, region.x2 + padding, region.y2 + padding);
  padded.Intersect(viewWindow);
  return !padded.IsEmpty();
}
} // namespace

void CUnionDirtyRegionSolver::Solve(const CDirtyRegionList &input, CDirtyRegionList &output)
{
  CDirtyRegion unifiedRegion;
  for (unsigned int i = 0; i < input.size(); i++)
    unifiedRegion.Union(input[i]);

  if (!unifiedRegion.IsEmpty())
    output.push_back(unifiedRegion);
}

void CFillViewportAlwaysRegionSolver::Solve(const CDirtyRegionList &input, CDirtyRegionList &output)
{
  CDirtyRegion unifiedRegion(CServiceBroker::GetWinSystem()->GetGfxContext().GetViewWindow());
  output.push_back(unifiedRegion);
}

void CFillViewportOnChangeRegionSolver::Solve(const CDirtyRegionList &input, CDirtyRegionList &output)
{
  if (!input.empty())
    output.assign(1,CDirtyRegion(CServiceBroker::GetWinSystem()->GetGfxContext().GetViewWindow()));
}

CGreedyDirtyRegionSolver::CGreedyDirtyRegionSolver()
{
  m_costNewRegion = 10.0f;
  m_costPerArea   = 0.01f;
}

void CGreedyDirtyRegionSolver::Solve(const CDirtyRegionList &input, CDirtyRegionList &output)
{
  SolveImpl(input, output, 0, CRect(), 0.0f, false);
}

bool CGreedyDirtyRegionSolver::SolveWithLimit(const CDirtyRegionList& input,
                                              CDirtyRegionList& output,
                                              size_t maxRegions,
                                              const CRect& viewWindow,
                                              float padding)
{
  return SolveImpl(input, output, maxRegions, viewWindow, padding, maxRegions > 0);
}

bool CGreedyDirtyRegionSolver::SolveImpl(const CDirtyRegionList& input,
                                         CDirtyRegionList& output,
                                         size_t maxRegions,
                                         const CRect& viewWindow,
                                         float padding,
                                         bool useLimit) const
{
  if (input.empty() && output.empty())
    return false;

  bool allPositiveFinite = true;
  bool trackLimit = useLimit && maxRegions > 0 && IsPositiveFiniteRect(viewWindow) &&
                    std::isfinite(padding) && padding >= 0.0f;

  std::vector<uint8_t> outputInView;
  size_t inViewCount = 0;
  if (trackLimit)
    outputInView.reserve(output.size() + maxRegions + 1);

  for (const auto& existing : output)
  {
    if (!IsPositiveFiniteRect(existing))
    {
      allPositiveFinite = false;
      trackLimit = false;
    }
    if (trackLimit)
    {
      const bool inView = ContributesNonEmptyDamage(existing, viewWindow, padding);
      outputInView.push_back(inView ? 1 : 0);
      if (inView)
        ++inViewCount;
    }
  }
  if (trackLimit && inViewCount > maxRegions)
    return true;

  for (unsigned int i = 0; i < input.size(); i++)
  {
    const CDirtyRegion& currentRegion = input[i];
    if (allPositiveFinite && !IsPositiveFiniteRect(currentRegion))
    {
      allPositiveFinite = false;
      trackLimit = false;
    }

    CDirtyRegion possibleUnionRegion;
    int   possibleUnionNbr = -1;
    float possibleUnionCost = 100000.0f;

    for (unsigned int j = 0; j < output.size(); j++)
    {
      CDirtyRegion temporaryUnion = output[j];
      temporaryUnion.Union(currentRegion);
      float temporaryCost = m_costPerArea * (temporaryUnion.Area() - output[j].Area());
      if (temporaryCost < possibleUnionCost)
      {
        possibleUnionRegion = temporaryUnion;
        possibleUnionNbr    = j;
        possibleUnionCost   = temporaryCost;
        if (allPositiveFinite && temporaryCost <= 0.0f)
          break;
      }
    }

    float newRegionTotalCost = m_costPerArea * currentRegion.Area() + m_costNewRegion;

    if (possibleUnionNbr >= 0 && possibleUnionCost < newRegionTotalCost)
    {
      output[possibleUnionNbr] = possibleUnionRegion;
      if (trackLimit && !outputInView[possibleUnionNbr] &&
          ContributesNonEmptyDamage(output[possibleUnionNbr], viewWindow, padding))
      {
        outputInView[possibleUnionNbr] = 1;
        if (++inViewCount > maxRegions)
          return true;
      }
    }
    else
    {
      output.push_back(currentRegion);
      if (trackLimit)
      {
        const bool inView = ContributesNonEmptyDamage(currentRegion, viewWindow, padding);
        outputInView.push_back(inView ? 1 : 0);
        if (inView && ++inViewCount > maxRegions)
          return true;
      }
    }
  }

  return false;
}
