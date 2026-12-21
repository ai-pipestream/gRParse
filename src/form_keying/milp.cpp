#include "form_keying/milp.h"

#include <cmath>
#include <format>

#include "Highs.h"

namespace grparse::form_keying {
namespace {

// scipy's _highs_to_scipy_status_message prefixes.
std::string_view scipy_prefix(HighsModelStatus status) {
  switch (status) {
    case HighsModelStatus::kOptimal:
      return "Optimization terminated successfully. ";
    case HighsModelStatus::kTimeLimit:
      return "Time limit reached. ";
    case HighsModelStatus::kIterationLimit:
      return "Iteration limit reached. ";
    case HighsModelStatus::kInfeasible:
      return "The problem is infeasible. ";
    case HighsModelStatus::kUnbounded:
      return "The problem is unbounded. ";
    case HighsModelStatus::kUnboundedOrInfeasible:
      return "The problem is unbounded or infeasible. ";
    case HighsModelStatus::kNotset:
    case HighsModelStatus::kLoadError:
    case HighsModelStatus::kModelError:
    case HighsModelStatus::kPresolveError:
    case HighsModelStatus::kSolveError:
    case HighsModelStatus::kPostsolveError:
    case HighsModelStatus::kModelEmpty:
    case HighsModelStatus::kObjectiveBound:
    case HighsModelStatus::kObjectiveTarget:
      return "";
    default:
      return "The HiGHS status code was not recognized. ";
  }
}

std::string scipy_message(HighsModelStatus status, const std::string& detail) {
  return std::format("{}(HiGHS Status {}: {})", scipy_prefix(status), static_cast<int>(status),
                     detail);
}

}  // namespace

MilpResult solve_program(const Program& program, double time_limit_seconds, bool probing) {
  const HighsInt columns = static_cast<HighsInt>(program.costs.size());
  const HighsInt rows = static_cast<HighsInt>(program.rows.size());

  HighsLp lp;
  lp.num_col_ = columns;
  lp.num_row_ = rows;
  lp.col_cost_ = program.costs;
  lp.col_lower_.assign(columns, 0.0);
  lp.col_upper_.assign(columns, 1.0);
  lp.row_lower_ = program.lower;
  lp.row_upper_ = program.upper;
  lp.integrality_.assign(columns, HighsVarType::kInteger);
  // Column-wise, each column's entries in row order: what scipy's
  // coo_matrix(...).tocsc() gives.
  std::vector<HighsInt> counts(columns + 1, 0);
  for (const auto& row : program.rows) {
    for (const auto& [column, coefficient] : row) ++counts[column + 1];
  }
  for (HighsInt c = 0; c < columns; ++c) counts[c + 1] += counts[c];
  lp.a_matrix_.format_ = MatrixFormat::kColwise;
  lp.a_matrix_.num_col_ = columns;
  lp.a_matrix_.num_row_ = rows;
  lp.a_matrix_.start_ = counts;
  lp.a_matrix_.index_.resize(counts[columns]);
  lp.a_matrix_.value_.resize(counts[columns]);
  std::vector<HighsInt> next(counts.begin(), counts.end() - 1);
  for (HighsInt r = 0; r < rows; ++r) {
    for (const auto& [column, coefficient] : program.rows[r]) {
      lp.a_matrix_.index_[next[column]] = r;
      lp.a_matrix_.value_[next[column]] = coefficient;
      ++next[column];
    }
  }

  Highs highs;
  highs.setOptionValue("log_to_console", false);
  highs.setOptionValue("time_limit", time_limit_seconds);
  highs.setOptionValue("mip_rel_gap", 0.0);
  // One thread. HiGHS keeps a worker pool per calling thread, half the
  // machine's cores each, and these programs are small; the answers are the
  // same with one thread, four, or the default (checked on every fixture).
  highs.setOptionValue("threads", 1);
  // Probing is the one presolve rule that fixes columns to see what follows.
  if (!probing) highs.setOptionValue("presolve_rule_off", 1 << kPresolveRuleProbing);

  MilpResult result;
  if (highs.passModel(std::move(lp)) == HighsStatus::kError) {
    result.message = scipy_message(HighsModelStatus::kModelError,
                                   highs.modelStatusToString(HighsModelStatus::kModelError));
    return result;
  }
  if (highs.run() == HighsStatus::kError) {
    const HighsModelStatus status = highs.getModelStatus();
    result.message = scipy_message(status, highs.modelStatusToString(status));
    return result;
  }
  const HighsModelStatus status = highs.getModelStatus();
  const HighsInfo& info = highs.getInfo();
  const bool limit = status == HighsModelStatus::kTimeLimit ||
                     status == HighsModelStatus::kIterationLimit ||
                     status == HighsModelStatus::kSolutionLimit;
  if ((status != HighsModelStatus::kOptimal && !limit) ||
      (limit && std::isinf(info.objective_function_value))) {
    result.message = scipy_message(
        status, std::format("model_status is {}; primal_status is {}",
                            highs.modelStatusToString(status),
                            highs.solutionStatusToString(info.primal_solution_status)));
    return result;
  }
  result.message = scipy_message(status, highs.modelStatusToString(status));
  if (status != HighsModelStatus::kOptimal) return result;
  result.optimal = true;
  result.x = highs.getSolution().col_value;
  return result;
}

}  // namespace grparse::form_keying
