cmake_minimum_required(VERSION 3.18)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT DEFINED DMOD_MODULE_VERSION)
    set(DMOD_MODULE_VERSION "0.1" CACHE STRING "DMOD module version")
endif()

set(DMOD_MODE "DMOD_MODULE" CACHE STRING "DMOD build mode")
set(DMOD_BUILD_TESTS OFF CACHE BOOL "Build tests")
set(DMOD_BUILD_EXAMPLES OFF CACHE BOOL "Build examples")
set(DMOD_BUILD_TOOLS OFF CACHE BOOL "Build tools")
set(DMOD_BUILD_TEMPLATES OFF CACHE BOOL "Build templates")
option(DMOD_USE_INSTALLED_SDK "Use an installed dmod-dev SDK when available" ON)

# Explicit source paths take precedence over an installed SDK. Resolve DMOD
# before project() so DMOD_TOOLS_NAME can select the compiler in either flow.
set(_dmod_installed_sdk FALSE)
if(DMOD_USE_INSTALLED_SDK AND DMOD_MODE STREQUAL "DMOD_MODULE"
        AND NOT DMOD_DIR AND NOT FETCHCONTENT_SOURCE_DIR_DMOD)
    find_package(dmod CONFIG QUIET)
    if(dmod_FOUND)
        set(_dmod_installed_sdk TRUE)
    endif()
endif()

if(NOT _dmod_installed_sdk)
    if(DEFINED DMOD_DIR AND NOT "${DMOD_DIR}" STREQUAL "")
        set(FETCHCONTENT_SOURCE_DIR_DMOD "${DMOD_DIR}" CACHE PATH "" FORCE)
    endif()
    include(FetchContent)
    FetchContent_Declare(
        dmod
        GIT_REPOSITORY https://github.com/choco-technologies/dmod.git
        GIT_TAG        develop
    )
    FetchContent_MakeAvailable(dmod)
endif()

project(dmcurl VERSION ${DMOD_MODULE_VERSION}
    DESCRIPTION "dmcurl DMOD library module"
    LANGUAGES C CXX)

if(NOT _dmod_installed_sdk)
    set(DMOD_DIR "${dmod_SOURCE_DIR}" CACHE PATH "DMOD source directory")
    set(DMOD_SCRIPTS_DIR "${DMOD_DIR}/scripts" CACHE PATH "DMOD scripts directory")
    include("${DMOD_DIR}/paths.cmake")
    dmod_setup_external_module()
endif()

# Name of the module
set(DMOD_MODULE_NAME        dmcurl)

# Author (should be string)
set(DMOD_AUTHOR_NAME        "Patryk Kubiak")

# Stack size for the module (should be integer)
set(DMOD_STACK_SIZE         16384)

# Path to the .dmr file - enables release package creation in build/packages/
set(DMOD_DMR_PATH           ${CMAKE_CURRENT_SOURCE_DIR}/dmcurl.dmr)

# List of MAL interfaces implemented by this module (leave empty if none)
set(DMOD_MAL_IMPLS          )

# List of DIF interfaces implemented by this module (leave empty if none)
set(DMOD_DIF_IMPLS          )

# The built-in platform (dmtcp + dmdns + dmrng) can be left out; the application
# then supplies its own with dmcurl_set_platform() before the first transfer.
option(DMCURL_WITH_DMTCP "Build the built-in dmtcp/dmdns platform" ON)
set(DMCURL_DEFAULT_CA_FILE "/etc/ssl/cert.pem" CACHE STRING
    "CA bundle used for HTTPS when DMCURLOPT_CAINFO is not set")

if(DMCURL_WITH_DMTCP)
    set(DMCURL_PLATFORM_SOURCE src/dmcurl_net.c)
else()
    set(DMCURL_PLATFORM_SOURCE src/dmcurl_net_none.c)
endif()

#
#   dmod_add_library - create a library module
#   it has the same signature as add_library
#   and can be used in the same way after the creation
#   (for example, to link libraries)
#
dmod_add_library(${DMOD_MODULE_NAME} ${DMOD_MODULE_VERSION}
    # List of source files - can include C and C++ files
    src/dmcurl.c
    ${DMCURL_PLATFORM_SOURCE}
)

target_include_directories(${DMOD_MODULE_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(${DMOD_MODULE_NAME} PRIVATE
    DMCURL_DEFAULT_CA_FILE="${DMCURL_DEFAULT_CA_FILE}"
)

target_include_directories(${DMOD_MODULE_NAME}_if INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# The HTTP/HTTPS engine is dmhttp (redirects, chunked framing, deadlines,
# verified TLS through dmtls); dmcurl is the libcurl-style facade on top of
# it. Listing it here puts it in dmcurl.dmd, so dmf-get installs it together
# with dmcurl - the same way dmdns is pulled in by the modules that use it.
set(DMCURL_LINK_MODULES dmhttp dmtls dmosi)
if(DMCURL_WITH_DMTCP)
    list(APPEND DMCURL_LINK_MODULES dmtcp dmdns dmip dmroute dmnetif)
endif()

# TLS needs strong entropy and dmtls has no implicit source. The hardware RNG
# driver (dmrng) is released per CPU family, so the built-in platform uses it only
# where it exists; elsewhere HTTPS needs dmcurl_set_platform() with an entropy
# callback (plain HTTP works regardless).
set(DMCURL_DMRNG_FAMILIES stm32f4 stm32f7 esp32s3)
if(NOT DMOD_CPU_FAMILY AND DMOD_TOOLS_NAME MATCHES "/esp32s3$")
    # The release builds are per architecture and do not set DMOD_CPU_FAMILY;
    # for the ESP32-S3 the architecture is the family. Without this the module
    # was built with no entropy source and HTTPS failed on the board.
    set(DMOD_CPU_FAMILY esp32s3)
endif()
if(DMCURL_WITH_DMTCP AND DMOD_CPU_FAMILY IN_LIST DMCURL_DMRNG_FAMILIES)
    list(APPEND DMCURL_LINK_MODULES dmrng)
    target_compile_definitions(${DMOD_MODULE_NAME} PRIVATE DMCURL_WITH_DMRNG=1)
endif()

dmod_link_modules(${DMOD_MODULE_NAME} ${DMCURL_LINK_MODULES})

enable_testing()
add_subdirectory(tests)
