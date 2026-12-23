#include "risk/kill_switch.hpp"

#include <gtest/gtest.h>

#include <thread>
#include <vector>

namespace ttt::risk {
namespace {

TEST(KillSwitch, StartsArmed) {
  KillSwitch ks;
  EXPECT_FALSE(ks.tripped());
  EXPECT_EQ(ks.reason(), KillReason::None);
}

TEST(KillSwitch, TripLatches) {
  KillSwitch ks;
  ks.trip(KillReason::Manual);
  EXPECT_TRUE(ks.tripped());
  EXPECT_EQ(ks.reason(), KillReason::Manual);
}

TEST(KillSwitch, FirstReasonWins) {
  KillSwitch ks;
  ks.trip(KillReason::Loss);
  ks.trip(KillReason::Shutdown);
  ks.trip(KillReason::FeedDown);
  EXPECT_EQ(ks.reason(), KillReason::Loss);
}

TEST(KillSwitch, TripWithNoneDoesNothing) {
  KillSwitch ks;
  ks.trip(KillReason::None);
  EXPECT_FALSE(ks.tripped());
}

TEST(KillSwitch, ConcurrentTripsLeaveOneReason) {
  KillSwitch ks;
  std::vector<std::thread> ts;
  for (auto r : {KillReason::Manual, KillReason::Signal, KillReason::Loss, KillReason::FeedDown}) {
    ts.emplace_back([&ks, r] { ks.trip(r); });
  }
  for (auto& t : ts) t.join();
  EXPECT_TRUE(ks.tripped());
  EXPECT_NE(ks.reason(), KillReason::None);
}

} // namespace
} // namespace ttt::risk
