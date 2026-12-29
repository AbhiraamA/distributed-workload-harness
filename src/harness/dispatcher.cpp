#include "harness/dispatcher.h"

#include <algorithm>
#include <cmath>

#include "platform/platform.h"

namespace dwh {

struct Dispatcher::Call {
  grpc::ClientContext ctx;
  v1::TaskRequest req;
  v1::TaskResult res;
  uint32_t index;
  int worker;
};

const char* to_string(Outcome o) {
  switch (o) {
    case Outcome::kPending: return "pending";
    case Outcome::kOk: return "ok";
    case Outcome::kDeadline: return "deadline";
    case Outcome::kAttempts: return "attempts_exhausted";
    case Outcome::kBudget: return "retry_budget_exhausted";
    case Outcome::kRejected: return "rejected";
  }
  return "?";
}

namespace {

constexpr double kBudgetBurst = 50;

// Every operation here carries an idempotency key, so any failure that does
// not say "this request is wrong" is safe to retry.
bool retryable(grpc::StatusCode c) {
  switch (c) {
    case grpc::StatusCode::UNAVAILABLE:
    case grpc::StatusCode::DEADLINE_EXCEEDED:
    case grpc::StatusCode::RESOURCE_EXHAUSTED:
    case grpc::StatusCode::ABORTED:
    case grpc::StatusCode::CANCELLED:
    case grpc::StatusCode::INTERNAL:  // how a stream cut mid-reply can surface
    case grpc::StatusCode::UNKNOWN:
      return true;
    default:
      return false;
  }
}

std::chrono::system_clock::time_point deadline_in(int64_t ns) {
  return std::chrono::system_clock::now() + std::chrono::microseconds(std::max<int64_t>(ns, 0) / 1000);
}

}  // namespace

Dispatcher::Dispatcher(const Scenario& s, const std::vector<int>& ports,
                       const std::vector<TaskInput>& inputs, std::string run_id, uint64_t seed)
    : s_(s), inputs_(inputs), run_id_(std::move(run_id)), rng_(seed) {
  for (int port : ports) {
    grpc::ChannelArguments a;
    a.SetInt(GRPC_ARG_ENABLE_RETRIES, 0);  // two retry layers would multiply
    a.SetInt(GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL, 1);  // no connection reuse across runs
    a.SetInt(GRPC_ARG_INITIAL_RECONNECT_BACKOFF_MS, 50);
    a.SetInt(GRPC_ARG_MIN_RECONNECT_BACKOFF_MS, 1000);  // also the connect timeout
    a.SetInt(GRPC_ARG_MAX_RECONNECT_BACKOFF_MS, 200);
    a.SetInt(GRPC_ARG_ENABLE_HTTP_PROXY, 0);
    a.SetMaxReceiveMessageSize(-1);
    auto w = std::make_unique<WorkerState>();
    w->channel = grpc::CreateCustomChannel("127.0.0.1:" + std::to_string(port),
                                           grpc::InsecureChannelCredentials(), a);
    w->stub = v1::Worker::NewStub(w->channel);
    workers_.push_back(std::move(w));
  }
  const uint32_t total = s.load.warmup + s.load.requests;
  requests_.resize(total);
  for (auto& r : requests_) r.input = uint32_t(rng_.below(inputs.size()));
  budget_ = kBudgetBurst;
  health_thread_ = std::thread([this] { health_loop(); });
}

Dispatcher::~Dispatcher() {
  { std::lock_guard l(m_); stop_ = true; }
  cv_.notify_all();
  health_thread_.join();
  while (polls_ > 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

void Dispatcher::health_loop() {
  struct Poll { grpc::ClientContext ctx; v1::StatusRequest req; v1::WorkerStatus res; };
  std::unique_lock l(m_);
  while (!stop_) {
    l.unlock();
    for (size_t i = 0; i < workers_.size(); ++i) {
      WorkerState& w = *workers_[i];
      if (w.polling.exchange(true)) continue;
      ++polls_;
      auto* p = new Poll;
      p->ctx.set_deadline(deadline_in(300 * kMs));
      w.stub->async()->Status(&p->ctx, &p->req, &p->res, [this, p, i, &w](grpc::Status st) {
        if (st.ok()) {
          w.reported_in_flight = p->res.in_flight();
          w.status_ns = now_ns();
        }
        w.reachable = st.ok();
        {
          std::lock_guard g(m_);
          health_.push_back({int(i), st.ok(), p->res.incarnation_id()});
        }
        cv_.notify_all();
        delete p;
        w.polling = false;
        --polls_;
      });
    }
    l.lock();
    cv_.wait_for(l, std::chrono::milliseconds(health_poll_ms_), [&] { return stop_; });
  }
}

bool Dispatcher::wait_ready(int timeout_ms) {
  const int64_t end = now_ns() + timeout_ms * kMs;
  for (;;) {
    std::vector<Health> h;
    { std::lock_guard l(m_); h.swap(health_); }
    for (auto& e : h) on_health(e);
    if (std::all_of(workers_.begin(), workers_.end(), [](auto& w) { return w->up; })) break;
    if (now_ns() > end) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  events_.clear();
  return true;
}

bool Dispatcher::workers_idle() {
  const int64_t recent = now_ns() - 400 * kMs;
  for (auto& w : workers_)
    if (w->reachable && (w->reported_in_flight > 0 || w->status_ns < recent)) return false;
  return true;
}

void Dispatcher::mark(int i, bool up, const char* why) {
  WorkerState& w = *workers_[size_t(i)];
  if (w.up == up) return;
  w.up = up;
  w.went_down |= !up;
  events_.push_back({now_ns(), "worker_" + std::to_string(i) + (up ? " up" : " down") + " (" + why + ")"});
}

void Dispatcher::on_health(const Health& h) {
  WorkerState& w = *workers_[size_t(h.worker)];
  if (!h.ok) {
    if (++w.misses >= 2) mark(h.worker, false, "health checks failed");
    return;
  }
  w.misses = 0;
  if (!w.incarnation.empty() && w.incarnation != h.incarnation) {
    ++restarts_;
    events_.push_back({now_ns(), "worker_" + std::to_string(h.worker) + " restarted"});
  }
  w.incarnation = h.incarnation;
  mark(h.worker, true, "healthy");
}

// Least loaded healthy worker, round robin among ties. A retry goes elsewhere
// when it can.
int Dispatcher::pick_worker(int avoid) {
  int best = -1;
  const int n = int(workers_.size());
  for (int pass = 0; pass < 2 && best < 0; ++pass)
    for (int k = 0; k < n; ++k) {
      const int i = (rr_ + k) % n;
      if (!workers_[size_t(i)]->up || (pass == 0 && i == avoid)) continue;
      if (best < 0 || workers_[size_t(i)]->in_flight < workers_[size_t(best)]->in_flight) best = i;
    }
  if (best >= 0) rr_ = (best + 1) % n;
  return best;
}

void Dispatcher::finish(uint32_t i, Outcome o, int64_t t) {
  Request& r = requests_[i];
  if (r.outcome != Outcome::kPending) return;
  r.outcome = o;
  // A failure counts as at least the full deadline. Otherwise failing fast
  // would improve the percentiles.
  r.done_ns = o == Outcome::kOk ? t : std::max(t, r.intended_ns + s_.client.deadline_ms * kMs);
  ++finished_;
}

void Dispatcher::send(uint32_t i, int64_t now, bool duplicate) {
  Request& r = requests_[i];
  const int wi = pick_worker(r.worker);
  if (wi < 0) return;
  duplicates_ += duplicate;
  const TaskInput& in = inputs_[r.input];
  auto* c = new Call;
  c->index = i;
  c->worker = wi;
  c->req.set_task_id(task_id(i));
  c->req.set_operation(in.op);
  c->req.set_seed(in.seed);
  c->req.set_size(in.size);
  if (!r.first_send_ns) r.first_send_ns = now;
  // A duplicate is the same message delivered twice, attempt number included.
  c->req.set_attempt(duplicate ? r.attempts : ++r.attempts);
  c->ctx.set_deadline(deadline_in(std::min(s_.client.attempt_timeout_ms * kMs,
                                           r.intended_ns + s_.client.deadline_ms * kMs - now)));
  r.worker = int16_t(wi);
  ++r.outstanding;
  ++in_flight_;
  ++workers_[size_t(wi)]->in_flight;
  workers_[size_t(wi)]->stub->async()->Execute(&c->ctx, &c->req, &c->res, [this, c](grpc::Status st) {
    const int64_t t = now_ns();
    std::lock_guard l(m_);  // notify under the lock: run() may return right after
    done_.push_back({c, t, std::move(st)});
    cv_.notify_all();
  });
}

void Dispatcher::on_done(Done& d) {
  std::unique_ptr<Call> c(d.call);
  Request& r = requests_[c->index];
  WorkerState& w = *workers_[size_t(c->worker)];
  --r.outstanding;
  --in_flight_;
  --w.in_flight;
  r.last_code = d.status.error_code();
  ++w.codes[r.last_code];
  if (d.status.ok()) {
    ++w.completed;
    if (c->res.output() != inputs_[r.input].expected || c->res.task_id() != c->req.task_id())
      r.wrong_output = true;
    finish(c->index, Outcome::kOk, d.t_ns);
    return;
  }
  // A dead worker fails calls instantly, so it always looks least loaded and
  // would attract every new request until health checks noticed. The channel
  // state tells a lost connection from UNAVAILABLE returned by a live worker.
  if (d.status.error_code() == grpc::StatusCode::UNAVAILABLE &&
      w.channel->GetState(false) != GRPC_CHANNEL_READY)
    mark(c->worker, false, "connection lost");
  if (r.outcome != Outcome::kPending || r.outstanding > 0) return;  // a duplicate is still out
  if (!retryable(d.status.error_code())) return finish(c->index, Outcome::kRejected, d.t_ns);
  if (r.attempts >= s_.client.max_attempts) return finish(c->index, Outcome::kAttempts, d.t_ns);
  if (budget_ < 1) return finish(c->index, Outcome::kBudget, d.t_ns);
  budget_ -= 1;
  const double cap = std::min<double>(s_.client.backoff_max_ms,
                                      s_.client.backoff_base_ms * std::pow(2, r.attempts - 1));
  retries_.push({d.t_ns + int64_t(cap * rng_.uniform() * kMs), c->index});
}

void Dispatcher::run() {
  const platform::PunctualThread punctual;  // a late arrival counts as latency
  const bool open = s_.load.mode == LoadMode::kOpen;
  const uint32_t total = uint32_t(requests_.size());
  const int cap = int(open ? s_.load.max_in_flight : s_.load.concurrency);
  const double mean_gap = open ? 1e9 / s_.load.rate_rps : 0;
  Rng arrivals(rng_.next());

  uint32_t next = 0;  // next request to admit
  int64_t next_arrival = now_ns() + 5 * kMs;
  std::vector<Done> done;
  std::vector<Health> health;

  auto admit = [&](int64_t intended, int64_t now) {
    Request& r = requests_[next];
    r.intended_ns = intended;
    r.admitted_ns = now;
    pending_.push_back(next);
    budget_ = std::min(budget_ + s_.client.retry_budget, kBudgetBurst);
    if (on_admit) on_admit(next);
    ++next;
  };

  while (finished_ < total || in_flight_ > 0) {
    for (auto& h : health) on_health(h);
    for (auto& d : done) on_done(d);
    health.clear();
    done.clear();

    int64_t now = now_ns();
    if (open) {
      while (next < total && next_arrival <= now) {
        admit(next_arrival, now);
        const double gap = s_.load.poisson ? -std::log1p(-arrivals.uniform()) * mean_gap : mean_gap;
        next_arrival += int64_t(gap);
      }
    } else {
      while (next < total && in_flight_ + int(pending_.size() + retries_.size()) < cap) admit(now, now);
    }
    while (!retries_.empty() && retries_.top().first <= now) {
      pending_.push_front(retries_.top().second);
      retries_.pop();
    }
    // Requests are pending in roughly deadline order, so expire from the front.
    while (!pending_.empty()) {
      const uint32_t i = pending_.front();
      if (now < requests_[i].intended_ns + s_.client.deadline_ms * kMs) break;
      pending_.pop_front();
      finish(i, Outcome::kDeadline, now);
    }
    const bool any_up = std::any_of(workers_.begin(), workers_.end(), [](auto& w) { return w->up; });
    while (any_up && !pending_.empty() && in_flight_ < cap) {
      const uint32_t i = pending_.front();
      pending_.pop_front();
      send(i, now, false);
      if (const double dup = duplicate_rate_; dup > 0 && rng_.uniform() < dup) send(i, now, true);
      now = now_ns();
    }

    int64_t wake = now + 50 * kMs;
    if (open && next < total) wake = std::min(wake, next_arrival);
    if (!retries_.empty()) wake = std::min(wake, retries_.top().first);
    std::unique_lock l(m_);
    cv_.wait_until(l, to_steady(wake), [&] { return !done_.empty() || !health_.empty(); });
    done.swap(done_);
    health.swap(health_);
  }
}

}  // namespace dwh
