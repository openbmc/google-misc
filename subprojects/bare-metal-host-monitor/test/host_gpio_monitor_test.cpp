#include "host_gpio_monitor.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

namespace bare_metal
{
namespace
{

using ::testing::_;
using ::testing::AnyNumber;
using ::testing::InSequence;
using ::testing::Ne;
using ::testing::Return;
using ::testing::StrictMock;

constexpr auto kPrepTarget1 = "gbmc-bare-metal-prep@1.target";
constexpr auto kActiveTarget1 = "gbmc-bare-metal-active@1.target";
constexpr auto kPrepTarget0 = "gbmc-bare-metal-prep@0.target";
constexpr auto kActiveTarget0 = "gbmc-bare-metal-active@0.target";

constexpr auto kPowerOff = "xyz.openbmc_project.State.Chassis.PowerState.Off";
constexpr auto kPowerOn = "xyz.openbmc_project.State.Chassis.PowerState.On";

constexpr auto kOsStandby =
    "xyz.openbmc_project.State.OperatingSystem.Status.OSStatus.Standby";
constexpr auto kOsInactive =
    "xyz.openbmc_project.State.OperatingSystem.Status.OSStatus.Inactive";
constexpr auto kCpuInReset =
    "xyz.openbmc_project.State.Host.ResetState.InReset";
constexpr auto kCpuNotInReset =
    "xyz.openbmc_project.State.Host.ResetState.NotInReset";

class MockSystemInterface : public SystemInterface
{
  public:
    MOCK_METHOD(std::optional<std::string>, readProperty,
                (const std::string& service, const std::string& objectPath,
                 const std::string& interface, const std::string& property),
                (override));
    MOCK_METHOD(UnitResult, runUnit, (const std::string& unit, bool start),
                (override));
    MOCK_METHOD(std::chrono::steady_clock::time_point, now, (),
                (const, override));
    MOCK_METHOD(void, processOrWait,
                (std::optional<std::chrono::microseconds> timeout), (override));
};

class HostGpioMonitorTest : public ::testing::Test
{
  protected:
    HostGpioMonitorTest() :
        currentTime_(std::chrono::steady_clock::time_point{})
    {
        config_.hostLabel = "1";
        config_.service = "xyz.openbmc_project.State.Chassis1";
        config_.objectPath = "/xyz/openbmc_project/state/chassis1";
        config_.interface = "xyz.openbmc_project.State.Chassis";
        config_.property = "CurrentPowerState";
        config_.hostInResetValue = kPowerOff;
        config_.startupService = config_.service;
        config_.startupObjectPath = config_.objectPath;
        config_.startupInterface = config_.interface;
        config_.startupProperty = config_.property;
        config_.startupHostRunningValue = kPowerOn;

        EXPECT_CALL(system_, now()).Times(AnyNumber()).WillRepeatedly([this]() {
            return currentTime_;
        });
    }

    void allowTimedWaits()
    {
        EXPECT_CALL(system_, processOrWait(Ne(std::nullopt)))
            .Times(AnyNumber())
            .WillRepeatedly(
                [this](std::optional<std::chrono::microseconds> dt) {
                    waitLog_.push_back(*dt);
                    currentTime_ += *dt;
                });
    }

    MonitorConfig makeSplitConfig() const
    {
        MonitorConfig cfg = config_;
        cfg.service = "xyz.openbmc_project.State.Host1";
        cfg.objectPath = "/xyz/openbmc_project/state/host1";
        cfg.interface = "xyz.openbmc_project.State.Host";
        cfg.property = "CPUResetStatus";
        cfg.hostInResetValue = kCpuInReset;

        cfg.startupService = "xyz.openbmc_project.State.OperatingSystem1";
        cfg.startupObjectPath = "/xyz/openbmc_project/state/os1";
        cfg.startupInterface =
            "xyz.openbmc_project.State.OperatingSystem.Status";
        cfg.startupProperty = "OperatingSystemState";
        cfg.startupHostRunningValue = kOsStandby;
        return cfg;
    }

    MonitorConfig config_;
    StrictMock<MockSystemInterface> system_;
    std::chrono::steady_clock::time_point currentTime_;
    std::vector<std::chrono::microseconds> waitLog_;
};

TEST_F(HostGpioMonitorTest, StartupHostRunningStartsActiveTarget)
{
    InSequence seq;
    EXPECT_CALL(system_, readProperty(config_.service, config_.objectPath,
                                      config_.interface, config_.property))
        .WillOnce(Return(std::string(kPowerOn)));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, true))
        .WillOnce(Return(UnitResult::Done));

    HostGpioMonitor monitor(config_, system_);
    EXPECT_TRUE(monitor.runStartup());
}

TEST_F(HostGpioMonitorTest, StartupHostInResetStopsPrepAndActiveTargets)
{
    InSequence seq;
    EXPECT_CALL(system_, readProperty(config_.service, config_.objectPath,
                                      config_.interface, config_.property))
        .WillOnce(Return(std::string(kPowerOff)));
    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));

    HostGpioMonitor monitor(config_, system_);
    EXPECT_TRUE(monitor.runStartup());
}

TEST_F(HostGpioMonitorTest, StartupHostInResetTreatsPrepNotFoundAsSuccess)
{
    InSequence seq;
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOff)));
    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::NotFound));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));

    HostGpioMonitor monitor(config_, system_);
    EXPECT_TRUE(monitor.runStartup());
}

TEST_F(HostGpioMonitorTest,
       StartupHostInResetContinuesStoppingActiveWhenPrepFailsThenRetries)
{
    allowTimedWaits();
    InSequence seq;
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOff)));
    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Failed));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));

    // Attempt 2 retries stopTargets() directly via latched resetPending_.
    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));

    HostGpioMonitor monitor(config_, system_);
    EXPECT_TRUE(monitor.runStartup());
    EXPECT_EQ(waitLog_.size(), 1U);
    EXPECT_EQ(waitLog_[0], std::chrono::milliseconds(250));
}

TEST_F(HostGpioMonitorTest,
       StartupFailedStopFollowedByEarlyBootStillRetriesStopBeforeReady)
{
    const MonitorConfig splitCfg = makeSplitConfig();
    HostGpioMonitor monitor(splitCfg, system_);

    InSequence seq;
    EXPECT_CALL(system_, readProperty(splitCfg.service, _, _, _))
        .WillOnce(Return(std::string(kCpuInReset)));
    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Failed));

    // Host exits reset 10 ms into the 250 ms unit-failure backoff; the monitor
    // must still observe the full backoff and complete teardown before READY=1.
    EXPECT_CALL(system_, processOrWait(std::optional<std::chrono::microseconds>(
                             std::chrono::milliseconds(250))))
        .WillOnce([&](std::optional<std::chrono::microseconds>) {
            currentTime_ += std::chrono::milliseconds(10);
            monitor.onPropertyChanged(kCpuNotInReset);
        });
    EXPECT_CALL(system_, processOrWait(std::optional<std::chrono::microseconds>(
                             std::chrono::milliseconds(240))))
        .WillOnce([&](std::optional<std::chrono::microseconds>) {
            currentTime_ += std::chrono::milliseconds(240);
        });

    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));

    EXPECT_TRUE(monitor.runStartup());
    EXPECT_EQ(currentTime_.time_since_epoch(), std::chrono::milliseconds(250));
}

TEST_F(HostGpioMonitorTest, StartupUnexpectedNonEmptyStateIsNoOp)
{
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(
            "xyz.openbmc_project.State.OperatingSystem.Status.OSStatus."
            "BootComplete")));

    HostGpioMonitor monitor(config_, system_);
    EXPECT_TRUE(monitor.runStartup());
}

TEST_F(HostGpioMonitorTest,
       StartupSplitPropertyStartsActiveWhenRunningAndNotInReset)
{
    const MonitorConfig splitCfg = makeSplitConfig();

    InSequence seq;
    EXPECT_CALL(system_, readProperty(splitCfg.service, splitCfg.objectPath,
                                      splitCfg.interface, splitCfg.property))
        .WillOnce(Return(std::string(kCpuNotInReset)));
    EXPECT_CALL(
        system_,
        readProperty(splitCfg.startupService, splitCfg.startupObjectPath,
                     splitCfg.startupInterface, splitCfg.startupProperty))
        .WillOnce(Return(std::string(kOsStandby)));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, true))
        .WillOnce(Return(UnitResult::Done));

    HostGpioMonitor monitor(splitCfg, system_);
    EXPECT_TRUE(monitor.runStartup());
}

TEST_F(HostGpioMonitorTest,
       StartupSplitPropertyResetInResetStopsWithoutReadingStartupProperty)
{
    const MonitorConfig splitCfg = makeSplitConfig();

    InSequence seq;
    EXPECT_CALL(system_, readProperty(splitCfg.service, _, _, _))
        .WillOnce(Return(std::string(kCpuInReset)));
    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));

    HostGpioMonitor monitor(splitCfg, system_);
    EXPECT_TRUE(monitor.runStartup());
}

TEST_F(HostGpioMonitorTest,
       StartupSplitPropertyEarlyBootNotRunningAndNotInResetIsNoOp)
{
    const MonitorConfig splitCfg = makeSplitConfig();

    InSequence seq;
    EXPECT_CALL(system_, readProperty(splitCfg.service, _, _, _))
        .WillOnce(Return(std::string(kCpuNotInReset)));
    EXPECT_CALL(system_, readProperty(splitCfg.startupService, _, _, _))
        .WillOnce(Return(std::string(kOsInactive)));

    HostGpioMonitor monitor(splitCfg, system_);
    EXPECT_TRUE(monitor.runStartup());
}

TEST_F(HostGpioMonitorTest,
       StartupSplitPropertyStartupInactiveWhileResetUnavailableNoActiveStart)
{
    allowTimedWaits();
    MonitorConfig splitCfg = makeSplitConfig();
    splitCfg.startupTimeout = std::chrono::seconds(1);
    splitCfg.startupRetryInitial = std::chrono::milliseconds(500);
    splitCfg.startupRetryMax = std::chrono::milliseconds(500);

    EXPECT_CALL(system_, readProperty(splitCfg.service, _, _, _))
        .WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(system_, readProperty(splitCfg.startupService, _, _, _))
        .WillRepeatedly(Return(std::string(kOsInactive)));

    HostGpioMonitor monitor(splitCfg, system_);
    EXPECT_FALSE(monitor.runStartup());
}

TEST_F(HostGpioMonitorTest,
       StartupSplitPropertyStartupStandbyWhileResetUnavailableStartsActive)
{
    allowTimedWaits();
    MonitorConfig splitCfg = makeSplitConfig();
    splitCfg.startupTimeout = std::chrono::seconds(1);
    splitCfg.startupRetryInitial = std::chrono::milliseconds(500);
    splitCfg.startupRetryMax = std::chrono::milliseconds(500);

    EXPECT_CALL(system_, readProperty(splitCfg.service, _, _, _))
        .WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(system_, readProperty(splitCfg.startupService, _, _, _))
        .WillRepeatedly(Return(std::string(kOsStandby)));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, true))
        .WillOnce(Return(UnitResult::Done));

    HostGpioMonitor monitor(splitCfg, system_);
    EXPECT_FALSE(monitor.runStartup());
}

TEST_F(HostGpioMonitorTest,
       StartupSplitPropertySingleFieldDifferenceTriggersTwoReads)
{
    const auto verifyTwoReads = [this](MonitorConfig cfg) {
        InSequence seq;
        EXPECT_CALL(system_, readProperty(cfg.service, cfg.objectPath,
                                          cfg.interface, cfg.property))
            .WillOnce(Return(std::string(kPowerOn)));
        EXPECT_CALL(system_,
                    readProperty(cfg.startupService, cfg.startupObjectPath,
                                 cfg.startupInterface, cfg.startupProperty))
            .WillOnce(Return(std::string(kPowerOn)));
        EXPECT_CALL(system_, runUnit(kActiveTarget1, true))
            .WillOnce(Return(UnitResult::Done));

        HostGpioMonitor monitor(cfg, system_);
        EXPECT_TRUE(monitor.runStartup());
    };

    MonitorConfig diffService = config_;
    diffService.startupService = "xyz.openbmc_project.State.Other1";
    verifyTwoReads(diffService);

    MonitorConfig diffPath = config_;
    diffPath.startupObjectPath = "/xyz/openbmc_project/state/other1";
    verifyTwoReads(diffPath);

    MonitorConfig diffIface = config_;
    diffIface.startupInterface = "xyz.openbmc_project.State.Other";
    verifyTwoReads(diffIface);

    MonitorConfig diffProp = config_;
    diffProp.startupProperty = "OtherState";
    verifyTwoReads(diffProp);
}

TEST_F(HostGpioMonitorTest,
       StartupRetriesTransientPropertyErrorsWithCappedBackoff)
{
    allowTimedWaits();
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::nullopt))
        .WillOnce(Return(std::nullopt))
        .WillOnce(Return(std::nullopt))
        .WillOnce(Return(std::nullopt))
        .WillOnce(Return(std::nullopt))
        .WillOnce(Return(std::string(kPowerOn)));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, true))
        .WillOnce(Return(UnitResult::Done));

    HostGpioMonitor monitor(config_, system_);
    EXPECT_TRUE(monitor.runStartup());

    const std::vector<std::chrono::microseconds> expectedWaits = {
        std::chrono::milliseconds(250),  std::chrono::milliseconds(500),
        std::chrono::milliseconds(1000), std::chrono::milliseconds(2000),
        std::chrono::milliseconds(2000),
    };
    EXPECT_EQ(waitLog_, expectedWaits);
}

TEST_F(HostGpioMonitorTest, StartupRetriesEmptyUninitializedPropertyValues)
{
    allowTimedWaits();
    const MonitorConfig splitCfg = makeSplitConfig();

    InSequence seq;
    // Attempt 1: reset property empty, startup property standby -> retry.
    EXPECT_CALL(system_, readProperty(splitCfg.service, _, _, _))
        .WillOnce(Return(std::string("")));
    EXPECT_CALL(system_, readProperty(splitCfg.startupService, _, _, _))
        .WillOnce(Return(std::string(kOsStandby)));
    // Attempt 2: reset property ready, startup property empty -> retry.
    EXPECT_CALL(system_, readProperty(splitCfg.service, _, _, _))
        .WillOnce(Return(std::string(kCpuNotInReset)));
    EXPECT_CALL(system_, readProperty(splitCfg.startupService, _, _, _))
        .WillOnce(Return(std::string("")));
    // Attempt 3: both properties ready -> start active target.
    EXPECT_CALL(system_, readProperty(splitCfg.service, _, _, _))
        .WillOnce(Return(std::string(kCpuNotInReset)));
    EXPECT_CALL(system_, readProperty(splitCfg.startupService, _, _, _))
        .WillOnce(Return(std::string(kOsStandby)));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, true))
        .WillOnce(Return(UnitResult::Done));

    HostGpioMonitor monitor(splitCfg, system_);
    EXPECT_TRUE(monitor.runStartup());
    EXPECT_EQ(waitLog_.size(), 2U);
}

TEST_F(HostGpioMonitorTest, StartupRetriesTransientStartUnitFailureAndSucceeds)
{
    allowTimedWaits();
    InSequence seq;
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOn)));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, true))
        .WillOnce(Return(UnitResult::Failed));
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOn)));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, true))
        .WillOnce(Return(UnitResult::Done));

    HostGpioMonitor monitor(config_, system_);
    EXPECT_TRUE(monitor.runStartup());
    EXPECT_EQ(waitLog_.size(), 1U);
    EXPECT_EQ(waitLog_[0], std::chrono::milliseconds(250));
}

TEST_F(HostGpioMonitorTest,
       StartupTimeoutOnReadFailureClampsFinalWaitAndHandlesFailedFallbackStart)
{
    allowTimedWaits();
    config_.startupTimeout = std::chrono::seconds(1);
    config_.startupRetryInitial = std::chrono::milliseconds(300);
    config_.startupRetryMax = std::chrono::milliseconds(600);

    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, true))
        .WillOnce(Return(UnitResult::Failed));

    HostGpioMonitor monitor(config_, system_);
    EXPECT_FALSE(monitor.runStartup());
    EXPECT_EQ(currentTime_.time_since_epoch(), std::chrono::seconds(1));

    const std::vector<std::chrono::microseconds> expectedWaits = {
        std::chrono::milliseconds(300),
        std::chrono::milliseconds(600),
        std::chrono::milliseconds(100),
    };
    EXPECT_EQ(waitLog_, expectedWaits);
}

TEST_F(HostGpioMonitorTest,
       StartupTimeoutOnStartUnitFailureReturnsFalseWithoutExtraStart)
{
    allowTimedWaits();
    config_.startupTimeout = std::chrono::seconds(1);
    config_.startupRetryInitial = std::chrono::milliseconds(500);
    config_.startupRetryMax = std::chrono::milliseconds(500);

    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillRepeatedly(Return(std::string(kPowerOn)));
    // t=0ms (fail, wait 500ms), t=500ms (fail, wait 500ms), t=1000ms (fail,
    // deadline reached -> return false without an extra StartUnit call).
    EXPECT_CALL(system_, runUnit(kActiveTarget1, true))
        .Times(3)
        .WillRepeatedly(Return(UnitResult::Failed));

    HostGpioMonitor monitor(config_, system_);
    EXPECT_FALSE(monitor.runStartup());
}

TEST_F(HostGpioMonitorTest,
       StartupTimeoutOnStopTargetsWhenKnownInResetDoesNotStartActive)
{
    allowTimedWaits();
    config_.startupTimeout = std::chrono::seconds(1);
    config_.startupRetryInitial = std::chrono::milliseconds(500);
    config_.startupRetryMax = std::chrono::milliseconds(500);

    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOff)));
    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .Times(3)
        .WillRepeatedly(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .Times(3)
        .WillRepeatedly(Return(UnitResult::Failed));

    HostGpioMonitor monitor(config_, system_);
    EXPECT_FALSE(monitor.runStartup());
}

TEST_F(HostGpioMonitorTest,
       StartupWarmResetPulseDuringStartUnitIsLatchedForMainLoop)
{
    HostGpioMonitor monitor(config_, system_);

    InSequence seq;
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOn)));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, true))
        .WillOnce([&](const std::string&, bool) {
            // Brief reset pulse arrives while StartUnit is waiting for
            // JobRemoved.
            monitor.onPropertyChanged(kPowerOff);
            monitor.onPropertyChanged(kPowerOn);
            return UnitResult::Done;
        });

    EXPECT_TRUE(monitor.runStartup());

    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    monitor.step();
}

TEST_F(HostGpioMonitorTest,
       StartupWarmResetPulseDuringReadRetryStopsTargetsBeforeReady)
{
    HostGpioMonitor monitor(config_, system_);

    InSequence seq;
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::nullopt));
    EXPECT_CALL(system_, processOrWait(Ne(std::nullopt)))
        .WillOnce([&](std::optional<std::chrono::microseconds>) {
            // Warm reset pulse arrives 10 ms into the 250 ms startup wait.
            currentTime_ += std::chrono::milliseconds(10);
            monitor.onPropertyChanged(kPowerOff);
            monitor.onPropertyChanged(kPowerOn);
        });
    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));

    EXPECT_TRUE(monitor.runStartup());
    EXPECT_EQ(currentTime_.time_since_epoch(), std::chrono::milliseconds(10));
}

TEST_F(HostGpioMonitorTest, StartupServiceOwnerChangeWakesReadRetryBackoffEarly)
{
    HostGpioMonitor monitor(config_, system_);

    InSequence seq;
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::nullopt));
    EXPECT_CALL(system_, processOrWait(Ne(std::nullopt)))
        .WillOnce([&](std::optional<std::chrono::microseconds>) {
            currentTime_ += std::chrono::milliseconds(15);
            monitor.onServiceOwnerChanged();
        });
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOn)));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, true))
        .WillOnce(Return(UnitResult::Done));

    EXPECT_TRUE(monitor.runStartup());
    EXPECT_EQ(currentTime_.time_since_epoch(), std::chrono::milliseconds(15));

    // No redundant property read should run after startup; monitor is idle.
    EXPECT_CALL(system_, processOrWait(std::optional<std::chrono::microseconds>(
                             std::nullopt)))
        .Times(1);
    monitor.step();
}

TEST_F(HostGpioMonitorTest,
       StartupServiceOwnerChangeDuringStartUnitTriggersPostStartupRead)
{
    HostGpioMonitor monitor(config_, system_);

    InSequence seq;
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOn)));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, true))
        .WillOnce([&](const std::string&, bool) {
            monitor.onServiceOwnerChanged();
            return UnitResult::Done;
        });

    EXPECT_TRUE(monitor.runStartup());

    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOff)));
    monitor.step();

    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    monitor.step();
}

TEST_F(HostGpioMonitorTest,
       RuntimeWarmResetPulseFollowedByRunningStillStopsTargets)
{
    HostGpioMonitor monitor(config_, system_);
    monitor.onPropertyChanged(kPowerOff);
    monitor.onPropertyChanged(kPowerOn);

    InSequence seq;
    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));

    monitor.step();
}

TEST_F(HostGpioMonitorTest, RuntimeSecondResetDuringStopTargetsTriggersAnother)
{
    HostGpioMonitor monitor(config_, system_);
    monitor.onPropertyChanged(kPowerOff);

    InSequence seq;
    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce([&](const std::string&, bool) {
            monitor.onPropertyChanged(kPowerOff);
            return UnitResult::Done;
        });
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    monitor.step();

    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    monitor.step();

    EXPECT_CALL(system_, processOrWait(std::optional<std::chrono::microseconds>(
                             std::nullopt)))
        .Times(1);
    monitor.step();
}

TEST_F(HostGpioMonitorTest,
       RuntimeStopFailureRetriesWithCappedBackoffAndResetsOnSuccess)
{
    allowTimedWaits();
    config_.stopRetryMin = std::chrono::milliseconds(100);
    config_.stopRetryMax = std::chrono::milliseconds(300);

    HostGpioMonitor monitor(config_, system_);
    monitor.onPropertyChanged(kPowerOff);

    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .Times(5)
        .WillRepeatedly(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Failed))
        .WillOnce(Return(UnitResult::Failed))
        .WillOnce(Return(UnitResult::Failed))
        .WillOnce(Return(UnitResult::Done))
        .WillOnce(Return(UnitResult::Failed));

    monitor.step(); // fails -> waits 100ms
    monitor.step(); // fails -> waits 200ms
    monitor.step(); // fails -> waits 300ms (capped)
    monitor.step(); // succeeds -> resets backoff to 100ms

    monitor.onPropertyChanged(kPowerOff);
    monitor.step(); // fails -> waits 100ms again

    const std::vector<std::chrono::microseconds> expectedWaits = {
        std::chrono::milliseconds(100),
        std::chrono::milliseconds(200),
        std::chrono::milliseconds(300),
        std::chrono::milliseconds(100),
    };
    EXPECT_EQ(waitLog_, expectedWaits);
}

TEST_F(HostGpioMonitorTest, RuntimeStopTreatsPrepNotFoundAsSuccess)
{
    HostGpioMonitor monitor(config_, system_);
    monitor.onPropertyChanged(kPowerOff);

    InSequence seq;
    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::NotFound));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    monitor.step();

    EXPECT_CALL(system_, processOrWait(std::optional<std::chrono::microseconds>(
                             std::nullopt)))
        .Times(1);
    monitor.step();
}

TEST_F(HostGpioMonitorTest, RuntimeStopRetriesWhenActiveTargetReturnsNotFound)
{
    allowTimedWaits();
    HostGpioMonitor monitor(config_, system_);
    monitor.onPropertyChanged(kPowerOff);

    InSequence seq;
    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::NotFound));
    monitor.step();
    EXPECT_EQ(waitLog_.size(), 1U);

    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    monitor.step();
}

TEST_F(HostGpioMonitorTest,
       RuntimeStopContinuesStoppingActiveWhenPrepFailsThenRetries)
{
    allowTimedWaits();
    HostGpioMonitor monitor(config_, system_);
    monitor.onPropertyChanged(kPowerOff);

    InSequence seq;
    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Failed));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    monitor.step();
    EXPECT_EQ(waitLog_.size(), 1U);

    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    monitor.step();
}

TEST_F(HostGpioMonitorTest, RuntimeWaitWithEventsHandlesMultiplePartialWakeups)
{
    config_.stopRetryMin = std::chrono::milliseconds(100);
    HostGpioMonitor monitor(config_, system_);
    monitor.onPropertyChanged(kPowerOff);

    InSequence seq;
    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Failed));
    EXPECT_CALL(system_, processOrWait(std::optional<std::chrono::microseconds>(
                             std::chrono::milliseconds(100))))
        .WillOnce([&](std::optional<std::chrono::microseconds>) {
            currentTime_ += std::chrono::milliseconds(30);
        });
    EXPECT_CALL(system_, processOrWait(std::optional<std::chrono::microseconds>(
                             std::chrono::milliseconds(70))))
        .WillOnce([&](std::optional<std::chrono::microseconds>) {
            currentTime_ += std::chrono::milliseconds(40);
        });
    EXPECT_CALL(system_, processOrWait(std::optional<std::chrono::microseconds>(
                             std::chrono::milliseconds(30))))
        .WillOnce([&](std::optional<std::chrono::microseconds>) {
            currentTime_ += std::chrono::milliseconds(30);
        });

    monitor.step();
    EXPECT_EQ(currentTime_.time_since_epoch(), std::chrono::milliseconds(100));
}

TEST_F(HostGpioMonitorTest,
       RuntimePropertyInvalidatedReadsPropertyAndStopsIfInReset)
{
    HostGpioMonitor monitor(config_, system_);
    monitor.onPropertyInvalidated();

    InSequence seq;
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOff)));
    monitor.step();

    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    monitor.step();
}

TEST_F(HostGpioMonitorTest, RuntimePropertyInvalidatedLeavesTargetsAloneIfOn)
{
    HostGpioMonitor monitor(config_, system_);
    monitor.onPropertyInvalidated();

    InSequence seq;
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOn)));
    monitor.step();

    EXPECT_CALL(system_, processOrWait(std::optional<std::chrono::microseconds>(
                             std::nullopt)))
        .Times(1);
    monitor.step();
}

TEST_F(HostGpioMonitorTest,
       RuntimeServiceRestartRetriesTransientErrorsAndEmptyValuesWithCap)
{
    allowTimedWaits();
    config_.runtimeRetryInitial = std::chrono::milliseconds(100);
    config_.runtimeRetryMax = std::chrono::milliseconds(250);

    HostGpioMonitor monitor(config_, system_);
    monitor.onServiceOwnerChanged();

    InSequence seq;
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::nullopt));
    monitor.step();
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string("")));
    monitor.step();
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::nullopt));
    monitor.step();
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOff)));
    monitor.step();

    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    monitor.step();

    const std::vector<std::chrono::microseconds> expectedWaits = {
        std::chrono::milliseconds(100),
        std::chrono::milliseconds(200),
        std::chrono::milliseconds(250),
    };
    EXPECT_EQ(waitLog_, expectedWaits);
}

TEST_F(HostGpioMonitorTest,
       RuntimeServiceRestartExhaustsMaxRetriesWithoutCrashing)
{
    allowTimedWaits();
    config_.maxRuntimeRetries = 2;

    HostGpioMonitor monitor(config_, system_);
    monitor.onServiceOwnerChanged();

    // Initial attempt plus maxRuntimeRetries (2) = 3 reads total.
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .Times(3)
        .WillRepeatedly(Return(std::nullopt));

    monitor.step();
    monitor.step();
    monitor.step();
    EXPECT_EQ(waitLog_.size(), 2U);

    // After exhausting retries, monitor returns to idle.
    EXPECT_CALL(system_, processOrWait(std::optional<std::chrono::microseconds>(
                             std::nullopt)))
        .Times(1);
    monitor.step();
}

TEST_F(HostGpioMonitorTest,
       RuntimePropertyChangedInResetWakesReadRetryWaitAndTakesPriority)
{
    config_.runtimeRetryInitial = std::chrono::milliseconds(500);
    HostGpioMonitor monitor(config_, system_);
    monitor.onServiceOwnerChanged();

    InSequence seq;
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::nullopt));
    EXPECT_CALL(system_, processOrWait(Ne(std::nullopt)))
        .WillOnce([&](std::optional<std::chrono::microseconds>) {
            // Reset signal arrives 5 ms into the 500 ms backoff wait.
            currentTime_ += std::chrono::milliseconds(5);
            monitor.onPropertyChanged(kPowerOff);
        });

    monitor.step();
    EXPECT_EQ(currentTime_.time_since_epoch(), std::chrono::milliseconds(5));

    // Next step stops targets immediately without waiting or retrying the read.
    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    monitor.step();
}

TEST_F(HostGpioMonitorTest,
       RuntimePropertyChangedRunningCancelsPendingReadRetries)
{
    config_.runtimeRetryInitial = std::chrono::milliseconds(500);
    HostGpioMonitor monitor(config_, system_);
    monitor.onServiceOwnerChanged();

    InSequence seq;
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::nullopt));
    EXPECT_CALL(system_, processOrWait(Ne(std::nullopt)))
        .WillOnce([&](std::optional<std::chrono::microseconds>) {
            currentTime_ += std::chrono::milliseconds(5);
            monitor.onPropertyChanged(kPowerOn);
        });

    monitor.step();
    EXPECT_EQ(currentTime_.time_since_epoch(), std::chrono::milliseconds(5));

    EXPECT_CALL(system_, processOrWait(std::optional<std::chrono::microseconds>(
                             std::nullopt)))
        .Times(1);
    monitor.step();
}

TEST_F(HostGpioMonitorTest, RuntimeNewServiceOwnerWakesReadRetryBackoffEarly)
{
    config_.runtimeRetryInitial = std::chrono::milliseconds(500);
    HostGpioMonitor monitor(config_, system_);
    monitor.onServiceOwnerChanged();

    InSequence seq;
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::nullopt));
    EXPECT_CALL(system_, processOrWait(Ne(std::nullopt)))
        .WillOnce([&](std::optional<std::chrono::microseconds>) {
            currentTime_ += std::chrono::milliseconds(10);
            monitor.onServiceOwnerChanged();
        });

    monitor.step();
    EXPECT_EQ(currentTime_.time_since_epoch(), std::chrono::milliseconds(10));

    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOn)));
    monitor.step();
}

TEST_F(HostGpioMonitorTest,
       RuntimeEmptyPropertyChangedDoesNotCancelPendingReadRetries)
{
    HostGpioMonitor monitor(config_, system_);
    monitor.onServiceOwnerChanged();
    monitor.onPropertyChanged("");

    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOn)));
    monitor.step();
}

TEST_F(HostGpioMonitorTest, RuntimeNewServiceOwnerResetsRetryBudget)
{
    allowTimedWaits();
    config_.maxRuntimeRetries = 1;

    HostGpioMonitor monitor(config_, system_);
    monitor.onServiceOwnerChanged();

    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .Times(2)
        .WillRepeatedly(Return(std::nullopt));
    monitor.step();
    monitor.step();

    // A fresh service restart gets a full retry budget again.
    monitor.onServiceOwnerChanged();
    InSequence seq;
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::nullopt));
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOff)));
    monitor.step();
    monitor.step();

    EXPECT_CALL(system_, runUnit(kPrepTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget1, false))
        .WillOnce(Return(UnitResult::Done));
    monitor.step();
}

TEST_F(HostGpioMonitorTest, RuntimeIdleStepWaitsIndefinitelyForBusEvent)
{
    EXPECT_CALL(system_, processOrWait(std::optional<std::chrono::microseconds>(
                             std::nullopt)))
        .Times(1);

    HostGpioMonitor monitor(config_, system_);
    monitor.step();
}

TEST_F(HostGpioMonitorTest, HostLabelZeroUsesZeroTargetSuffix)
{
    config_.hostLabel = "0";
    InSequence seq;
    EXPECT_CALL(system_, readProperty(_, _, _, _))
        .WillOnce(Return(std::string(kPowerOff)));
    EXPECT_CALL(system_, runUnit(kPrepTarget0, false))
        .WillOnce(Return(UnitResult::Done));
    EXPECT_CALL(system_, runUnit(kActiveTarget0, false))
        .WillOnce(Return(UnitResult::Done));

    HostGpioMonitor monitor(config_, system_);
    EXPECT_TRUE(monitor.runStartup());
}

} // namespace
} // namespace bare_metal
