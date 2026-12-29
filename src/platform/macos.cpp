#include <fcntl.h>
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <sys/event.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <stdexcept>

#include "platform/platform.h"

namespace dwh::platform {
namespace {

// Mach time runs in ticks, which are nanoseconds on Intel but not on Apple silicon.
double ns_per_tick() {
  static const double ns = [] {
    mach_timebase_info_data_t t{};
    mach_timebase_info(&t);
    return double(t.numer) / double(t.denom);
  }();
  return ns;
}
uint32_t mach_ticks(double ns) { return uint32_t(ns / ns_per_tick()); }

bool read_usage(pid_t pid, rusage_info_v4& r) {
  return proc_pid_rusage(pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&r)) == 0;
}

bool set_flags(int fd, bool non_blocking) {
  if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return false;
  return !non_blocking || fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) >= 0;
}

// macOS has no per-call MSG_NOSIGNAL, so the socket itself is marked.
bool prepare_socket(int fd) {
  int one = 1;
  return set_flags(fd, true) && setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one) == 0;
}

}  // namespace

// Resident size keeps counting pages the allocator has already given back, until
// another process needs them. The physical footprint is what the kernel charges
// to the process and what its own memory limits act on.
int64_t memory_bytes(pid_t pid) {
  rusage_info_v4 r{};
  return read_usage(pid, r) ? int64_t(r.ri_phys_footprint) : -1;
}

double cpu_seconds(pid_t pid) {
  rusage_info_v4 r{};
  return read_usage(pid, r) ? double(r.ri_user_time + r.ri_system_time) * ns_per_tick() / 1e9 : -1;
}

void close_other_descriptors(posix_spawn_file_actions_t*, short& flags) {
  flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
}

// The system allocator keeps freed large blocks for reuse and they stay charged to
// the process. A worker would then hold its peak for ever, so a memory cap set
// above it would never be crossed. This makes it unmap them, as glibc does.
std::vector<std::string> worker_environment() { return {"MallocLargeCache=0"}; }

bool can_pin_cpus() { return false; }
std::vector<std::string> pin_command(const std::string&) {
  throw std::runtime_error("macOS cannot pin a process to CPUs");
}
bool can_run_containers() { return false; }

bool make_pipe(int fds[2]) {
  return pipe(fds) == 0 && set_flags(fds[0], false) && set_flags(fds[1], false);
}

int tcp_socket() {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0 || prepare_socket(fd)) return fd;
  close(fd);
  return -1;
}

int accept_socket(int listener) {
  for (;;) {
    const int fd = accept(listener, nullptr, nullptr);
    if (fd < 0 || prepare_socket(fd)) return fd;
    close(fd);  // the peer has already gone; try the next one
  }
}

ssize_t send_bytes(int fd, const void* data, size_t n) { return send(fd, data, n, 0); }

const short kPeerClosed = POLLHUP;

Waker::Waker() {
  int p[2];
  if (pipe(p)) throw std::runtime_error("pipe failed");
  read_fd_ = p[0];
  write_fd_ = p[1];
  if (!set_flags(read_fd_, true) || !set_flags(write_fd_, true)) {
    close(read_fd_);
    close(write_fd_);
    throw std::runtime_error("fcntl failed");
  }
}
Waker::~Waker() {
  close(read_fd_);
  close(write_fd_);
}
void Waker::wake() {
  // A full pipe is fine: a wake-up is already pending.
  [[maybe_unused]] auto n = write(write_fd_, "", 1);
}
void Waker::clear() {
  char buf[256];
  while (read(read_fd_, buf, sizeof buf) > 0) {}
}

// A kqueue is itself a descriptor that becomes readable when one of its events
// fires. Adding one to the poll() set covers what poll() lacks here:
//
// - Timeouts shorter than a millisecond. NOTE_CRITICAL opts out of timer
//   coalescing, which would otherwise delay a 20 ms timeout by about 4 ms.
// - A peer that hangs up during the wait. poll() misses this while unread data is
//   queued. A read filter with a low-water mark that is never reached ignores the
//   data and still reports the end of the stream.
Poller::Poller() : kqueue_(kqueue()) {
  if (kqueue_ < 0 || !set_flags(kqueue_, false)) throw std::runtime_error("kqueue failed");
}
Poller::~Poller() { close(kqueue_); }
int Poller::wait(std::vector<pollfd>& fds, int64_t timeout_ns) {
  std::vector<struct kevent> events;
  auto add = [&](uintptr_t id, int16_t filter, uint32_t flags, int64_t data) {
    struct kevent e;
    EV_SET(&e, id, filter, EV_ADD, flags, data, nullptr);
    events.push_back(e);
  };
  if (timeout_ns > 0) add(0, EVFILT_TIMER, NOTE_NSECONDS | NOTE_CRITICAL, timeout_ns);
  if (timeout_ns != 0)
    for (auto& p : fds)
      if (p.fd >= 0 && p.events == kPeerClosed)
        add(uintptr_t(p.fd), EVFILT_READ, NOTE_LOWAT, INT_MAX);
  if (events.empty()) return poll(fds.data(), nfds_t(fds.size()), timeout_ns < 0 ? -1 : 0);

  if (kevent(kqueue_, events.data(), int(events.size()), nullptr, 0, nullptr) < 0) return -1;
  fds.push_back({kqueue_, POLLIN, 0});
  int n = poll(fds.data(), nfds_t(fds.size()), -1);
  const int error = errno;
  const bool fired = n > 0 && fds.back().revents;
  fds.pop_back();
  if (fired) {
    std::vector<struct kevent> out(events.size());
    const timespec now{};
    const int k = kevent(kqueue_, nullptr, 0, out.data(), int(out.size()), &now);
    for (int i = 0; i < k; ++i)
      for (auto& p : fds)
        if (out[size_t(i)].filter == EVFILT_READ && uintptr_t(p.fd) == out[size_t(i)].ident)
          p.revents |= POLLHUP;
    n = int(std::count_if(fds.begin(), fds.end(), [](auto& p) { return p.revents != 0; }));
  }
  // Fired or not, nothing may be left to end the next wait early.
  for (auto& e : events) {
    e.flags = EV_DELETE;
    kevent(kqueue_, &e, 1, nullptr, 0, nullptr);
  }
  errno = error;
  return n;
}

// Without this a 20 ms wait typically ends 7 ms late, whatever the thread's quality
// of service. The figures say what the thread needs: up to 1 ms of CPU within 5 ms
// of waking, at no fixed period. The kernel demotes a thread that exceeds them. If
// the policy is refused, waits are late and the generator lag check reports it.
PunctualThread::PunctualThread() {
  thread_time_constraint_policy_data_t p{0, mach_ticks(1'000'000), mach_ticks(5'000'000), 1};
  thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                    reinterpret_cast<thread_policy_t>(&p), THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}
PunctualThread::~PunctualThread() {
  thread_standard_policy_data_t p{};
  thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_STANDARD_POLICY,
                    reinterpret_cast<thread_policy_t>(&p), THREAD_STANDARD_POLICY_COUNT);
}

}  // namespace dwh::platform
