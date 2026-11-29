#!/bin/sh
set -eu

source_path=$1
patch_path=$2
output_path=$3
output_dir=$(dirname "$output_path")
mkdir -p "$output_dir"
temporary_dir=$(mktemp -d "$output_dir/.civetweb.XXXXXX")
trap 'rm -rf "$temporary_dir"' EXIT

patch -s -f -F 0 -o "$temporary_dir/civetweb.c" \
    -r "$temporary_dir/rejected.patch" "$source_path" "$patch_path"
mv "$temporary_dir/civetweb.c" "$output_path"
