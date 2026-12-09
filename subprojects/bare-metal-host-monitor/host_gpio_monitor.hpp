#pragma once

#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/system/error_code.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace bare_metal
{

struct MonitorConfig
{
    std::string hostLabel = "0";
    std::string serviceName;
    std::string objectPath;
    std::string interfaceName;
    std::string propertyName;
    std::string hostInResetValue;
    std::string hostRunningValue;
    std::chrono::milliseconds debounceDelay{100};
    std::chrono::milliseconds startupRetryDelay{250};
    std::chrono::milliseconds maxStartupRetryDelay{std::chrono::seconds(2)};
    std::chrono::milliseconds startupTimeout{std::chrono::seconds(60)};
    std::chrono::milliseconds runtimeRetryDelay{250};
    size_t maxRuntimeRetries = 20;
};

class SystemInterface
{
  public:
    virtual ~SystemInterface() = default;

    using PropertyCallback = std::function<void(
        const boost::system::error_code&, const std::string&)>;
    using UnitCallback = std::function<void(bool success)>;

    virtual void readHostProperty(PropertyCallback callback) = 0;
    // Starts or stops the systemd unit and invokes callback(true) once the
    // queued systemd job completes with "done", or callback(false) on error.
    virtual void startUnit(const std::string& unitName,
                           UnitCallback callback) = 0;
    virtual void stopUnit(const std::string& unitName,
                          UnitCallback callback) = 0;
    virtual void notifyReady() = 0;
    virtual void requestExit(int exitCode) = 0;
};

// Monitors a configured host state D-Bus property and manages the bare-metal
// systemd targets. Callers must ensure io_context and SystemInterface outlive
// this object, and that D-Bus signal matches are destroyed and io_context is
// stopped (not run again) before ~HostGpioMonitor().
class HostGpioMonitor
{
  public:
    HostGpioMonitor(boost::asio::io_context& io, MonitorConfig config,
                    SystemInterface& system);

    HostGpioMonitor(const HostGpioMonitor&) = delete;
    HostGpioMonitor& operator=(const HostGpioMonitor&) = delete;
    HostGpioMonitor(HostGpioMonitor&&) = delete;
    HostGpioMonitor& operator=(HostGpioMonitor&&) = delete;

    void start();
    void onPropertyChanged(std::string_view propertyName);
    void onServiceOwnerChanged(std::string_view newOwner);
    bool isStartupComplete() const;

  private:
    void queryStartupState(size_t attempt);
    void handleStartupProperty(size_t attempt,
                               const boost::system::error_code& ec,
                               const std::string& state);
    std::chrono::milliseconds startupBackoffDelay(size_t attempt) const;
    void scheduleStartupRetry(size_t nextAttempt,
                              std::chrono::milliseconds delay);
    void finishStartup(size_t attempt, bool ok);
    void scheduleResetCheck();
    void checkResetState(size_t attempt, size_t generation);
    void scheduleRuntimeRetry(size_t nextAttempt, size_t generation);
    void deactivateTargets(std::optional<size_t> generation,
                           SystemInterface::UnitCallback callback);
    std::string activeTargetName() const;
    std::string prepTargetName() const;

    MonitorConfig config_;
    SystemInterface& system_;
    boost::asio::steady_timer filterTimer_;
    boost::asio::steady_timer retryTimer_;
    std::chrono::steady_clock::time_point startupDeadline_;
    size_t resetCheckGeneration_ = 0;
    bool startupComplete_ = false;
    bool pendingResetCheck_ = false;
    bool shuttingDown_ = false;
};

} // namespace bare_metal
