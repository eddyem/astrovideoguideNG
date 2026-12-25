cmake_minimum_required(VERSION 3.16)
set(PROJ astrovideoguide)

project(${PROJ} VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# options
option(USE_SEP "Enable SEP (Source Extractor as a Library) support if installed" ON)
option(DEBUG "Enable debug flags and DBG() macros" OFF)

# common definitions for all (with plugins)
add_definitions(
    -D_GNU_SOURCE
    -D_DEFAULT_SOURCE
)

if(DEBUG)
    set(CMAKE_VERBOSE_MAKEFILE ON)
    add_definitions(-DEBUG)
    add_compile_options(-Wall -Wextra -Werror -O0 -g3 -pedantic-errors)
else()
    add_compile_options(-Wall -Wextra -O2)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(USEFULL_MACROS REQUIRED IMPORTED_TARGET usefull_macros)
pkg_check_modules(CCDCAPTURE REQUIRED IMPORTED_TARGET ccdcapture)


find_library(DL_LIB dl REQUIRED)
find_library(M_LIB m REQUIRED)

find_package(Threads REQUIRED)

if(USE_SEP)
    find_path(SEP_INCLUDE_DIR sep.h)
    find_library(SEP_LIBRARY sep)
    if(SEP_INCLUDE_DIR AND SEP_LIBRARY)
        message(STATUS "Found SEP: ${SEP_LIBRARY}")
        add_compile_definitions(HAVE_SEP)
    else()
        message(STATUS "SEP not found; building with built-in star detector")
    endif()
endif()

include_directories(${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)

set(SOURCES
    src/main.c
    src/cmdlnopts.c
    src/plugin_mgr.c
    src/cam_client.c
    src/tracker.c
)

# Main guider daemon
add_executable(${PROJ} ${SOURCES})

link_directories(
    ${USEFULL_MACROS_LIBRARY_DIRS}
    ${CCDCAPTURE_LIBRARY_DIRS}
)

target_link_libraries(${PROJ} PRIVATE
    PkgConfig::USEFULL_MACROS
    PkgConfig::CCDCAPTURE
    Threads::Threads
    ${DL_LIB}
    ${M_LIB}
)

if(USE_SEP AND SEP_INCLUDE_DIR AND SEP_LIBRARY)
    target_include_directories(${PROJ} PRIVATE ${SEP_INCLUDE_DIR})
    target_link_libraries(${PROJ} PRIVATE ${SEP_LIBRARY})
endif()

# Example actuator plugin (for `astar` plugin of ccd_capture)
add_library(guide_astar SHARED plugins/guide_astar.c)
target_include_directories(guide_astar PRIVATE src)
target_link_libraries(guide_astar PRIVATE
    PkgConfig::USEFULL_MACROS
    PkgConfig::CCDCAPTURE
    ${M_LIB}
)
# Create second distinct .so target so dlopen isolates static state when loaded twice
add_library(guide_astar_tel SHARED plugins/guide_astar.c)
target_include_directories(guide_astar_tel PRIVATE src)
target_link_libraries(guide_astar_tel PRIVATE
    PkgConfig::USEFULL_MACROS
    PkgConfig::CCDCAPTURE
    ${M_LIB}
)


install(TARGETS ${PROJ} guide_astar guide_astar_tel
        RUNTIME DESTINATION bin
        LIBRARY DESTINATION lib/guiderd
)

