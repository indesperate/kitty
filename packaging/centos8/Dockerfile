# Self-contained CentOS 8 / EL8 (glibc 2.28, Linux 5.10+) builder for kitty-cpu (--cpu-only).
# Produces a fully relocatable tarball requiring zero GPU / OpenGL / Mesa / Python / modern FreeType on target hosts.
FROM almalinux:8

SHELL ["/bin/bash", "-euo", "pipefail", "-c"]

# 1. Base EL8 build toolchain (gcc-toolset-12 generates GLIBC <= 2.28 binaries) + stock EL8 X11/Fontconfig/OpenSSL headers
RUN dnf -y install dnf-plugins-core epel-release && \
    dnf config-manager --set-enabled powertools && \
    dnf -y install \
        gcc-toolset-12-gcc gcc-toolset-12-gcc-c++ gcc-toolset-12-binutils \
        make cmake bison flex pkgconf-pkg-config git curl tar xz gzip bzip2 patch patchelf findutils diffutils \
        libX11-devel libXext-devel libXcursor-devel libXi-devel libXinerama-devel libXrandr-devel libXrender-devel libXfixes-devel \
        libxcb-devel fontconfig-devel dbus-devel openssl-devel zlib-devel bzip2-devel expat-devel libffi-devel xz-devel \
        fribidi-devel brotli-devel \
        sqlite-devel readline-devel ncurses-devel xkeyboard-config && \
    dnf clean all

ENV DEPS_PREFIX=/opt/kitty-deps
ENV PATH="/opt/rh/gcc-toolset-12/root/usr/bin:/usr/local/go/bin:${DEPS_PREFIX}/bin:${PATH}"
ENV PKG_CONFIG_PATH="${DEPS_PREFIX}/lib/pkgconfig:${DEPS_PREFIX}/lib64/pkgconfig:/usr/lib64/pkgconfig:/usr/share/pkgconfig"
ENV LD_LIBRARY_PATH="${DEPS_PREFIX}/lib:${DEPS_PREFIX}/lib64"
ENV CPPFLAGS="-I${DEPS_PREFIX}/include"
ENV LDFLAGS="-L${DEPS_PREFIX}/lib -Wl,--disable-new-dtags -Wl,-rpath,\$ORIGIN"

WORKDIR /tmp/deps

# 2. Go 1.27.5 (build-time only for kitten binary; matches go.mod)
RUN curl -fsSL https://go.dev/dl/go1.27.5.linux-amd64.tar.gz | tar -xz -C /usr/local && \
    go version

# 3. Python 3.12.10 (relocatable shared library + stdlib bundled into final tarball)
RUN curl -fsSL https://www.python.org/ftp/python/3.12.10/Python-3.12.10.tar.xz | tar -xJ && \
    cd Python-3.12.10 && \
    ./configure \
        --prefix="${DEPS_PREFIX}" \
        --libdir="${DEPS_PREFIX}/lib" \
        --enable-shared \
        --without-ensurepip \
        --disable-test-modules \
        CFLAGS="-O2 -fPIC" \
        LDFLAGS="-Wl,--disable-new-dtags -Wl,-rpath,\$ORIGIN/../lib" && \
    make -j"$(nproc)" && \
    make install && \
    cd /tmp/deps && rm -rf Python-3.12.10 && \
    curl -fsSL https://bootstrap.pypa.io/get-pip.py | "${DEPS_PREFIX}/bin/python3" && \
    "${DEPS_PREFIX}/bin/pip3" install --no-cache-dir meson ninja

# 4. Copy host-fetched dependency tarballs + SymbolsNerdFontMono-Regular.ttf from BuildKit 'deps' context
COPY --from=deps . /tmp/deps-cache/

# 5. Header-only simde 0.8.2 + libxxhash 0.8.2
RUN tar -xJf /tmp/deps-cache/simde-amalgamated-0.8.2.tar.xz && \
    mkdir -p "${DEPS_PREFIX}/include/simde" && \
    cp -a simde-amalgamated-0.8.2/* "${DEPS_PREFIX}/include/simde/" && \
    rm -rf simde-amalgamated-0.8.2 && \
    tar -xzf /tmp/deps-cache/xxHash-0.8.2.tar.gz && \
    make -C xxHash-0.8.2 -j"$(nproc)" PREFIX="${DEPS_PREFIX}" LIBDIR="${DEPS_PREFIX}/lib" CFLAGS="-O2 -fPIC" install && \
    rm -rf xxHash-0.8.2

# 6. libpng 1.6.57 + lcms2 2.17
RUN tar -xJf /tmp/deps-cache/libpng-1.6.57.tar.xz && \
    cd libpng-1.6.57 && \
    ./configure --prefix="${DEPS_PREFIX}" --libdir="${DEPS_PREFIX}/lib" --disable-static CFLAGS="-O2 -fPIC" && \
    make -j"$(nproc)" && make install && \
    cd /tmp/deps && rm -rf libpng-1.6.57 && \
    tar -xzf /tmp/deps-cache/lcms2-2.17.tar.gz && \
    cd lcms2-2.17 && \
    ./configure --prefix="${DEPS_PREFIX}" --libdir="${DEPS_PREFIX}/lib" --disable-static CFLAGS="-O2 -fPIC" && \
    make -j"$(nproc)" && make install && \
    cd /tmp/deps && rm -rf lcms2-2.17

# 7. libxkbcommon 1.7.0 (with X11 xkbcommon-x11)
RUN tar -xJf /tmp/deps-cache/libxkbcommon-1.7.0.tar.xz && \
    meson setup libxkbcommon-1.7.0/build libxkbcommon-1.7.0 \
        --prefix="${DEPS_PREFIX}" --libdir=lib --buildtype=release \
        -Denable-wayland=false -Denable-docs=false -Denable-tools=false -Denable-xkbregistry=false \
        -Dxkb-config-root=/usr/share/X11/xkb -Dx-locale-root=/usr/share/X11/locale && \
    ninja -C libxkbcommon-1.7.0/build install && \
    rm -rf libxkbcommon-1.7.0

# 8. pixman 0.44.2 + freetype 2.13.3 + harfbuzz 10.4.0 + cairo 1.18.2
RUN tar -xJf /tmp/deps-cache/pixman-0.44.2.tar.xz && \
    meson setup pixman-0.44.2/build pixman-0.44.2 \
        --prefix="${DEPS_PREFIX}" --libdir=lib --buildtype=release \
        -Dtests=disabled -Ddemos=disabled -Dgtk=disabled -Dlibpng=disabled && \
    ninja -C pixman-0.44.2/build install && \
    rm -rf pixman-0.44.2 && \
    tar -xJf /tmp/deps-cache/freetype-2.13.3.tar.xz && \
    meson setup freetype-2.13.3/build freetype-2.13.3 \
        --prefix="${DEPS_PREFIX}" --libdir=lib --buildtype=release \
        -Dzlib=system -Dbzip2=enabled -Dpng=enabled -Dharfbuzz=disabled -Dbrotli=disabled -Dtests=disabled && \
    ninja -C freetype-2.13.3/build install && \
    rm -rf freetype-2.13.3 && \
    tar -xJf /tmp/deps-cache/harfbuzz-10.4.0.tar.xz && \
    meson setup harfbuzz-10.4.0/build harfbuzz-10.4.0 \
        --prefix="${DEPS_PREFIX}" --libdir=lib --buildtype=release \
        -Dfreetype=enabled -Dglib=disabled -Dgobject=disabled -Dcairo=disabled \
        -Dicu=disabled -Dgraphite2=disabled -Dtests=disabled -Ddocs=disabled -Dutilities=disabled && \
    ninja -C harfbuzz-10.4.0/build install && \
    rm -rf harfbuzz-10.4.0 && \
    tar -xJf /tmp/deps-cache/cairo-1.18.2.tar.xz && \
    meson setup cairo-1.18.2/build cairo-1.18.2 \
        --prefix="${DEPS_PREFIX}" --libdir=lib --buildtype=release \
        -Dfreetype=enabled -Dfontconfig=enabled -Dpng=enabled -Dzlib=enabled \
        -Dxlib=disabled -Dxcb=disabled -Dglib=disabled -Dspectre=disabled -Dtests=disabled -Dtee=disabled && \
    ninja -C cairo-1.18.2/build install && \
    rm -rf cairo-1.18.2

# 9. Stage SymbolsNerdFontMono-Regular.ttf and clean temp tarballs
RUN mkdir -p /opt/kitty-fonts && \
    cp /tmp/deps-cache/SymbolsNerdFontMono-Regular.ttf /opt/kitty-fonts/ && \
    rm -rf /tmp/deps-cache

WORKDIR /src
COPY container-build.sh /usr/local/bin/container-build.sh
RUN chmod +x /usr/local/bin/container-build.sh

ENTRYPOINT ["/usr/local/bin/container-build.sh"]
