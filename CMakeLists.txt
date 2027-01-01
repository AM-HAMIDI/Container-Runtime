# =========== Project setup ===========
cmake_minimum_required(VERSION 3.12)
project(ContainerRuntime_C VERSION 0.2.0 LANGUAGES C)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

# =========== External packages ===========
find_package(PkgConfig REQUIRED)
pkg_check_modules(JSONC REQUIRED IMPORTED_TARGET json-c)
pkg_check_modules(SECCOMP REQUIRED IMPORTED_TARGET libseccomp)
pkg_check_modules(SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)

# =========== Runtime code, shared by the executable and the tests ===========
file(GLOB_RECURSE RUNTIME_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
list(REMOVE_ITEM RUNTIME_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/main.c)

add_library(runtime STATIC ${RUNTIME_SOURCES})
target_include_directories(runtime PUBLIC
    src
    src/cli
    src/config_manager
    src/container
    src/debug
    src/network
    src/seccomp
    src/storage
    src/util
    src/verifier
)
target_compile_options(runtime PRIVATE -Wall -Wextra)
target_compile_definitions(runtime PRIVATE RUNTIME_VERSION="${PROJECT_VERSION}")
target_link_libraries(runtime PUBLIC PkgConfig::JSONC PkgConfig::SECCOMP PkgConfig::SYSTEMD)

# =========== Executable ===========
add_executable(${PROJECT_NAME} src/main.c)
target_link_libraries(${PROJECT_NAME} PRIVATE runtime)

# =========== Tests ===========
include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
