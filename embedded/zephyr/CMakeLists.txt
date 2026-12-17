# Zephyr application: dhara ring buffer with thread + timer-ISR producers.
#   west build -b qemu_cortex_m3 embedded/zephyr && west build -t run
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(dhara_zephyr)

target_include_directories(app PRIVATE lib)
target_sources(app PRIVATE src/main.c lib/dhara_ring.c)
