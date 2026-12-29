#include <gtest/gtest.h>

#include "harness/ledger.h"

using namespace dwh;

namespace {
grpc::Status commit(Ledger& l, const std::string& key, const std::string& task,
                    const std::string& output = "x", const std::string& incarnation = "i",
                    uint32_t attempt = 1, bool* applied = nullptr) {
  v1::CommitRequest r;
  r.set_idempotency_key(key);
  r.set_task_id(task);
  r.set_output(output);
  r.set_worker_id("worker_0");
  r.set_incarnation_id(incarnation);
  r.set_attempt(attempt);
  v1::CommitReply p;
  auto s = l.Commit(nullptr, &r, &p);
  if (applied) *applied = p.applied();
  return s;
}
}  // namespace

TEST(Ledger, SameKeyAppliesOnce) {
  Ledger l;
  bool applied = false;
  EXPECT_TRUE(commit(l, "k", "t", "x", "a", 1, &applied).ok());
  EXPECT_TRUE(applied);
  EXPECT_TRUE(commit(l, "k", "t", "x", "b", 2, &applied).ok());
  EXPECT_FALSE(applied);
  const auto t = l.audit().at("t");
  EXPECT_EQ(t.effects, 1u);
  EXPECT_EQ(t.executions, 2u);  // ran twice, took effect once: that is fine
  EXPECT_EQ(t.calls, 2u);
}
TEST(Ledger, DifferentKeysForOneTaskAreADuplicateEffect) {
  Ledger l;
  commit(l, "k1", "t");
  commit(l, "k2", "t");
  EXPECT_EQ(l.audit().at("t").effects, 2u);
}
TEST(Ledger, FlagsConflictingOutput) {
  Ledger l;
  commit(l, "k", "t", "x");
  commit(l, "k", "t", "y");
  EXPECT_TRUE(l.audit().at("t").conflicting);
}
TEST(Ledger, ErrorBeforeApplyStoresNothing) {
  Ledger l;
  l.set_errors(1.0, false);
  EXPECT_EQ(commit(l, "k", "t").error_code(), grpc::StatusCode::UNAVAILABLE);
  EXPECT_EQ(l.audit().at("t").effects, 0u);
}
TEST(Ledger, ErrorAfterApplyStoresAndStillFails) {
  Ledger l;
  l.set_errors(1.0, true);
  EXPECT_EQ(commit(l, "k", "t").error_code(), grpc::StatusCode::UNAVAILABLE);
  l.set_errors(0, false);
  EXPECT_TRUE(commit(l, "k", "t").ok());
  EXPECT_EQ(l.audit().at("t").effects, 1u);
}
TEST(Ledger, KillAfterCommitFiresOnceWithTheEffectInPlace) {
  Ledger l;
  int kills = 0;
  uint32_t effects_at_kill = 0;
  l.arm_kill_after_commit("worker_0", [&] {
    ++kills;
    effects_at_kill = l.audit().at("t").effects;
  });
  EXPECT_FALSE(commit(l, "k", "t").ok());
  EXPECT_TRUE(commit(l, "k", "t").ok());
  EXPECT_EQ(kills, 1);
  EXPECT_EQ(effects_at_kill, 1u);
}
