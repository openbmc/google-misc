#include "host_gpio_monitor.hpp"

#include <phosphor-logging/lg2.hpp>

#include <chrono>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace bare_metal
{
namespace
{

constexpr std::string_view kActiveTargetTemplate =
    "gbmc-bare-metal-active@{}.target";

} // namespace

HostGpioMonitor::HostGpioMonitor(MonitorConfig config,
                                 SystemInterface& system) :
    config_(std::move(config)), system_(system),
    activeTarget_(std::format(kActiveTargetTemplate, config_.hostLabel)),
    stopRetryDelay_(config_.stopRetryMin)
{}

void HostGpioMonitor::onPropertyChanged(std::string_view state)
{
    lg2::info("Monitored property {PROP} changed to {STATE}", "PROP",
              config_.property, "STATE", state);
    resetPending_ |= (state == config_.hostInResetValue);
}

void HostGpioMonitor::onPropertyInvalidated()
{
    readPending_ = true;
}

bool HostGpioMonitor::runStartup()
{
    auto startupState =
        system_.readProperty(config_.startupService, config_.startupObjectPath,
                             config_.startupInterface, config_.startupProperty);
    if (!startupState)
    {
        return false;
    }

    lg2::info("Startup state ({PROP}) is {STATE}", "PROP",
              config_.startupProperty, "STATE", *startupState);
    if (*startupState != config_.startupHostRunningValue)
    {
        return true;
    }

    // The startup property can be different from the monitored reset property;
    // both must agree before activating the target.
    auto resetState = system_.readProperty(config_.service, config_.objectPath,
                                           config_.interface, config_.property);
    if (!resetState)
    {
        return false;
    }
    if (*resetState == config_.hostInResetValue)
    {
        lg2::info("Host is in reset ({PROP})", "PROP", config_.property);
        return true;
    }

    if (system_.runUnit(activeTarget_, true) != UnitResult::Done)
    {
        lg2::error("Failed to start {TARGET} during startup", "TARGET",
                   activeTarget_);
        return false;
    }

    return true;
}

void HostGpioMonitor::step()
{
    if (readPending_)
    {
        readPending_ = false;
        auto state = system_.readProperty(config_.service, config_.objectPath,
                                          config_.interface, config_.property);
        if (!state)
        {
            readPending_ = true;
            waitWithEvents(config_.stopRetryMin);
            return;
        }
        if (*state == config_.hostInResetValue)
        {
            resetPending_ = true;
        }
    }

    if (!resetPending_)
    {
        system_.processOrWait(std::nullopt);
        return;
    }

    lg2::info("Host reset, stopping {TARGET}", "TARGET", activeTarget_);
    // A reset seen from here on needs another stop.
    resetPending_ = false;
    if (system_.runUnit(activeTarget_, false) == UnitResult::Done)
    {
        stopRetryDelay_ = config_.stopRetryMin;
        return;
    }

    lg2::error("Failed to stop {TARGET}; retrying after backoff", "TARGET",
               activeTarget_);
    resetPending_ = true;
    waitWithEvents(stopRetryDelay_);
    stopRetryDelay_ = nextBackoff(stopRetryDelay_, config_.stopRetryMax);
}

void HostGpioMonitor::run()
{
    while (true)
    {
        step();
    }
}

std::chrono::milliseconds HostGpioMonitor::nextBackoff(
    std::chrono::milliseconds current, std::chrono::milliseconds maxDelay)
{
    if (current >= maxDelay || current > maxDelay / 2)
    {
        return maxDelay;
    }
    return current * 2;
}

void HostGpioMonitor::waitWithEvents(std::chrono::microseconds delay)
{
    const auto deadline = system_.now() + delay;
    while (true)
    {
        const auto now = system_.now();
        if (now >= deadline)
        {
            return;
        }
        const auto remaining =
            std::chrono::ceil<std::chrono::microseconds>(deadline - now);
        system_.processOrWait(remaining);
    }
}

} // namespace bare_metal
