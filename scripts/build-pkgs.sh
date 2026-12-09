#!/bin/sh
# Build libnl and wpa_supplicant for one lin0 arch.
# Usage: scripts/build-pkgs.sh <aarch64|arm|x86_64> <prefix>
set -e

arch=$1
prefix=$2
root=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)

case "$arch" in
aarch64)
	cc=${PKGS_CC:-aarch64-linux-musl-gcc}
	host=aarch64-linux
	;;
arm)
	cc=${PKGS_CC:-arm-linux-musleabi-gcc}
	host=arm-linux
	;;
x86_64)
	if [ -n "$PKGS_CC" ]; then
		cc=$PKGS_CC
	elif [ -x "$root/rootfs/bin/musl-gcc" ]; then
		cc=$root/rootfs/bin/musl-gcc
	else
		cc=x86_64-linux-musl-gcc
	fi
	host=x86_64-linux
	;;
*)
	echo "error: arch must be aarch64, arm, or x86_64" >&2
	exit 1
	;;
esac

if ! command -v "$cc" >/dev/null 2>&1 && [ ! -x "$cc" ]; then
	echo "error: need a $arch musl compiler ($cc) for extra packages" >&2
	exit 1
fi

libnl=$root/build/libnl-3.11.0
wpa=$root/build/wpa_supplicant-2.11/wpa_supplicant
jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)

# libnl's ematch parser needs bison >= 3. macOS ships 2.3.
if bison --version 2>/dev/null | head -1 | grep -q ' 2\.'; then
	for b in /opt/homebrew/opt/bison/bin /usr/local/opt/bison/bin; do
		if [ -x "$b/bison" ]; then
			PATH="$b:$PATH"
			break
		fi
	done
	export PATH
fi

echo "==> libnl 3.11.0 ($arch)"
cd "$libnl"
make distclean >/dev/null 2>&1 || true
# lin0's dynamic linker is /lib/libc.so, not ld-musl-*.so.1.
export CFLAGS="-Os"
export LDFLAGS="-Wl,-rpath,/lib -Wl,-dynamic-linker,/lib/libc.so"
./configure --prefix="$prefix" --host="$host" CC="$cc" \
	--disable-static --enable-shared --disable-cli \
	--disable-dependency-tracking
make -j"$jobs"
make install

echo "==> wpa_supplicant 2.11 ($arch)"
cp "$root/configs/wpa_supplicant.config" "$wpa/.config"
cd "$wpa"
make clean >/dev/null 2>&1 || true
# lin0's dynamic linker is /lib/libc.so, not ld-musl-*.so.1.
# Export CFLAGS and LDFLAGS so the Makefile's += lines keep their -I paths.
export PKG_CONFIG_PATH="$prefix/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
export CFLAGS="-Os -I$prefix/include"
export LDFLAGS="-L$prefix/lib -Wl,-rpath,/lib -Wl,-dynamic-linker,/lib/libc.so"
make -j"$jobs" CC="$cc" wpa_supplicant wpa_cli

mkdir -p "$prefix/bin"
install -m 0755 wpa_supplicant wpa_cli "$prefix/bin/"
echo "extra packages installed in $prefix"
