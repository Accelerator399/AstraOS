#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu

vendor=$1
destination=$2
archive=$(awk 'NR == 1 { print $2 }' "$vendor/SHA256SUMS")
parent=$(dirname "$destination")
mkdir -p "$parent"
stage=$(mktemp -d "$parent/.linux.XXXXXX")
trap 'rm -rf -- "$stage"' EXIT
trap 'exit 1' HUP INT TERM

cat "$vendor/$archive.00" "$vendor/$archive.01" > "$stage/$archive"
(cd "$stage" && sha256sum -c "$vendor/SHA256SUMS")
mkdir "$stage/source"
tar -xJf "$stage/$archive" -C "$stage/source" --strip-components=1
touch "$stage/source/.cscc-source"
rm -rf -- "$destination"
mv -- "$stage/source" "$destination"
