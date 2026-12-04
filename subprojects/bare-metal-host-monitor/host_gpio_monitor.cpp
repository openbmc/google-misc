
#include "absl/flags/flag.h"
#include "absl/flags/parse.h"

#include "host_gpio_monitor_conf.hpp"

#include <systemd/sd-daemon.h>

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/asio/connection.hpp>
#include <sdbusplus/asio/property.hpp>
#include <sdbusplus/bus.hpp>
#include <sdbusplus/bus/match.hpp>

#include <chrono>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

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

const constexpr int StartupGetPropertyMaxAttempts = 20;
const constexpr auto StartupGetPropertyRetryDelay =
    std::chrono::milliseconds(250);

struct StartupJobState
{
    std::optional<std::string> jobPath;
    std::unordered_map<std::string, std::string> completedJobs;
    std::unique_ptr<sdbusplus::match> match;
    bool finished = false;
};

void setUnitStatus(sdbusplus::asio::connection& bus, bool status,
                   const std::string& host_instance)
{
    auto method = bus.new_method_call(SystemdService, SystemdManagerObject,
                                      SystemdManagerInterface,
                                      status ? "StartUnit" : "StopUnit");
    method.append(std::format(BareMetalActiveTargetTemplate, host_instance),
                  "replace");

    bus.call(method);
}

void finishStartupJob(StartupJobState& state, boost::asio::io_context& io,
                      sdbusplus::asio::connection& conn, int& exitCode, bool ok)
{
    if (state.finished)
    {
        return;
    }
    state.finished = true;

    if (ok)
    {
        sd_notify(0, "READY=1");
        boost::asio::post(io, [&state, &conn]() {
            state.match.reset();
            state.completedJobs.clear();
            conn.async_method_call([](const boost::system::error_code&) {},
                                   SystemdService, SystemdManagerObject,
                                   SystemdManagerInterface, "Unsubscribe");
        });
    }
    else
    {
        exitCode = 2;
        io.stop();
    }
}

void handleStartupJobResult(StartupJobState& state, boost::asio::io_context& io,
                            sdbusplus::asio::connection& conn,
                            const std::string& target, int& exitCode,
                            const std::string& result)
{
    if (result == "done" || result == "canceled")
    {
        lg2::info("Startup activation of {TARGET} finished: {RESULT}", "TARGET",
                  target, "RESULT", result);
        finishStartupJob(state, io, conn, exitCode, true);
    }
    else
    {
        lg2::error("Startup activation of {TARGET} failed: {RESULT}", "TARGET",
                   target, "RESULT", result);
        finishStartupJob(state, io, conn, exitCode, false);
    }
}

void activateTargetAndNotify(StartupJobState& state,
                             boost::asio::io_context& io,
                             sdbusplus::asio::connection& conn,
                             const std::string& host_instance, int& exitCode)
{
    std::string target =
        std::format(BareMetalActiveTargetTemplate, host_instance);

    conn.async_method_call(
        [&state, &io, &conn, target,
         &exitCode](const boost::system::error_code& ec) {
            if (ec)
            {
                lg2::error("Failed to subscribe to systemd signals: {ERR}",
                           "ERR", ec.message());
                finishStartupJob(state, io, conn, exitCode, false);
                return;
            }

            state.match = std::make_unique<sdbusplus::match>(
                static_cast<sdbusplus::bus_t&>(conn),
                std::format("type='signal',sender='{}',path='{}',interface='{}'"
                            ",member='JobRemoved'",
                            SystemdService, SystemdManagerObject,
                            SystemdManagerInterface),
                [&state, &io, &conn, target,
                 &exitCode](sdbusplus::message_t& msg) {
                    if (msg.is_method_error() || state.finished)
                    {
                        return;
                    }
                    try
                    {
                        uint32_t id = 0;
                        sdbusplus::message::object_path job;
                        std::string unit;
                        std::string result;
                        msg.read(id, job, unit, result);
                        if (state.jobPath && *state.jobPath == job.str)
                        {
                            handleStartupJobResult(state, io, conn, target,
                                                   exitCode, result);
                        }
                        else if (!state.jobPath)
                        {
                            state.completedJobs.emplace(job.str, result);
                        }
                    }
                    catch (const std::exception& e)
                    {
                        lg2::error("Failed to parse JobRemoved signal: {ERR}",
                                   "ERR", e.what());
                    }
                });

            conn.async_method_call(
                [&state, &io, &conn, target,
                 &exitCode](const boost::system::error_code& startEc,
                            const sdbusplus::message::object_path& job) {
                    if (startEc)
                    {
                        lg2::error("Failed to start {TARGET}: {ERR}", "TARGET",
                                   target, "ERR", startEc.message());
                        finishStartupJob(state, io, conn, exitCode, false);
                        return;
                    }
                    if (auto it = state.completedJobs.find(job.str);
                        it != state.completedJobs.end())
                    {
                        handleStartupJobResult(state, io, conn, target,
                                               exitCode, it->second);
                        return;
                    }
                    state.jobPath = job.str;
                },
                SystemdService, SystemdManagerObject, SystemdManagerInterface,
                "StartUnit", target, std::string("replace"));
        },
        SystemdService, SystemdManagerObject, SystemdManagerInterface,
        "Subscribe");
}

void checkPostComplete(sdbusplus::asio::connection& bus,
                       const std::string& state, bool action,
                       const std::string& host_instance)
{
    sdbusplus::asio::getProperty<std::string>(
        bus, std::format(DBUS_SERVICE_NAME, host_instance),
        std::format(DBUS_OBJECT_PATH, host_instance), DBUS_INTERFACE,
        DBUS_PROPERTY_NAME,
        [&bus, host_instance, state,
         action](const boost::system::error_code& ec,
                 const std::string& postCompleteState) {
            if (ec)
            {
                lg2::error("Error when checking Post Complete GPIO state");
                return;
            }

            lg2::info("Post Complete state is {STATE}", "STATE",
                      postCompleteState);

            /*
             * If the host OS is running (e.g. OperatingSystemState is Standby),
             * enable the bare-metal-active systemd target.
             * If the host CPU is in reset (e.g. OperatingSystemState is
             * Inactive), no-op cause IPMI is enabled by default.
             */
            if (postCompleteState == state)
            {
                setUnitStatus(bus, action, host_instance);
            }
        });
}

/* This only gets called once on startup. */
void checkPostCompleteStartup(
    StartupJobState& startupState, boost::asio::io_context& io,
    sdbusplus::asio::connection& bus, boost::asio::steady_timer& retryTimer,
    const std::string& host_instance, int& exitCode, int attempt = 1)
{
    sdbusplus::asio::getProperty<std::string>(
        bus, std::format(DBUS_SERVICE_NAME, host_instance),
        std::format(DBUS_OBJECT_PATH, host_instance), DBUS_INTERFACE,
        DBUS_PROPERTY_NAME,
        [&startupState, &io, &bus, &retryTimer, host_instance, &exitCode,
         attempt](const boost::system::error_code& ec,
                  const std::string& postCompleteState) {
            if (ec)
            {
                if (attempt < StartupGetPropertyMaxAttempts)
                {
                    lg2::warning(
                        "Error checking Post Complete GPIO state (attempt "
                        "{ATTEMPT}/{MAX}): {ERR}",
                        "ATTEMPT", attempt, "MAX",
                        StartupGetPropertyMaxAttempts, "ERR", ec.message());
                    retryTimer.expires_after(StartupGetPropertyRetryDelay);
                    retryTimer.async_wait(
                        [&startupState, &io, &bus, &retryTimer, host_instance,
                         &exitCode,
                         attempt](const boost::system::error_code& timerEc) {
                            if (timerEc)
                            {
                                return;
                            }
                            checkPostCompleteStartup(startupState, io, bus,
                                                     retryTimer, host_instance,
                                                     exitCode, attempt + 1);
                        });
                    return;
                }
                lg2::error("Error when checking Post Complete GPIO state after "
                           "{MAX} attempts: {ERR}",
                           "MAX", StartupGetPropertyMaxAttempts, "ERR",
                           ec.message());
                exitCode = 2;
                io.stop();
                return;
            }

            lg2::info("Post Complete state is {STATE}", "STATE",
                      postCompleteState);

            /*
             * If the host OS is running (e.g. OperatingSystemState is Standby),
             * start gbmc-bare-metal-active and wait for it to finish before
             * notifying systemd that startup is complete.
             */
            if (postCompleteState == DBUS_PROPERTY_HOST_RUNNING_VALUE)
            {
                activateTargetAndNotify(startupState, io, bus, host_instance,
                                        exitCode);
                return;
            }

            sd_notify(0, "READY=1");
        });
}

/* Gets called when a GPIO state change is detected. */
void checkPostCompleteEvent(sdbusplus::asio::connection& bus,
                            const std::string& host_instance)
{
    checkPostComplete(bus, DBUS_PROPERTY_HOST_IN_RESET_VALUE, false,
                      host_instance);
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
        int exitCode = 0;

        /*
         * Set up an event handler to process Post Complete GPIO state changes
         * before checking the initial state so transitions are not missed.
         */
        boost::asio::steady_timer filterTimer(io);
        boost::asio::steady_timer startupRetryTimer(io);
        StartupJobState startupState;

        /*
         * Prepare object path we want to monitor, substituting in the host
         * label, if needed.
         */
        std::string objectPath = std::format(DBUS_OBJECT_PATH, host_label);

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

                /*
                 * This implicitly cancels the timer, if it's already pending.
                 * If there's a burst of events within a short period, we want
                 * to handle them all at once. So, we will wait this long for no
                 * more events to occur, before processing them.
                 */
                filterTimer.expires_from_now(std::chrono::milliseconds(100));

                filterTimer.async_wait(
                    [&](const boost::system::error_code& ec) {
                        if (ec == boost::asio::error::operation_aborted)
                        {
                            /* we were canceled */
                            return;
                        }
                        if (ec)
                        {
                            lg2::error("timer error");
                            return;
                        }

                        /*
                         * Stop the bare metal active target if the post
                         * complete got deasserted.
                         */
                        checkPostCompleteEvent(conn, host_label);
                    });
            });

        /*
         * Check host OS state at startup and wait for gbmc-bare-metal-active
         * (if needed) before sending READY=1.
         */
        checkPostCompleteStartup(startupState, io, conn, startupRetryTimer,
                                 host_label, exitCode);

        io.run();
        return exitCode;
    }
    catch (const std::exception& e)
    {
        lg2::error(e.what(), "REDFISH_MESSAGE_ID",
                   std::string("OpenBMC.1.0.ServiceException"));

        return 2;
    }
    return 1;
}
