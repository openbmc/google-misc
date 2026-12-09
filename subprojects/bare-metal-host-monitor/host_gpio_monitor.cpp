#include "host_gpio_monitor.hpp"

#include <boost/asio/error.hpp>
#include <phosphor-logging/lg2.hpp>

#include <algorithm>
#include <utility>

namespace bare_metal
{
namespace
{

constexpr std::string_view kActiveTargetPrefix = "gbmc-bare-metal-active@";
constexpr std::string_view kPrepTargetPrefix = "gbmc-bare-metal-prep@";
constexpr std::string_view kTargetSuffix = ".target";

std::string buildTargetName(std::string_view prefix, std::string_view label)
{
    std::string target;
    target.reserve(prefix.size() + label.size() + kTargetSuffix.size());
    target.append(prefix);
    target.append(label);
    target.append(kTargetSuffix);
    return target;
}

} // namespace

HostGpioMonitor::HostGpioMonitor(boost::asio::io_context& io,
                                 MonitorConfig config,
                                 SystemInterface& system) :
    config_(std::move(config)), system_(system), filterTimer_(io),
    retryTimer_(io)
{}

void HostGpioMonitor::start()
{
    startupDeadline_ =
        std::chrono::steady_clock::now() + config_.startupTimeout;
    queryStartupState(0);
}

bool HostGpioMonitor::isStartupComplete() const
{
    return startupComplete_;
}

void HostGpioMonitor::onPropertyChanged(std::string_view propertyName)
{
    if (shuttingDown_ || propertyName != config_.propertyName)
    {
        return;
    }

    if (!startupComplete_)
    {
        pendingResetCheck_ = true;
        return;
    }

    scheduleResetCheck();
}

void HostGpioMonitor::onServiceOwnerChanged(std::string_view newOwner)
{
    if (shuttingDown_ || newOwner.empty())
    {
        return;
    }

    if (!startupComplete_)
    {
        pendingResetCheck_ = true;
        return;
    }

    lg2::info("Monitored D-Bus service restarted; scheduling host state check");
    scheduleResetCheck();
}

void HostGpioMonitor::queryStartupState(size_t attempt)
{
    // Any earlier startup signal is superseded by this fresh property read.
    pendingResetCheck_ = false;
    system_.readHostProperty(
        [this, attempt](const boost::system::error_code& ec,
                        const std::string& state) {
            handleStartupProperty(attempt, ec, state);
        });
}

void HostGpioMonitor::handleStartupProperty(size_t attempt,
                                            const boost::system::error_code& ec,
                                            const std::string& state)
{
    if (shuttingDown_)
    {
        return;
    }

    if (ec || state.empty())
    {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            startupDeadline_ - std::chrono::steady_clock::now());
        if (remaining > std::chrono::milliseconds(0))
        {
            auto delay = std::min(startupBackoffDelay(attempt), remaining);
            scheduleStartupRetry(attempt + 1, delay);
            return;
        }

        const std::string errMsg =
            ec ? ec.message() : std::string("empty state value");
        lg2::error("Timed out reading host state at startup after {ATTEMPTS} "
                   "attempts: {ERROR}",
                   "ATTEMPTS", attempt + 1, "ERROR", errMsg);
        shuttingDown_ = true;
        system_.startUnit(activeTargetName(), [this](bool ok) {
            if (!ok)
            {
                lg2::error("Failed to start bare-metal active target on "
                           "startup timeout");
            }
            system_.requestExit(1);
        });
        return;
    }

    lg2::info("Post Complete state is {STATE}", "STATE", state);
    if (state == config_.hostRunningValue)
    {
        system_.startUnit(activeTargetName(), [this, attempt](bool ok) {
            finishStartup(attempt, ok);
        });
    }
    else if (state == config_.hostInResetValue)
    {
        deactivateTargets(std::nullopt, [this, attempt](bool ok) {
            finishStartup(attempt, ok);
        });
    }
    else
    {
        // Keep existing no-op behavior for non-empty third states (e.g.,
        // OperatingSystemState values such as BootComplete or PXEBoot that can
        // persist on some platforms) so startup does not stall or fail.
        lg2::warning("Unexpected host state at startup: {STATE}", "STATE",
                     state);
        finishStartup(attempt, true);
    }
}

std::chrono::milliseconds HostGpioMonitor::startupBackoffDelay(
    size_t attempt) const
{
    auto delay = config_.startupRetryDelay;
    const auto maxDelay =
        std::max(config_.startupRetryDelay, config_.maxStartupRetryDelay);
    for (size_t i = 0; i < attempt && delay < maxDelay; ++i)
    {
        if (delay > maxDelay / 2)
        {
            return maxDelay;
        }
        delay *= 2;
    }
    return delay;
}

void HostGpioMonitor::scheduleStartupRetry(size_t nextAttempt,
                                           std::chrono::milliseconds delay)
{
    retryTimer_.expires_after(delay);
    retryTimer_.async_wait(
        [this, nextAttempt](const boost::system::error_code& ec) {
            if (ec == boost::asio::error::operation_aborted || shuttingDown_)
            {
                return;
            }
            if (ec)
            {
                lg2::error("Startup retry timer error: {ERROR}", "ERROR",
                           ec.message());
                shuttingDown_ = true;
                system_.requestExit(1);
                return;
            }
            queryStartupState(nextAttempt);
        });
}

void HostGpioMonitor::finishStartup(size_t attempt, bool ok)
{
    if (shuttingDown_)
    {
        return;
    }

    if (!ok)
    {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            startupDeadline_ - std::chrono::steady_clock::now());
        if (remaining > std::chrono::milliseconds(0))
        {
            lg2::warning("Failed to sync bare-metal target state during "
                         "startup (attempt {ATTEMPT}); retrying",
                         "ATTEMPT", attempt + 1);
            auto delay = std::min(startupBackoffDelay(attempt), remaining);
            scheduleStartupRetry(attempt + 1, delay);
            return;
        }

        lg2::error("Failed to sync bare-metal target state during startup "
                   "after {ATTEMPTS} attempts",
                   "ATTEMPTS", attempt + 1);
        shuttingDown_ = true;
        system_.requestExit(1);
        return;
    }

    startupComplete_ = true;
    system_.notifyReady();

    if (pendingResetCheck_)
    {
        pendingResetCheck_ = false;
        scheduleResetCheck();
    }
}

void HostGpioMonitor::scheduleResetCheck()
{
    // Supersede any in-flight runtime read or pending retry.
    const size_t generation = ++resetCheckGeneration_;
    retryTimer_.cancel();

    // Coalesce bursts of state changes before reading the settled value.
    filterTimer_.expires_after(config_.debounceDelay);
    filterTimer_.async_wait([this,
                             generation](const boost::system::error_code& ec) {
        if (ec == boost::asio::error::operation_aborted || shuttingDown_ ||
            generation != resetCheckGeneration_)
        {
            return;
        }
        if (ec)
        {
            lg2::error("Debounce timer error: {ERROR}", "ERROR", ec.message());
            return;
        }
        checkResetState(0, generation);
    });
}

void HostGpioMonitor::checkResetState(size_t attempt, size_t generation)
{
    system_.readHostProperty([this, attempt,
                              generation](const boost::system::error_code& ec,
                                          const std::string& state) {
        if (shuttingDown_ || generation != resetCheckGeneration_)
        {
            return;
        }
        if (ec || state.empty())
        {
            if (attempt < config_.maxRuntimeRetries)
            {
                scheduleRuntimeRetry(attempt + 1, generation);
                return;
            }
            const std::string errMsg =
                ec ? ec.message() : std::string("empty state value");
            lg2::error("Error reading host state after {ATTEMPTS} attempts: "
                       "{ERROR}",
                       "ATTEMPTS", attempt + 1, "ERROR", errMsg);
            return;
        }

        lg2::info("Post Complete state is {STATE}", "STATE", state);
        if (state == config_.hostInResetValue)
        {
            deactivateTargets(generation, [](bool ok) {
                if (!ok)
                {
                    lg2::error("Failed to stop bare-metal active target");
                }
            });
        }
    });
}

void HostGpioMonitor::scheduleRuntimeRetry(size_t nextAttempt,
                                           size_t generation)
{
    retryTimer_.expires_after(config_.runtimeRetryDelay);
    retryTimer_.async_wait(
        [this, nextAttempt, generation](const boost::system::error_code& ec) {
            if (ec == boost::asio::error::operation_aborted || shuttingDown_ ||
                generation != resetCheckGeneration_)
            {
                return;
            }
            if (ec)
            {
                lg2::error("Runtime retry timer error: {ERROR}", "ERROR",
                           ec.message());
                return;
            }
            checkResetState(nextAttempt, generation);
        });
}

void HostGpioMonitor::deactivateTargets(std::optional<size_t> generation,
                                        SystemInterface::UnitCallback callback)
{
    system_.stopUnit(
        prepTargetName(),
        [this, generation, cb = std::move(callback)](bool prepOk) mutable {
            if (shuttingDown_ || (generation.has_value() &&
                                  *generation != resetCheckGeneration_))
            {
                return;
            }
            if (!prepOk)
            {
                lg2::warning("Failed to stop bare-metal prep target; "
                             "continuing to stop active target");
            }
            system_.stopUnit(activeTargetName(), std::move(cb));
        });
}

std::string HostGpioMonitor::activeTargetName() const
{
    return buildTargetName(kActiveTargetPrefix, config_.hostLabel);
}

std::string HostGpioMonitor::prepTargetName() const
{
    return buildTargetName(kPrepTargetPrefix, config_.hostLabel);
}

} // namespace bare_metal
