# Vendored ESP-IDF `fatfs` component (from ESP-IDF 5.4.0, PlatformIO framework-espidf 3.50400.0)

A copy of `components/fatfs` from ESP-IDF, placed here so it overrides the IDF one. Only `src/ffconf.h` is changed:

- `FF_FS_EXFAT 1`: exFAT support. Every 64 GB+ (SDXC) microSD card ships formatted as exFAT, and stock ESP-IDF 5.4
  cannot mount those.
- `FF_USE_FASTSEEK` / `FF_USE_LABEL` defined as explicit 0/1. The exFAT code uses them in C expressions, where an
  unset Kconfig bool would not compile.
- `FF_FS_NOFSINFO 1`: the first free-space query after mounting counts the free clusters in the FAT instead of
  trusting the FAT32 FSINFO hint. That hint is often stale on a card last used by a phone, camera or another OS (an
  8 GB card with 6 GB free showed "0.1 GB free"). The count runs in the background while the watch shows
  "Checking SD card...". exFAT is not affected (FatFs always counts its allocation bitmap).

To update ESP-IDF: copy the new `components/fatfs` here again (without `host_test`, `test_apps` and
`test_fatfsgen`) and re-apply these edits.
