#pragma once

// The solver call of the keying: the page's 0/1 program handed to HiGHS
// the way scipy.optimize.milp hands one over (column-wise matrix, every
// column an integer in [0, 1], mip_rel_gap 0, a time limit).

#include <string>
#include <vector>

#include "form_keying/types.h"

namespace grparse::form_keying {

struct MilpResult {
  // The solver proved an optimum; `x` holds it. Anything else, a time
  // limit with a feasible point included, is not an answer.
  bool optimal = false;
  // scipy's message for the outcome, e.g. "Time limit reached. (HiGHS
  // Status 13: Time limit reached)".
  std::string message;
  std::vector<double> x;
};

// Without `probing`, presolve does not fix each column both ways to follow
// its implications. The optimum's value is the same; where several choices
// reach it, which one comes back can differ, so the reference's program is
// solved with probing, as scipy does.
MilpResult solve_program(const Program& program, double time_limit_seconds,
                         bool probing = true);

}  // namespace grparse::form_keying
