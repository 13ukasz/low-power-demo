cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(low_power_demo)

target_sources(app PRIVATE
    src/main.c
    src/ble/ble_service.c
    src/sensors/sensor_manager.c
    src/storage/data_store.c
)

target_include_directories(app PRIVATE src)
