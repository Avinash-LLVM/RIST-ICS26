#!/usr/bin/env bash
set -euo pipefail

pass_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
bash "$pass_dir/build.sh"
exec bash "$pass_dir/tests/check-lower-single.sh"
