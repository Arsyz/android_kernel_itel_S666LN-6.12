# itel RS4 (S666LN) — Linux 6.12

Unofficial Android kernel for the **itel RS4** (MediaTek Helio G99, MT6789,
arm64). The RS4 kernel configuration, drivers and module lists live in
[`S666LN/`](S666LN/).

## Branches

| Branch | Linux | Purpose |
| --- | --- | --- |
| `android16-6.12-common` | 6.12.119 | RS4 ROM builds using the `lineage-24.0-beta2` device tree, including the Evolution X bring-up |
| `android16-6.12` | 6.12.92 | Earlier RS4 development line |

For the beta2 device tree, select **`android16-6.12-common`** explicitly.
Keep the kernel, device tree blobs and modules from the same build. Mixing
KMI generations can prevent storage, display or touch drivers from loading.

## Build with Kleaf

The [RS4 device tree](https://github.com/Arsyz/device_itel_S666LN/tree/lineage-24.0-beta2)
sets up the kernel workspace under `kernel/platform/kernel-6.12/`.
This repository occupies the `common/` directory. The ROM manifest supplies
the Kleaf tools and toolchain.

From the ROM root on Linux, with the device tree at `device/itel/S666LN`:

```bash
. build/envsetup.sh
python3 device/itel/S666LN/tools/check_kernel.py kernel/platform/kernel-6.12/common
```

After selecting the S666LN lunch target for your ROM, build the kernel images:

```bash
m bootimage vendorbootimage dtboimage vendor_dlkmimage
```

The Kleaf distribution target is `//S666LN:S666LN_dist`. See
[`BUILD.bazel`](S666LN/BUILD.bazel) for outputs and
[`vendor_boot.modules.load.recovery`](S666LN/vendor_boot.modules.load.recovery)
for the recovery module list.

## Status

RS4 hardware validation is ongoing. The upstream X6837 test results apply to
that device only. Keep a known-working boot slot available during testing.

## Credits

Thank you to the developers whose work this kernel builds on:

- [vlxlxlv (raja)](https://github.com/vlxlxlv):
  [android-kernel-common-6.12](https://github.com/vlxlxlv/android-kernel-common-6.12),
  the 6.12.119 common kernel imported in the `android16-6.12-common` branch,
  and [android-kernel-common-6.18](https://github.com/vlxlxlv/android-kernel-common-6.18),
  a reference for the `android17-6.18` branch.
- [mmetem55](https://github.com/mmetem55): the
  [Infinix X6837 6.12 port](https://github.com/mmetem55/android_kernel_infinix_X6837),
  which this repository is forked from.
- [iasnezhkov (Ilia Snezhkov)](https://github.com/iasnezhkov): the
  [iKKO MindOne kernel](https://github.com/iasnezhkov/android_kernel_ikko_mindone),
  which the X6837 port is forked from.
- The [Android Common Kernel](https://android.googlesource.com/kernel/common/)
  and Linux kernel developers.

The original X6837 sources remain in [`X6837/`](X6837/).
See [COPYING](COPYING), [LICENSES/](LICENSES/) and individual source headers
for licensing terms.
