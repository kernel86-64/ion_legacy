# ion_legacy

Out-of-tree `/dev/ion` compatibility shim for Linux 7.3 on MSM8998
(LG V30 / joan), used by `gralloc.msm8998.so` and Adreno's `libgsl.so`.

Linux removed the ION framework; current kernels expose dma-buf heaps
instead. This module registers a legacy `/dev/ion` character device and
translates the 64-bit Qualcomm/Android ION ioctl ABI onto the mainline
`system` (cached) and `system-uncached` dma-buf heaps, so the unmodified
vendor userspace keeps working without the old ION core.

Build against a configured kernel tree:

```sh
make -C <kernel> M=$PWD O=<kernel-out> ARCH=arm64 LLVM=1 modules
```

Load it together with the KGSL driver from
[kgsl_joan](https://github.com/kernel86-64/kgsl_joan) (branch `joan-7.3`);
on joan the GPU runs with `msm.separate_gpu_kms=1`.

The module is experimental and is not built by the LineageOS device tree yet;
the test device loads it separately.

License: GPL-2.0-only.
