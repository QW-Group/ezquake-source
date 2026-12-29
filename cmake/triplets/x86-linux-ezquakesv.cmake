set(VCPKG_TARGET_ARCHITECTURE x86)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_BUILD_TYPE release)

set(VCPKG_CMAKE_SYSTEM_NAME Linux)
set(VCPKG_CHAINLOAD_TOOLCHAIN_FILE "${CMAKE_CURRENT_LIST_DIR}/i686-toolchain.cmake")

if(PORT STREQUAL "curl")
    # Cross builds cannot auto-detect the target system's CA bundle.
    list(APPEND VCPKG_CMAKE_CONFIGURE_OPTIONS "-DCURL_CA_BUNDLE=/etc/ssl/certs/ca-certificates.crt")
endif()
