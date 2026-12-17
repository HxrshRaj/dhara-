cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(dhara_ring_test)

target_include_directories(app PRIVATE ../../lib)
target_sources(app PRIVATE src/test_ring.c ../../lib/dhara_ring.c)
