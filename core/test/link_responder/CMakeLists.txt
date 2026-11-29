# Link responder (ADR 0004, 0019): core side of the UART protocol on the S3 with
# a simulated ride and presets in RAM, to test the dash against real hardware
# before the core firmware exists.
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(link_responder)
