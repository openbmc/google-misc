#include "absl/flags/flag.h"
#include "absl/flags/parse.h"

#include "host_gpio_monitor.hpp"
#include "host_gpio_monitor_conf.hpp"

#include <systemd/sd-bus.h>
#include <systemd/sd-daemon.h>

#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/system/errc.hpp>
#include <boost/system/error_code.hpp>
#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/asio/connection.hpp>
#include <sdbusplus/bus.hpp>
#include <sdbusplus/bus/match.hpp>
#include <sdbusplus/message.hpp>
#include <sdbusplus/message/native_types.hpp>

#include <chrono>
#include <cstdint>
#include <exception>
#include <format>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

ABSL_FLAG(std::string, host_label, "0",
          "Label for the host in question. Usually this is an integer.");

namespace
{

constexpr char kDbusPropertiesInterface[] = "org.freedesktop.DBus.Properties";
constexpr char kSystemdService[] = "org.freedesktop.systemd1";
constexpr char kSystemdManagerObject[] = "/org/freedesktop/systemd1";
constexpr char kSystemdManagerInterface[] = "org.freedesktop.systemd1.Manager";
constexpr auto kPropertyCallTimeout = std::chrono::seconds(5);
constexpr auto kSystemdJobTimeout = std::chrono::seconds(15);
constexpr uint64_t kPropertyCallTimeoutUsec =
    std::chrono::microseconds(kPropertyCallTimeout).count();
constexpr uint64_t kSystemdUnitCallTimeoutUsec =
    std::chrono::microseconds(kSystemdJobTimeout).count();

// Returns true if a PropertiesChanged message updates or invalidates
// propertyName. Uses sd_bus_message_skip("v") instead of sdbusplus::read() so
// unrelated properties with arbitrary D-Bus variant types do not throw. Falls
// back to true on any parse error or unexpected EOF so valid signals are not
// dropped.
bool messageContainsProperty(sdbusplus::message_t& message,
                             std::string_view propertyName)
{
    sd_bus_message* raw = message.get();
    const char* interfaceName = nullptr;
    if (sd_bus_message_read_basic(raw, 's', &interfaceName) <= 0)
    {
        lg2::error("Failed to read interface name from PropertiesChanged");
        return true;
    }

    if (sd_bus_message_enter_container(raw, 'a', "{sv}") <= 0)
    {
        lg2::error("Failed to enter changed properties map");
        return true;
    }

    int rc = 0;
    while ((rc = sd_bus_message_enter_container(raw, 'e', "sv")) > 0)
    {
        const char* key = nullptr;
        if (sd_bus_message_read_basic(raw, 's', &key) <= 0)
        {
            return true;
        }
        if (key != nullptr && propertyName == key)
        {
            return true;
        }
        if (sd_bus_message_skip(raw, "v") <= 0)
        {
            return true;
        }
        if (sd_bus_message_exit_container(raw) < 0)
        {
            return true;
        }
    }
    if (rc < 0 || sd_bus_message_exit_container(raw) < 0)
    {
        return true;
    }

    if (sd_bus_message_enter_container(raw, 'a', "s") <= 0)
    {
        return true;
    }

    const char* invalidated = nullptr;
    while ((rc = sd_bus_message_read_basic(raw, 's', &invalidated)) > 0)
    {
        if (invalidated != nullptr && propertyName == invalidated)
        {
            return true;
        }
    }
    if (rc < 0 || sd_bus_message_exit_container(raw) < 0)
    {
        return true;
    }

    return false;
}

class DbusSystemInterface : public bare_metal::SystemInterface
{
  public:
    DbusSystemInterface(boost::asio::io_context& io,
                        sdbusplus::asio::connection& conn,
                        const bare_metal::MonitorConfig& config) :
        io_(io), conn_(conn), config_(config)
    {
        // systemd sends JobRemoved to the caller that queued the job without
        // needing a persistent Manager.Subscribe() call.
        const std::string jobMatchRule = std::format(
            "type='signal',sender='{}',path='{}',interface='{}',"
            "member='JobRemoved'",
            kSystemdService, kSystemdManagerObject, kSystemdManagerInterface);
        jobMatch_ = std::make_unique<sdbusplus::bus::match_t>(
            static_cast<sdbusplus::bus_t&>(conn_), jobMatchRule,
            [this](sdbusplus::message_t& msg) { handleJobRemoved(msg); });
    }

    ~DbusSystemInterface() override
    {
        jobMatch_.reset();
        for (const auto& op : pendingJobs_)
        {
            op->finished = true;
            op->timer.cancel();
            op->callback = nullptr;
        }
        pendingJobs_.clear();
    }

    void readHostProperty(PropertyCallback callback) override
    {
        conn_.async_method_call_timed(
            [cb = std::move(callback)](const boost::system::error_code& ec,
                                       const std::variant<std::string>& value) {
                if (ec)
                {
                    cb(ec, "");
                    return;
                }
                const auto* str = std::get_if<std::string>(&value);
                if (str == nullptr)
                {
                    cb(boost::system::errc::make_error_code(
                           boost::system::errc::invalid_argument),
                       "");
                    return;
                }
                cb(ec, *str);
            },
            config_.serviceName, config_.objectPath, kDbusPropertiesInterface,
            "Get", kPropertyCallTimeoutUsec, config_.interfaceName,
            config_.propertyName);
    }

    void startUnit(const std::string& unitName, UnitCallback callback) override
    {
        callSystemdMethod("StartUnit", unitName, std::move(callback));
    }

    void stopUnit(const std::string& unitName, UnitCallback callback) override
    {
        callSystemdMethod("StopUnit", unitName, std::move(callback));
    }

    void notifyReady() override
    {
        int notifyRc = sd_notify(0, "READY=1");
        if (notifyRc < 0)
        {
            lg2::warning("sd_notify READY=1 failed with error {RC}", "RC",
                         notifyRc);
        }
    }

    void requestExit(int exitCode) override
    {
        exitCode_ = exitCode;
        io_.stop();
    }

    int exitCode() const
    {
        return exitCode_;
    }

  private:
    struct PendingJob
    {
        PendingJob(boost::asio::io_context& io, const char* methodName,
                   std::string unit, UnitCallback cb) :
            method(methodName), unitName(std::move(unit)), timer(io),
            callback(std::move(cb))
        {}

        const char* method;
        std::string unitName;
        std::string jobPath;
        std::map<std::string, std::string> earlyResults;
        boost::asio::steady_timer timer;
        UnitCallback callback;
        bool rpcDone = false;
        bool finished = false;
    };

    void callSystemdMethod(const char* method, const std::string& unitName,
                           UnitCallback callback)
    {
        auto op = std::make_shared<PendingJob>(io_, method, unitName,
                                               std::move(callback));
        pendingJobs_.push_back(op);

        op->timer.expires_after(kSystemdJobTimeout);
        op->timer.async_wait([this, op](const boost::system::error_code& ec) {
            if (ec == boost::asio::error::operation_aborted || op->finished)
            {
                return;
            }
            lg2::error("Timed out waiting for systemd {METHOD} job for {UNIT}",
                       "METHOD", op->method, "UNIT", op->unitName);
            completeJob(op, false);
        });

        conn_.async_method_call_timed(
            [this, op](const boost::system::error_code& ec,
                       const sdbusplus::message::object_path& jobPath) {
                if (op->finished)
                {
                    return;
                }
                if (ec)
                {
                    lg2::error("systemd {METHOD} failed for {UNIT}: {ERROR}",
                               "METHOD", op->method, "UNIT", op->unitName,
                               "ERROR", ec.message());
                    completeJob(op, false);
                    return;
                }
                if (jobPath.str.empty())
                {
                    lg2::error("systemd {METHOD} returned empty job path for "
                               "{UNIT}",
                               "METHOD", op->method, "UNIT", op->unitName);
                    completeJob(op, false);
                    return;
                }

                op->rpcDone = true;
                op->jobPath = jobPath.str;
                auto earlyIt = op->earlyResults.find(op->jobPath);
                if (earlyIt != op->earlyResults.end())
                {
                    std::string result = std::move(earlyIt->second);
                    op->earlyResults.clear();
                    finishJobWithResult(op, result);
                    return;
                }
                op->earlyResults.clear();
            },
            kSystemdService, kSystemdManagerObject, kSystemdManagerInterface,
            method, kSystemdUnitCallTimeoutUsec, unitName, "replace");
    }

    void handleJobRemoved(sdbusplus::message_t& msg)
    {
        if (pendingJobs_.empty())
        {
            return;
        }
        if (msg.is_method_error())
        {
            lg2::error("JobRemoved callback method error");
            return;
        }

        uint32_t id = 0;
        sdbusplus::message::object_path path;
        std::string unit;
        std::string result;
        try
        {
            msg.read(id, path, unit, result);
        }
        catch (const std::exception& e)
        {
            lg2::error("Failed to read JobRemoved: {ERROR}", "ERROR", e.what());
            return;
        }

        std::vector<std::shared_ptr<PendingJob>> matched;
        for (const auto& op : pendingJobs_)
        {
            if (op->finished)
            {
                continue;
            }
            if (!op->rpcDone)
            {
                if (op->unitName == unit)
                {
                    op->earlyResults[path.str] = result;
                }
                continue;
            }
            if (op->jobPath == path.str)
            {
                matched.push_back(op);
            }
        }

        for (const auto& op : matched)
        {
            finishJobWithResult(op, result);
        }
    }

    void finishJobWithResult(const std::shared_ptr<PendingJob>& op,
                             const std::string& result)
    {
        if (result != "done")
        {
            lg2::error("systemd {METHOD} job {JOB} for {UNIT} finished with "
                       "{RESULT}",
                       "METHOD", op->method, "JOB", op->jobPath, "UNIT",
                       op->unitName, "RESULT", result);
        }
        completeJob(op, result == "done");
    }

    void completeJob(const std::shared_ptr<PendingJob>& op, bool ok)
    {
        if (op->finished)
        {
            return;
        }
        op->finished = true;
        op->timer.cancel();
        op->earlyResults.clear();
        std::erase(pendingJobs_, op);
        auto cb = std::move(op->callback);
        if (cb)
        {
            cb(ok);
        }
    }

    boost::asio::io_context& io_;
    sdbusplus::asio::connection& conn_;
    bare_metal::MonitorConfig config_;
    std::vector<std::shared_ptr<PendingJob>> pendingJobs_;
    std::unique_ptr<sdbusplus::bus::match_t> jobMatch_;
    int exitCode_ = 0;
};

bare_metal::MonitorConfig buildConfig(const std::string& hostLabel)
{
    bare_metal::MonitorConfig config;
    config.hostLabel = hostLabel;
    config.serviceName = std::format(DBUS_SERVICE_NAME, hostLabel);
    config.objectPath = std::format(DBUS_OBJECT_PATH, hostLabel);
    config.interfaceName = DBUS_INTERFACE;
    config.propertyName = DBUS_PROPERTY_NAME;
    config.hostInResetValue = DBUS_PROPERTY_HOST_IN_RESET_VALUE;
    config.hostRunningValue = DBUS_PROPERTY_HOST_RUNNING_VALUE;
    return config;
}

} // namespace

int main(int argc, char** argv)
{
    absl::ParseCommandLine(argc, argv);
    const std::string hostLabel = absl::GetFlag(FLAGS_host_label);

    try
    {
        boost::asio::io_context io;
        sdbusplus::asio::connection conn(io);

        bare_metal::MonitorConfig config = buildConfig(hostLabel);
        DbusSystemInterface system(io, conn, config);
        bare_metal::HostGpioMonitor monitor(io, config, system);

        const std::string propsMatchRule =
            sdbusplus::bus::match::rules::propertiesChanged(
                config.objectPath, config.interfaceName);

        sdbusplus::bus::match_t propsMatch(
            static_cast<sdbusplus::bus_t&>(conn), propsMatchRule,
            [&monitor, propertyName = config.propertyName](
                sdbusplus::message_t& message) {
                if (message.is_method_error())
                {
                    lg2::error("PropertiesChanged callback method error");
                    return;
                }
                if (messageContainsProperty(message, propertyName))
                {
                    monitor.onPropertyChanged(propertyName);
                }
            });

        const std::string ownerMatchRule =
            sdbusplus::bus::match::rules::nameOwnerChanged(config.serviceName);

        sdbusplus::bus::match_t ownerMatch(
            static_cast<sdbusplus::bus_t&>(conn), ownerMatchRule,
            [&monitor](sdbusplus::message_t& message) {
                if (message.is_method_error())
                {
                    lg2::error("NameOwnerChanged callback method error");
                    return;
                }
                std::string name;
                std::string oldOwner;
                std::string newOwner;
                try
                {
                    message.read(name, oldOwner, newOwner);
                }
                catch (const std::exception& e)
                {
                    lg2::error("Failed to read NameOwnerChanged: {ERROR}",
                               "ERROR", e.what());
                    return;
                }
                monitor.onServiceOwnerChanged(newOwner);
            });

        monitor.start();
        io.run();
        return system.exitCode();
    }
    catch (const std::exception& e)
    {
        lg2::error("{ERROR}", "ERROR", e.what(), "REDFISH_MESSAGE_ID",
                   std::string("OpenBMC.1.0.ServiceException"));
        return 2;
    }
}
