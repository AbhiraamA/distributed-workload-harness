#include "harness/ledger.h"

#include <algorithm>
#include <stdexcept>
#include <thread>

namespace dwh {

std::string Ledger::start(const std::string& host) {
  int port = 0;
  grpc::ServerBuilder b;
  b.AddListeningPort(host + ":0", grpc::InsecureServerCredentials(), &port);
  b.SetMaxReceiveMessageSize(-1);
  b.RegisterService(this);
  server_ = b.BuildAndStart();
  if (!server_ || !port) throw std::runtime_error("ledger cannot listen on " + host);
  return host + ":" + std::to_string(port);
}

void Ledger::stop() {
  if (server_) {
    server_->Shutdown(std::chrono::system_clock::now() + std::chrono::milliseconds(200));
    server_->Wait();
    server_.reset();
  }
}

void Ledger::set_errors(double rate, bool apply_first) {
  std::lock_guard l(m_);
  error_rate_ = rate;
  apply_first_ = apply_first;
}

void Ledger::arm_kill_after_commit(std::string worker_id, std::function<void()> kill) {
  std::lock_guard l(m_);
  armed_worker_ = std::move(worker_id);
  armed_kill_ = std::move(kill);
}

void Ledger::arm_stall_commit(std::string worker_id, int ms, std::function<void(bool)> freeze) {
  std::lock_guard l(m_);
  stall_worker_ = std::move(worker_id);
  stall_ms_ = ms;
  armed_stall_ = std::move(freeze);
}

std::unordered_map<std::string, Ledger::Task> Ledger::audit() const {
  std::lock_guard l(m_);
  return tasks_;
}

bool Ledger::apply(const v1::CommitRequest& r) {
  const uint64_t digest = hash_bytes(r.output());
  Task& t = tasks_[r.task_id()];
  if (!keys_.emplace(r.idempotency_key(), digest).second) {
    if (digest != t.digest) t.conflicting = true;
    return false;
  }
  if (t.effects++ == 0) t.digest = digest;
  else if (digest != t.digest) t.conflicting = true;
  return true;
}

grpc::Status Ledger::Commit(grpc::ServerContext*, const v1::CommitRequest* r,
                            v1::CommitReply* reply) {
  ++calls_;
  last_call_ = now_ns();
  if (auto us = delay_us_.load()) std::this_thread::sleep_for(std::chrono::microseconds(us));
  if (r->idempotency_key().empty() || r->task_id().empty())
    return {grpc::StatusCode::INVALID_ARGUMENT, "idempotency_key and task_id are required"};

  std::function<void(bool)> stall;
  int stall_ms = 0;
  {
    std::lock_guard l(m_);
    if (armed_stall_ && r->worker_id() == stall_worker_) {
      stall = std::exchange(armed_stall_, nullptr);
      stall_ms = stall_ms_;
    }
  }
  if (stall) {
    stall(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(stall_ms));
  }
  // Unfreeze only after the stale write has been applied or rejected below.
  struct Thaw {
    std::function<void(bool)>& f;
    ~Thaw() { if (f) f(false); }
  } thaw{stall};

  std::function<void()> kill;
  {
    std::lock_guard l(m_);
    Task& t = tasks_[r->task_id()];
    ++t.calls;
    const uint64_t who = hash_bytes(r->incarnation_id()) * 31 + r->attempt();
    if (std::find(t.seen.begin(), t.seen.end(), who) == t.seen.end()) {
      t.seen.push_back(who);
      ++t.executions;
    }
    const bool error = error_rate_ > 0 && rng_.uniform() < error_rate_;
    if (error) {
      ++injected_;
      if (apply_first_) apply(*r);
      return {grpc::StatusCode::UNAVAILABLE, "injected storage failure"};
    }
    reply->set_applied(apply(*r));
    if (reply->applied() && armed_kill_ && r->worker_id() == armed_worker_)
      kill = std::exchange(armed_kill_, nullptr);
  }
  if (kill) {
    kill();
    return {grpc::StatusCode::UNAVAILABLE, "worker killed after commit"};
  }
  return grpc::Status::OK;
}

}  // namespace dwh
