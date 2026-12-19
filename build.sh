#!/usr/bin/env bash
# Examples: bash build.sh | bash build.sh xsd sqlite xtp | bash build.sh all
set -euo pipefail
XS_BUILD_ROOT=$(cd -- "$(dirname -- "$0")" && pwd)
exec python3 "$XS_BUILD_ROOT/tools/build.py" "$@"
