cmake_minimum_required(VERSION 3.18)

# Pick the board with -DPICO_BOARD=pico (RP2040, default) or pico2 (RP2350).
if (NOT DEFINED PICO_BOARD)
    set(PICO_BOARD pico CACHE STRING "Board type")
endif ()

include(pico_sdk_import.cmake)

project(pico_stream C CXX ASM)
set(CMAKE_C_STANDARD 11)

pico_sdk_init()

# --- JPEG decoder: bitbank2/JPEGDEC (Apache-2.0), pinned to a commit ---------
# Offline? Pass -DFETCHCONTENT_SOURCE_DIR_JPEGDEC=<path to a JPEGDEC checkout>.
include(FetchContent)
set(JPEGDEC_COMMIT ff585f2fd2bdc2c5776a368aaae818071e1b60a5)
FetchContent_Declare(jpegdec
    URL https://github.com/bitbank2/JPEGDEC/archive/${JPEGDEC_COMMIT}.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR no-cmake  # its CMakeLists.txt is for ESP-IDF; we only want the sources
)
FetchContent_MakeAvailable(jpegdec)

# --- firmware ---------------------------------------------------------------
add_executable(pico_stream
    src/main.c
    src/lcd.c
    src/proto.c
    src/jpeg_frame.c
    src/jpegdec_lib.c
    src/usb_descriptors.c
)

target_include_directories(pico_stream PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/src
    ${jpegdec_SOURCE_DIR}/src
)
target_compile_options(pico_stream PRIVATE -Wall -Wextra -Wno-unused-parameter)

# JPEGDEC: take its plain-C branch (no Arduino.h) and keep its warnings quiet.
set_source_files_properties(src/jpeg_frame.c src/jpegdec_lib.c PROPERTIES
    COMPILE_DEFINITIONS __MCUXPRESSO)
set_source_files_properties(src/jpegdec_lib.c PROPERTIES COMPILE_OPTIONS "-w")

# Fastest officially supported system clock (SDK feature, RP2040: 200 MHz and
# the SDK raises the core voltage to 1.15 V itself; RP2350: 150 MHz, the default).
# The SDK's clock setup is compiled into this target, so a target define is enough.
option(PICO_STREAM_FAST_CLOCK "Use the fastest officially supported system clock" OFF)
if (PICO_STREAM_FAST_CLOCK)
    target_compile_definitions(pico_stream PRIVATE PICO_USE_FASTEST_SUPPORTED_CLOCK=1)
endif ()

# Copy the whole program from flash to RAM at boot and run it from there.
# Code from flash goes through a 16 KB cache; the JPEG decoder alone is ~50 KB.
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
    hardware_spi
    hardware_dma
    tinyusb_device
)

# USB is ours (TinyUSB CDC), so the SDK's USB stdio must stay off.
pico_enable_stdio_usb(pico_stream 0)
pico_enable_stdio_uart(pico_stream 0)

pico_add_extra_outputs(pico_stream)
