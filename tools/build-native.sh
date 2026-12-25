#!/bin/bash
# Build vendor/lib/libbsg.a: the tree-sitter runtime, the shim and every grammar.
#
#   tools/build-native.sh [TRAINING_DIR]
#
# With a directory of source code, the runtime and the grammars it exercises are compiled with
# profile-guided optimisation, which makes parsing about 20% faster. Without one, plain -O3.
set -euo pipefail
cd "$(dirname "$0")/.."
train=${1:-}
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
jobs=$(( $(getconf _NPROCESSORS_ONLN) / 2 )); [ "$jobs" -gt 0 ] || jobs=1
flags="-O3 -DNDEBUG -w -fPIC -Ivendor/tree-sitter/include -Ivendor/tree-sitter/src -Ivendor/tree-sitter-typescript/typescript/src"
[ "$(uname)" = Darwin ] && flags="$flags -mmacosx-version-min=15.0 -mcpu=apple-m1"
profdata=llvm-profdata; [ "$(uname)" = Darwin ] && profdata="xcrun llvm-profdata"
srcs=$(ls csrc/shim.c csrc/langs/*.c)
compile() { # OUTDIR EXTRA_FLAGS SOURCES...
  mkdir -p "$1"
  export OUT=$1 FLAGS="$flags $2"; shift 2
  printf '%s\n' "$@" | xargs -P "$jobs" -n1 sh -c 'clang $FLAGS -c "$0" -o "$OUT/$(basename "$0" .c).o"'
}
compile "$work/plain" "" $srcs
if [ -n "$train" ]; then
  compile "$work/gen" "-fprofile-instr-generate" $srcs
  clang $flags -fprofile-instr-generate tools/train.c "$work"/gen/*.o -o "$work/train"
  LLVM_PROFILE_FILE="$work/raw" "$work/train" "$train"
  $profdata merge -o "$work/prof" "$work/raw"
  # Only what the training run executed: a never-run grammar would be optimised as cold code.
  compile "$work/plain" "-fprofile-instr-use=$work/prof" csrc/shim.c $(cat "$work/trained")
fi
mkdir -p vendor/lib; rm -f vendor/lib/libbsg.a
ar rcs vendor/lib/libbsg.a "$work"/plain/*.o
ls -la vendor/lib/libbsg.a
