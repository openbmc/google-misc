#include "host_gpio_monitor.hpp"

#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/system/error_code.hpp>

#include <chrono>
#include <string>
#include <utility>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

namespace bare_metal
{
namespace
{

using ::testing::_;
using ::testing::AtLeast;
using ::testing::InSequence;
using ::testing::StrictMock;

class MockSystem : public SystemInterface
{
  public:
    MOCK_METHOD(void, readHostProperty, (PropertyCallback callback),
                (override));
    MOCK_METHOD(void, startUnit,
                (const std::string& unitName, UnitCallback callback),
                (override));
    MOCK_METHOD(void, stopUnit,
                (const std::string& unitName, UnitCallback callback),
                (override));
    MOCK_METHOD(void, notifyReady, (), (override));
    MOCK_METHOD(void, requestExit, (int exitCode), (override));
};

class HostGpioMonitorTest : public ::testing::Test
{
  protected:
    MonitorConfig makeConfig()
    {
        MonitorConfig config;
        config.hostLabel = "1";
        config.serviceName = "xyz.openbmc_project.State.Chassis1";
        config.objectPath = "/xyz/openbmc_project/state/chassis1";
        config.interfaceName = "xyz.openbmc_project.State.Chassis";
        config.propertyName = "CurrentPowerState";
        config.hostInResetValue =
            "xyz.openbmc_project.State.Chassis.PowerState.Off";
        config.hostRunningValue =
            "xyz.openbmc_project.State.Chassis.PowerState.On";
        config.debounceDelay = std::chrono::milliseconds(5);
        config.startupRetryDelay = std::chrono::milliseconds(5);
        config.maxStartupRetryDelay = std::chrono::milliseconds(10);
        config.startupTimeout = std::chrono::milliseconds(200);
        config.runtimeRetryDelay = std::chrono::milliseconds(5);
        config.maxRuntimeRetries = 3;
        return config;
    }

    static boost::system::error_code dbusError()
    {
        return boost::asio::error::host_not_found;
    }

    boost::asio::io_context io_;
    StrictMock<MockSystem> system_;
};

TEST_F(HostGpioMonitorTest, StartupHostRunningActivatesTargetBeforeReady)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();
    EXPECT_TRUE(monitor.isStartupComplete());
}

TEST_F(HostGpioMonitorTest, StartupHostInResetStopsTargetsBeforeReady)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostInResetValue);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-prep@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();
    EXPECT_TRUE(monitor.isStartupComplete());
}

TEST_F(HostGpioMonitorTest, StartupPrepStopFailureStillStopsActive)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostInResetValue);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-prep@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(false);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();
    EXPECT_TRUE(monitor.isStartupComplete());
}

TEST_F(HostGpioMonitorTest, StartupUnexpectedStateStillNotifiesReady)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([](SystemInterface::PropertyCallback cb) {
            cb({}, "Unknown");
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();
    EXPECT_TRUE(monitor.isStartupComplete());
}

TEST_F(HostGpioMonitorTest, StartupRetriesTransientErrorsThenSucceeds)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([](SystemInterface::PropertyCallback cb) {
            cb(dbusError(), "");
        })
        .WillOnce([](SystemInterface::PropertyCallback cb) {
            cb(dbusError(), "");
        })
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostInResetValue);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-prep@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();
    EXPECT_TRUE(monitor.isStartupComplete());
}

TEST_F(HostGpioMonitorTest, StartupTimeoutActivatesTargetAndExits)
{
    MonitorConfig config = makeConfig();
    config.startupRetryDelay = std::chrono::milliseconds(5);
    config.startupTimeout = std::chrono::milliseconds(200);
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .Times(AtLeast(2))
        .WillRepeatedly([](SystemInterface::PropertyCallback cb) {
            cb(dbusError(), "");
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, requestExit(1));

    monitor.start();
    io_.run();
    EXPECT_FALSE(monitor.isStartupComplete());
}

TEST_F(HostGpioMonitorTest, StartupRetriesTransientUnitFailureThenSucceeds)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(false);
        });
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();
    EXPECT_TRUE(monitor.isStartupComplete());
}

TEST_F(HostGpioMonitorTest, StartupUnitFailurePastDeadlineExitsWithoutReady)
{
    MonitorConfig config = makeConfig();
    config.startupRetryDelay = std::chrono::milliseconds(5);
    config.startupTimeout = std::chrono::milliseconds(200);
    HostGpioMonitor monitor(io_, config, system_);

    EXPECT_CALL(system_, readHostProperty(_))
        .Times(AtLeast(2))
        .WillRepeatedly([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .Times(AtLeast(2))
        .WillRepeatedly([](const std::string&,
                           SystemInterface::UnitCallback cb) { cb(false); });
    EXPECT_CALL(system_, requestExit(1));

    monitor.start();
    io_.run();
    EXPECT_FALSE(monitor.isStartupComplete());
}

TEST_F(HostGpioMonitorTest, StartupEmptyStateRetriesThenSucceeds)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([](SystemInterface::PropertyCallback cb) { cb({}, ""); })
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();
    EXPECT_TRUE(monitor.isStartupComplete());
}

TEST_F(HostGpioMonitorTest, StartupEmptyStateTimeoutActivatesTargetAndExits)
{
    MonitorConfig config = makeConfig();
    config.startupRetryDelay = std::chrono::milliseconds(5);
    config.startupTimeout = std::chrono::milliseconds(200);
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .Times(AtLeast(2))
        .WillRepeatedly([](SystemInterface::PropertyCallback cb) {
            cb({}, "");
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, requestExit(1));

    monitor.start();
    io_.run();
    EXPECT_FALSE(monitor.isStartupComplete());
}

TEST_F(HostGpioMonitorTest, RuntimeUnrelatedPropertyChangeIsIgnored)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();

    io_.restart();
    monitor.onPropertyChanged("LastStateChangeTime");
    io_.run();
}

TEST_F(HostGpioMonitorTest, RuntimeResetStopsPrepAndActiveTargets)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();

    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostInResetValue);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-prep@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });

    io_.restart();
    monitor.onPropertyChanged(config.propertyName);
    io_.run();
}

TEST_F(HostGpioMonitorTest, RuntimeBriefGlitchDoesNotStopTargets)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();

    // Multiple events coalesce into one read; settled value is still Running.
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });

    io_.restart();
    monitor.onPropertyChanged(config.propertyName);
    monitor.onPropertyChanged(config.propertyName);
    io_.run();
}

TEST_F(HostGpioMonitorTest, PropertyChangeDuringStartupRunsAfterStartup)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    SystemInterface::UnitCallback pendingStartCb;
    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([&](const std::string&, SystemInterface::UnitCallback cb) {
            pendingStartCb = std::move(cb);
        });
    EXPECT_CALL(system_, notifyReady());
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostInResetValue);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-prep@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });

    monitor.start();
    // Signal arrives before StartUnit finishes.
    monitor.onPropertyChanged(config.propertyName);
    ASSERT_TRUE(pendingStartCb);
    pendingStartCb(true);
    io_.run();
}

TEST_F(HostGpioMonitorTest, ServiceRestartReChecksAndStopsOnReset)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();

    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostInResetValue);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-prep@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });

    io_.restart();
    monitor.onServiceOwnerChanged("");
    monitor.onServiceOwnerChanged(":1.42");
    io_.run();
}

TEST_F(HostGpioMonitorTest, ServiceRestartRetriesTransientErrorThenStopsOnReset)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();

    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([](SystemInterface::PropertyCallback cb) {
            cb(dbusError(), "");
        })
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostInResetValue);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-prep@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });

    io_.restart();
    monitor.onServiceOwnerChanged(":1.43");
    io_.run();
}

TEST_F(HostGpioMonitorTest, ServiceRestartWhileRunningLeavesStateUnchanged)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostInResetValue);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-prep@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();

    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });

    io_.restart();
    monitor.onServiceOwnerChanged(":1.99");
    io_.run();
}

TEST_F(HostGpioMonitorTest, NewPropertyChangeSupersedesInFlightRead)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();

    SystemInterface::PropertyCallback staleReadCb;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            staleReadCb = std::move(cb);
            // A fresh event arrives before the previous read completes.
            monitor.onPropertyChanged(config.propertyName);
        })
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            // Deliver stale reply first; it must be ignored.
            ASSERT_TRUE(staleReadCb);
            staleReadCb({}, config.hostInResetValue);
            // Fresh reply reports host running; targets must stay untouched.
            cb({}, config.hostRunningValue);
        });

    io_.restart();
    monitor.onPropertyChanged(config.propertyName);
    io_.run();
}

TEST_F(HostGpioMonitorTest, StartupTimeoutUnitFailureStillRequestsExit)
{
    MonitorConfig config = makeConfig();
    config.startupRetryDelay = std::chrono::milliseconds(5);
    config.startupTimeout = std::chrono::milliseconds(200);
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .Times(AtLeast(2))
        .WillRepeatedly([](SystemInterface::PropertyCallback cb) {
            cb(dbusError(), "");
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(false);
        });
    EXPECT_CALL(system_, requestExit(1));

    monitor.start();
    io_.run();
    EXPECT_FALSE(monitor.isStartupComplete());
}

TEST_F(HostGpioMonitorTest, ServiceOwnerChangedDuringStartupRunsAfterStartup)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    SystemInterface::UnitCallback pendingStartCb;
    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([&](const std::string&, SystemInterface::UnitCallback cb) {
            pendingStartCb = std::move(cb);
        });
    EXPECT_CALL(system_, notifyReady());
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostInResetValue);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-prep@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });

    monitor.start();
    monitor.onServiceOwnerChanged(":1.50");
    ASSERT_TRUE(pendingStartCb);
    pendingStartCb(true);
    io_.run();
}

TEST_F(HostGpioMonitorTest, RuntimeEmptyStateRetriesThenStopsOnReset)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();

    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([](SystemInterface::PropertyCallback cb) { cb({}, ""); })
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostInResetValue);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-prep@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });

    io_.restart();
    monitor.onServiceOwnerChanged(":1.51");
    io_.run();
}

TEST_F(HostGpioMonitorTest, RuntimeRetriesExhaustedStopsWithoutDeactivating)
{
    MonitorConfig config = makeConfig();
    config.maxRuntimeRetries = 2;
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();

    // Initial attempt plus maxRuntimeRetries (2) = 3 total reads, no stopUnit.
    EXPECT_CALL(system_, readHostProperty(_))
        .Times(3)
        .WillRepeatedly([](SystemInterface::PropertyCallback cb) {
            cb(dbusError(), "");
        });

    io_.restart();
    monitor.onServiceOwnerChanged(":1.52");
    io_.run();
}

TEST_F(HostGpioMonitorTest, NewPropertyChangeCancelsPendingRuntimeRetry)
{
    MonitorConfig config = makeConfig();
    config.runtimeRetryDelay = std::chrono::milliseconds(50);
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();

    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb(dbusError(), "");
            // Queue a fresh property change while the 50 ms retry is armed.
            monitor.onPropertyChanged(config.propertyName);
        })
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });

    io_.restart();
    monitor.onServiceOwnerChanged(":1.53");
    io_.run();
}

TEST_F(HostGpioMonitorTest, DefaultHostLabelZeroUsesInstanceZeroTargets)
{
    MonitorConfig config = makeConfig();
    config.hostLabel = MonitorConfig{}.hostLabel;
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostInResetValue);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-prep@0.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-active@0.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();
    EXPECT_TRUE(monitor.isStartupComplete());
}

TEST_F(HostGpioMonitorTest, StartupInResetRetriesTransientActiveStopFailure)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostInResetValue);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-prep@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(false);
        });
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostInResetValue);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-prep@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();
    EXPECT_TRUE(monitor.isStartupComplete());
}

TEST_F(HostGpioMonitorTest, StartupRetryClearsStalePendingResetCheck)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            // Signal arrives during failed attempt 0; attempt 1's fresh read
            // supersedes it so no redundant post-startup read should run.
            monitor.onServiceOwnerChanged(":1.60");
            cb(dbusError(), "");
        })
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();
    EXPECT_TRUE(monitor.isStartupComplete());
}

TEST_F(HostGpioMonitorTest, RuntimePrepStopFailureStillStopsActive)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();

    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostInResetValue);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-prep@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(false);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(false);
        });

    io_.restart();
    monitor.onPropertyChanged(config.propertyName);
    io_.run();
}

TEST_F(HostGpioMonitorTest,
       NewPropertyChangeAbortsInFlightPrepStopBeforeActiveStop)
{
    MonitorConfig config = makeConfig();
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();

    SystemInterface::UnitCallback stalePrepStopCb;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostInResetValue);
        });
    EXPECT_CALL(system_, stopUnit("gbmc-bare-metal-prep@1.target", _))
        .WillOnce([&](const std::string&, SystemInterface::UnitCallback cb) {
            stalePrepStopCb = std::move(cb);
            // A newer event supersedes this generation before prep finishes.
            monitor.onPropertyChanged(config.propertyName);
        });
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            ASSERT_TRUE(stalePrepStopCb);
            // Stale prep completion must not invoke stopUnit(active).
            stalePrepStopCb(true);
            cb({}, config.hostRunningValue);
        });

    io_.restart();
    monitor.onPropertyChanged(config.propertyName);
    io_.run();
}

TEST_F(HostGpioMonitorTest, RuntimeEmptyStateExhaustedStopsWithoutDeactivating)
{
    MonitorConfig config = makeConfig();
    config.maxRuntimeRetries = 2;
    HostGpioMonitor monitor(io_, config, system_);

    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .WillOnce([&](SystemInterface::PropertyCallback cb) {
            cb({}, config.hostRunningValue);
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([](const std::string&, SystemInterface::UnitCallback cb) {
            cb(true);
        });
    EXPECT_CALL(system_, notifyReady());

    monitor.start();
    io_.run();

    EXPECT_CALL(system_, readHostProperty(_))
        .Times(3)
        .WillRepeatedly([](SystemInterface::PropertyCallback cb) {
            cb({}, "");
        });

    io_.restart();
    monitor.onServiceOwnerChanged(":1.61");
    io_.run();
}

TEST_F(HostGpioMonitorTest, SignalsIgnoredWhileShuttingDown)
{
    MonitorConfig config = makeConfig();
    config.startupRetryDelay = std::chrono::milliseconds(5);
    config.startupTimeout = std::chrono::milliseconds(200);
    HostGpioMonitor monitor(io_, config, system_);

    SystemInterface::UnitCallback pendingTimeoutStartCb;
    InSequence seq;
    EXPECT_CALL(system_, readHostProperty(_))
        .Times(AtLeast(2))
        .WillRepeatedly([](SystemInterface::PropertyCallback cb) {
            cb(dbusError(), "");
        });
    EXPECT_CALL(system_, startUnit("gbmc-bare-metal-active@1.target", _))
        .WillOnce([&](const std::string&, SystemInterface::UnitCallback cb) {
            pendingTimeoutStartCb = std::move(cb);
            monitor.onPropertyChanged(config.propertyName);
            monitor.onServiceOwnerChanged(":1.62");
            pendingTimeoutStartCb(true);
        });
    EXPECT_CALL(system_, requestExit(1));

    monitor.start();
    io_.run();
    EXPECT_FALSE(monitor.isStartupComplete());
}

} // namespace
} // namespace bare_metal
