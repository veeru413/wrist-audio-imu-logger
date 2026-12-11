# Vendored ESP-IDF `fatfs` component (from ESP-IDF 5.4.0, PlatformIO framework-espidf 3.50400.0)

A copy of `components/fatfs` from ESP-IDF, placed here so it overrides the IDF one. Only `src/ffconf.h` is changed:

- `FF_FS_EXFAT 1`: exFAT support. Every 64 GB+ (SDXC) microSD card ships formatted as exFAT, and stock ESP-IDF 5.4
  cannot mount those.
- `FF_USE_FASTSEEK` / `FF_USE_LABEL` defined as explicit 0/1. The exFAT code uses them in C expressions, where an
  unset Kconfig bool would not compile.

To update ESP-IDF: copy the new `components/fatfs` here again (without `host_test`, `test_apps` and
`test_fatfsgen`) and re-apply these two edits.
