cmake_minimum_required(VERSION 3.18)

# Pick the board with -DPICO_BOARD=pico (RP2040, default) or pico2 (RP2350).
if (NOT DEFINED PICO_BOARD)
    set(PICO_BOARD pico CACHE STRING "Board type")
endif ()

include(pico_sdk_import.cmake)

# The release version. picotool shows it, the info reply sends it ("fw="), and
# release.ps1 names the zip after it.
project(pico_stream VERSION 1.1.0 LANGUAGES C CXX ASM)
set(CMAKE_C_STANDARD 11)

pico_sdk_init()

# --- firmware ---------------------------------------------------------------
add_executable(pico_stream
    src/main.c
    src/lcd.c
    src/proto.c
    src/jpeg_frame.c
    src/jpeg420.c
    src/jpeg420_m0.S
    src/usb_descriptors.c
)

target_include_directories(pico_stream PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/src
)
pico_set_program_version(pico_stream ${PROJECT_VERSION})
pico_set_program_url(pico_stream "https://github.com/Shannon-toppo/pico-stream")
target_compile_options(pico_stream PRIVATE -Wall -Wextra -Wno-unused-parameter)
# Damaged JPEGs can overflow the decoder's arithmetic; wrap like the assembly does.
set_source_files_properties(src/jpeg420.c test/jpeg420_portable.c PROPERTIES COMPILE_OPTIONS -fwrapv)

# Fastest officially supported system clock (SDK feature, RP2040: 200 MHz and
# the SDK raises the core voltage to 1.15 V itself; RP2350: 150 MHz, the default).
# The SDK's clock setup is compiled into this target, so a target define is enough.
option(PICO_STREAM_FAST_CLOCK "Use the fastest officially supported system clock" OFF)
if (PICO_STREAM_FAST_CLOCK)
    target_compile_definitions(pico_stream PRIVATE PICO_USE_FASTEST_SUPPORTED_CLOCK=1)
endif ()

# Copy the whole program from flash to RAM at boot and run it from there.
# Code from flash goes through a 16 KB cache (the JPEG inner loops are always in RAM).
option(PICO_STREAM_RUN_FROM_RAM "Run the program from RAM (copy_to_ram)" OFF)
if (PICO_STREAM_RUN_FROM_RAM)
    pico_set_binary_type(pico_stream copy_to_ram)
endif ()
target_link_options(pico_stream PRIVATE -Wl,--print-memory-usage)

target_link_libraries(pico_stream
    pico_stdlib
    pico_multicore
    pico_unique_id
    pico_bootrom
    hardware_clocks
    hardware_pio
    hardware_spi
    hardware_dma
    tinyusb_device
)

# USB is ours (TinyUSB CDC), so the SDK's USB stdio must stay off.
pico_enable_stdio_usb(pico_stream 0)
pico_enable_stdio_uart(pico_stream 0)

pico_add_extra_outputs(pico_stream)

# --- tests on the Pico itself (only built on request: --target device_test) --
# src/ must not be an include directory here: its tusb_config.h would replace
# the one of the SDK's USB stdio, and the Pico would no longer show up as a port.
add_executable(device_test EXCLUDE_FROM_ALL
    test/device_test.c
    test/jpeg420_portable.c
    src/jpeg420.c
    src/jpeg420_m0.S
)
target_link_libraries(device_test
    pico_stdlib
    hardware_clocks
    hardware_pio
    hardware_spi
    hardware_dma
)
if (PICO_STREAM_FAST_CLOCK)
    target_compile_definitions(device_test PRIVATE PICO_USE_FASTEST_SUPPORTED_CLOCK=1)
endif ()
if (PICO_STREAM_RUN_FROM_RAM)
    pico_set_binary_type(device_test copy_to_ram)
endif ()
pico_enable_stdio_usb(device_test 1)
pico_enable_stdio_uart(device_test 0)
pico_add_extra_outputs(device_test)
