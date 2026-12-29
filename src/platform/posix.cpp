#include <fcntl.h>
#include <signal.h>
#include <spawn.h>

#include <cstdlib>
#include <cstring>
#include <stdexcept>

#include "platform/platform.h"

extern char** environ;

namespace dwh::platform {

pid_t spawn(const std::vector<std::string>& argv, const std::string& log) {
  std::vector<char*> a;
  for (auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
  a.push_back(nullptr);
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
  posix_spawn_file_actions_adddup2(&fa, 1, 2);
  short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETPGROUP;
  close_other_descriptors(&fa, flags);  // do not leak harness sockets
  posix_spawnattr_t at;
  posix_spawnattr_init(&at);
  sigset_t none;
  sigemptyset(&none);
  posix_spawnattr_setsigmask(&at, &none);
  posix_spawnattr_setpgroup(&at, 0);  // a terminal Ctrl-C must reach the harness only
  posix_spawnattr_setflags(&at, flags);
  auto extra = worker_environment();
  std::vector<char*> env;
  for (char** e = environ; *e; ++e) env.push_back(*e);
  for (auto& e : extra)
    if (!getenv(e.substr(0, e.find('=')).c_str())) env.push_back(e.data());
  env.push_back(nullptr);
  pid_t pid = -1;
  const int e = posix_spawnp(&pid, a[0], &fa, &at, a.data(), env.data());
  posix_spawn_file_actions_destroy(&fa);
  posix_spawnattr_destroy(&at);
  if (e) throw std::runtime_error("cannot run " + argv[0] + ": " + strerror(e));
  return pid;
}

}  // namespace dwh::platform
