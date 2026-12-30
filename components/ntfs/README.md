# ntfs — NTFS read/write driver

Plain C99 (`include/ntfs.h`), no ESP-IDF dependencies; the volume is
accessed through `ntfs_blockdev_t` (one partition, sector 0 = NTFS boot
sector). Not thread safe: the VFS adapter must serialize calls per volume.
All functions return 0/count or a negative errno.

## Supported

- NTFS 3.1 read/write, 1.2/3.0 read-only. Cluster sizes 512 B – 64 KiB
  (up to 2 MiB accepted), MFT records 1/2/4 KiB, index blocks 4 KiB.
- Read: resident/non-resident data, sparse runs, `$ATTRIBUTE_LIST` with
  extension records, B+tree directories of any depth, hard links, DOS names
  (hidden from readdir), reparse points listed (open → `-ENOTSUP`).
- Write: create/overwrite/append/truncate, resident ↔ non-resident,
  cluster allocation with look-ahead on append (trimmed on close/fsync),
  mkdir/rmdir/unlink/rename (incl. moves and replacing a file), utime,
  index splits/merges, `$MFT` growth, `$MFTMirr` kept in sync, FILE_NAME
  duplicate info in parent indexes updated on close.
- Safety: a read/write mount falls back to read-only when `$LogFile` is not
  clean, `hiberfil.sys` is active or the version is < 3.1
  (`ntfs_ro_reason()`). On rw mount `$LogFile` is emptied (0xFF) like
  ntfs-3g does, unless it already is.
- Dirty flag: set on the card only while a change is in progress (a file
  open for writing, or during mkdir / unlink / rename / utime) and cleared
  right after, so a volume unplugged while idle stays clean. A volume that
  is already dirty at mount is mounted read/write anyway (like ntfs-3g);
  its flag is then never cleared here, so Windows runs chkdsk on it.

## Not supported (clean errors)

- LZNT1-compressed and EFS-encrypted files: read/write → `-ENOTSUP`.
- Changing the allocation of a file whose data spans several MFT records
  (`$ATTRIBUTE_LIST` files): extend beyond the last cluster / truncate →
  `-EFBIG`. Reading and in-place overwrite work.
- A file whose runlist no longer fits its MFT record (≈ 70+ fragments with
  1 KiB records) → `-ENOSPC`/`-EFBIG` on further growth; nothing is changed.
- Directory indexes in extension records cannot grow (`-EFBIG`).
- No `$UsnJrnl`/`$Secure`/quota updates; new files inherit the parent's
  security id.
- `ntfs_readdir()` sizes come from the index (lag behind for files Windows
  wrote); `ntfs_stat()` reads the record.
- Unlink/rename of a file that is open → `-EBUSY`.

## Memory

Heap only, no static RAM. Measured peak while mounted: ~56 KB (6 × 4 KiB
metadata cache = 24 KiB, inode cache, `$UpCase` cache 2 KiB, runlists).
`NTFS_CACHE_PAGES` / `NTFS_INODE_KEEP` in `src/ntfs_int.h` tune it.
Code: ~35 KB text on ESP32-S3 (`-Os`). Largest stack frame 608 B (name buffers are heap scratch).

## Tests (host only)

`test/run.sh [workdir]` builds `test/ntfs_test.c` with ASan/UBSan and runs
scripted, randomized (vs. an in-memory model), big-directory churn,
attribute-list, read-only-fallback and ntfs-3g-written-image scenarios on
mkntfs images (cluster 512 B–64 KiB). Every result is cross-checked with
ntfs-3g (`ntfsls`, `ntfscat`), `ntfsresize --info` (MFT walk + cluster
accounting), `ntfsfix -n` and a built-in structural checker (index order and
structure, `$Bitmap` vs runlists, MFT bitmap vs in-use records, `$MFTMirr`,
link counts, FILE_NAME ↔ index entries). Not tested against Windows chkdsk.
