#pragma once
#include <map>
#include <string>
#include <vector>

#include "harness/config.h"
#include "harness/dispatcher.h"

namespace dwh {

struct FaultRecord {
  std::string type;
  int target = -1;
  double at_ms = -1;       // since the start of the measured phase
  double cleared_ms = -1;
  bool fired = false;
};

struct RunResult {
  std::string scenario, variant;
  int round = 0;
  std::map<std::string, double> metrics;
  // Correctness invariants broken in this run. Each is a plain statement with
  // an example task id where there is one.
  std::vector<std::string> violations;
  // Reasons the measurement itself cannot be trusted.
  std::vector<std::string> invalid;
  std::vector<FaultRecord> faults;
  std::vector<std::string> events;
};

std::vector<TaskInput> build_inputs(const Scenario&, uint64_t seed);

RunResult run_once(const Suite&, const Scenario&, const Variant&, const std::string& variant_name,
                   int round, const std::vector<TaskInput>&, const std::string& out_dir);

}  // namespace dwh
