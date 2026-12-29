// Reference system under test. Built twice: `worker` is the correct version;
// `worker_mutant` (DWH_MUTANTS) can additionally be told to misbehave in one of
// the ways the harness claims to detect. The correct binary contains none of
// that code.
#include <grpcpp/grpcpp.h>
#include <grpcpp/health_check_service_interface.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <thread>

#include "common/util.h"
#include "dwh.grpc.pb.h"
#include "workloads/kernels.h"

using namespace dwh;
using grpc::StatusCode;

namespace {

struct Options {
  std::string listen = "127.0.0.1:50051", id = "worker_0", ledger;
  int threads = 1;
  int max_queue = 256;
  int commit_attempts = 4;
  int commit_timeout_ms = 1000;
  std::string mutant = "none";
};

// Bounded admission: at most `threads` tasks compute at once and at most
// `max_queue` wait. Beyond that the worker sheds load instead of queueing
// without limit.
class Slots {
 public:
  Slots(int threads, int max_queue) : free_(threads), max_queue_(max_queue) {}
  bool acquire() {
    std::unique_lock l(m_);
    if (free_ == 0 && waiting_ >= max_queue_) return false;
    ++waiting_;
    cv_.wait(l, [&] { return free_ > 0; });
    --waiting_;
    --free_;
    return true;
  }
  void release() {
    { std::lock_guard l(m_); ++free_; }
    cv_.notify_one();
  }

 private:
  std::mutex m_;
  std::condition_variable cv_;
  int free_, waiting_ = 0;
  const int max_queue_;
};

std::string new_incarnation() {
  std::random_device rd;
  char buf[24];
  snprintf(buf, sizeof buf, "%08x%08x", rd(), rd());
  return buf;
}

class WorkerService final : public v1::Worker::Service {
 public:
  explicit WorkerService(Options o)
      : o_(std::move(o)), incarnation_(new_incarnation()), slots_(o_.threads, o_.max_queue) {
    grpc::ChannelArguments args;
    args.SetInt(GRPC_ARG_ENABLE_RETRIES, 0);  // retries live in commit(), in one place
    args.SetInt(GRPC_ARG_INITIAL_RECONNECT_BACKOFF_MS, 50);
    args.SetInt(GRPC_ARG_MAX_RECONNECT_BACKOFF_MS, 500);
    args.SetMaxReceiveMessageSize(-1);
    ledger_ = v1::Ledger::NewStub(
        grpc::CreateCustomChannel(o_.ledger, grpc::InsecureChannelCredentials(), args));
  }

  grpc::Status Execute(grpc::ServerContext* ctx, const v1::TaskRequest* req,
                       v1::TaskResult* res) override {
    if (req->task_id().empty() || req->size() == 0 || req->size() > 4'000'000)
      return {StatusCode::INVALID_ARGUMENT, "task_id and size are required"};
    struct InFlight {  // counts queued work too, so "0 in flight" means idle
      std::atomic<uint32_t>& n;
      explicit InFlight(std::atomic<uint32_t>& c) : n(c) { ++n; }
      ~InFlight() { --n; }
    } counted(in_flight_);
    if (!slots_.acquire()) return {StatusCode::RESOURCE_EXHAUSTED, "queue full"};
    struct Release {
      Slots& s;
      ~Release() { s.release(); }
    } release{slots_};

    // The caller may have given up while this task was queued.
    if (ctx->IsCancelled()) return {StatusCode::CANCELLED, "abandoned before start"};

    const int64_t t0 = now_ns();
    std::string output;
    try {
      if (auto s = compute(*req, output); !s.ok()) return s;
    } catch (const std::bad_alloc&) {
      return {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
    const int64_t t1 = now_ns();
    if (auto s = commit(ctx, *req, output); !s.ok()) return s;
    const int64_t t2 = now_ns();

    res->set_task_id(req->task_id());
    res->set_output(std::move(output));
    res->set_attempt(req->attempt());
    res->set_worker_id(o_.id);
    res->set_incarnation_id(incarnation_);
    res->set_compute_ms(double(t1 - t0) / kMs);
    res->set_commit_ms(double(t2 - t1) / kMs);
    return grpc::Status::OK;
  }

  grpc::Status Status(grpc::ServerContext*, const v1::StatusRequest*,
                      v1::WorkerStatus* s) override {
    s->set_worker_id(o_.id);
    s->set_incarnation_id(incarnation_);
    s->set_in_flight(in_flight_);
    return grpc::Status::OK;
  }

 private:
  bool mutant([[maybe_unused]] const char* name) const {
#ifdef DWH_MUTANTS
    return o_.mutant == name;
#else
    return false;
#endif
  }

  grpc::Status compute(const v1::TaskRequest& r, std::string& out) {
    [[maybe_unused]] const uint64_t h = hash_bytes(r.task_id());
    if (mutant("crash") && h % 400 == 0 && r.attempt() == 1) abort();
    if (mutant("memory_leak")) {
      auto* leaked = new std::string(24 * 1024, 'x');
      asm volatile("" : : "r"(leaked->data()) : "memory");
    }
    switch (r.operation()) {
      case v1::MATMUL:
        out = kernels::matmul(r.seed(), r.size());
        break;
      case v1::SORT: out = kernels::sort(r.seed(), r.size()); break;
      case v1::JSON_PARSE: out = kernels::json_parse(r.seed(), r.size()); break;
      case v1::AGGREGATE: out = kernels::aggregate(r.seed(), r.size()); break;
      default: return {StatusCode::INVALID_ARGUMENT, "unknown operation"};
    }
    // 2% of requests stall. The median does not notice; p99 does.
    if (mutant("tail_latency") && h % 50 == 0)
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
    if (mutant("wrong_output") && h % 500 == 0 && !out.empty()) out[out.size() / 2] ^= 1;
    return grpc::Status::OK;
  }

  // Commit before acknowledging. The key is the task id, so a repeat from a
  // retry, another worker or a resumed zombie is absorbed by the ledger.
  grpc::Status commit(grpc::ServerContext* ctx, const v1::TaskRequest& r,
                      const std::string& output) {
    v1::CommitRequest c;
    c.set_idempotency_key(r.task_id());
    c.set_task_id(r.task_id());
    c.set_attempt(r.attempt());
    c.set_worker_id(o_.id);
    c.set_incarnation_id(incarnation_);
    c.set_output(output);

    const bool storm = mutant("retry_storm");
    const int attempts = storm ? 500 : o_.commit_attempts;
    thread_local Rng jitter(std::random_device{}());
    grpc::Status last;
    for (int i = 0; i < attempts; ++i) {
      if (ctx->IsCancelled() && !storm) return {StatusCode::CANCELLED, "abandoned before commit"};
      // The classic mistake: a fresh random key for every write.
      if (mutant("duplicate_effect")) c.set_idempotency_key(new_incarnation());
      grpc::ClientContext cc;
      cc.set_deadline(std::min(ctx->deadline(),
                               std::chrono::system_clock::now() +
                                   std::chrono::milliseconds(o_.commit_timeout_ms)));
      v1::CommitReply reply;
      last = ledger_->Commit(&cc, c, &reply);
      if (last.ok()) return last;
      if (last.error_code() != StatusCode::UNAVAILABLE &&
          last.error_code() != StatusCode::DEADLINE_EXCEEDED)
        break;
      if (!storm && i + 1 < attempts) {  // full jitter: 0 .. 25, 50, 100 ms
        const double cap = 25.0 * double(1 << i);
        std::this_thread::sleep_for(
            std::chrono::microseconds(int64_t(cap * 1000 * jitter.uniform())));
      }
    }
    if (mutant("lost_output")) return grpc::Status::OK;  // acknowledges without storing
    return {StatusCode::UNAVAILABLE, "commit failed: " + last.error_message()};
  }

  const Options o_;
  const std::string incarnation_;
  Slots slots_;
  std::atomic<uint32_t> in_flight_{0};
  std::unique_ptr<v1::Ledger::Stub> ledger_;
};

[[noreturn]] void usage(const std::string& why) {
  std::cerr << why << "\nusage: worker --listen HOST:PORT --id NAME --ledger HOST:PORT "
               "[--threads N] [--max-queue N]"
#ifdef DWH_MUTANTS
               " [--mutant tail_latency|crash|duplicate_effect|lost_output|memory_leak|"
               "retry_storm|wrong_output]"
#endif
            << "\n";
  std::exit(64);
}

}  // namespace

int main(int argc, char** argv) {
  Options o;
  std::map<std::string, std::function<void(const std::string&)>> flags = {
      {"--listen", [&](auto& v) { o.listen = v; }},
      {"--id", [&](auto& v) { o.id = v; }},
      {"--ledger", [&](auto& v) { o.ledger = v; }},
      {"--threads", [&](auto& v) { o.threads = std::stoi(v); }},
      {"--max-queue", [&](auto& v) { o.max_queue = std::stoi(v); }},
#ifdef DWH_MUTANTS
      {"--mutant", [&](auto& v) { o.mutant = v; }},
#endif
  };
  for (int i = 1; i < argc; i += 2) {
    auto f = flags.find(argv[i]);
    if (f == flags.end()) usage(std::string("unknown flag ") + argv[i]);
    if (i + 1 >= argc) usage(std::string("missing value for ") + argv[i]);
    f->second(argv[i + 1]);
  }
  if (o.ledger.empty()) usage("--ledger is required");
  if (o.threads < 1) usage("--threads must be at least 1");

  // SIGTERM: block it everywhere, wait for it here, then drain.
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGTERM);
  sigaddset(&set, SIGINT);
  pthread_sigmask(SIG_BLOCK, &set, nullptr);

  grpc::EnableDefaultHealthCheckService(true);
  WorkerService service(o);
  grpc::ServerBuilder b;
  int port = 0;
  b.AddListeningPort(o.listen, grpc::InsecureServerCredentials(), &port);
  b.AddChannelArgument(GRPC_ARG_ALLOW_REUSEPORT, 0);  // a port clash must fail loudly
  b.SetMaxReceiveMessageSize(-1);
  b.RegisterService(&service);
  auto server = b.BuildAndStart();
  if (!server || port == 0) {
    std::cerr << "cannot listen on " << o.listen << "\n";
    return 1;
  }
  int sig = 0;
  sigwait(&set, &sig);
  server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
  server->Wait();
  return 0;
}
