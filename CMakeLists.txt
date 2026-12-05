cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Start with the app and PlatformIO support. ESP-IDF pulls in their dependencies.
set(COMPONENTS main __pio_env)
project(human_camera)
