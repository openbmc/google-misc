
#include "absl/flags/flag.h"
#include "absl/flags/parse.h"

#include "host_gpio_monitor_conf.hpp"

#include <systemd/sd-bus.h>
#include <systemd/sd-daemon.h>

#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/asio/connection.hpp>
#include <sdbusplus/asio/property.hpp>
#include <sdbusplus/bus.hpp>
#include <sdbusplus/bus/match.hpp>

#include <cstdint>
#include <format>
#include <functional>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>

ABSL_FLAG(std::string, host_label, "0",
          "Label for the host in question. Usually this is an integer.");

const constexpr char* OperatingSystemStateInactive =
    "xyz.openbmc_project.State.OperatingSystem.Status.OSStatus.Inactive";
const constexpr char* BareMetalActiveTargetTemplate =
    "gbmc-bare-metal-active@{}.target";

const constexpr char* SystemdService = "org.freedesktop.systemd1";
const constexpr char* SystemdManagerObject = "/org/freedesktop/systemd1";
const constexpr char* SystemdManagerInterface =
    "org.freedesktop.systemd1.Manager";

struct PropertyUpdate
{
    std::optional<std::string> value;
    bool invalidated = false;
};

/*
 * Parse a PropertiesChanged signal safely without requiring all unrelated
 * properties on the interface to match a fixed std::variant type list.
 */
PropertyUpdate parsePropertiesChanged(sdbusplus::message_t& message,
                                      std::string_view targetProp)
{
    PropertyUpdate update;
    sd_bus_message* m = message.get();
    const char* iface = nullptr;
    if (sd_bus_message_read_basic(m, 's', &iface) < 0)
    {
        return update;
    }

    if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0)
    {
        while (sd_bus_message_enter_container(m, 'e', "sv") > 0)
        {
            const char* key = nullptr;
            if (sd_bus_message_read_basic(m, 's', &key) < 0)
            {
                sd_bus_message_exit_container(m);
                break;
            }
            if (key != nullptr && std::string_view(key) == targetProp)
            {
                const char* contents = nullptr;
                char type = 0;
                if (sd_bus_message_peek_type(m, &type, &contents) > 0 &&
                    type == 'v' && contents != nullptr &&
                    std::string_view(contents) == "s")
                {
                    if (sd_bus_message_enter_container(m, 'v', "s") >= 0)
                    {
                        const char* val = nullptr;
                        if (sd_bus_message_read_basic(m, 's', &val) >= 0 &&
                            val != nullptr)
                        {
                            update.value = std::string(val);
                        }
                        sd_bus_message_exit_container(m);
                    }
                }
                else
                {
                    sd_bus_message_skip(m, "v");
                }
            }
            else
            {
                sd_bus_message_skip(m, "v");
            }
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
    }

    if (!update.value.has_value() &&
        sd_bus_message_enter_container(m, 'a', "s") >= 0)
    {
        const char* invProp = nullptr;
        while (sd_bus_message_read_basic(m, 's', &invProp) > 0)
        {
            if (invProp != nullptr && std::string_view(invProp) == targetProp)
            {
                update.invalidated = true;
            }
        }
        sd_bus_message_exit_container(m);
    }

    return update;
}

auto setUnitStatus(sdbusplus::asio::connection& bus, bool status,
                   const std::string& host_instance)
{
    auto method = bus.new_method_call(SystemdService, SystemdManagerObject,
                                      SystemdManagerInterface,
                                      status ? "StartUnit" : "StopUnit");
    method.append(std::format(BareMetalActiveTargetTemplate, host_instance),
                  "replace");

    return bus.call(method);
}

std::string getDbusStringProperty(
    sdbusplus::asio::connection& bus, const std::string& service,
    const std::string& objectPath, const std::string& interface,
    const std::string& property)
{
    auto method = bus.new_method_call(service.c_str(), objectPath.c_str(),
                                      "org.freedesktop.DBus.Properties", "Get");
    method.append(interface, property);
    return std::get<std::string>(
        bus.call(method).unpack<std::variant<std::string>>());
}

/*
 * This only gets called once on startup, before we report READY. It blocks
 * until the bare metal active target has finished starting if the host is
 * already running, so units ordered after us can rely on it.
 */
void checkPostCompleteStartup(sdbusplus::asio::connection& bus,
                              const std::string& host_instance)
{
    auto startupState = getDbusStringProperty(
        bus, std::format(DBUS_STARTUP_SERVICE_NAME, host_instance),
        std::format(DBUS_STARTUP_OBJECT_PATH, host_instance),
        DBUS_STARTUP_INTERFACE, DBUS_STARTUP_PROPERTY_NAME);
    lg2::info("Startup state ({PROP}) is {STATE}", "PROP",
              std::string_view(DBUS_STARTUP_PROPERTY_NAME), "STATE",
              startupState);
    if (startupState != DBUS_STARTUP_HOST_RUNNING_VALUE)
    {
        return;
    }

    if (std::string_view(DBUS_INTERFACE) !=
            std::string_view(DBUS_STARTUP_INTERFACE) ||
        std::string_view(DBUS_PROPERTY_NAME) !=
            std::string_view(DBUS_STARTUP_PROPERTY_NAME))
    {
        auto resetState = getDbusStringProperty(
            bus, std::format(DBUS_SERVICE_NAME, host_instance),
            std::format(DBUS_OBJECT_PATH, host_instance), DBUS_INTERFACE,
            DBUS_PROPERTY_NAME);
        lg2::info("Reset monitor state ({PROP}) is {STATE}", "PROP",
                  std::string_view(DBUS_PROPERTY_NAME), "STATE", resetState);
        if (resetState == DBUS_PROPERTY_HOST_IN_RESET_VALUE)
        {
            return;
        }
    }

    /* systemd sends JobRemoved to the caller that queued the job. */
    std::string job, result;
    sdbusplus::match match(
        static_cast<sdbusplus::bus_t&>(bus),
        std::format("type='signal',sender='{}',member='JobRemoved'",
                    SystemdService),
        [&](sdbusplus::message_t& msg) {
            auto [id, path, unit, res] =
                msg.unpack<uint32_t, sdbusplus::message::object_path,
                           std::string, std::string>();
            if (path.str == job)
            {
                result = res;
            }
        });
    job = setUnitStatus(bus, true, host_instance)
              .unpack<sdbusplus::message::object_path>()
              .str;
    while (result.empty())
    {
        if (!bus.process_discard())
        {
            bus.wait();
        }
    }
    if (result != "done")
    {
        throw std::runtime_error(
            std::format("Starting bare metal active target: {}", result));
    }
}

int main(int argc, char** argv)
{
    absl::ParseCommandLine(argc, argv);
    std::string host_label = absl::GetFlag(FLAGS_host_label);

    try
    {
        /* Setup connection to dbus. */
        boost::asio::io_context io;
        auto conn = sdbusplus::asio::connection(io);

        boost::asio::steady_timer retryTimer(io);
        std::string objectPath = std::format(DBUS_OBJECT_PATH, host_label);
        std::string targetUnit =
            std::format(BareMetalActiveTargetTemplate, host_label);

        /*
         * Latch reset assertions directly from PropertiesChanged so short
         * reset pulses cannot be cancelled by a debounce timer or a fast
         * transition back to Running. Keep the latch active until systemd
         * completes StopUnit(gbmc-bare-metal-active@<host>.target) and
         * re-enables host interfaces (KCS/BPC/IPMI).
         */
        bool resetLatched = false;
        bool stopInFlight = false;
        std::string activeStopJob;
        std::set<std::string> earlyCompletedJobs;

        try
        {
            auto sub =
                conn.new_method_call(SystemdService, SystemdManagerObject,
                                     SystemdManagerInterface, "Subscribe");
            conn.call(sub);
        }
        catch (const std::exception& e)
        {
            lg2::warning("systemd Subscribe failed: {ERR}", "ERR", e.what());
        }

        std::function<void()> triggerLatchedTeardown;
        triggerLatchedTeardown = [&]() {
            if (!resetLatched || stopInFlight)
            {
                return;
            }
            resetLatched = false;
            stopInFlight = true;
            activeStopJob.clear();
            earlyCompletedJobs.clear();

            lg2::info("Host reset latched; stopping {TARGET}", "TARGET",
                      targetUnit);

            conn.async_method_call(
                [&](const boost::system::error_code& ec,
                    const sdbusplus::message::object_path& jobPath) {
                    if (ec)
                    {
                        lg2::error("Failed to stop {TARGET}: {ERR}; retrying",
                                   "TARGET", targetUnit, "ERR", ec.message());
                        stopInFlight = false;
                        resetLatched = true;
                        retryTimer.expires_after(
                            std::chrono::milliseconds(100));
                        retryTimer.async_wait(
                            [&](const boost::system::error_code& waitEc) {
                                if (!waitEc)
                                {
                                    triggerLatchedTeardown();
                                }
                            });
                        return;
                    }

                    if (earlyCompletedJobs.erase(jobPath.str) > 0)
                    {
                        lg2::info(
                            "Stop job {JOB} for {TARGET} already completed; releasing reset latch",
                            "JOB", jobPath.str, "TARGET", targetUnit);
                        stopInFlight = false;
                        earlyCompletedJobs.clear();
                        triggerLatchedTeardown();
                        return;
                    }

                    activeStopJob = jobPath.str;
                    lg2::info("Queued stop job {JOB} for {TARGET}", "JOB",
                              activeStopJob, "TARGET", targetUnit);
                },
                SystemdService, SystemdManagerObject, SystemdManagerInterface,
                "StopUnit", targetUnit, "replace");
        };

        auto jobMatch = std::make_unique<sdbusplus::match>(
            static_cast<sdbusplus::bus_t&>(conn),
            std::format("type='signal',sender='{}',member='JobRemoved'",
                        SystemdService),
            [&](sdbusplus::message_t& msg) {
                if (!stopInFlight)
                {
                    return;
                }
                auto [id, path, unit, res] =
                    msg.unpack<uint32_t, sdbusplus::message::object_path,
                               std::string, std::string>();
                if (unit != targetUnit)
                {
                    return;
                }
                if (activeStopJob.empty())
                {
                    earlyCompletedJobs.insert(path.str);
                    return;
                }
                if (path.str == activeStopJob)
                {
                    lg2::info(
                        "Stop job {JOB} for {TARGET} finished ({RES}); releasing reset latch",
                        "JOB", activeStopJob, "TARGET", targetUnit, "RES", res);
                    activeStopJob.clear();
                    stopInFlight = false;
                    earlyCompletedJobs.clear();
                    if (res != "done")
                    {
                        resetLatched = true;
                        retryTimer.expires_after(
                            std::chrono::milliseconds(100));
                        retryTimer.async_wait(
                            [&](const boost::system::error_code& waitEc) {
                                if (!waitEc)
                                {
                                    triggerLatchedTeardown();
                                }
                            });
                        return;
                    }
                    triggerLatchedTeardown();
                }
            });

        auto match = std::make_unique<sdbusplus::match>(
            static_cast<sdbusplus::bus_t&>(conn),
            std::format(
                "type='signal',member='PropertiesChanged',path_namespace='"
                "{}',arg0namespace='{}'",
                objectPath, DBUS_INTERFACE),
            [&](sdbusplus::message_t& message) {
                if (message.is_method_error())
                {
                    lg2::error("eventHandler callback method error");
                    return;
                }

                PropertyUpdate update =
                    parsePropertiesChanged(message, DBUS_PROPERTY_NAME);
                if (update.value.has_value())
                {
                    lg2::info("Monitored property {PROP} changed to {STATE}",
                              "PROP", std::string_view(DBUS_PROPERTY_NAME),
                              "STATE", *update.value);
                    if (*update.value == DBUS_PROPERTY_HOST_IN_RESET_VALUE)
                    {
                        resetLatched = true;
                        triggerLatchedTeardown();
                    }
                    return;
                }

                if (update.invalidated)
                {
                    sdbusplus::asio::getProperty<std::string>(
                        conn, std::format(DBUS_SERVICE_NAME, host_label),
                        objectPath, DBUS_INTERFACE, DBUS_PROPERTY_NAME,
                        [&](const boost::system::error_code& ec,
                            const std::string& state) {
                            if (ec)
                            {
                                lg2::error(
                                    "Error reading invalidated property {PROP}",
                                    "PROP",
                                    std::string_view(DBUS_PROPERTY_NAME));
                                return;
                            }
                            if (state == DBUS_PROPERTY_HOST_IN_RESET_VALUE)
                            {
                                resetLatched = true;
                                triggerLatchedTeardown();
                            }
                        });
                }
            });

        /*
         * Check the host state at startup, now that state changes can no
         * longer be missed, and notify that the service is done starting up.
         */
        checkPostCompleteStartup(conn, host_label);
        sd_notify(0, "READY=1");

        io.run();
        return 0;
    }
    catch (const std::exception& e)
    {
        lg2::error(e.what(), "REDFISH_MESSAGE_ID",
                   std::string("OpenBMC.1.0.ServiceException"));

        return 2;
    }
    return 1;
}
