#!/usr/bin/env bash
# Runs inside the image build, from the tarballs in /src/tarballs: Vinyl
# without patches, unpatched Slash, and xkey from varnish-modules with the cachetag benchmark's
# compatibility header, plus the production cachetag VMOD. Every compile runs with
# V=1 so that build-image.sh can check the flags of every measured binary.
set -euxo pipefail
CF="-O2 -g -fno-omit-frame-pointer"
cd /src
for t in tarballs/vinyl-*.tar.gz tarballs/slash-*.tar.gz tarballs/cachetag-*.tar.gz tarballs/varnish-modules-*.tar.gz; do
    tar -xzf "$t"
done
(cd tarballs && sha256sum *.tar.gz) > /opt/deps-tarballs.sha256

(cd vinyl && ./autogen.sh)
make -C vinyl/bin/vinyltest/vtest2 version.h
mkdir -p vinyl-build
(cd vinyl-build && CFLAGS="$CF" ../vinyl/configure --prefix=/opt/vinyl --with-unwind \
    --enable-developer-warnings --disable-stack-protector --with-persistent-storage)
make -C vinyl-build -j"$(nproc)" V=1
make -C vinyl-build install

export PATH=/opt/vinyl/sbin:/opt/vinyl/bin:$PATH
export PKG_CONFIG_PATH=/opt/vinyl/lib/pkgconfig
export LD_LIBRARY_PATH=/opt/vinyl/lib

printf 'none (upstream Slash)\n' > /opt/fellow-patches.sha256
(cd slash && mkdir -p m4 && cp ../vinyl/m4/ax_*.m4 m4/ && cat > m4/ax_execinfo.m4 <<'EOF'
AC_DEFUN([AX_EXECINFO], [
	AC_CHECK_HEADERS([execinfo.h])
	AC_SEARCH_LIBS([backtrace], [execinfo], [$1], [$2])
])
EOF
)
inc="-I/src/vinyl-build/include -I/src/vinyl-build/lib/libvsc"
# Slash, like Vinyl, adds -fstack-protector-all unless told not to; Vinyl is
# configured without it above, so every component keeps the compiler's own
# default. Slash's unconditional -fno-early-inlining is its authors' choice
# and stays.
(cd slash && CPPFLAGS="$inc" CFLAGS="$CF $inc" VINYLSRC=/src/vinyl ./bootstrap --prefix=/opt/vinyl --disable-stack-protector)
make -C slash -j"$(nproc)" V=1
grep -Fx "#define HAVE_LIBURING_H 1" slash/config.h

# Vinyl installs cache/cache_int.h where xkey includes cache/cache_varnishd.h;
# the compatibility header maps one to the other and changes nothing else.
xk=/src/xkey-build
mkdir -p "$xk/config"
cp -a cachetag/benchmarks/xkey/compat "$xk/compat"
test "$(awk 'NR==1{print $1}' cachetag/benchmarks/xkey/compat/cache_varnishd.h.sha256)" = \
    "$(sha256sum "$xk/compat/cache/cache_varnishd.h" | cut -d' ' -f1)"
cp cachetag/benchmarks/xkey/config/xkey-benchmark-config-v1.h "$xk/config/config.h"
cp varnish-modules/src/vmod_xkey.c "$xk/"
cd "$xk"
python3 /src/vinyl/lib/libvcc/vmodtool.py --strict --boilerplate -o vcc_xkey_if /src/varnish-modules/src/vmod_xkey.vcc
python3 /src/vinyl/lib/libvsc/vsctool.py -c /src/varnish-modules/src/xkey.vsc
python3 /src/vinyl/lib/libvsc/vsctool.py -h /src/varnish-modules/src/xkey.vsc
xf="$CF -fPIC -DPIC -Iconfig -Icompat -I. -I/src/varnish-modules/src -I/src/vinyl-build -I/src/vinyl-build/include
    -I/opt/vinyl/include/vinyl-cache -I/src/vinyl/include -I/src/vinyl/bin/vinyld -I/src/vinyl/lib/libvgz
    -I/src/vinyl/lib/libvsc -I/src/vinyl/lib/libvinyl -I/src/vinyl/lib/libvinylapi -Wall -Werror -Wno-format-y2k"
for c in vmod_xkey VSC_xkey vcc_xkey_if; do
    echo "gcc $xf -c $c.c -o $c.o"
    gcc $xf -c $c.c -o $c.o
done
echo "gcc $CF -shared -o libvmod_xkey.so vmod_xkey.o VSC_xkey.o vcc_xkey_if.o"
gcc $CF -shared -o libvmod_xkey.so vmod_xkey.o VSC_xkey.o vcc_xkey_if.o
cd /src

mkdir -p /opt/fellow /opt/xkey
cp slash/src/.libs/libvmod_slash.so /opt/fellow/
cp "$xk/libvmod_xkey.so" /opt/xkey/
sha256sum /opt/vinyl/sbin/vinyld /opt/vinyl/lib/libvinylapi.so.3 /opt/fellow/libvmod_slash.so /opt/xkey/libvmod_xkey.so > /opt/deps-binaries.sha256

cd /src/cachetag
CFLAGS="$CF" ./bootstrap --prefix=/opt/vinyl --with-vcache=vinyl --disable-demo-diagnostics --disable-test-hooks
make -j"$(nproc)" V=1
mkdir -p /opt/cachetag
cp src/.libs/libvmod_cachetag.so /opt/cachetag/
sha256sum /opt/cachetag/libvmod_cachetag.so >> /opt/deps-binaries.sha256
