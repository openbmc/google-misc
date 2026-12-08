
#include "absl/flags/flag.h"
#include "absl/flags/parse.h"

#include "host_gpio_monitor_conf.hpp"

#include <systemd/sd-daemon.h>

#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/bus.hpp>
#include <sdbusplus/bus/match.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <format>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

ABSL_FLAG(std::string, host_label, "0",
          "Label for the host in question. Usually this is an integer.");

const constexpr char* BareMetalActiveTargetTemplate =
    "gbmc-bare-metal-active@{}.target";

const constexpr char* SystemdService = "org.freedesktop.systemd1";
const constexpr char* SystemdManagerObject = "/org/freedesktop/systemd1";
const constexpr char* SystemdManagerInterface =
    "org.freedesktop.systemd1.Manager";

const constexpr char* PropertiesInterface = "org.freedesktop.DBus.Properties";

const constexpr auto StopRetryMin = std::chrono::milliseconds(100);
const constexpr auto StopRetryMax = std::chrono::seconds(10);

std::string getStringProperty(sdbusplus::bus_t& bus, const std::string& service,
                              const std::string& objectPath,
                              const std::string& interface,
                              const std::string& property)
{
    auto method = bus.new_method_call(service.c_str(), objectPath.c_str(),
                                      PropertiesInterface, "Get");
    method.append(interface, property);
    return std::get<std::string>(
        bus.call(method).unpack<std::variant<std::string>>());
}

/*
 * Queues a start or stop job for the bare metal active target and blocks
 * until systemd is done with it. Returns the result of the job. Other signals
 * keep getting dispatched in the meantime, so their handlers must not queue
 * jobs of their own.
 */
std::string runTargetJob(sdbusplus::bus_t& bus, const std::string& target,
                         bool start)
{
    /* systemd sends JobRemoved to the caller that queued the job. */
    std::string job, result;
    sdbusplus::bus::match_t match(
        bus,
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
    auto method = bus.new_method_call(SystemdService, SystemdManagerObject,
                                      SystemdManagerInterface,
                                      start ? "StartUnit" : "StopUnit");
    method.append(target, "replace");
    job = bus.call(method).unpack<sdbusplus::message::object_path>().str;
    while (result.empty())
    {
        if (!bus.process_discard())
        {
            bus.wait();
        }
    }
    return result;
}

/*
 * This only gets called once on startup, before we report READY. It blocks
 * until the bare metal active target has finished starting if the host is
 * already running, so units ordered after us can rely on it.
 */
void checkPostCompleteStartup(sdbusplus::bus_t& bus, const std::string& host,
                              const std::string& target)
{
    auto startupState =
        getStringProperty(bus, std::format(DBUS_STARTUP_SERVICE_NAME, host),
                          std::format(DBUS_STARTUP_OBJECT_PATH, host),
                          DBUS_STARTUP_INTERFACE, DBUS_STARTUP_PROPERTY_NAME);
    lg2::info("Startup state ({PROP}) is {STATE}", "PROP",
              std::string_view(DBUS_STARTUP_PROPERTY_NAME), "STATE",
              startupState);
    if (startupState != DBUS_STARTUP_HOST_RUNNING_VALUE)
    {
        return;
    }

    /* The startup property can be a different one, it must agree. */
    auto resetState =
        getStringProperty(bus, std::format(DBUS_SERVICE_NAME, host),
                          std::format(DBUS_OBJECT_PATH, host), DBUS_INTERFACE,
                          DBUS_PROPERTY_NAME);
    if (resetState == DBUS_PROPERTY_HOST_IN_RESET_VALUE)
    {
        lg2::info("Host is in reset ({PROP})", "PROP",
                  std::string_view(DBUS_PROPERTY_NAME));
        return;
    }

    auto result = runTargetJob(bus, target, true);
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
        auto bus = sdbusplus::bus::new_default();

        std::string service = std::format(DBUS_SERVICE_NAME, host_label);
        std::string objectPath = std::format(DBUS_OBJECT_PATH, host_label);
        std::string target =
            std::format(BareMetalActiveTargetTemplate, host_label);

        /*
         * A reset is latched from the signal itself and only handled by the
         * loop below, so a reset pulse that is over by the time we look still
         * stops the target, and one seen while a job is running is not lost.
         */
        bool resetPending = false;
        bool readPending = false;
        sdbusplus::bus::match_t match(
            bus,
            std::format("type='signal',sender='{}',path='{}',interface='{}',"
                        "member='PropertiesChanged',arg0='{}'",
                        service, objectPath, PropertiesInterface,
                        DBUS_INTERFACE),
            [&](sdbusplus::message_t& msg) {
                /* Values of any other type are read as an empty string. */
                auto [iface, changed, invalidated] =
                    msg.unpack<std::string,
                               std::map<std::string, std::variant<std::string>>,
                               std::vector<std::string>>();
                if (iface != DBUS_INTERFACE)
                {
                    return;
                }
                auto it = changed.find(DBUS_PROPERTY_NAME);
                if (it != changed.end())
                {
                    const auto& state = std::get<std::string>(it->second);
                    lg2::info("Monitored property {PROP} changed to {STATE}",
                              "PROP", std::string_view(DBUS_PROPERTY_NAME),
                              "STATE", state);
                    resetPending |= state == DBUS_PROPERTY_HOST_IN_RESET_VALUE;
                }
                else if (std::ranges::contains(invalidated, DBUS_PROPERTY_NAME))
                {
                    readPending = true;
                }
            });

        /*
         * Check the host state at startup, now that state changes can no
         * longer be missed, and notify that the service is done starting up.
         */
        checkPostCompleteStartup(bus, host_label, target);
        sd_notify(0, "READY=1");

        auto retry = StopRetryMin;
        while (true)
        {
            if (readPending)
            {
                readPending = false;
                resetPending |=
                    getStringProperty(bus, service, objectPath, DBUS_INTERFACE,
                                      DBUS_PROPERTY_NAME) ==
                    DBUS_PROPERTY_HOST_IN_RESET_VALUE;
            }
            if (!resetPending)
            {
                if (!bus.process_discard())
                {
                    bus.wait();
                }
                continue;
            }

            lg2::info("Host reset, stopping {TARGET}", "TARGET", target);
            std::string result;
            try
            {
                /* A reset seen from here on needs another stop. */
                resetPending = false;
                result = runTargetJob(bus, target, false);
            }
            catch (const std::exception& e)
            {
                result = e.what();
            }
            if (result == "done")
            {
                retry = StopRetryMin;
                continue;
            }
            lg2::error("Failed to stop {TARGET}: {RESULT}", "TARGET", target,
                       "RESULT", result);
            resetPending = true;
            std::this_thread::sleep_for(retry);
            retry =
                std::min<std::chrono::milliseconds>(retry * 2, StopRetryMax);
        }
    }
    catch (const std::exception& e)
    {
        lg2::error(e.what(), "REDFISH_MESSAGE_ID",
                   std::string("OpenBMC.1.0.ServiceException"));

        return 2;
    }
    return 1;
}
