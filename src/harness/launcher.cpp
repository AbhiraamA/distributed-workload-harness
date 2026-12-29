#include "harness/launcher.h"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <fstream>
#include <sstream>
#include <thread>

#include "common/util.h"
#include "harness/proxy.h"

extern char** environ;

namespace dwh {
namespace {

std::atomic<pid_t> g_pids[256];

void track(pid_t p) {
  for (auto& slot : g_pids) {
    pid_t zero = 0;
    if (slot.compare_exchange_strong(zero, p)) return;
  }
}
void untrack(pid_t p) {
  for (auto& slot : g_pids) {
    pid_t want = p;
    if (slot.compare_exchange_strong(want, 0)) return;
  }
}

int64_t proc_status_kb(pid_t pid, const char* key) {
  std::ifstream f("/proc/" + std::to_string(pid) + "/status");
  for (std::string line; std::getline(f, line);)
    if (line.rfind(key, 0) == 0) return std::stoll(line.substr(std::string(key).size() + 1));
  return -1;
}

// Smallest reading over 300 ms. A single reading can land in the middle of a
// task, count its buffers as normal use, and set a cap that never bites.
int64_t proc_status_kb_floor(pid_t pid, const char* key) {
  int64_t low = proc_status_kb(pid, key);
  for (int i = 0; i < 60 && low >= 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (const int64_t v = proc_status_kb(pid, key); v >= 0) low = std::min(low, v);
  }
  return low;
}

double proc_cpu_seconds(pid_t pid) {
  std::ifstream f("/proc/" + std::to_string(pid) + "/stat");
  std::string all((std::istreambuf_iterator<char>(f)), {});
  const auto close = all.rfind(')');  // the name field may contain spaces
  if (close == std::string::npos) return -1;
  std::istringstream in(all.substr(close + 2));
  std::string skip;
  for (int i = 0; i < 11; ++i) in >> skip;
  double user = 0, sys = 0;
  in >> user >> sys;
  return (user + sys) / double(sysconf(_SC_CLK_TCK));
}

pid_t spawn(const std::vector<std::string>& argv, const std::string& log) {
  std::vector<char*> a;
  for (auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
  a.push_back(nullptr);
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
  posix_spawn_file_actions_adddup2(&fa, 1, 2);
  posix_spawn_file_actions_addclosefrom_np(&fa, 3);  // do not leak harness sockets
  posix_spawnattr_t at;
  posix_spawnattr_init(&at);
  sigset_t none;
  sigemptyset(&none);
  posix_spawnattr_setsigmask(&at, &none);
  posix_spawnattr_setpgroup(&at, 0);  // a terminal Ctrl-C must reach the harness only
  posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETPGROUP);
  pid_t pid = -1;
  const int e = posix_spawnp(&pid, a[0], &fa, &at, a.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  posix_spawnattr_destroy(&at);
  if (e) throw std::runtime_error("cannot run " + argv[0] + ": " + strerror(e));
  return pid;
}

std::string describe(int status) {
  if (WIFSIGNALED(status)) return std::string("killed by ") + strsignal(WTERMSIG(status));
  return "exit code " + std::to_string(WEXITSTATUS(status));
}

class ProcessLauncher final : public Launcher {
 public:
  ProcessLauncher(const Suite& s, const Variant& v, std::string log_dir)
      : suite_(s), command_(v.command), log_dir_(std::move(log_dir)), w_(size_t(s.workers)) {
    for (auto& w : w_) w.port = free_port();
    throttler_ = std::thread([this] { throttle_loop(); });
    memory_watch_ = std::thread([this] { memory_loop(); });
  }
  ~ProcessLauncher() override {
    stop_all();
    { std::lock_guard l(m_); quit_ = true; }
    cv_.notify_all();
    throttler_.join();
    memory_watch_.join();
  }

  std::string ledger_host() override { return "127.0.0.1"; }
  int port(int i) const override { return w_[size_t(i)].port; }

  void start(int i, const std::string& ledger) override {
    std::lock_guard l(m_);
    W& w = w_[size_t(i)];
    if (w.pid > 0 || quit_) return;
    std::vector<std::string> argv;
    if (!suite_.worker_cpus.empty()) argv = {"taskset", "-c", suite_.worker_cpus[size_t(i)]};
    argv.insert(argv.end(), command_.begin(), command_.end());
    for (std::string a : {std::string("--listen"), "127.0.0.1:" + std::to_string(w.port),
                          std::string("--id"), "worker_" + std::to_string(i),
                          std::string("--threads"), std::to_string(suite_.threads),
                          std::string("--ledger"), ledger})
      argv.push_back(a);
    w.pid = spawn(argv, log_dir_ + "/worker_" + std::to_string(i) + ".log");
    track(w.pid);
  }

  void kill(int i) override {
    std::lock_guard l(m_);
    kill_locked(w_[size_t(i)]);
  }
  void pause(int i, bool on) override {
    std::lock_guard l(m_);
    if (pid_t p = w_[size_t(i)].pid; p > 0) ::kill(p, on ? SIGSTOP : SIGCONT);
  }
  void throttle(int i, double share) override {
    { std::lock_guard l(m_);
      w_[size_t(i)].share = share;
      if (share >= 1 && w_[size_t(i)].pid > 0) ::kill(w_[size_t(i)].pid, SIGCONT); }
    cv_.notify_all();
  }
  void limit_memory(int i, int headroom_mb) override {
    // Emulates the container behaviour: exceed the cap in resident memory and be
    // killed. RLIMIT_AS is no substitute. It limits address space, which shrinks
    // whenever an idle thread's stack is released, so the cap goes slack.
    pid_t p;
    { std::lock_guard l(m_); p = w_[size_t(i)].pid; }
    int64_t cap = 0;
    if (headroom_mb > 0) {
      const int64_t kb = p > 0 ? proc_status_kb_floor(p, "VmRSS:") : -1;
      if (kb < 0) throw std::runtime_error("memory_limit: worker is not running");
      cap = kb + int64_t(headroom_mb) * 1024;
    }
    { std::lock_guard l(m_); w_[size_t(i)].rss_cap_kb = cap; }
    cv_.notify_all();
  }

  Usage usage(int i) override {
    std::lock_guard l(m_);
    W& w = w_[size_t(i)];
    if (w.pid <= 0) return {0, w.cpu_dead, false};
    const int64_t kb = proc_status_kb(w.pid, "VmRSS:");
    const double cpu = proc_cpu_seconds(w.pid);
    if (kb < 0 || cpu < 0) return {0, w.cpu_dead, false};
    return {kb * 1024, w.cpu_dead + cpu, true};
  }

  std::vector<Exit> collect_exits() override {
    std::lock_guard l(m_);
    std::vector<Exit> out;
    for (size_t i = 0; i < w_.size(); ++i) {
      int st = 0;
      rusage ru{};
      if (w_[i].pid > 0 && wait4(w_[i].pid, &st, WNOHANG, &ru) == w_[i].pid) {
        reaped(w_[i], ru);
        out.push_back({int(i), describe(st)});
      }
    }
    return out;
  }

  void stop_all() override {
    std::lock_guard l(m_);
    for (auto& w : w_) kill_locked(w);
  }

 private:
  struct W { int port = 0; pid_t pid = -1; double cpu_dead = 0, share = 1; int64_t rss_cap_kb = 0; };

  static void reaped(W& w, const rusage& ru) {
    untrack(w.pid);
    w.pid = -1;
    w.cpu_dead += double(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) +
                  double(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
  }
  static void kill_locked(W& w) {
    if (w.pid <= 0) return;
    ::kill(w.pid, SIGKILL);
    rusage ru{};
    int st = 0;
    while (wait4(w.pid, &st, 0, &ru) < 0 && errno == EINTR) {}
    reaped(w, ru);
  }

  void memory_loop() {
    std::unique_lock l(m_);
    auto capped = [&] {
      return std::any_of(w_.begin(), w_.end(), [](const W& w) { return w.rss_cap_kb > 0; });
    };
    while (!quit_) {
      if (!capped()) {
        cv_.wait(l, [&] { return quit_ || capped(); });
        continue;
      }
      // Killed but not reaped, so collect_exits() reports it like any other exit.
      for (auto& w : w_)
        if (w.rss_cap_kb > 0 && w.pid > 0 && proc_status_kb(w.pid, "VmRSS:") > w.rss_cap_kb)
          ::kill(w.pid, SIGKILL);
      cv_.wait_for(l, std::chrono::milliseconds(3));
    }
  }

  // Duty-cycles SIGSTOP/SIGCONT over 50 ms, which is close to what a CFS quota
  // does and needs no cgroup permissions.
  void throttle_loop() {
    constexpr double kPeriod = 50;
    std::unique_lock l(m_);
    while (!quit_) {
      auto throttled = [&] {
        return std::any_of(w_.begin(), w_.end(), [](const W& w) { return w.share < 1; });
      };
      if (!throttled()) {
        cv_.wait(l, [&] { return quit_ || throttled(); });
        continue;
      }
      double share = 1;
      for (auto& w : w_) share = std::min(share, w.share);
      auto signal = [&](int sig) {
        for (auto& w : w_) if (w.share < 1 && w.pid > 0) ::kill(w.pid, sig);
      };
      signal(SIGSTOP);
      cv_.wait_for(l, std::chrono::duration<double, std::milli>(kPeriod * (1 - share)));
      signal(SIGCONT);
      cv_.wait_for(l, std::chrono::duration<double, std::milli>(kPeriod * share));
    }
  }

  const Suite& suite_;
  const std::vector<std::string> command_;
  const std::string log_dir_;
  mutable std::mutex m_;
  std::condition_variable cv_;
  std::vector<W> w_;
  bool quit_ = false;
  std::thread throttler_, memory_watch_;
};

// Runs one command and returns its stdout. No shell, so nothing to quote.
std::string docker(std::vector<std::string> args, bool must_succeed = true) {
  args.insert(args.begin(), "docker");
  int p[2];
  if (pipe2(p, O_CLOEXEC)) throw std::runtime_error("pipe failed");
  std::vector<char*> a;
  for (auto& s : args) a.push_back(s.data());
  a.push_back(nullptr);
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, p[1], 1);
  posix_spawn_file_actions_adddup2(&fa, p[1], 2);
  pid_t pid = -1;
  const int e = posix_spawnp(&pid, "docker", &fa, nullptr, a.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  close(p[1]);
  std::string out;
  char buf[4096];
  if (!e)
    for (ssize_t n; (n = read(p[0], buf, sizeof buf)) > 0;) out.append(buf, size_t(n));
  close(p[0]);
  int st = 0;
  if (!e) waitpid(pid, &st, 0);
  while (!out.empty() && isspace(static_cast<unsigned char>(out.back()))) out.pop_back();
  if (must_succeed && (e || st)) throw std::runtime_error("docker " + args[1] + " failed: " + out);
  return out;
}

class DockerLauncher final : public Launcher {
 public:
  DockerLauncher(const Suite& s, const Variant& v, const std::string& run_id, std::string log_dir)
      : suite_(s), v_(v), log_dir_(std::move(log_dir)), w_(size_t(s.workers)) {
    gateway_ = docker({"network", "inspect", "bridge", "-f",
                       "{{(index .IPAM.Config 0).Gateway}}"});
    for (size_t i = 0; i < w_.size(); ++i) {
      w_[i].port = free_port();
      w_[i].name = "dwh-" + std::to_string(getpid()) + "-" + run_id + "-w" + std::to_string(i);
    }
  }
  ~DockerLauncher() override { stop_all(); }

  // Workers dial the harness on the bridge gateway, so the ledger is not
  // exposed on external interfaces.
  std::string ledger_host() override { return gateway_; }
  int port(int i) const override { return w_[size_t(i)].port; }

  void start(int i, const std::string& ledger) override {
    std::lock_guard l(m_);
    W& w = w_[size_t(i)];
    if (w.running) return;
    if (w.created) {
      docker({"start", w.name});
    } else {
      std::vector<std::string> a = {
          "run", "-d", "--name", w.name, "--label", "dwh=1",
          "--cpus", std::to_string(suite_.docker_cpus),
          "--memory", mem(suite_.docker_memory_mb), "--memory-swap", mem(suite_.docker_memory_mb),
          "-p", "127.0.0.1:" + std::to_string(w.port) + ":50051"};
      if (!suite_.worker_cpus.empty()) {
        a.push_back("--cpuset-cpus");
        a.push_back(suite_.worker_cpus[size_t(i)]);
      }
      a.push_back(v_.image);
      a.insert(a.end(), v_.args.begin(), v_.args.end());
      for (std::string x : {std::string("--listen"), std::string("0.0.0.0:50051"),
                            std::string("--id"), "worker_" + std::to_string(i),
                            std::string("--threads"), std::to_string(suite_.threads),
                            std::string("--ledger"), ledger})
        a.push_back(x);
      w.created = true;
      docker(a);
    }
    w.pid = std::stoi(docker({"inspect", "-f", "{{.State.Pid}}", w.name}));
    w.running = true;
  }

  void kill(int i) override {
    std::lock_guard l(m_);
    W& w = w_[size_t(i)];
    if (!w.running) return;
    bank_cpu(w);
    docker({"kill", w.name}, false);
    w.running = false;
  }
  void pause(int i, bool on) override {
    std::lock_guard l(m_);
    if (w_[size_t(i)].running) docker({on ? "pause" : "unpause", w_[size_t(i)].name}, false);
  }
  void throttle(int i, double share) override {
    std::lock_guard l(m_);
    // Docker's floor is 0.01 CPU.
    docker({"update", "--cpus", std::to_string(std::max(0.01, suite_.docker_cpus * share)),
            w_[size_t(i)].name});
  }
  void limit_memory(int i, int headroom_mb) override {
    std::lock_guard l(m_);
    W& w = w_[size_t(i)];
    const int full = suite_.docker_memory_mb;
    int mb = full;
    if (headroom_mb > 0 && w.running)
      mb = std::min<int>(full, int(proc_status_kb_floor(w.pid, "VmRSS:") / 1024) + headroom_mb);
    // The kernel charges page cache too and refuses a cap below current use, so
    // step up until it accepts one.
    for (;; mb += 4) {
      try {
        docker({"update", "--memory", mem(mb), "--memory-swap", mem(mb), w.name});
        return;
      } catch (const std::exception&) {
        if (mb + 4 >= full) throw;
      }
    }
  }
  Usage usage(int i) override {
    std::lock_guard l(m_);
    W& w = w_[size_t(i)];
    if (!w.running) return {0, w.cpu_dead, false};
    const int64_t kb = proc_status_kb(w.pid, "VmRSS:");
    const double cpu = proc_cpu_seconds(w.pid);
    if (kb < 0 || cpu < 0) return {0, w.cpu_dead, false};
    w.cpu_live = cpu;
    return {kb * 1024, w.cpu_dead + cpu, true};
  }
  std::vector<Exit> collect_exits() override {
    std::lock_guard l(m_);
    std::vector<Exit> out;
    for (size_t i = 0; i < w_.size(); ++i) {
      W& w = w_[i];
      if (!w.running || ::kill(w.pid, 0) == 0 || errno == EPERM) continue;
      bank_cpu(w);
      w.running = false;
      out.push_back({int(i), docker({"inspect", "-f",
                                     "exit code {{.State.ExitCode}}{{if .State.OOMKilled}} "
                                     "(out of memory){{end}}", w.name}, false)});
    }
    return out;
  }
  void stop_all() override {
    std::lock_guard l(m_);
    for (size_t i = 0; i < w_.size(); ++i) {
      if (!w_[i].created) continue;
      std::ofstream(log_dir_ + "/worker_" + std::to_string(i) + ".log")
          << docker({"logs", w_[i].name}, false);
      docker({"rm", "-f", w_[i].name}, false);
      w_[i].created = w_[i].running = false;
    }
  }

 private:
  struct W {
    int port = 0;
    std::string name;
    pid_t pid = -1;
    bool created = false, running = false;
    double cpu_dead = 0, cpu_live = 0;
  };
  static std::string mem(int mb) { return std::to_string(mb) + "m"; }
  static void bank_cpu(W& w) {
    const double cpu = proc_cpu_seconds(w.pid);
    w.cpu_dead += cpu >= 0 ? cpu : w.cpu_live;
    w.cpu_live = 0;
  }

  const Suite& suite_;
  const Variant& v_;
  const std::string log_dir_;
  std::string gateway_;
  std::mutex m_;
  std::vector<W> w_;
};

}  // namespace

std::unique_ptr<Launcher> make_launcher(const Suite& s, const Variant& v,
                                        const std::string& run_id, const std::string& log_dir) {
  if (s.launcher == "docker") {
    if (v.image.empty()) throw ConfigError("docker launcher needs an image for each variant");
    return std::make_unique<DockerLauncher>(s, v, run_id, log_dir);
  }
  if (v.command.empty()) throw ConfigError("process launcher needs a command for each variant");
  return std::make_unique<ProcessLauncher>(s, v, log_dir);
}

void kill_all_processes_from_signal() {
  for (auto& p : g_pids)
    if (pid_t v = p.load(); v > 0) ::kill(v, SIGKILL);
}

}  // namespace dwh
