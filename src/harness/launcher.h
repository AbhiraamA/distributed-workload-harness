#pragma once
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "harness/config.h"

namespace dwh {

// Owns the worker processes or containers and the faults applied to them from
// outside. The SUT needs no fault-injection hooks of its own.
class Launcher {
 public:
  struct Exit { int worker; std::string reason; };
  struct Usage { int64_t memory_bytes = 0; double cpu_seconds = 0; bool ok = false; };

  virtual ~Launcher() = default;
  virtual std::string ledger_host() = 0;     // interface workers can reach
  virtual void start(int worker, const std::string& ledger_addr) = 0;
  virtual void kill(int worker) = 0;         // SIGKILL; an expected exit
  virtual void pause(int worker, bool on) = 0;
  virtual void throttle(int worker, double cpu_share) = 0;  // 1 lifts it
  virtual void limit_memory(int worker, int headroom_mb) = 0;  // 0 lifts it
  virtual Usage usage(int worker) = 0;       // cpu is cumulative over restarts
  virtual std::vector<Exit> collect_exits() = 0;  // exits the harness did not cause
  virtual int port(int worker) const = 0;
  virtual void stop_all() = 0;
};

// Throws ConfigError if this host cannot run the suite's launcher.
void check_launcher(const Suite&);

std::unique_ptr<Launcher> make_launcher(const Suite&, const Variant&, const std::string& run_id,
                                        const std::string& log_dir);

// Kills every worker started by this process. Async-signal-safe for processes.
void kill_all_processes_from_signal();

}  // namespace dwh
