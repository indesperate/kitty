# Self-Contained CentOS 8 (EL8 / X11 / No-GPU) Build for kitty-cpu

This directory builds a fully relocatable, GPU-free `kitty` + `kitten` bundle targeting **CentOS 8 / RHEL 8 / AlmaLinux 8 / Rocky Linux 8** (`glibc 2.28`, Linux kernel `5.10+`, X11 without OpenGL/Mesa).

## Build

Requires Docker with BuildKit enabled on any x86-64 Linux host:

```bash
./packaging/centos8/build.sh
```

This outputs `dist/kitty-cpu-centos8-x86_64.tar.xz` (~29 MB), bundling:
- `kitty` compiled with `--cpu-only` (`-DKITTY_CPU_ONLY=1`, portable x86-64 baseline with runtime CPUID dispatch to AVX2/SSE4.2) and `kitten` (Go 1.27.5)
- Relocatable Python 3.12.10, FreeType 2.13.3, HarfBuzz 10.4.0, Cairo 1.18.2, Pixman 0.44.2, FriBidi, Brotli, libpng 1.6.57, lcms2 2.17, xxHash 0.8.2, libxkbcommon 1.7.0, and small X11 client extension libs (`libXcursor`, `libXrandr`, `libXinerama`, `libXi`, `libXrender`, `libXfixes`, `libxcb-xkb`)
- Zero `libGL` / `libEGL` / `libGLX` / `libvulkan` / `libwayland` / `shader-slang` dependencies, verified strictly `<= GLIBC_2.28`

## Deploy on CentOS 8 X11 VM

```bash
tar -xJf kitty-cpu-centos8-x86_64.tar.xz -C /opt
/opt/kitty-cpu-centos8-x86_64/bin/kitty
```

## Runtime Configuration (`kitty.conf` & Environment Variables)

```conf
# Backend selection (dual-backend builds; --cpu-only always uses cpu):
# auto | gl | cpu  (override with KITTY_RENDERER=cpu|gl|auto)
renderer auto

# Worker thread count for parallel row rasterization (-1 = auto up to 8, 1 = single-threaded)
# Override with KITTY_CPU_THREADS=N
cpu_render_threads -1

# Text & alpha blending color space:
# linear (default, exact GPU parity via 12-bit LUT) | srgb (fast direct 8-bit blending)
cpu_render_color_space linear

# Kitty Graphics image resampling: bilinear (default, tile-cached) | nearest
cpu_render_image_scaling bilinear
```

Set `KITTY_CPU_NO_SHM=1` to force standard `XPutImage` over SSH X11 forwarding or displays without MIT-SHM (automatic fallback also triggers if `XShmAttach` fails).
