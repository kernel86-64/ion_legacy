# ion_legacy for LG V30 (joan)

Out-of-tree Linux 7.3 `/dev/ion` compatibility for the experimental LineageOS 24.0
(Android 17) MSM8998 port. Status updated 2026-11-29. It supports unmodified
64-bit Qualcomm/Android vendor userspace without bringing back the old ION core.

## Supported paths

- Cached allocations use the mainline `system` dma-buf heap.
- Uncached allocations use `system-uncached`.
- Qualcomm QSEECOM heap mask **`BIT(27)`** uses a contiguous CMA heap,
  `reserved` or `default_cma_region`. Load `cma_heap.ko` before using this path.
  This allocation is needed by TrustZone listeners, Gatekeeper and fingerprint;
  graphics-only testing does not validate it.

Pair the module with [kgsl_joan](https://github.com/kernel86-64/kgsl_joan)
(`joan-7.3`) and the vendor Adreno userspace. On joan,
`msm.separate_gpu_kms=1` gives KGSL the GPU and DRM/MSM the display.
GLES 3.2 and Vulkan 1.1.128 have worked with this combination. Eight QSEE
listeners and hardware PIN verification have also been observed working.
Intermittent system reboots remain under investigation; ION is not established
as their cause. The test phone's intermittent fingerprint failure is a separate
unresolved sensor/flex/TEE diagnosis.

## Android integration

The current [device tree](https://github.com/kernel86-64/android_device_lge_joan)
**builds and installs this module by default** through
`TARGET_KERNEL_EXT_MODULES`, together with KGSL, QSEECom and FPC. The source is
synced at `device/lge/joan/modules/ion_legacy`, and external object output uses
Lineage's `MO` path under `out/.../KERNEL_OBJ/external`. No developer /tmp module
or overlayfs injection is required for the installed baseline.

For a standalone external-module build, first prepare a matching configured
kernel and toolchain, then use its existing outputs (do not clean them):

```sh
make -C "$KERNEL_SRC" O="$KERNEL_OUT" M="$PWD" MO="$MODULE_OUT" \
    ARCH=arm64 LLVM=1 modules
```

The device product's ordinary build remains the preferred integrated path.
Inspect a dry run before execution. Do not mix 6.18 modules, stale objects,
incompatible ION UAPI layouts or a different kernel configuration with this ABI.

This module is experimental. Successful allocation does not validate complete
FBE, biometric enrollment, hardware-backed Android KeyMint or suspend stability.

License: GPL-2.0-only.
