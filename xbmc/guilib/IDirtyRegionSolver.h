/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DirtyRegion.h"

#include <cstddef>

#define DIRTYREGION_SOLVER_FILL_VIEWPORT_ALWAYS 0
#define DIRTYREGION_SOLVER_UNION 1
#define DIRTYREGION_SOLVER_COST_REDUCTION 2
#define DIRTYREGION_SOLVER_FILL_VIEWPORT_ON_CHANGE 3

class IDirtyRegionSolver
{
public:
  virtual ~IDirtyRegionSolver() = default;

  // Takes a number of dirty regions which will become a number of needed rendering passes.
  virtual void Solve(const CDirtyRegionList &input, CDirtyRegionList &output) = 0;

  // Bounded solve: when maxRegions > 0 and the solved output is guaranteed to yield
  // more than maxRegions non-empty regions after expanding by padding and clipping to
  // viewWindow, may stop early and return true (capped). Returns false when solved fully.
  virtual bool SolveWithLimit(const CDirtyRegionList& input,
                              CDirtyRegionList& output,
                              size_t /*maxRegions*/,
                              const CRect& /*viewWindow*/,
                              float /*padding*/)
  {
    Solve(input, output);
    return false;
  }
};
