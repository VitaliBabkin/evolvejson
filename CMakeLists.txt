cmake_minimum_required(VERSION 3.21)

project(evolvejson
    VERSION     0.1.0
    LANGUAGES   CXX
    DESCRIPTION "Header-only C++23 library for versioned JSON config files: schema migrations, atomic writes, versioned backups, key masking."
    HOMEPAGE_URL "https://github.com/VitaliBabkin/evolvejson"
)

option(EVOLVEJSON_BUILD_TESTS "Build GoogleTest unit tests" OFF)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

find_package(nlohmann_json CONFIG REQUIRED)

# ---------------------------------------------------------------------------
# Header-only library target
# ---------------------------------------------------------------------------
add_library(evolvejson INTERFACE)
add_library(evolvejson::evolvejson ALIAS evolvejson)

target_compile_features(evolvejson INTERFACE cxx_std_23)

target_include_directories(evolvejson INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

target_link_libraries(evolvejson INTERFACE nlohmann_json::nlohmann_json)

# ---------------------------------------------------------------------------
# Install + export for find_package(evolvejson CONFIG)
# ---------------------------------------------------------------------------
install(TARGETS evolvejson
    EXPORT evolvejsonTargets
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

install(DIRECTORY include/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.hpp"
)

install(EXPORT evolvejsonTargets
    NAMESPACE   evolvejson::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/evolvejson
    FILE        evolvejsonTargets.cmake
)

configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/evolvejson_config.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/evolvejsonConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/evolvejson
)

write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/evolvejsonConfigVersion.cmake"
    VERSION       ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/evolvejsonConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/evolvejsonConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/evolvejson
)

# ---------------------------------------------------------------------------
# Tests (opt-in)
# ---------------------------------------------------------------------------
if (EVOLVEJSON_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
