#!/usr/bin/env bash
set -euo pipefail

TOOL_DIR="$(cd "$(dirname "$0")" && pwd)"
DIST_DIR="$TOOL_DIR/dist"
mkdir -p "$DIST_DIR"

TARGET="${1:-all}"

build_linux() {
  echo "==> Building PR Opti Benchmark (Linux x86_64)..."
  cargo build --manifest-path "$TOOL_DIR/Cargo.toml" --release
  cp "$TOOL_DIR/target/release/pr-opti-bench" "$DIST_DIR/pr-opti-bench-linux-x64.tmp"
  chmod +x "$DIST_DIR/pr-opti-bench-linux-x64.tmp"
  mv -f "$DIST_DIR/pr-opti-bench-linux-x64.tmp" "$DIST_DIR/pr-opti-bench-linux-x64"
  ls -lh "$DIST_DIR/pr-opti-bench-linux-x64"
}

build_windows() {
  echo "==> Building PR Opti Benchmark (Windows x86_64 GNU)..."
  cargo build --manifest-path "$TOOL_DIR/Cargo.toml" --release --target x86_64-pc-windows-gnu
  cp "$TOOL_DIR/target/x86_64-pc-windows-gnu/release/pr-opti-bench.exe" \
     "$DIST_DIR/pr-opti-bench-windows-x64.exe.tmp"
  mv -f "$DIST_DIR/pr-opti-bench-windows-x64.exe.tmp" \
     "$DIST_DIR/pr-opti-bench-windows-x64.exe"
  ls -lh "$DIST_DIR/pr-opti-bench-windows-x64.exe"
}

case "$TARGET" in
  linux)   build_linux ;;
  windows) build_windows ;;
  all)     build_linux; build_windows ;;
  *)
    echo "Usage: $0 [linux|windows|all]" >&2
    exit 2
    ;;
esac
