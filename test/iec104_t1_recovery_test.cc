#include <gtest/gtest.h>

#include <chrono>

#include "IEC104T1Recovery.hpp"

namespace {
using namespace std::chrono_literals;
using IEC104::T1Recovery;
using Phase = T1Recovery::Phase;
constexpr auto start = T1Recovery::Clock::time_point{};

// 验证半个 T1 的等待期封顶 30 秒，测试应答不提前放行，也不顺延额外窗口的截止时间。
TEST(IEC104T1RecoveryTest, ProbeAndExtensionUseFixedDeadlines) {
  T1Recovery recovery;
  recovery.begin(start, 80s, 7);
  EXPECT_EQ(recovery.phase(), Phase::Probe);
  EXPECT_EQ(recovery.deadline(), start + 30s);
  EXPECT_TRUE(recovery.confirmProbe(start + 1s));
  EXPECT_FALSE(recovery.confirmProbe(start + 29s));
  EXPECT_FALSE(recovery.openWindow(start + 29s, 32, 32, true));
  ASSERT_TRUE(recovery.openWindow(start + 30s, 32, 32, true));
  EXPECT_EQ(recovery.deadline(), start + 110s);
  EXPECT_FALSE(recovery.confirmProbe(start + 31s));
  EXPECT_FALSE(recovery.openWindow(start + 31s, 32, 32, true));
  EXPECT_TRUE(recovery.canSendExtra(start + 109s, 63));
  EXPECT_FALSE(recovery.canSendExtra(start + 109s, 64));
  EXPECT_TRUE(recovery.exhausted(64));
  EXPECT_FALSE(recovery.canSendExtra(start + 110s, 40));
  EXPECT_EQ(recovery.deadline(), start + 110s);
}

// 验证积压数据按 T1/K 留出确认时间，首帧立即可发，最后一段间隔不能顺延固定截止时间。
TEST(IEC104T1RecoveryTest, BacklogIsPacedWithoutMovingTheFinalDeadline) {
  T1Recovery recovery;
  recovery.begin(start, 60s, 7);
  ASSERT_TRUE(recovery.confirmProbe(start + 2s));
  const auto opened = start + 30s;
  ASSERT_TRUE(recovery.openWindow(opened, 32, 32, true));
  EXPECT_TRUE(recovery.canSendExtra(opened, 32));
  EXPECT_EQ(recovery.afterExtraWrite(opened), opened + 1875ms);
  EXPECT_FALSE(recovery.canSendExtra(opened + 1874ms, 33));
  EXPECT_TRUE(recovery.canSendExtra(opened + 1875ms, 33));
  EXPECT_EQ(recovery.afterExtraWrite(opened + 59s), opened + 60s);
  EXPECT_FALSE(recovery.canSendExtra(opened + 60s, 34));
  EXPECT_FALSE(recovery.finalExpired(opened + 59999ms));
  EXPECT_TRUE(recovery.finalExpired(opened + 60s));
  recovery.reset();
  EXPECT_FALSE(recovery.finalExpired(opened + 61s));
}

// 验证未收到测试确认、迟到确认、未满窗、混合业务和失效定时器均不能打开额外窗口。
TEST(IEC104T1RecoveryTest, OnlyConfirmedFullTelemetryWindowIsEligible) {
  T1Recovery recovery;
  recovery.begin(start, 1s, 4);
  EXPECT_EQ(recovery.deadline(), start + 500ms);
  EXPECT_FALSE(recovery.confirmProbe(start + 500ms));
  EXPECT_FALSE(recovery.openWindow(start + 500ms, 2, 2, true));
  recovery.reset();
  EXPECT_FALSE(recovery.confirmProbe(start + 10ms));
  recovery.begin(start, 1s, 5);
  EXPECT_EQ(recovery.modeEpoch(), 5u);
  EXPECT_FALSE(recovery.openWindow(start + 500ms, 2, 2, true));
  recovery.reset();
  recovery.begin(start, 1s, 6);
  ASSERT_TRUE(recovery.confirmProbe(start + 200ms));
  EXPECT_FALSE(recovery.openWindow(start + 500ms, 2, 1, true));
  EXPECT_FALSE(recovery.openWindow(start + 500ms, 2, 2, false));
  EXPECT_FALSE(recovery.openWindow(start + 1500ms, 2, 2, true));
}

// 验证扩窗后的累计确认只要推进就收回额外额度，仍有至少 K 帧时只允许继续排空。
TEST(IEC104T1RecoveryTest, PartialAckRestoresOnlyTheOriginalWindow) {
  T1Recovery recovery;
  recovery.begin(start, 60s, 1);
  ASSERT_TRUE(recovery.confirmProbe(start + 1s));
  ASSERT_TRUE(recovery.openWindow(start + 30s, 32, 32, true));
  recovery.acknowledge(40, 32);
  EXPECT_EQ(recovery.phase(), Phase::Draining);
  EXPECT_FALSE(recovery.canSendExtra(start + 31s, 40));
  EXPECT_FALSE(recovery.openWindow(start + 31s, 32, 32, true));
  recovery.acknowledge(32, 32);
  EXPECT_EQ(recovery.phase(), Phase::Draining);
  recovery.acknowledge(31, 32);
  EXPECT_EQ(recovery.phase(), Phase::Idle);
  recovery.begin(start + 35s, 60s, 1);
  recovery.acknowledge(0, 32);
  EXPECT_EQ(recovery.phase(), Phase::Idle);
  EXPECT_FALSE(recovery.confirmProbe(start + 36s));
}

// 验证追加遥测跨过 32767 后，迟到的确认仍从原始基线计算，重复或回退确认不能释放额度。
TEST(IEC104T1RecoveryTest, CumulativeAckKeepsItsBaseAcrossSequenceWrap) {
  T1Recovery recovery;
  recovery.begin(start, 2s, 0);
  ASSERT_TRUE(recovery.confirmProbe(start + 100ms));
  ASSERT_TRUE(recovery.openWindow(start + 1s, 3, 3, true));
  // 首批 32766、32767、0，追加 1、2。N(R)=0 只确认前两帧。
  EXPECT_EQ(IEC104::seqDistance(32766, 32766), 0u);
  EXPECT_GT(IEC104::seqDistance(32766, 32765), 5u);
  ASSERT_EQ(IEC104::seqDistance(32766, 0), 2u);
  recovery.acknowledge(5 - IEC104::seqDistance(32766, 0), 3);
  EXPECT_EQ(recovery.phase(), Phase::Draining);
  recovery.acknowledge(3 - IEC104::seqDistance(0, 3), 3);
  EXPECT_EQ(recovery.phase(), Phase::Idle);
}

// 验证两批未确认帧不得占满 15 位序号空间，否则回绕后的确认号与原基准重合。
TEST(IEC104T1RecoveryTest, TwoWindowsMustFitTheSequenceSpace) {
  for (const auto k : {1u, 32u, 16383u, 16384u, 32767u}) {
    SCOPED_TRACE(k);
    T1Recovery recovery;
    recovery.begin(start, 2s, 0);
    ASSERT_TRUE(recovery.confirmProbe(start + 500ms));
    EXPECT_EQ(recovery.openWindow(start + 1s, k, k, true), k < 16384);
    EXPECT_EQ(recovery.canSendExtra(start + 1s, k), k < 16384);
  }
}
}  // 命名空间结束
