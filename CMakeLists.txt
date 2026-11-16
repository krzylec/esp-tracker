cmake_minimum_required(VERSION 3.16)
# the Spotify tile was never registered: keep its component out of the build
set(EXCLUDE_COMPONENTS spotify)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
set(PROJECT_VER "0.36.0")
project(esp-tracker)
