#!/usr/bin/env bash
set -euo pipefail

DEPS_PREFIX="${DEPS_PREFIX:-/opt/kitty-deps}"
OUT_DIR="${OUT_DIR:-/out}"
BUNDLE_NAME="${BUNDLE_NAME:-kitty-cpu-centos8-x86_64}"
WORK_DIR="/tmp/kitty-work"
BUNDLE_DIR="/tmp/${BUNDLE_NAME}"

echo "=== [1/5] Preparing clean build tree ==="
rm -rf "${WORK_DIR}" "${BUNDLE_DIR}"
mkdir -p "${WORK_DIR}"
tar -C /src \
    --exclude='./.git' \
    --exclude='./build' \
    --exclude='./shaders' \
    --exclude='./dist' \
    --exclude='./linux-package' \
    --exclude='./kitty/*.so' \
    --exclude='./kitty/launcher/kitty' \
    --exclude='./kitty/launcher/kitten' \
    --exclude='./kittens/transfer/*.so' \
    -cf - . | tar -C "${WORK_DIR}" -xf -

if [[ ! -f "${WORK_DIR}/fonts/SymbolsNerdFontMono-Regular.ttf" ]]; then
    mkdir -p "${WORK_DIR}/fonts"
    cp /opt/kitty-fonts/SymbolsNerdFontMono-Regular.ttf "${WORK_DIR}/fonts/"
fi

cd "${WORK_DIR}"

echo "=== [2/5] Staging self-contained Python 3.12 & modern native libraries ==="
mkdir -p "${BUNDLE_DIR}/lib"

# Copy bundled shared libraries (preserving symlinks)
for pat in \
    'libpython3.12.so*' \
    'libcairo.so*' \
    'libfreetype.so*' \
    'libharfbuzz.so*' \
    'libpixman-1.so*' \
    'libpng16.so*' \
    'liblcms2.so*' \
    'libxxhash.so*' \
    'libxkbcommon.so*' \
    'libxkbcommon-x11.so*'; do
    cp -a "${DEPS_PREFIX}/lib/"${pat} "${BUNDLE_DIR}/lib/"
done

# Also bundle small X11 client extension libs + fribidi/brotli so minimal headless EL8 VMs work out of the box
for pat in \
    'libXrandr.so.2*' \
    'libXinerama.so.1*' \
    'libXi.so.6*' \
    'libXcursor.so.1*' \
    'libXrender.so.1*' \
    'libXfixes.so.3*' \
    'libxcb-xkb.so.1*' \
    'libfribidi.so.0*' \
    'libbrotlidec.so.1*' \
    'libbrotlicommon.so.1*'; do
    cp -a /usr/lib64/${pat} "${BUNDLE_DIR}/lib/"
done

# Copy trimmed Python 3.12 standard library (must exist before setup.py invokes bin/kitty!)
cp -a "${DEPS_PREFIX}/lib/python3.12" "${BUNDLE_DIR}/lib/python3.12"
rm -rf \
    "${BUNDLE_DIR}/lib/python3.12/test" \
    "${BUNDLE_DIR}/lib/python3.12/idlelib" \
    "${BUNDLE_DIR}/lib/python3.12/tkinter" \
    "${BUNDLE_DIR}/lib/python3.12/turtledemo" \
    "${BUNDLE_DIR}/lib/python3.12/ensurepip" \
    "${BUNDLE_DIR}/lib/python3.12/site-packages" \
    "${BUNDLE_DIR}/lib/python3.12/config-3.12-"* \
    "${BUNDLE_DIR}/lib/python3.12/lib2to3" \
    "${BUNDLE_DIR}/lib/python3.12/pydoc_data"
find "${BUNDLE_DIR}/lib/python3.12" -name '*.a' -delete

echo "=== [3/5] Building kitty (--cpu-only, portable x86-64 + runtime AVX2/SSE4.2 dispatch) ==="
export PKG_CONFIG_PATH="${DEPS_PREFIX}/lib/pkgconfig:${DEPS_PREFIX}/lib64/pkgconfig:/usr/lib64/pkgconfig:/usr/share/pkgconfig"
export LD_LIBRARY_PATH="${DEPS_PREFIX}/lib"
export CPPFLAGS="-I${DEPS_PREFIX}/include -DSET_PYTHON_HOME=\\\"../..\\\""
export CFLAGS="-Wno-maybe-uninitialized"
export LDFLAGS="-L${DEPS_PREFIX}/lib -Wl,--as-needed -Wl,--disable-new-dtags -Wl,-rpath,\$ORIGIN/../lib"

# Skip Sphinx HTML/man doc generation when sphinx-build is not installed in the minimal builder
if ! command -v sphinx-build >/dev/null 2>&1; then
    mkdir -p "${WORK_DIR}/docs/_build/html" "${WORK_DIR}/docs/_build/man"
fi

"${DEPS_PREFIX}/bin/python3" setup.py linux-package \
    --cpu-only \
    --prefix="${BUNDLE_DIR}" \
    --update-check-interval=0

# Ensure SymbolsNerdFontMono-Regular.ttf is present in bundled kitty fonts
if [[ ! -f "${BUNDLE_DIR}/lib/kitty/fonts/SymbolsNerdFontMono-Regular.ttf" ]]; then
    mkdir -p "${BUNDLE_DIR}/lib/kitty/fonts"
    cp "${WORK_DIR}/fonts/SymbolsNerdFontMono-Regular.ttf" "${BUNDLE_DIR}/lib/kitty/fonts/"
fi

echo "=== [4/5] Patching relocatable DT_RPATH and verifying CentOS 8 (GLIBC <= 2.28, zero GL/Vulkan/Slang) ABI ==="
patchelf --force-rpath --set-rpath '$ORIGIN/../lib' "${BUNDLE_DIR}/bin/kitty"
for f in "${BUNDLE_DIR}"/lib/*.so*; do
    [[ -f "$f" && ! -L "$f" ]] && patchelf --force-rpath --set-rpath '$ORIGIN' "$f"
done
for f in "${BUNDLE_DIR}"/lib/kitty/kitty/*.so; do
    [[ -f "$f" ]] && patchelf --force-rpath --set-rpath '$ORIGIN/../..' "$f"
done
for f in "${BUNDLE_DIR}"/lib/kitty/kittens/transfer/*.so; do
    [[ -f "$f" ]] && patchelf --force-rpath --set-rpath '$ORIGIN/../../..' "$f"
done
for f in "${BUNDLE_DIR}"/lib/python3.12/lib-dynload/*.so; do
    [[ -f "$f" ]] && patchelf --force-rpath --set-rpath '$ORIGIN/../..' "$f"
done

# Strict ABI verification on all ELF binaries in the bundle
"${DEPS_PREFIX}/bin/python3" - "${BUNDLE_DIR}" <<'PYEOF'
import os, re, subprocess, sys

bundle = sys.argv[1]
elfs = []
for root, _, files in os.walk(bundle):
    for name in files:
        p = os.path.join(root, name)
        if os.path.islink(p):
            continue
        try:
            with open(p, "rb") as f:
                if f.read(4) == b"\x7fELF":
                    elfs.append(p)
        except OSError:
            pass

max_glibc = (0, 0)
max_glibcxx = (0, 0, 0)
bad_gl = []
bad_rpath = []

for p in sorted(elfs):
    out_d = subprocess.check_output(["readelf", "-d", p], text=True, errors="replace")
    for line in out_d.splitlines():
        if "(NEEDED)" in line and re.search(r"lib(GL|EGL|GLX|wayland|vulkan|slang)", line):
            bad_gl.append((p, line.strip()))
        if ("(RPATH)" in line or "(RUNPATH)" in line) and "/opt/kitty-deps" in line:
            bad_rpath.append((p, line.strip()))
    out_v = subprocess.check_output(["readelf", "-V", p], text=True, errors="replace")
    for m in re.finditer(r"GLIBC_(\d+)\.(\d+)", out_v):
        v = (int(m.group(1)), int(m.group(2)))
        if v > max_glibc:
            max_glibc = v
        if v > (2, 28):
            raise SystemExit(f"ERROR: {p} requires GLIBC_{v[0]}.{v[1]} > GLIBC_2.28!")
    for m in re.finditer(r"GLIBCXX_(\d+)\.(\d+)\.(\d+)", out_v):
        v = (int(m.group(1)), int(m.group(2)), int(m.group(3)))
        if v > max_glibcxx:
            max_glibcxx = v
        if v > (3, 4, 25):
            raise SystemExit(f"ERROR: {p} requires GLIBCXX_{v[0]}.{v[1]}.{v[2]} > GLIBCXX_3.4.25!")

print(f"Verified {len(elfs)} ELF binaries:")
print(f"  Max GLIBC version  : GLIBC_{max_glibc[0]}.{max_glibc[1]} (<= 2.28 OK)")
print(f"  Max GLIBCXX version: GLIBCXX_{max_glibcxx[0]}.{max_glibcxx[1]}.{max_glibcxx[2]} (<= 3.4.25 OK)")
if bad_gl:
    raise SystemExit(f"ERROR: Unexpected GPU/Wayland dependencies: {bad_gl}")
if bad_rpath:
    raise SystemExit(f"ERROR: Non-relocatable RPATH found: {bad_rpath}")
print("  GL/Vulkan/Wayland  : NONE (OK)")
print("  Relocatable RPATH  : OK")
PYEOF

echo "=== [5/5] Packaging ${OUT_DIR}/${BUNDLE_NAME}.tar.xz ==="
mkdir -p "${OUT_DIR}"
XZ_OPT="-T0" tar -C /tmp -cJf "${OUT_DIR}/${BUNDLE_NAME}.tar.xz" "${BUNDLE_NAME}"
ls -lh "${OUT_DIR}/${BUNDLE_NAME}.tar.xz"
echo "Done! Extract on any CentOS 8 X11 VM and run ./${BUNDLE_NAME}/bin/kitty"
