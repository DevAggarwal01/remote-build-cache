#!/usr/bin/env bash
set -euo pipefail
project=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
fetch() {
  local name=$1 url=$2 tag=$3 commit=$4
  local destination="$project/.deps/workloads/$name"
  if [[ ! -e "$destination" ]]; then
    mkdir -p "$project/.deps/workloads"
    git clone --depth 1 --single-branch --branch "$tag" "$url" "$destination"
  fi
  [[ $(git -C "$destination" rev-parse HEAD) == "$commit" ]] || {
    echo "Unexpected $name revision; refusing to overwrite an existing checkout." >&2; return 1;
  }
  git -C "$destination" diff --quiet HEAD || {
    echo "Modified $name sources; refusing to use an unpinned workload." >&2; return 1;
  }
}
fetch googletest https://github.com/google/googletest.git v1.15.2 b514bdc898e2951020cbdca1304b75f5950d1f59
fetch abseil https://github.com/abseil/abseil-cpp.git 20240722.0 4447c7562e3bc702ade25105912dce503f0c4010
