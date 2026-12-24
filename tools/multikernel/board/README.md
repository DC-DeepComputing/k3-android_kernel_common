# FML13V05 board deployment assets

Inputs for the multikernel bring-up on the FML13V05 (SpacemiT K3) board.
These used to live in scratch directories; they are kept here so a fresh
build needs only the repository.

- `baseline.dts` -- baseline resource split. Requests harts 1-3 and 512MB
  of RAM from the host into the pool; applied once through
  `/sys/fs/multikernel/device_tree`.
- `instance-create.dts` -- overlay that creates instance `spawn0` (id 1)
  and lends it hart 1 and 256MB from the pool.
- `mk_up.sh` -- the init service script installed at `/vendor/bin/mk_up.sh`.
  Applies the two binaries above, allocates the 32MB shared framebuffer,
  loads and execs the spawn kernel, then waits on `mkbridge`. All payload
  comes from `/vendor/multikernel` and `/vendor/bin`; only runtime state
  (logs and sockets) lives in `/data/local/tmp/mk`. Keep it LF: CRLF makes
  init restart the service in a loop.
- `kerf.c` -- source of the static riscv64 `kerf` helper used by `mk_up.sh`
  to load/halt/exec a spawn instance through the multikernel kexec ABI.

## Build

    make -C tools/multikernel board-dtbs

produces `baseline.dtb` and `instance-create.dtbo` next to the sources
with AOSP's dtc. The binaries are deliberately not tracked (`*.dtb` and
`*.dtbo` are gitignored): they are byte-for-byte reproducible from the
two `.dts` files, and the ones on the board are 21ce30d6 / d2c89237.

    make -C tools/multikernel host-tools

builds `board/kerf` from `kerf.c` with the configured riscv64 cross
compiler (`CROSS_COMPILE`, static). It is gitignored too; functional
equivalence, not
byte identity, is what matters here since ELF output depends on the
toolchain build.

## Deploy

`mk_rebuild_all.sh` stages the clean-built `Image`, `initramfs.cpio.gz`,
`kerf`, `baseline.dtb`, `instance-create.dtbo` into
`device/rise/common/multikernel/prebuilt/` and syncs `mk_up.sh` to
`device/rise/spacemit/k3/mk_up.sh`.  AOSP's `PRODUCT_COPY_FILES` and
`prebuilt_bin kerf` install all of them under `/vendor`, so flashing the
images alone brings up spawn with no adb push.
