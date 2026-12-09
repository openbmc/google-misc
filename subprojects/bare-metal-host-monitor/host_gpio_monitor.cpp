#include "host_gpio_monitor.hpp"

#include <boost/asio/error.hpp>
#include <phosphor-logging/lg2.hpp>

#include <utility>

namespace bare_metal
{
namespace
{

constexpr std::string_view kActiveTargetPrefix = "gbmc-bare-metal-active@";
constexpr std::string_view kTargetSuffix = ".target";

} // namespace

HostGpioMonitor::HostGpioMonitor(boost::asio::io_context& io,
                                 MonitorConfig config,
                                 SystemInterface& system) :
    config_(std::move(config)), system_(system), filterTimer_(io)
{}

void HostGpioMonitor::start()
{
    system_.readHostProperty([this](const boost::system::error_code& ec,
                                    const std::string& state) {
        if (shuttingDown_)
        {
            return;
        }
        if (ec)
        {
            lg2::error("Error reading host state at startup: {ERROR}", "ERROR",
                       ec.message());
            shuttingDown_ = true;
            system_.requestExit(1);
            return;
        }

        lg2::info("Post Complete state is {STATE}", "STATE", state);
        if (state == config_.hostRunningValue)
        {
            system_.startUnit(activeTargetName(), [this](bool ok) {
                if (shuttingDown_)
                {
                    return;
                }
                if (!ok)
                {
                    lg2::error("Failed to start bare-metal active target at "
                               "startup");
                    shuttingDown_ = true;
                    system_.requestExit(1);
                    return;
                }
                markStartupComplete();
            });
            return;
        }

        markStartupComplete();
    });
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

void HostGpioMonitor::markStartupComplete()
{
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
    // Coalesce bursts of state changes before reading the settled value.
    filterTimer_.expires_after(config_.debounceDelay);
    filterTimer_.async_wait([this](const boost::system::error_code& ec) {
        if (ec == boost::asio::error::operation_aborted || shuttingDown_)
        {
            return;
        }
        if (ec)
        {
            lg2::error("Debounce timer error: {ERROR}", "ERROR", ec.message());
            return;
        }
        checkResetState();
    });
}

void HostGpioMonitor::checkResetState()
{
    system_.readHostProperty(
        [this](const boost::system::error_code& ec, const std::string& state) {
            if (shuttingDown_)
            {
                return;
            }
            if (ec)
            {
                lg2::error("Error reading host state: {ERROR}", "ERROR",
                           ec.message());
                return;
            }

            lg2::info("Post Complete state is {STATE}", "STATE", state);
            if (state == config_.hostInResetValue)
            {
                system_.stopUnit(activeTargetName(), [](bool ok) {
                    if (!ok)
                    {
                        lg2::error("Failed to stop bare-metal active target");
                    }
                });
            }
        });
}

std::string HostGpioMonitor::activeTargetName() const
{
    std::string target;
    target.reserve(kActiveTargetPrefix.size() + config_.hostLabel.size() +
                   kTargetSuffix.size());
    target.append(kActiveTargetPrefix);
    target.append(config_.hostLabel);
    target.append(kTargetSuffix);
    return target;
}

} // namespace bare_metal
