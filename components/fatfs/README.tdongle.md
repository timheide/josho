# fatfs (project override)

This is ESP-IDF's `components/fatfs` (IDF commit `bfe5caf58f`, v6.0-dev),
copied into the project so it replaces the IDF component of the same name.
Test apps, host tests and the image generator scripts were left out;
`project_include.cmake` still calls the generators from `$IDF_PATH`.

The changes are in `tdongle-exfat.patch`: `FF_FS_EXFAT` 0 → 1, and
`FF_USE_LABEL` made 0/1 explicitly (exFAT code uses it in C expressions,
where an unset Kconfig option would be undefined).

Why a copy: `ff.h` includes `ffconf.h` with quotes, so the copy next to
`ff.h` always wins and the option cannot be overridden from outside.

## After an ESP-IDF update

```sh
rm -rf components/fatfs/{CMakeLists.txt,Kconfig,diskio,port,src,vfs,project_include.cmake,sbom.yml}
cp -r $IDF_PATH/components/fatfs/{CMakeLists.txt,Kconfig,diskio,port,src,vfs,project_include.cmake,sbom.yml} components/fatfs/
cd components/fatfs && patch -p1 < tdongle-exfat.patch
```
