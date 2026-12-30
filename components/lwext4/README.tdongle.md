# lwext4 (vendored)

ext2/ext3/ext4 library used by `components/sd_card` to mount ext volumes.

- Upstream: https://github.com/gkostka/lwext4, commit `a53c4c7`
- Copied from upstream: `src/`, `include/`, `LICENSE`, `README.md`
- Local change: `tdongle-lazy-itable.patch` (ext4_fs.c, ext4.c, ext4_fs.h).
  Upstream zeroes the whole inode table of every group it touches that
  mke2fs left uninitialised (lazy_itable_init, the default), and after
  journal recovery it touches every group of the volume. On a 128 GB card
  that is ~2 GB of writes (~14 min over SDMMC) on the first mount. The
  patch leaves inode tables alone (new inodes are fully initialised and
  bg_itable_unused is maintained, like the Linux kernel does) and reads the
  free counters after recovery without initialising groups.
- Configuration lives in `CMakeLists.txt` (compile definitions)

**License: GPL-2.0-or-later.** Most files are BSD-3-Clause, but
`ext4_xattr.c` and `ext4_extent.c` are "GPL version 2 or (at your option)
any later version", which makes the library, and the T-Dongle firmware that
links it, GPL when distributed. The project itself is GPL-2.0-or-later (see
the top-level LICENSE).
