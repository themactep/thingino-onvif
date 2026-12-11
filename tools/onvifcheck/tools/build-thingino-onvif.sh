#!/bin/bash
# build-thingino-onvif.sh: build thingino-onvif for the host, so onvifcheck can run against it
# with no camera (tools/onvif_host.py serves it).
#
#   build-thingino-onvif.sh SRC OUT
#
# SRC is a thingino-onvif source: a git checkout (its HEAD is built; uncommitted changes are
# not), a source folder, or a git URL with an optional @REF (default
# https://github.com/themactep/thingino-onvif@master). OUT gets the three programs
# (onvif_simple_server, onvif_notify_server, wsd_simple_server) beside the tree's res/, ready
# for `onvif_host.py --tree OUT`.
#
# The libraries thingino-onvif links are built once into CACHE (default
# ~/.cache/onvifcheck/deps), at the versions Thingino's firmware ships them, each download
# checked against its SHA-256: jct 1.2.1, mxml 4.0.4 and mbedtls 3.6.7 (crypto only).
# Needs gcc, make, curl, tar and bzip2. JOBS sets make's -j (default: nproc).
set -euo pipefail

SRC=${1:-}
OUT=${2:-}
if [ -z "$SRC" ] || [ -z "$OUT" ]; then
	echo "usage: build-thingino-onvif.sh SRC OUT   (SRC: a checkout, a folder, or URL[@REF])" >&2
	exit 2
fi
CACHE=${CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/onvifcheck/deps}
JOBS=${JOBS:-$(nproc)}
P=$CACHE/prefix

fetch() { # URL FILE SHA256
	local f=$CACHE/dl/$2
	if [ ! -f "$f" ]; then
		mkdir -p "$CACHE/dl"
		curl -fsSL -o "$f.part" "$1"
		mv "$f.part" "$f"
	fi
	echo "$3  $f" | sha256sum -c --quiet - || {
		echo "checksum mismatch: $f" >&2
		rm -f "$f"
		exit 1
	}
}

deps() {
	[ -f "$P/.done-1" ] && return 0
	rm -rf "$P" "$CACHE/build"
	mkdir -p "$P/lib" "$P/include" "$CACHE/build"
	fetch https://github.com/themactep/jct/archive/refs/tags/v1.2.1.tar.gz jct-1.2.1.tar.gz \
		e6ffc8061b56a30d85d401ba76d78b75c5bc57a39f094666c809d38369d30b5d
	fetch https://github.com/michaelrsweet/mxml/releases/download/v4.0.4/mxml-4.0.4.tar.gz mxml-4.0.4.tar.gz \
		c8d1728d6ccf71a862a1538bd5e132daa2181bb42fe14b078baa2ec1510c0150
	fetch https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.7/mbedtls-3.6.7.tar.bz2 mbedtls-3.6.7.tar.bz2 \
		a7e8bcbec0e6f761b4af24f25677626b35f762f68eef79c08677a363212d11f6
	local b=$CACHE/build
	tar -xzf "$CACHE/dl/jct-1.2.1.tar.gz" -C "$b"
	tar -xzf "$CACHE/dl/mxml-4.0.4.tar.gz" -C "$b"
	tar -xjf "$CACHE/dl/mbedtls-3.6.7.tar.bz2" -C "$b"

	echo "== jct 1.2.1"
	make -s -C "$b/jct-1.2.1" -j"$JOBS" CC=gcc lib >/dev/null
	cp "$b/jct-1.2.1/libjct.a" "$P/lib/"
	cp "$b"/jct-1.2.1/src/*.h "$P/include/"

	echo "== mxml 4.0.4"
	(cd "$b/mxml-4.0.4" && ./configure -q --prefix="$P" --disable-shared --enable-static >/dev/null &&
		make -s -j"$JOBS" >/dev/null && make -s install >/dev/null)

	echo "== mbedtls 3.6.7 (crypto)"
	make -s -C "$b/mbedtls-3.6.7/library" -j"$JOBS" CC=gcc libmbedcrypto.a >/dev/null
	cp "$b/mbedtls-3.6.7/library/libmbedcrypto.a" "$P/lib/"
	cp -r "$b/mbedtls-3.6.7/include/mbedtls" "$b/mbedtls-3.6.7/include/psa" "$P/include/"
	touch "$P/.done-1"
}

deps

rm -rf "$OUT"
mkdir -p "$OUT"
if [ -d "$SRC" ] && [ "$(git -C "$SRC" rev-parse --show-toplevel 2>/dev/null)" = "$(cd "$SRC" && pwd -P)" ]; then
	git -C "$SRC" archive HEAD | tar -x -C "$OUT"
	echo "== thingino-onvif $(git -C "$SRC" rev-parse --short HEAD)"
elif [ -d "$SRC" ]; then
	cp -a "$SRC"/. "$OUT"/
	echo "== thingino-onvif from $SRC"
else
	url=${SRC%@*}
	ref=master
	[ "$url" != "$SRC" ] && ref=${SRC##*@}
	tmp=$(mktemp -d)
	trap 'rm -rf "$tmp"' EXIT
	git clone -q "$url" "$tmp/src"
	git -C "$tmp/src" checkout -q "$ref"
	git -C "$tmp/src" archive HEAD | tar -x -C "$OUT"
	echo "== thingino-onvif $url $ref ($(git -C "$tmp/src" rev-parse --short HEAD))"
fi
make -C "$OUT" -j"$JOBS" HAVE_MBEDTLS=y CC=gcc \
	MXML_CFLAGS="-I$P/include/libmxml4 -I$P/include" MXML_LIBS="-L$P/lib -lmxml4" \
	CFLAGS="-I$P/include -O1 -g" LDFLAGS="-L$P/lib" \
	onvif_simple_server onvif_notify_server wsd_simple_server >"$OUT/build.log" 2>&1 || {
	tail -30 "$OUT/build.log"
	exit 1
}
ls -l "$OUT"/onvif_simple_server "$OUT"/onvif_notify_server "$OUT"/wsd_simple_server
