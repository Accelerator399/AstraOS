#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Regenerate the two parsers used by the pinned Linux source in an offline build.
set -eu

linux=$(realpath "$1")
output=$(realpath -m "$2")
stage=$(mktemp -d)
trap 'rm -rf -- "$stage"' EXIT
trap 'exit 1' HUP INT TERM
cd "$stage"
for suite in kconfig dtc; do
    dir=scripts/$suite
    mkdir -p "$dir"
    case $suite in
        kconfig) prefix= ;;
        dtc) prefix=dtc- ;;
    esac
    lexer=${prefix}lexer
    parser=${prefix}parser
    flex -o "$dir/$lexer.lex.c" -L "$linux/$dir/$lexer.l"
    bison -o "$dir/$parser.tab.c" --defines="$dir/$parser.tab.h" -t -l "$linux/$dir/$parser.y"
    for file in "$dir/$lexer.lex.c" "$dir/$parser.tab.c" "$dir/$parser.tab.h"; do
        mv "$file" "$file.shipped"
    done
done

tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -cJf "$output" scripts
