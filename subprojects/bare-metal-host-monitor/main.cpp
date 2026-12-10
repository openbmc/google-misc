#include "absl/flags/flag.h"
#include "absl/flags/parse.h"

#include "host_gpio_monitor.hpp"
#include "host_gpio_monitor_conf.hpp"

#include <systemd/sd-daemon.h>

#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/bus.hpp>
#include <sdbusplus/bus/match.hpp>
#include <sdbusplus/exception.hpp>
#include <sdbusplus/message.hpp>
#include <sdbusplus/message/native_types.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <exception>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

ABSL_FLAG(std::string, host_label, "0",
          "Label for the host in question. Usually this is an integer.");

namespace
{

constexpr const char* kDbusService = "org.freedesktop.DBus";
constexpr const char* kDbusObjectPath = "/org/freedesktop/DBus";
constexpr const char* kDbusInterface = "org.freedesktop.DBus";
constexpr const char* kSystemdService = "org.freedesktop.systemd1";
constexpr const char* kSystemdManagerObject = "/org/freedesktop/systemd1";
constexpr const char* kSystemdManagerInterface =
    "org.freedesktop.systemd1.Manager";
constexpr const char* kPropertiesInterface = "org.freedesktop.DBus.Properties";
constexpr std::string_view kNoSuchUnitError =
    "org.freedesktop.systemd1.NoSuchUnit";

constexpr std::chrono::seconds kDbusCallTimeout{5};
constexpr std::chrono::seconds kJobTimeout{15};

class DbusSystemInterface : public bare_metal::SystemInterface
{
  public:
    explicit DbusSystemInterface(sdbusplus::bus_t& bus) : bus_(bus) {}

    std::optional<std::string> readProperty(
        const std::string& service, const std::string& objectPath,
        const std::string& interface, const std::string& property) override
    {
        try
        {
            auto method =
                bus_.new_method_call(service.c_str(), objectPath.c_str(),
                                     kPropertiesInterface, "Get");
            method.append(interface, property);
            auto reply = bus_.call(
                method, std::chrono::duration_cast<std::chrono::microseconds>(
                            kDbusCallTimeout));
            return std::get<std::string>(
                reply.unpack<std::variant<std::string>>());
        }
        catch (const std::exception& e)
        {
            lg2::error("Error reading {PROP} from {SERVICE} {PATH}: {ERROR}",
                       "PROP", property, "SERVICE", service, "PATH", objectPath,
                       "ERROR", e.what());
            return std::nullopt;
        }
    }

    bare_metal::UnitResult runUnit(const std::string& unit, bool start) override
    {
        const char* methodName = start ? "StartUnit" : "StopUnit";
        std::string job;
        std::string result;

        // systemd sends JobRemoved to the caller that queued the job.
        std::optional<sdbusplus::bus::match_t> match;
        try
        {
            match.emplace(
                bus_,
                std::format("type='signal',sender='{}',path='{}',interface='{}'"
                            ",member='JobRemoved'",
                            kSystemdService, kSystemdManagerObject,
                            kSystemdManagerInterface),
                [&](sdbusplus::message_t& msg) {
                    if (msg.is_method_error())
                    {
                        lg2::error("JobRemoved callback method error");
                        return;
                    }
                    try
                    {
                        auto [id, path, unitName, res] =
                            msg.unpack<std::uint32_t,
                                       sdbusplus::message::object_path,
                                       std::string, std::string>();
                        if (!job.empty() && path.str == job)
                        {
                            result = res;
                        }
                    }
                    catch (const std::exception& e)
                    {
                        lg2::error("Failed to unpack JobRemoved: {ERROR}",
                                   "ERROR", e.what());
                    }
                });
        }
        catch (const std::exception& e)
        {
            lg2::error(
                "Failed to register JobRemoved match for {UNIT}: {ERROR}",
                "UNIT", unit, "ERROR", e.what());
            if (!bus_.is_open())
            {
                throw;
            }
            return bare_metal::UnitResult::Failed;
        }

        const auto deadline = std::chrono::steady_clock::now() + kJobTimeout;
        try
        {
            auto method =
                bus_.new_method_call(kSystemdService, kSystemdManagerObject,
                                     kSystemdManagerInterface, methodName);
            method.append(unit, "replace");
            auto reply = bus_.call(
                method, std::chrono::duration_cast<std::chrono::microseconds>(
                            kDbusCallTimeout));
            job = reply.unpack<sdbusplus::message::object_path>().str;
        }
        catch (const sdbusplus::exception::SdBusError& e)
        {
            if (!start && e.name() != nullptr &&
                std::string_view(e.name()) == kNoSuchUnitError)
            {
                return bare_metal::UnitResult::NotFound;
            }
            lg2::error("systemd {METHOD} failed for {UNIT}: {ERROR}", "METHOD",
                       methodName, "UNIT", unit, "ERROR", e.what());
            return bare_metal::UnitResult::Failed;
        }
        catch (const std::exception& e)
        {
            lg2::error("systemd {METHOD} failed for {UNIT}: {ERROR}", "METHOD",
                       methodName, "UNIT", unit, "ERROR", e.what());
            return bare_metal::UnitResult::Failed;
        }

        if (job.empty())
        {
            lg2::error("systemd {METHOD} returned empty job path for {UNIT}",
                       "METHOD", methodName, "UNIT", unit);
            return bare_metal::UnitResult::Failed;
        }

        while (result.empty())
        {
            const auto current = std::chrono::steady_clock::now();
            if (current >= deadline)
            {
                lg2::error("Timed out waiting for systemd {METHOD} job {JOB} "
                           "for {UNIT}",
                           "METHOD", methodName, "JOB", job, "UNIT", unit);
                return bare_metal::UnitResult::Failed;
            }
            const auto remaining = std::chrono::ceil<std::chrono::microseconds>(
                deadline - current);
            processOrWait(remaining);
        }

        if (result != "done")
        {
            lg2::error("systemd {METHOD} job {JOB} for {UNIT} finished with "
                       "result {RESULT}",
                       "METHOD", methodName, "JOB", job, "UNIT", unit, "RESULT",
                       result);
            return bare_metal::UnitResult::Failed;
        }

        return bare_metal::UnitResult::Done;
    }

    std::chrono::steady_clock::time_point now() const override
    {
        return std::chrono::steady_clock::now();
    }

    void processOrWait(
        std::optional<std::chrono::microseconds> timeout) override
    {
        if (bus_.process_discard())
        {
            return;
        }
        if (timeout && *timeout < std::chrono::microseconds::zero())
        {
            timeout = std::chrono::microseconds::zero();
        }
        try
        {
            if (bus_.wait(timeout) > 0)
            {
                bus_.process_discard();
            }
        }
        catch (const sdbusplus::exception::SdBusError& e)
        {
            if (e.get_errno() != EINTR)
            {
                throw;
            }
        }
    }

  private:
    sdbusplus::bus_t& bus_;
};

} // namespace

int main(int argc, char** argv)
{
    absl::ParseCommandLine(argc, argv);
    const std::string hostLabel = absl::GetFlag(FLAGS_host_label);

    try
    {
        auto bus = sdbusplus::bus::new_default();

        bare_metal::MonitorConfig config;
        config.hostLabel = hostLabel;
        config.service = std::format(DBUS_SERVICE_NAME, hostLabel);
        config.objectPath = std::format(DBUS_OBJECT_PATH, hostLabel);
        config.interface = DBUS_INTERFACE;
        config.property = DBUS_PROPERTY_NAME;
        config.hostInResetValue = DBUS_PROPERTY_HOST_IN_RESET_VALUE;
        config.startupService =
            std::format(DBUS_STARTUP_SERVICE_NAME, hostLabel);
        config.startupObjectPath =
            std::format(DBUS_STARTUP_OBJECT_PATH, hostLabel);
        config.startupInterface = DBUS_STARTUP_INTERFACE;
        config.startupProperty = DBUS_STARTUP_PROPERTY_NAME;
        config.startupHostRunningValue = DBUS_STARTUP_HOST_RUNNING_VALUE;

        DbusSystemInterface system(bus);
        bare_metal::HostGpioMonitor monitor(config, system);

        // Subscribe before the startup check so state changes arriving during
        // startup cannot be missed.
        sdbusplus::bus::match_t match(
            bus,
            std::format("type='signal',sender='{}',path='{}',interface='{}',"
                        "member='PropertiesChanged',arg0='{}'",
                        config.service, config.objectPath, kPropertiesInterface,
                        config.interface),
            [&](sdbusplus::message_t& msg) {
                if (msg.is_method_error())
                {
                    lg2::error("PropertiesChanged callback method error");
                    return;
                }
                try
                {
                    // Values of any other type are skipped and read as empty.
                    auto [iface, changed, invalidated] = msg.unpack<
                        std::string,
                        std::map<std::string, std::variant<std::string>>,
                        std::vector<std::string>>();
                    if (iface != config.interface)
                    {
                        return;
                    }
                    auto it = changed.find(config.property);
                    if (it != changed.end())
                    {
                        monitor.onPropertyChanged(
                            std::get<std::string>(it->second));
                    }
                    else if (std::ranges::contains(invalidated,
                                                   config.property))
                    {
                        monitor.onPropertyInvalidated();
                    }
                }
                catch (const std::exception& e)
                {
                    lg2::error("Failed to unpack PropertiesChanged: {ERROR}",
                               "ERROR", e.what());
                    monitor.onPropertyInvalidated();
                }
            });

        sdbusplus::bus::match_t nameOwnerMatch(
            bus,
            std::format("type='signal',sender='{}',path='{}',interface='{}',"
                        "member='NameOwnerChanged',arg0='{}'",
                        kDbusService, kDbusObjectPath, kDbusInterface,
                        config.service),
            [&](sdbusplus::message_t& msg) {
                if (msg.is_method_error())
                {
                    lg2::error("NameOwnerChanged callback method error");
                    return;
                }
                try
                {
                    auto [name, oldOwner, newOwner] =
                        msg.unpack<std::string, std::string, std::string>();
                    if (name == config.service && !newOwner.empty())
                    {
                        monitor.onServiceOwnerChanged();
                    }
                }
                catch (const std::exception& e)
                {
                    lg2::error("Failed to unpack NameOwnerChanged: {ERROR}",
                               "ERROR", e.what());
                }
            });

        if (!monitor.runStartup())
        {
            return 1;
        }

        if (const int rc = sd_notify(0, "READY=1"); rc < 0)
        {
            lg2::warning("sd_notify READY=1 failed with error {RC}", "RC", rc);
        }

        monitor.run();
        return 0;
    }
    catch (const std::exception& e)
    {
        lg2::error("{ERROR}", "ERROR", e.what(), "REDFISH_MESSAGE_ID",
                   std::string("OpenBMC.1.0.ServiceException"));
        return 2;
    }
}
