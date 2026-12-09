#!/usr/bin/env bash
# Cross build ttyplot release binaries with zig cc, for many OSes and CPUs.
# This is not the regular build (see Makefile) and not the distro packages:
# it makes the binaries attached to GitHub releases.
#
#   ./crossbuild.sh [build]        build all targets into dist/
#   ./crossbuild.sh <target>...    build some targets (see: list)
#   ./crossbuild.sh test [target]  run the binaries' -v: Linux in docker+qemu, macOS here
#   ./crossbuild.sh sign [tag]     sign and notarize the macOS binaries: of dist/, or
#                                  of release tag, which then get replaced on it
#   ./crossbuild.sh list | clean
#
# sign needs DEV_ID and NOTARY_PROFILE in .env (see .env.example; git ignores
# .env), the Developer ID in the keychain, a notarytool keychain profile, and
# gh for a tag. The release workflow uploads unsigned macOS binaries; then run
# sign with the tag on a Mac.
#
# curses is linked statically everywhere except macOS, which has no static
# ncurses (its system libncurses is on every Mac). Linux is fully static (musl).
# The BSDs use their own static curses, which reads their own terminfo format,
# and link libc dynamically. Needs: zig, curl, tar, file; macOS targets need
# the macOS SDK (xcrun). Latest Alpine, FreeBSD, NetBSD and OpenBSD are found
# at build time.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")" && pwd)
ZIG=${ZIG:-zig}
BUILD=${BUILD:-$ROOT/build-zig}
DIST=${DIST:-$ROOT/dist}
VERSION=$(awk -F= '/^VERSION[[:space:]]*=/{gsub(/[ \t]/,"",$2);print $2;exit}' "$ROOT/Makefile")
ALPINE=https://dl-cdn.alpinelinux.org/alpine/latest-stable/main
FBSD=https://download.freebsd.org/releases
NBSD=https://cdn.netbsd.org/pub/NetBSD
OBSD=https://cdn.openbsd.org/pub/OpenBSD

# name | zig-target | curses source | docker platform ('-': not run in docker) | extra cflags
MANIFEST='
linux/x86_64       x86_64-linux-musl       alpine:x86_64          linux/amd64
linux/aarch64      aarch64-linux-musl      alpine:aarch64         linux/arm64
linux/armv7        arm-linux-musleabihf    alpine:armv7           linux/arm/v7
linux/armhf        arm-linux-musleabihf    alpine:armhf           linux/arm/v6   -mcpu=arm1176jzf_s
linux/x86          x86-linux-musl          alpine:x86             linux/386
linux/riscv64      riscv64-linux-musl      alpine:riscv64         linux/riscv64
macos/aarch64      aarch64-macos.11.0      macos                  -
macos/x86_64       x86_64-macos.10.13      macos                  -
freebsd/x86_64     x86_64-freebsd          freebsd:amd64/amd64    -
freebsd/aarch64    aarch64-freebsd         freebsd:arm64/aarch64  -
netbsd/x86_64      x86_64-netbsd           netbsd:amd64           -
netbsd/aarch64     aarch64-netbsd          netbsd:evbarm-aarch64  -
openbsd/x86_64     x86_64-openbsd          openbsd:amd64          -
openbsd/aarch64    aarch64-openbsd         openbsd:arm64          -
'

each_target() { printf '%s\n' "$MANIFEST" | awk 'NF && $1 !~ /^#/'; }
out_name()    { echo "ttyplot-$(echo "$1" | tr / -)"; }   # linux/x86_64 -> ttyplot-linux-x86_64
latest()      { sort -V -u | tail -1; }
get() {  # <url> <file>: download once
  [ -f "$2" ] && return 0
  curl -fsSL -o "$2.part" "$1"
  mv "$2.part" "$2"
}

# Each fetch_* sets SYSROOT: a dir with usr/include and the static curses libs.
# Not called in $(...), where bash ignores set -e.

fetch_alpine() {  # <arch>
  local arch=$1 base="$ALPINE/$1" list dev stc root f
  list=$(curl -fsSL "$base/")
  dev=$(printf '%s' "$list" | grep -oE 'ncurses-dev-[0-9][^"]*\.apk'    | latest)
  stc=$(printf '%s' "$list" | grep -oE 'ncurses-static-[0-9][^"]*\.apk' | latest)
  root="$BUILD/alpine-$arch-${stc%.apk}"
  if [ ! -f "$root/.done" ]; then
    rm -rf "$root"; mkdir -p "$root"
    for f in "$dev" "$stc"; do
      get "$base/$f" "$BUILD/$arch-$f"
      tar -xzf "$BUILD/$arch-$f" -C "$root" 2>/dev/null || true   # apk has extra headers
    done
    touch "$root/.done"
  fi
  SYSROOT=$root
}

fetch_terminfo() {  # Alpine's terminfo for the Linux test containers
  local base="$ALPINE/x86_64" f
  f=$(curl -fsSL "$base/" | grep -oE 'ncurses-terminfo-base-[0-9][^"]*\.apk' | latest)
  SYSROOT="$BUILD/terminfo-${f%.apk}"
  if [ ! -f "$SYSROOT/.done" ]; then
    get "$base/$f" "$BUILD/$f"
    rm -rf "$SYSROOT"; mkdir -p "$SYSROOT"
    tar -xzf "$BUILD/$f" -C "$SYSROOT" 2>/dev/null || true
    [ -f "$SYSROOT/etc/terminfo/x/xterm" ] || { echo "no xterm in $f" >&2; exit 1; }
    touch "$SYSROOT/.done"
  fi
}

fetch_freebsd() {  # <arch/machine>, e.g. amd64/amd64
  local mpath=$1 key ver root txz
  key=$(echo "$1" | tr / -)
  ver=$(curl -fsSL "$FBSD/$mpath/" | grep -oE '[0-9]+\.[0-9]+-RELEASE' | latest)
  root="$BUILD/freebsd-$key-$ver"; txz="$BUILD/freebsd-$key-$ver.txz"
  if [ ! -f "$root/.done" ]; then
    get "$FBSD/$mpath/$ver/base.txz" "$txz"
    rm -rf "$root"; mkdir -p "$root"
    # libncursesw.a is a linker script: INPUT(-lncursesw_real -ltinfow)
    tar -xf "$txz" -C "$root" ./usr/include ./usr/lib/libncursesw_real.a ./usr/lib/libtinfow.a
    touch "$root/.done"
  fi
  SYSROOT=$root
}

fetch_netbsd() {  # <machine>, e.g. amd64 or evbarm-aarch64
  local m=$1 ver root txz
  ver=$(curl -fsSL "$NBSD/" | grep -oE 'NetBSD-[0-9]+\.[0-9]+(\.[0-9]+)?/' | tr -d / | latest)
  root="$BUILD/netbsd-$m-$ver"; txz="$BUILD/netbsd-$m-$ver-comp.tar.xz"
  if [ ! -f "$root/.done" ]; then
    get "$NBSD/$ver/$m/binary/sets/comp.tar.xz" "$txz"
    rm -rf "$root"; mkdir -p "$root/shim"
    tar -xJf "$txz" -C "$root" ./usr/include ./usr/lib/libcurses.a ./usr/lib/libterminfo.a
    echo '#include <curses.h>' > "$root/shim/ncurses.h"   # NetBSD curses is not ncurses
    touch "$root/.done"
  fi
  SYSROOT=$root
}

fetch_openbsd() {  # <arch>, e.g. amd64 or arm64
  local a=$1 ver root tgz
  ver=$(curl -fsSL "$OBSD/" | grep -oE '"[0-9]+\.[0-9]+/' | tr -d '"/' | latest)
  root="$BUILD/openbsd-$a-$ver"; tgz="$BUILD/openbsd-$a-$ver-comp.tgz"
  if [ ! -f "$root/.done" ]; then
    get "$OBSD/$ver/$a/comp$(echo "$ver" | tr -d .).tgz" "$tgz"
    rm -rf "$root"; mkdir -p "$root"
    tar -xzf "$tgz" -C "$root" ./usr/include ./usr/lib/libcurses.a
    touch "$root/.done"
  fi
  SYSROOT=$root
}

build_one() {  # <name> <zig-target> <source> <extra-cflags...>
  local name=$1 target=$2 src=$3; shift 3
  local out root sdk; local -a cc=("$ZIG" cc -target "$target" -O2 -s "$@" -DVERSION_STR="\"$VERSION\"")
  out="$DIST/$(out_name "$name")"
  case "$src" in
    alpine:*)
      fetch_alpine "${src#alpine:}"; root=$SYSROOT
      "${cc[@]}" -static -DNCURSES_WIDECHAR=1 -I"$root/usr/include" "$ROOT/ttyplot.c" \
        -L"$root/usr/lib" -lncursesw -lm -o "$out" ;;
    macos)
      sdk=$(xcrun --sdk macosx --show-sdk-path)   # fails loudly when not on macOS
      "${cc[@]}" --sysroot "$sdk" -idirafter "$sdk/usr/include" "$ROOT/ttyplot.c" \
        -L/usr/lib -lncurses -lm -o "$out" ;;
    freebsd:*)
      fetch_freebsd "${src#freebsd:}"; root=$SYSROOT
      "${cc[@]}" -DNCURSES_WIDECHAR=1 -idirafter "$root/usr/include" "$ROOT/ttyplot.c" \
        "$root/usr/lib/libncursesw_real.a" "$root/usr/lib/libtinfow.a" -lm -o "$out" ;;
    netbsd:*)
      fetch_netbsd "${src#netbsd:}"; root=$SYSROOT
      "${cc[@]}" -I"$root/shim" -idirafter "$root/usr/include" "$ROOT/ttyplot.c" \
        "$root/usr/lib/libcurses.a" "$root/usr/lib/libterminfo.a" -lm -o "$out" ;;
    openbsd:*)
      fetch_openbsd "${src#openbsd:}"; root=$SYSROOT
      "${cc[@]}" -idirafter "$root/usr/include" "$ROOT/ttyplot.c" \
        "$root/usr/lib/libcurses.a" -lm -o "$out" ;;
    *) echo "unknown source $src" >&2; exit 1 ;;
  esac
  printf '  %-17s %s\n' "$name" "$(file -b "$out" | sed 's/, BuildID[^,]*//; s/, stripped//')"
}

selected() {  # <name> <filter...>: no filter selects all
  local name=$1; shift
  [ $# -eq 0 ] && return 0
  case " $* " in *" $name "*) return 0 ;; esac
  return 1
}

cmd_build() {
  mkdir -p "$BUILD" "$DIST"
  each_target | while read -r name target src _dplat extra; do
    selected "$name" "$@" || continue
    build_one "$name" "$target" "$src" $extra
  done
  echo "-> $DIST"
}

# Run -v, then plot 30 values for a second: the screen must show the title and
# the braille mark of line 1 (U+28FF). Linux runs in docker+qemu with Alpine's
# terminfo, macOS runs here; the BSDs cannot run here.
cmd_test() {
  local name target src dplat extra bin out a draw ti=
  draw=$(mktemp)
  if command -v docker >/dev/null; then mkdir -p "$BUILD"; fetch_terminfo; ti=$SYSROOT/etc/terminfo; fi
  each_target | while read -r name target src dplat extra; do
    selected "$name" "$@" || continue
    bin="$DIST/$(out_name "$name")"
    [ -f "$bin" ] || { printf '  %-17s not built\n' "$name"; exit 1; }
    case "$name" in
      linux/*)
        command -v docker >/dev/null || { printf '  %-17s skip: no docker\n' "$name"; continue; }
        docker run --rm -q --platform "$dplat" -e TERM=xterm -e LANG=C.UTF-8 \
          -v "$ti":/etc/terminfo:ro -v "$DIST":/d:ro alpine \
          sh -c "/d/${bin##*/} -v; seq 30 | timeout 1 /d/${bin##*/} -t probe; true" > "$draw" 2>&1 ;;
      macos/*)
        [ "$(uname)" = Darwin ] || { printf '  %-17s skip: not on macOS\n' "$name"; continue; }
        case "$name" in *aarch64) a=arm64 ;; *) a=x86_64 ;; esac   # x86_64: Rosetta
        arch -"$a" "$bin" -v > "$draw" 2>&1
        { seq 30 | TERM=xterm-256color LANG=en_US.UTF-8 arch -"$a" "$bin" -t probe >> "$draw" 2>&1 &
          sleep 1; kill $! 2>/dev/null; wait $! 2>/dev/null || true; } ;;
      *) printf '  %-17s skip: cannot run here\n' "$name"; continue ;;
    esac
    out=$(head -1 "$draw")
    if [ "$out" != "ttyplot $VERSION" ] || ! grep -q probe "$draw" ||
       ! LC_ALL=C grep -q -F $'\xe2\xa3\xbf' "$draw"; then
      printf '  %-17s FAIL: %s\n' "$name" "$(head -c 300 "$draw" | tr -c '[:print:]' ' ')"; exit 1
    fi
    printf '  %-17s ok: %s, draws\n' "$name" "$out"
  done
  rm -f "$draw"
}

# The value of KEY in .env: KEY := value (as Makefiles read it) or KEY=value.
conf() {
  [ -f "$ROOT/.env" ] || return 0
  sed -n "s/^[[:space:]]*$1[[:space:]]*:\{0,1\}=[[:space:]]*//p" "$ROOT/.env" |
    tail -1 | sed 's/[[:space:]]*$//; s/^"\(.*\)"$/\1/'
}

# Sign the macOS binaries with the Developer ID (hardened runtime, timestamp),
# have Apple notarize them and check that each one is in the ticket. A bare
# binary can't be stapled: Gatekeeper looks its ticket up online.
cmd_sign() {
  local tag=${1:-} dev prof dir want t f v n=0 id st k h
  [ "$(uname)" = Darwin ] || { echo "sign: needs macOS" >&2; exit 1; }
  dev=${DEV_ID:-$(conf DEV_ID)}; prof=${NOTARY_PROFILE:-$(conf NOTARY_PROFILE)}
  [ -n "$dev" ] && [ -n "$prof" ] ||
    { echo "sign: no DEV_ID or NOTARY_PROFILE: copy .env.example to .env and fill it in" >&2; exit 1; }
  security find-identity -v -p codesigning | grep -qF "\"$dev\"" ||
    { echo "sign: the DEV_ID identity is not in the keychain" >&2; exit 1; }
  t=$(mktemp -d); trap "rm -rf '$t'" EXIT   # expanded now: t is local
  if [ -n "$tag" ]; then
    dir=$t/ttyplot-$tag; want=$tag
    (cd "$ROOT" && gh release download "$tag" -p 'ttyplot-macos-*' -D "$dir")
    chmod +x "$dir"/ttyplot-macos-*
  else
    dir=$t/ttyplot-$VERSION; want=$VERSION
    mkdir -p "$dir"; cp "$DIST"/ttyplot-macos-* "$dir"/
  fi
  for f in "$dir"/ttyplot-macos-*; do
    v=$("$f" -v)   # x86_64 runs in Rosetta
    [ "$v" = "ttyplot $want" ] || { echo "sign: ${f##*/} says '$v', not ttyplot $want" >&2; exit 1; }
    codesign -f -s "$dev" -o runtime --timestamp "$f" 2> "$t/err" || { cat "$t/err" >&2; exit 1; }
    codesign --verify --strict "$f"
    n=$((n + 1))
  done
  echo "sign: $n binaries with the Developer ID"
  ditto -c -k --keepParent "$dir" "$t/mac.zip"
  xcrun notarytool submit "$t/mac.zip" --keychain-profile "$prof" \
    --wait --timeout 2h --output-format json > "$t/n.json" 2> "$t/n.err" || true
  id=$(plutil -extract id raw -o - "$t/n.json" 2>/dev/null) || id=
  st=$(plutil -extract status raw -o - "$t/n.json" 2>/dev/null) || st=
  echo "notarize: ${st:-no answer} $id"
  if [ "$st" != Accepted ]; then
    cat "$t/n.err" "$t/n.json" >&2
    [ -z "$id" ] || xcrun notarytool log "$id" --keychain-profile "$prof" >&2 || true
    exit 1
  fi
  xcrun notarytool log "$id" --keychain-profile "$prof" "$t/log.json" > /dev/null
  k=$(plutil -extract ticketContents raw -o - "$t/log.json")
  while [ "$k" -gt 0 ]; do
    k=$((k - 1)); plutil -extract "ticketContents.$k.cdhash" raw -o - "$t/log.json"
  done > "$t/ticket"
  for f in "$dir"/ttyplot-macos-*; do
    h=$(codesign -dvvv "$f" 2>&1 | sed -n 's/^CDHash=//p')
    grep -qx "$h" "$t/ticket" || { echo "sign: ${f##*/} is not in the ticket" >&2; exit 1; }
  done
  echo "notarize: all $n binaries are in the ticket"
  if [ -n "$tag" ]; then
    (cd "$ROOT" && gh release upload "$tag" "$dir"/ttyplot-macos-* --clobber)
    echo "sign: replaced the macOS binaries of release $tag"
  else
    cp "$dir"/ttyplot-macos-* "$DIST"/
    echo "sign: signed the macOS binaries in $DIST"
  fi
}

cmd=${1:-build}
case "$cmd" in
  build)          shift || true; cmd_build "$@" ;;
  test)           shift; cmd_test "$@" ;;
  sign)           shift; cmd_sign "$@" ;;
  list)           each_target | awk '{print $1}' ;;
  clean)          rm -rf "$BUILD"; rm -f "$DIST"/ttyplot-*; echo "cleaned $BUILD and $DIST/ttyplot-*" ;;
  */*)            cmd_build "$@" ;;
  -h|--help|help) sed -n '2,23p' "$0" ;;
  *)              echo "usage: $0 [build|test|sign|list|clean|<target>...]"; exit 1 ;;
esac
