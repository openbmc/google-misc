project(
    'host_gpio_monitor',
    'cpp',
    version: '0.1',
    meson_version: '>=1.1.1',
    default_options: ['warning_level=3', 'werror=true', 'cpp_std=c++23'],
)

absls = ['flags', 'flags_internal', 'flags_parse']
libabsl_deps = []
foreach absl : absls
    libabsl_deps += dependency('absl_' + absl)
endforeach

executable(
    'host_gpio_monitor',
    'host_gpio_monitor.cpp',
    'main.cpp',
    implicit_include_directories: false,
    include_directories: include_directories('.'),
    dependencies: [
        dependency('libsystemd'),
        dependency('phosphor-logging'),
        dependency('sdbusplus'),
        libabsl_deps,
    ],
    install: true,
    install_dir: get_option('libexecdir'),
)

systemd = dependency('systemd')
systemunitdir = systemd.get_variable('systemd_system_unit_dir')

libexecdir = get_option('prefix') / get_option('libexecdir')

configure_file(
    configuration: {'BIN': libexecdir / 'host_gpio_monitor'},
    input: 'host-gpio-monitor@.service.in',
    output: 'host-gpio-monitor@.service',
    install_mode: 'rw-r--r--',
    install_dir: systemunitdir,
)

# Set up config file with the dbus information that needs to be monitored.
conf_data = configuration_data()
conf_data.set_quoted(
    'DBUS_SERVICE_NAME',
    get_option('host_monitor_service_name'),
)
conf_data.set_quoted('DBUS_OBJECT_PATH', get_option('host_monitor_object_path'))
conf_data.set_quoted('DBUS_INTERFACE', get_option('host_monitor_interface'))
conf_data.set_quoted('DBUS_PROPERTY_NAME', get_option('host_monitor_property'))
conf_data.set_quoted(
    'DBUS_PROPERTY_HOST_IN_RESET_VALUE',
    get_option('host_monitor_host_in_reset_value'),
)
conf_data.set_quoted(
    'DBUS_PROPERTY_HOST_RUNNING_VALUE',
    get_option('host_monitor_host_running_value'),
)
startup_service = get_option('host_monitor_startup_service_name')
if startup_service == ''
    startup_service = get_option('host_monitor_service_name')
endif
startup_object_path = get_option('host_monitor_startup_object_path')
if startup_object_path == ''
    startup_object_path = get_option('host_monitor_object_path')
endif
startup_interface = get_option('host_monitor_startup_interface')
if startup_interface == ''
    startup_interface = get_option('host_monitor_interface')
endif
startup_property = get_option('host_monitor_startup_property')
if startup_property == ''
    startup_property = get_option('host_monitor_property')
endif
startup_running_value = get_option('host_monitor_startup_running_value')
if startup_running_value == ''
    startup_running_value = get_option('host_monitor_host_running_value')
endif
conf_data.set_quoted('DBUS_STARTUP_SERVICE_NAME', startup_service)
conf_data.set_quoted('DBUS_STARTUP_OBJECT_PATH', startup_object_path)
conf_data.set_quoted('DBUS_STARTUP_INTERFACE', startup_interface)
conf_data.set_quoted('DBUS_STARTUP_PROPERTY_NAME', startup_property)
conf_data.set_quoted('DBUS_STARTUP_HOST_RUNNING_VALUE', startup_running_value)
configure_file(output: 'host_gpio_monitor_conf.hpp', configuration: conf_data)

if get_option('tests').allowed()
    gtest_dep = dependency('gtest', main: true, disabler: true, required: false)
    gmock_dep = dependency('gmock', disabler: true, required: false)
    if not gtest_dep.found() or not gmock_dep.found()
        gtest_proj = import('cmake').subproject(
            'googletest',
            cmake_options: ['-DCMAKE_CXX_FLAGS=-Wno-pedantic'],
            required: false,
        )
        if gtest_proj.found()
            gtest_dep = declare_dependency(
                dependencies: [
                    dependency('threads'),
                    gtest_proj.dependency('gtest'),
                    gtest_proj.dependency('gtest_main'),
                ],
            )
            gmock_dep = gtest_proj.dependency('gmock')
        else
            assert(not get_option('tests').allowed(), 'Googletest is required')
        endif
    endif

    test(
        'host_gpio_monitor_test',
        executable(
            'host_gpio_monitor_test',
            'host_gpio_monitor.cpp',
            'test/host_gpio_monitor_test.cpp',
            implicit_include_directories: false,
            include_directories: include_directories('.'),
            dependencies: [
                dependency('phosphor-logging'),
                gtest_dep,
                gmock_dep,
            ],
        ),
    )
endif
