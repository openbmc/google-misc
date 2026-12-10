#pragma once

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace bare_metal
{

enum class UnitResult
{
    Failed,
    Done,
    NotFound,
};

struct MonitorConfig
{
    std::string hostLabel;
    std::string service;
    std::string objectPath;
    std::string interface;
    std::string property;
    std::string hostInResetValue;
    std::string startupService;
    std::string startupObjectPath;
    std::string startupInterface;
    std::string startupProperty;
    std::string startupHostRunningValue;
    std::chrono::seconds startupTimeout{60};
    std::chrono::milliseconds startupRetryInitial{250};
    std::chrono::milliseconds startupRetryMax{2000};
    std::chrono::milliseconds stopRetryMin{100};
    std::chrono::milliseconds stopRetryMax{10000};
    std::chrono::milliseconds runtimeRetryInitial{100};
    std::chrono::milliseconds runtimeRetryMax{1000};
    std::size_t maxRuntimeRetries = 20;
};

class SystemInterface
{
  public:
    virtual ~SystemInterface() = default;

    virtual std::optional<std::string> readProperty(
        const std::string& service, const std::string& objectPath,
        const std::string& interface, const std::string& property) = 0;

    // Starts or stops a systemd unit and waits for JobRemoved.
    virtual UnitResult runUnit(const std::string& unit, bool start) = 0;

    virtual std::chrono::steady_clock::time_point now() const = 0;

    // Dispatches one pending D-Bus message if available, or waits up to
    // timeout (indefinitely when std::nullopt) and dispatches on wakeup.
    virtual void processOrWait(
        std::optional<std::chrono::microseconds> timeout) = 0;
};

// Monitors a configured host state D-Bus property and manages the bare-metal
// systemd targets. Callers must ensure SystemInterface outlives this object.
class HostGpioMonitor
{
  public:
    HostGpioMonitor(MonitorConfig config, SystemInterface& system);

    void onPropertyChanged(std::string_view state);
    void onPropertyInvalidated();
    void onServiceOwnerChanged();

    // Runs the startup check with bounded retries before signaling systemd
    // readiness. Returns true when startup completed cleanly and false on
    // timeout/failure.
    bool runStartup();

    // Processes one iteration of the monitor event loop.
    void step();

    void run();

  private:
    static std::chrono::milliseconds nextBackoff(
        std::chrono::milliseconds current, std::chrono::milliseconds maxDelay);

    bool hasSeparateStartupProperty() const;
    bool stopTargets();
    void waitWithEvents(std::chrono::microseconds delay,
                        bool wakeOnSignal = false);

    MonitorConfig config_;
    SystemInterface& system_;
    std::string prepTarget_;
    std::string activeTarget_;
    bool resetPending_ = false;
    bool readPending_ = false;
    std::size_t signalEpoch_ = 0;
    std::chrono::milliseconds stopRetryDelay_;
    std::size_t readRetryCount_ = 0;
    std::chrono::milliseconds readRetryDelay_;
};

} // namespace bare_metal
