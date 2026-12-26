#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd -- "${BASH_SOURCE[0]%/*}/.." && pwd)
mode=${1:-check}
if (($# > 0)); then shift; fi

if [[ $(uname -s) == Linux ]]; then
  echo "Already running on Linux; executing natively." >&2
  case "$mode" in
    check|test|sanitize)
      exec make -C "$repo_root" "$mode"
      ;;
    shell)
      exec "${SHELL:-/bin/bash}"
      ;;
    *)
      make -C "$repo_root" build
      exec env BGX_BIN="$repo_root/build/bgx" \
        PYTHONPATH="$repo_root/tests" python3 -m unittest -v "$mode" "$@"
      ;;
  esac
fi

if ! command -v container >/dev/null 2>&1; then
  echo "Apple 'container' CLI is required on macOS for Linux tests." >&2
  exit 1
fi

zig_version=$(cat "$repo_root/.zig-version")
base_image="ubuntu:24.04"
case "$(uname -m)" in
  arm64|aarch64) zig_arch=aarch64 ;;
  x86_64|amd64) zig_arch=x86_64 ;;
  *) echo "Unsupported host architecture: $(uname -m)" >&2; exit 1 ;;
esac

IFS= read -r -d '' setup_script <<'EOF' || true
set -eu
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends \
  bash clang git libclang-rt-18-dev libc6-dev make procps python3 xz-utils zsh
rm -rf /var/lib/apt/lists/*
mkdir -p /opt/zig
tar -xJf /tmp/zig-src/zig.tar.xz -C /opt/zig --strip-components=1
ln -sf /opt/zig/zig /usr/local/bin/zig
zig version
clang --version | head -n 1
EOF

setup_hash=$(printf '%s\n%s\n%s\n%s\n' "$base_image" "$zig_arch" "$zig_version" "$setup_script" | shasum -a 256 | cut -c1-12)
image="bgx-linux-dev:${zig_version}-${setup_hash}"

if ! container image inspect "$image" >/dev/null 2>&1; then
  echo "Building Linux test image ${image}..." >&2
  builder="bgx-image-build-$$"
  stage=$(mktemp -d)
  cleanup_builder() {
    container delete -f "$builder" >/dev/null 2>&1 || true
    rm -rf "$stage"
  }
  trap cleanup_builder EXIT
  zig_url="https://ziglang.org/download/${zig_version}/zig-${zig_arch}-linux-${zig_version}.tar.xz"
  echo "Downloading ${zig_url} on host..." >&2
  curl -fL --progress-bar "$zig_url" -o "$stage/zig.tar.xz"
  # Build with container run + commit so arm64 Macs do not need Rosetta/BuildKit.
  container run \
    --name "$builder" \
    --progress none \
    -m 2G \
    -v "$stage:/tmp/zig-src:ro" \
    "$base_image" \
    bash -c "$setup_script"
  container commit "$builder" "$image"
  cleanup_builder
  trap - EXIT
fi

run_args=(
  --rm
  --progress none
  --entrypoint /usr/bin/env
  -m 2G
  -u ubuntu
  -v "$repo_root:/work:ro"
  -w /work
  -e PYTHONDONTWRITEBYTECODE=1
  -e ZIG_LOCAL_CACHE_DIR=/tmp/zig-cache
  -e ZIG_GLOBAL_CACHE_DIR=/tmp/zig-global-cache
  -e UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
  -e GIT_CONFIG_COUNT=1
  -e GIT_CONFIG_KEY_0=safe.directory
  -e GIT_CONFIG_VALUE_0=/work
)

case "$mode" in
  check)
    exec container run "${run_args[@]}" "$image" \
      make BUILD=/tmp/bgx-build SANITIZE_BUILD=/tmp/bgx-sanitize check
    ;;
  test)
    exec container run "${run_args[@]}" "$image" \
      make BUILD=/tmp/bgx-build test
    ;;
  sanitize)
    exec container run "${run_args[@]}" "$image" \
      make SANITIZE_BUILD=/tmp/bgx-sanitize sanitize
    ;;
  shell)
    exec container run "${run_args[@]}" -it "$image" bash
    ;;
  *)
    exec container run "${run_args[@]}" "$image" \
      bash -euo pipefail -c '
        make BUILD=/tmp/bgx-build build
        BGX_BIN=/tmp/bgx-build/bgx \
          PYTHONPATH=/work/tests python3 -m unittest -v "$@"
      ' -- "$mode" "$@"
    ;;
esac
