cmake_minimum_required(VERSION 3.16)

# Seconds since 1970 (UTC) at configure time: the clock's fallback when the RTC has lost its time.
string(TIMESTAMP WATCH_BUILD_EPOCH "%s" UTC)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp-watch)
