#!/usr/bin/env bash
set -euo pipefail
project_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$project_dir"
export VCPKG_DISABLE_METRICS=1
export VCPKG_MAX_CONCURRENCY="${VCPKG_MAX_CONCURRENCY:-2}"

pin() {
  python3 -c 'import json,sys; print(json.load(open("dependencies.lock.json"))[sys.argv[1]])' "$1"
}
checkout() {
  local url="$1" directory="$2" commit="$3"
  if [[ ! -d "$directory" ]]; then
    git clone --filter=blob:none --no-checkout "$url" "$directory"
    git -C "$directory" checkout --detach "$commit"
  fi
  if [[ "$(git -C "$directory" rev-parse HEAD)" != "$commit" ]]; then
    printf 'Dependency %s is not at pinned commit %s; refusing to overwrite it.\n' "$directory" "$commit" >&2
    exit 1
  fi
}
mkdir -p .deps
checkout https://github.com/microsoft/vcpkg.git .deps/vcpkg "$(pin vcpkg_commit)"
checkout https://github.com/bazelbuild/remote-apis.git .deps/remote-apis "$(pin remote_apis_commit)"
checkout https://github.com/googleapis/googleapis.git .deps/googleapis "$(pin googleapis_commit)"
if [[ ! -x .deps/vcpkg/vcpkg ]]; then
  .deps/vcpkg/bootstrap-vcpkg.sh -disableMetrics
fi

bazel_version="$(pin bazel_version)"
bazel_path=".deps/bazel-$bazel_version"
if [[ ! -f "$bazel_path" ]]; then
  curl --fail --location --retry 2 --output "$bazel_path" \
    "https://github.com/bazelbuild/bazel/releases/download/$bazel_version/bazel-$bazel_version-linux-x86_64"
fi
printf '%s  %s\n' "$(pin bazel_linux_x86_64_sha256)" "$bazel_path" | sha256sum --check
chmod +x "$bazel_path"
.deps/vcpkg/vcpkg install --triplet x64-linux --x-install-root=build/vcpkg_installed --disable-metrics
printf 'Dependencies ready. Configure with: cmake --preset dev\n'
