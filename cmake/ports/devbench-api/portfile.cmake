# devbench-api — header-only cross-plugin API for SKSE consumers.
# Mirrors the SkyrimVRESL port: installs the LGPL API header + its companion .cpp
# (compiled into the consumer via the config's INTERFACE_SOURCES).
#
# Pinned to a published commit. devbench-api isn't in the official vcpkg registry, so
# consumers add this directory to VCPKG_OVERLAY_PORTS (see README). To ship a newer API
# revision, bump REF to the new commit and SHA512 to its archive hash.

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO alandtse/devbench
    REF 76949347317759723b63e5cc6969afc554e41d0e
    SHA512 6c18688d23d55213bf0014465cdb749162b22f7bafb62f4e0c99f55781865734c66b18941e853986ea0978e20508fdfd0d7c0e556a941313a90ed38916ca4dd0
    HEAD_REF main
)

# LGPL API glue → header to include/, source to share/ (referenced by the config target).
file(INSTALL "${SOURCE_PATH}/include/DevBenchAPI.h"
    DESTINATION "${CURRENT_PACKAGES_DIR}/include")
file(INSTALL "${SOURCE_PATH}/include/DevBenchAPI.cpp"
    DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}/src")

# CMake package config — defines DevBench::API.
file(INSTALL "${CMAKE_CURRENT_LIST_DIR}/devbench-api-config.cmake"
    DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}")

# The API glue is LGPL (not the GPL-3.0 plugin) — ship those terms as the port copyright.
vcpkg_install_copyright(FILE_LIST
    "${SOURCE_PATH}/include/COPYING.LESSER"
    "${SOURCE_PATH}/include/COPYING")
