vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO            VitaliBabkin/evolvejson
    REF             v0.1.0
    SHA512          c3a3ad7f709122a5039e53db0449fd14271efcff93c8027e6047cb0d7808c30592d923357ef7cabd40e226010e52ed4882b937e501d939ff2036c398c6e46672
    HEAD_REF        main
)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        -DEVOLVEJSON_BUILD_TESTS=OFF
)

vcpkg_cmake_install()

vcpkg_cmake_config_fixup(PACKAGE_NAME evolvejson CONFIG_PATH lib/cmake/evolvejson)

# Header-only: no compiled artefacts to ship.
file(REMOVE_RECURSE
    "${CURRENT_PACKAGES_DIR}/debug"
    "${CURRENT_PACKAGES_DIR}/lib"
    "${CURRENT_PACKAGES_DIR}/bin"
)

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE")

file(INSTALL "${CMAKE_CURRENT_LIST_DIR}/usage"
     DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}")
