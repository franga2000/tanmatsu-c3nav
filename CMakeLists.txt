cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(application)

# The zlib that robotman2412/pax-codecs vendors uses K&R function definitions, which the ESP-IDF v6 compiler rejects under -Werror=old-style-definition (the launcher does the same).
foreach(zlib_target zlib zlibstatic)
    if(TARGET ${zlib_target})
        target_compile_options(${zlib_target} PRIVATE -Wno-error=old-style-definition -Wno-error=implicit-fallthrough)
    endif()
endforeach()
