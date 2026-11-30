# Copyright (c) 2026 Luca Machiedo
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

cmake_minimum_required(VERSION 3.16)
project(vortex_profiling_tools LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_BUILD_TYPE Release)
if(NOT TRACY_SOURCE)
  message(FATAL_ERROR "Pass -DTRACY_SOURCE=/path/to/patched/tracy")
endif()
# Only the server and two command-line tools. No vendor.cmake, GUI, network
# dependencies, disassembler, or parallel-sort library.
add_library(TracyCapstone INTERFACE)
add_library(libzstd INTERFACE)
target_link_libraries(libzstd INTERFACE zstd)
add_library(ppq INTERFACE)
add_library(PPQSort::PPQSort ALIAS ppq)
include(${TRACY_SOURCE}/cmake/server.cmake)
add_executable(tracy-csvexport ${TRACY_SOURCE}/csvexport/src/csvexport.cpp ${TRACY_SOURCE}/getopt/getopt.c)
add_executable(tracy-capture ${TRACY_SOURCE}/capture/src/capture.cpp)
foreach(tool tracy-csvexport tracy-capture)
  target_link_libraries(${tool} PRIVATE TracyServer pthread dl)
endforeach()
