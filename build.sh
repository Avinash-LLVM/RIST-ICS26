#!/usr/bin/env bash
set -euo pipefail

pass_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
tools_dir=$(python3 "$pass_dir/toolchain.py" llvm-config opt)
config="$tools_dir/llvm-config"
compiler=${CXX:-/usr/bin/g++-11}
if ! command -v -- "$compiler" >/dev/null; then
  echo "Cannot find plugin compiler '$compiler'. Set CXX to a compatible C++ compiler executable." >&2
  exit 1
fi

# LLVM 10 prints its leading include paths without shell quoting.
flags=$("$config" --cxxflags)
source_include=$("$config" --includedir)
object_root=$("$config" --obj-root)
llvm_flags=()
for include in "$source_include" "$object_root/include"; do
  if [[ "$flags " == "-I$include "* ]]; then
    llvm_flags+=("-I$include")
    flags=${flags#"-I$include"}
    flags=${flags# }
  fi
done
read -r -a remaining_flags <<< "$flags"

# Publish a complete plugin only after the selected opt can load and run it.
build_dir=$(mktemp -d "$pass_dir/.rist-build.XXXXXXXX")
trap 'rm -rf -- "$build_dir"' EXIT
"$compiler" "${llvm_flags[@]}" "${remaining_flags[@]}" -fPIC -shared \
  "$pass_dir/RIST.cpp" "$pass_dir/PointLoop.cpp" "$pass_dir/Tile.cpp" \
  "$pass_dir/Branching.cpp" "$pass_dir/Phases.cpp" "$pass_dir/Skew.cpp" -o "$build_dir/RIST.so"
"$tools_dir/opt" -load "$build_dir/RIST.so" -rist -verify -disable-output </dev/null
mv -f -- "$build_dir/RIST.so" "$pass_dir/RIST.so"
