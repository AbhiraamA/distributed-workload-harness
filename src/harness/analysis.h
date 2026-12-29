#pragma once
#include <string>
#include <vector>

#include "harness/config.h"
#include "harness/runner.h"
#include "harness/stats.h"

namespace dwh {

enum class Status { kPass, kFail, kInconclusive, kInvalid };
const char* to_string(Status);
int exit_code(Status);  // 0 pass, 1 fail, 2 inconclusive, 3 invalid

struct GateResult {
  Gate gate;
  double baseline = 0, candidate = 0;  // median over rounds
  // Signed change of candidate against baseline, relative or absolute like the
  // gate, with a 90% interval. Positive means the number went up.
  double change = 0, change_low = 0, change_high = 0;
  stats::Verdict verdict = stats::Verdict::kInconclusive;
};

struct ScenarioResult {
  const Scenario* scenario = nullptr;
  std::vector<RunResult> runs;
  std::vector<GateResult> gates;
  std::vector<std::string> failures;  // candidate broke these
  std::vector<std::string> invalid;   // reasons not to trust the scenario
  Status status = Status::kPass;
};

ScenarioResult analyse(const Scenario&, std::vector<RunResult>);
Status overall(const std::vector<ScenarioResult>&);

std::string to_markdown(const Suite&, const std::vector<ScenarioResult>&);
std::string to_json(const Suite&, const std::vector<ScenarioResult>&);

}  // namespace dwh
