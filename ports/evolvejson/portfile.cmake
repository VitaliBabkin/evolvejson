vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO            VitaliBabkin/evolvejson
    REF             v0.1.1
    SHA512          1e71d8b24c8df12e6385a0e8da1d3e407caefff4ab8794cd74bb44f71a44995c41374c3fcb1de7a94c1e3da179676265bf8fece02a232b102eb795a024734641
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
