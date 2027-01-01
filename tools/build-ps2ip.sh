#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PS2SDK_SRC="${PS2SDK_SRC:-$ROOT/ps2sdk}"
OUT="$ROOT/src/ee/lib/libps2ip.a"

if [ ! -f "$PS2SDK_SRC/ee/network/tcpip/Makefile" ]; then
  echo "error: PS2SDK source not found at: $PS2SDK_SRC" >&2
  echo "Place a ps2sdk source checkout at ./ps2sdk (or set PS2SDK_SRC), then retry." >&2
  exit 1
fi

make -C "$PS2SDK_SRC/ee/network/tcpip" clean all PS2SDKSRC="$PS2SDK_SRC"
mkdir -p "$(dirname "$OUT")"
cp -f "$PS2SDK_SRC/ee/network/tcpip/libps2ip.a" "$OUT"

echo "==> libps2ip.a copied to $OUT"
