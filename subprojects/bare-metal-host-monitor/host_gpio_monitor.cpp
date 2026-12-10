#include "host_gpio_monitor.hpp"

#include <phosphor-logging/lg2.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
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
    stopRetryDelay_(config_.stopRetryMin),
    readRetryDelay_(config_.runtimeRetryInitial)
{}

void HostGpioMonitor::onPropertyChanged(std::string_view state)
{
    lg2::info("Monitored property {PROP} changed to {STATE}", "PROP",
              config_.property, "STATE", state);
    if (state == config_.hostInResetValue)
    {
        resetPending_ = true;
    }
    // A fresh signal supersedes any pending property re-read.
    readPending_ = false;
    readRetryCount_ = 0;
    readRetryDelay_ = config_.runtimeRetryInitial;
    ++signalEpoch_;
}

void HostGpioMonitor::onPropertyInvalidated()
{
    readPending_ = true;
    readRetryCount_ = 0;
    readRetryDelay_ = config_.runtimeRetryInitial;
    ++signalEpoch_;
}

void HostGpioMonitor::onServiceOwnerChanged()
{
    lg2::info("Monitored D-Bus service restarted; scheduling host state check");
    readPending_ = true;
    readRetryCount_ = 0;
    readRetryDelay_ = config_.runtimeRetryInitial;
    ++signalEpoch_;
}

bool HostGpioMonitor::hasSeparateStartupProperty() const
{
    return config_.startupService != config_.service ||
           config_.startupObjectPath != config_.objectPath ||
           config_.startupInterface != config_.interface ||
           config_.startupProperty != config_.property;
}

bool HostGpioMonitor::runStartup()
{
    const auto deadline = system_.now() + config_.startupTimeout;
    auto retryDelay = config_.startupRetryInitial;
    std::size_t attempts = 0;

    while (true)
    {
        ++attempts;
        // Any earlier service-owner or invalidation signal is superseded by
        // this fresh startup iteration.
        readPending_ = false;
        readRetryCount_ = 0;
        readRetryDelay_ = config_.runtimeRetryInitial;

        bool wakeOnSignal = false;
        std::optional<std::string> resetState;
        if (!resetPending_)
        {
            resetState =
                system_.readProperty(config_.service, config_.objectPath,
                                     config_.interface, config_.property);
        }

        if (resetPending_ ||
            (resetState && *resetState == config_.hostInResetValue))
        {
            lg2::info("Host is in reset ({PROP})", "PROP", config_.property);
            // A reset arriving from here on needs another stop in the runtime
            // loop.
            resetPending_ = false;
            if (system_.runUnit(activeTarget_, false) == UnitResult::Done)
            {
                return true;
            }
            lg2::error("Failed to stop {TARGET}", "TARGET", activeTarget_);
            resetPending_ = true;
            if (system_.now() >= deadline)
            {
                lg2::error("Timed out stopping {TARGET} at startup after "
                           "{ATTEMPTS} attempts",
                           "TARGET", activeTarget_, "ATTEMPTS", attempts);
                return false;
            }
        }
        else
        {
            std::optional<std::string> startupState;
            if (resetState)
            {
                startupState =
                    hasSeparateStartupProperty()
                        ? system_.readProperty(
                              config_.startupService, config_.startupObjectPath,
                              config_.startupInterface, config_.startupProperty)
                        : resetState;
            }
            if (startupState)
            {
                lg2::info("Startup state ({PROP}) is {STATE}", "PROP",
                          config_.startupProperty, "STATE", *startupState);
                if (*startupState == config_.startupHostRunningValue)
                {
                    if (system_.runUnit(activeTarget_, true) ==
                        UnitResult::Done)
                    {
                        return true;
                    }
                    if (system_.now() >= deadline)
                    {
                        lg2::error("Timed out starting {TARGET} at startup "
                                   "after {ATTEMPTS} attempts",
                                   "TARGET", activeTarget_, "ATTEMPTS",
                                   attempts);
                        return false;
                    }
                }
                else
                {
                    // Keep existing no-op behavior for non-reset, non-running
                    // states (e.g. early boot or OperatingSystemState values
                    // such as BootComplete or PXEBoot).
                    return true;
                }
            }
            else
            {
                wakeOnSignal = true;
                if (system_.now() >= deadline)
                {
                    lg2::error("Timed out reading host state at startup after "
                               "{ATTEMPTS} attempts",
                               "ATTEMPTS", attempts);
                    return false;
                }
            }
        }

        const auto remaining = deadline - system_.now();
        if (remaining > std::chrono::steady_clock::duration::zero())
        {
            const auto waitMicros =
                std::chrono::ceil<std::chrono::microseconds>(
                    std::min<std::chrono::steady_clock::duration>(retryDelay,
                                                                  remaining));
            waitWithEvents(waitMicros, wakeOnSignal);
        }
        retryDelay = nextBackoff(retryDelay, config_.startupRetryMax);
    }
}

void HostGpioMonitor::step()
{
    if (resetPending_)
    {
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
        waitWithEvents(stopRetryDelay_, false);
        stopRetryDelay_ = nextBackoff(stopRetryDelay_, config_.stopRetryMax);
        return;
    }

    if (readPending_)
    {
        readPending_ = false;
        auto state = system_.readProperty(config_.service, config_.objectPath,
                                          config_.interface, config_.property);
        if (state)
        {
            readRetryCount_ = 0;
            readRetryDelay_ = config_.runtimeRetryInitial;
            lg2::info("Monitored property {PROP} is {STATE}", "PROP",
                      config_.property, "STATE", *state);
            if (*state == config_.hostInResetValue)
            {
                resetPending_ = true;
            }
            return;
        }

        if (readRetryCount_ < config_.maxRuntimeRetries)
        {
            ++readRetryCount_;
            readPending_ = true;
            const auto delay = readRetryDelay_;
            readRetryDelay_ =
                nextBackoff(readRetryDelay_, config_.runtimeRetryMax);
            waitWithEvents(delay, true);
            return;
        }

        lg2::error("Failed to read {PROP} after {ATTEMPTS} attempts", "PROP",
                   config_.property, "ATTEMPTS", readRetryCount_ + 1);
        readRetryCount_ = 0;
        readRetryDelay_ = config_.runtimeRetryInitial;
        return;
    }

    system_.processOrWait(std::nullopt);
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

void HostGpioMonitor::waitWithEvents(std::chrono::microseconds delay,
                                     bool wakeOnSignal)
{
    const std::size_t startEpoch = signalEpoch_;
    const auto deadline = system_.now() + delay;
    while (true)
    {
        if (wakeOnSignal && (resetPending_ || signalEpoch_ != startEpoch))
        {
            return;
        }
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
