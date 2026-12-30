# lwext4 (https://github.com/gkostka/lwext4), GPLv2 - see LICENSE / README.tdongle.md
file(GLOB srcs "src/*.c")
idf_component_register(SRCS ${srcs} INCLUDE_DIRS "include")

# Configuration (must be identical for the library and everything that
# includes its headers, therefore PUBLIC).
target_compile_definitions(${COMPONENT_LIB} PUBLIC
    CONFIG_USE_DEFAULT_CFG=1
    CONFIG_HAVE_OWN_OFLAGS=0        # use newlib's O_* values
    CONFIG_HAVE_OWN_ERRNO=0         # use newlib's errno values
    CONFIG_DEBUG_PRINTF=0
    CONFIG_DEBUG_ASSERT=0
    CONFIG_HAVE_OWN_ASSERT=0
    CONFIG_BLOCK_DEV_ENABLE_STATS=0
    CONFIG_BLOCK_DEV_CACHE_SIZE=8   # 8 blocks (32 KB with 4 KB blocks)
    CONFIG_EXT4_BLOCKDEVS_COUNT=1
    CONFIG_EXT4_MOUNTPOINTS_COUNT=1
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-variable -Wno-unused-function -Wno-implicit-fallthrough -Wno-sign-compare -Wno-type-limits -Wno-unused-but-set-variable)
