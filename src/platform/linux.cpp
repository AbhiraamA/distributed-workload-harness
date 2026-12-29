#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <fstream>
#include <iterator>
#include <sstream>
#include <stdexcept>

#include "platform/platform.h"

namespace dwh::platform {

int64_t memory_bytes(pid_t pid) {
  std::ifstream f("/proc/" + std::to_string(pid) + "/status");
  for (std::string line; std::getline(f, line);)
    if (line.rfind("VmRSS:", 0) == 0) return std::stoll(line.substr(6)) * 1024;
  return -1;
}

double cpu_seconds(pid_t pid) {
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

void close_other_descriptors(posix_spawn_file_actions_t* fa, short&) {
  posix_spawn_file_actions_addclosefrom_np(fa, 3);
}

// glibc maps large blocks separately and unmaps them on free.
std::vector<std::string> worker_environment() { return {}; }

bool can_pin_cpus() { return true; }
std::vector<std::string> pin_command(const std::string& cpus) { return {"taskset", "-c", cpus}; }
bool can_run_containers() { return true; }

bool make_pipe(int fds[2]) { return pipe2(fds, O_CLOEXEC) == 0; }
int tcp_socket() { return socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0); }
int accept_socket(int fd) { return accept4(fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC); }
ssize_t send_bytes(int fd, const void* data, size_t n) { return send(fd, data, n, MSG_NOSIGNAL); }

const short kPeerClosed = POLLRDHUP;

Waker::Waker() : read_fd_(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)), write_fd_(read_fd_) {
  if (read_fd_ < 0) throw std::runtime_error("eventfd failed");
}
Waker::~Waker() { close(read_fd_); }
void Waker::wake() {
  uint64_t one = 1;
  [[maybe_unused]] auto n = write(write_fd_, &one, sizeof one);
}
void Waker::clear() {
  uint64_t v;
  [[maybe_unused]] auto n = read(read_fd_, &v, sizeof v);
}

Poller::Poller() = default;
Poller::~Poller() = default;
int Poller::wait(std::vector<pollfd>& fds, int64_t timeout_ns) {
  const timespec ts{timeout_ns / 1'000'000'000, timeout_ns % 1'000'000'000};
  return ppoll(fds.data(), fds.size(), timeout_ns < 0 ? nullptr : &ts, nullptr);
}

// The default timer slack is 50 microseconds.
PunctualThread::PunctualThread() = default;
PunctualThread::~PunctualThread() = default;

}  // namespace dwh::platform
