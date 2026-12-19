#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
IMAGE_NAME="${IMAGE_NAME:-kitty-cpu-centos8-builder:el8}"
OUT_DIR="${OUT_DIR:-${REPO_ROOT}/dist}"
BUNDLE_NAME="${BUNDLE_NAME:-kitty-cpu-centos8-x86_64}"
CACHE_DIR="${CACHE_DIR:-/tmp/kitty-cpu-centos8-deps-cache}"

mkdir -p "${OUT_DIR}" "${CACHE_DIR}"

fetch() {
    local name="$1"
    shift
    if [[ ! -s "${CACHE_DIR}/${name}" ]]; then
        echo "Downloading ${name}..."
        local url
        for url in "$@"; do
            if curl -fsSL --connect-timeout 15 --max-time 120 --retry 2 --retry-delay 2 \
                -o "${CACHE_DIR}/${name}.tmp" "${url}"; then
                mv "${CACHE_DIR}/${name}.tmp" "${CACHE_DIR}/${name}"
                return 0
            fi
            echo "  Mirror failed (${url}), trying next..." >&2
            rm -f "${CACHE_DIR}/${name}.tmp"
        done
        echo "ERROR: failed to download ${name} from all mirrors" >&2
        return 1
    fi
}

echo "Fetching CentOS 8 dependency tarballs into ${CACHE_DIR}..."
fetch "simde-amalgamated-0.8.2.tar.xz" "https://github.com/simd-everywhere/simde/releases/download/v0.8.2/simde-amalgamated-0.8.2.tar.xz"
fetch "xxHash-0.8.2.tar.gz" "https://github.com/Cyan4973/xxHash/archive/refs/tags/v0.8.2.tar.gz"
fetch "libpng-1.6.57.tar.xz" "https://downloads.sourceforge.net/sourceforge/libpng/libpng-1.6.57.tar.xz"
fetch "lcms2-2.17.tar.gz" "https://github.com/mm2/Little-CMS/releases/download/lcms2.17/lcms2-2.17.tar.gz"
fetch "libxkbcommon-1.7.0.tar.xz" "https://xkbcommon.org/download/libxkbcommon-1.7.0.tar.xz"
fetch "pixman-0.44.2.tar.xz" "https://www.cairographics.org/releases/pixman-0.44.2.tar.xz"
fetch "freetype-2.13.3.tar.xz" \
    "https://downloads.sourceforge.net/freetype/freetype-2.13.3.tar.xz" \
    "https://download.savannah.gnu.org/releases/freetype/freetype-2.13.3.tar.xz" \
    "https://download-mirror.savannah.gnu.org/releases/freetype/freetype-2.13.3.tar.xz"
fetch "harfbuzz-10.4.0.tar.xz" "https://github.com/harfbuzz/harfbuzz/releases/download/10.4.0/harfbuzz-10.4.0.tar.xz"
fetch "cairo-1.18.2.tar.xz" "https://www.cairographics.org/releases/cairo-1.18.2.tar.xz"

if [[ ! -s "${CACHE_DIR}/SymbolsNerdFontMono-Regular.ttf" ]]; then
    if [[ -s "${REPO_ROOT}/fonts/SymbolsNerdFontMono-Regular.ttf" ]]; then
        cp "${REPO_ROOT}/fonts/SymbolsNerdFontMono-Regular.ttf" "${CACHE_DIR}/SymbolsNerdFontMono-Regular.ttf"
    else
        fetch "SymbolsNerdFontMono-Regular.ttf" \
            "https://github.com/ryanoasis/nerd-fonts/raw/master/patched-fonts/NerdFontsSymbolsOnly/SymbolsNerdFontMono-Regular.ttf"
    fi
fi

echo "Building AlmaLinux 8 (EL8 / glibc 2.28) builder image: ${IMAGE_NAME}"
DOCKER_BUILDKIT=1 docker build \
    --build-context "deps=${CACHE_DIR}" \
    -t "${IMAGE_NAME}" \
    "${SCRIPT_DIR}"

mkdir -p "${CACHE_DIR}/go-mod-cache" "${CACHE_DIR}/go-build-cache"
echo "Building self-contained CentOS 8 CPU-only bundle into ${OUT_DIR}/${BUNDLE_NAME}.tar.xz"
docker run --rm \
    -v "${REPO_ROOT}:/src:ro" \
    -v "${OUT_DIR}:/out" \
    -v "${CACHE_DIR}/go-mod-cache:/root/go/pkg/mod" \
    -v "${CACHE_DIR}/go-build-cache:/root/.cache/go-build" \
    -e "BUNDLE_NAME=${BUNDLE_NAME}" \
    -e "GOPROXY=https://proxy.golang.org,direct" \
    "${IMAGE_NAME}"
