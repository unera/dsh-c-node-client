#!/usr/bin/env bash
# Install the latest c-dshnc release into ~/.local/bin.
#   curl -fsSL https://raw.githubusercontent.com/unera/dsh-c-node-client/master/install.sh | bash -
set -euo pipefail

repo="unera/dsh-c-node-client"
base="https://github.com/${repo}/releases/latest/download"

os="$(uname -s)"
arch="$(uname -m)"
dest_name="c-dshnc"
case "$os" in
  Linux)
    case "$arch" in
      x86_64|amd64) asset="c-dshnc-linux-x64" ;;
      *) echo "install.sh: no prebuilt binary for Linux $arch (only x86_64)" >&2; exit 1 ;;
    esac
    ;;
  Darwin)
    case "$arch" in
      arm64|aarch64) asset="c-dshnc-macos-arm64" ;;
      *) echo "install.sh: no prebuilt binary for macOS $arch (only arm64)" >&2; exit 1 ;;
    esac
    ;;
  MINGW*|MSYS*|CYGWIN*|Windows_NT)
    case "$arch" in
      x86_64|amd64) asset="c-dshnc-windows-x64.exe"; dest_name="c-dshnc.exe" ;;
      *) echo "install.sh: no prebuilt binary for Windows $arch (only x86_64)" >&2; exit 1 ;;
    esac
    ;;
  *)
    echo "install.sh: unsupported OS: $os" >&2
    exit 1
    ;;
esac

bindir="${HOME}/.local/bin"
mkdir -p "$bindir"
dest="${bindir}/${dest_name}"
tmp="${dest}.tmp.$$"
trap 'rm -f "$tmp"' EXIT

echo "downloading ${asset} ..."
if command -v curl >/dev/null 2>&1; then
  curl -fsSL "${base}/${asset}" -o "$tmp"
elif command -v wget >/dev/null 2>&1; then
  wget -qO "$tmp" "${base}/${asset}"
else
  echo "install.sh: neither curl nor wget found" >&2
  exit 1
fi

chmod +x "$tmp"
mv -f "$tmp" "$dest"
trap - EXIT

echo "installed ${dest}"
"$dest" --version 2>/dev/null || true

case ":${PATH}:" in
  *":${bindir}:"*) ;;
  *) echo "note: ${bindir} is not in PATH; add it: export PATH=\"\$HOME/.local/bin:\$PATH\"" ;;
esac
