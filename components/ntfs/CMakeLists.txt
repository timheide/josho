# NTFS read/write driver (plain C, no ESP-IDF dependencies).
# test/ holds a host test suite; it is not part of the firmware build.
idf_component_register(
    SRCS "src/ntfs_core.c" "src/ntfs_index.c" "src/ntfs_api.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
)
