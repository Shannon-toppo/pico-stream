cmake_minimum_required(VERSION 3.18)

# Pick the board with -DPICO_BOARD=pico (RP2040, default) or pico2 (RP2350).
if (NOT DEFINED PICO_BOARD)
    set(PICO_BOARD pico CACHE STRING "Board type")
endif ()

include(pico_sdk_import.cmake)

project(pico_stream C CXX ASM)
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
target_compile_options(pico_stream PRIVATE -Wall -Wextra -Wno-unused-parameter)
# Damaged JPEGs can overflow the decoder's arithmetic; wrap like the assembly does.
set_source_files_properties(src/jpeg420.c PROPERTIES COMPILE_OPTIONS -fwrapv)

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
