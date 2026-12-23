cmake_minimum_required(VERSION 3.20.0)
list(APPEND EXTRA_ZEPHYR_MODULES "${CMAKE_CURRENT_SOURCE_DIR}/deps/ncs-zigbee")
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(epaper_test)
target_sources(app PRIVATE src/main.c src/screen.c src/meters.c src/radio.c src/status.c)
target_sources(app PRIVATE src/power_mode.c)

# Observe received beacons without changing the shared Nordic add-on. Rename
# only the platform implementation. ZBOSS still calls the usual entry point.
file(REAL_PATH "${CMAKE_CURRENT_SOURCE_DIR}/deps/ncs-zigbee/subsys" zigbee_subsys)
set_property(SOURCE "${zigbee_subsys}/osif/zb_nrf_transceiver.c"
    DIRECTORY "${zigbee_subsys}" APPEND PROPERTY COMPILE_DEFINITIONS
    zb_trans_get_next_packet=water_platform_get_next_packet)
target_sources(app PRIVATE src/beacons.c)
