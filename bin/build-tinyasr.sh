#!/bin/sh
# Build vox with tinyasr enabled (in-process int4 Zipformer recognition).
#
# tinyasr is a Rust static library with a C ABI. This script checks out the
# dkaraush/tinyasr repo next to vox (or under $TINYASR_DIR), builds
# libtinyasr.a with cargo, and then runs the normal vox build pointed at it.
#
# Needs: the bin/build dependencies plus `cargo` (rust).
#
#   TINYASR_DIR=../tinyasr bin/build-tinyasr   # use an existing checkout
#   bin/build-tinyasr                          # clone + build it for you
set -eu

ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
TINYASR_DIR="${TINYASR_DIR:-$ROOT/../tinyasr}"
TINYASR_REV="${TINYASR_REV:-main}"

if [ ! -f "$TINYASR_DIR/include/tinyasr.h" ]; then
    echo "tinyasr: cloning into $TINYASR_DIR"
    git clone --depth 1 --branch "$TINYASR_REV" \
        https://github.com/dkaraush/tinyasr "$TINYASR_DIR"
fi

if [ ! -f "$TINYASR_DIR/target/release/libtinyasr.a" ]; then
    echo "tinyasr: building libtinyasr.a (release)"
    (cd "$TINYASR_DIR" && cargo build --release --lib)
fi

mkdir -p "$ROOT/build"
cd "$ROOT/build"
qmake6 "$ROOT/vox.pro" "TINYASR_DIR=$TINYASR_DIR"
python3 "$ROOT/tools/patch_cdb.py" "$PWD"
make -j"$(nproc)"

echo "Built $ROOT/build/vox (tinyasr enabled)"
