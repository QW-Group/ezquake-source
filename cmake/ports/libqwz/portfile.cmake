vcpkg_check_linkage(ONLY_STATIC_LIBRARY)

string(CONCAT archive_hash
    "63469d4760c50c7233a87f8c0572a3c528d630e29fb8441bbb7e2fd937f7b2dc"
    "12cb5e4f245362829bf9fc9b96cab03271b78851c3d9a73a403869b879625a63"
)

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO QW-Group/libqwz
    REF "v${VERSION}"
    SHA512 "${archive_hash}"
)

vcpkg_cmake_configure(SOURCE_PATH "${SOURCE_PATH}")
vcpkg_cmake_install()
vcpkg_cmake_config_fixup(CONFIG_PATH lib/cmake/libqwz)
file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")
vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE.md")
