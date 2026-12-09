#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=${1:-"$repo/images"}
release=pre-20250615
base=https://github.com/oscomp/testsuits-for-oskernel/releases/download/$release
mkdir -p "$out"
stage=$(mktemp -d "$out/.download.XXXXXX")
trap 'rm -rf -- "$stage"' EXIT
trap 'exit 1' HUP INT TERM

for arch in rv la; do
    case $arch in
        rv) expected=2b59aee4d26681b2d78a8faa615ac216f723a8ea157544e7867bbc8c77aac087 ;;
        la) expected=3cbeae1095d788cd8255e4929bcc6dace96dbe4999b6eaec003ae6fe2cdba42b ;;
    esac
    name=sdcard-$arch.img
    compressed="$out/$name.xz"
    if ! [ -f "$compressed" ]; then
        curl --fail --silent --show-error --location --retry 3 \
            --output "$stage/$name.xz" "$base/$name.xz"
        printf '%s  %s\n' "$expected" "$stage/$name.xz" | sha256sum -c
        mv "$stage/$name.xz" "$compressed"
    fi
    printf '%s  %s\n' "$expected" "$compressed" | sha256sum -c
    if ! [ -f "$out/$name" ]; then
        ln "$compressed" "$stage/$name.xz"
        xz -dk "$stage/$name.xz"
        mv "$stage/$name" "$out/$name"
    fi
done
