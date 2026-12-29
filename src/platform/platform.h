#pragma once
#include <poll.h>
#include <spawn.h>
#include <sys/types.h>

#include <cstdint>
#include <string>
#include <vector>

// Everything the harness needs from the operating system that is not the same on
// Linux and macOS. linux.cpp and macos.cpp implement it and CMake picks one;
// posix.cpp holds what both share.
namespace dwh::platform {

// --- processes -------------------------------------------------------------

// Memory the process is using now, or -1 if it cannot be read. The memory cap
// and the leak gate both use this reading.
int64_t memory_bytes(pid_t);

// User plus system CPU time of a live process, or -1 if it cannot be read.
double cpu_seconds(pid_t);

// Starts argv[0] from PATH in its own process group with stdin from /dev/null
// and output appended to `log`. The child inherits no other descriptor.
pid_t spawn(const std::vector<std::string>& argv, const std::string& log);

// Makes a spawned child inherit only the descriptors set up by its file actions.
void close_other_descriptors(posix_spawn_file_actions_t*, short& spawn_flags);

// Environment variables, as NAME=VALUE, that a worker needs so that memory it
// frees leaves its memory_bytes(). A variable that is already set is kept.
std::vector<std::string> worker_environment();

// Command prefix that pins a process to a CPU list.
bool can_pin_cpus();
std::vector<std::string> pin_command(const std::string& cpus);

// Whether containers share this kernel, so that their processes can be observed
// and their bridge network reached from here.
bool can_run_containers();

// --- descriptors: all are close-on-exec ------------------------------------

bool make_pipe(int fds[2]);
int tcp_socket();              // non-blocking; -1 on failure
int accept_socket(int fd);     // non-blocking; -1 when nothing is waiting
ssize_t send_bytes(int fd, const void*, size_t);  // never raises SIGPIPE

// Event to request from Poller, on its own, to learn that the peer has closed its side,
// without asking for data.
extern const short kPeerClosed;

// Interrupts a poll() from another thread.
class Waker {
 public:
  Waker();
  ~Waker();
  Waker(const Waker&) = delete;
  int fd() const { return read_fd_; }
  void wake();
  void clear();

 private:
  int read_fd_ = -1, write_fd_ = -1;
};

// poll() with a nanosecond timeout. A negative timeout waits for ever.
class Poller {
 public:
  Poller();
  ~Poller();
  Poller(const Poller&) = delete;
  int wait(std::vector<pollfd>&, int64_t timeout_ns);

 private:
  [[maybe_unused]] int kqueue_ = -1;  // macOS only
};

// While one exists, timed waits of the thread that created it end on time instead
// of being batched with other timers to save power. For threads whose lateness
// would show up in the results.
class PunctualThread {
 public:
  PunctualThread();
  ~PunctualThread();
  PunctualThread(const PunctualThread&) = delete;
};

}  // namespace dwh::platform
