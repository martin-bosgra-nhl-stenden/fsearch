#!/usr/bin/env bash
set -Eeuo pipefail
app=./build/src/test_fsearch_gtk4
[[ -x "$app" ]] || { echo "Build test executable first." >&2; exit 1; }
smoke_dir=""
trap 'if [[ -n "$smoke_dir" ]]; then rm -rf -- "$smoke_dir"; fi' EXIT
make_fixture() {
  mkdir -p "$1/indexed" "$1/config" "$1/cache"
  printf x > "$1/indexed/gtk4-smoke-a.txt"
  printf xxxx > "$1/indexed/gtk4-smoke-b.md"
}
clean_run() {
  # Remove process-level overrides, not global settings. Portal/system accent and
  # color scheme remain in effect. Only the preview's XDG files are isolated.
  local dir="$1"; shift
  env -u GTK_THEME -u GTK_PATH -u GTK_DATA_PREFIX \
      -u ADW_DEBUG_ACCENT_COLOR -u ADW_DEBUG_COLOR_SCHEME -u ADW_DEBUG_HIGH_CONTRAST -u ADW_DEBUG_HC \
      G_DEBUG=fatal-criticals XDG_CONFIG_HOME="$dir/config" XDG_CACHE_HOME="$dir/cache" \
      FSEARCH_GTK4_SMOKE_ROOT="$dir/indexed" "$@"
}
themed_run() {
  local dir="$1"; shift
  local original_config="${XDG_CONFIG_HOME:-$HOME/.config}"
  # Symlink only the GTK stylesheet directory so relative CSS imports resolve.
  # The app still has isolated settings and cache. No stylesheet is written.
  if [[ -d "$original_config/gtk-4.0" && ! -e "$dir/config/gtk-4.0" ]]; then
    ln -s -- "$original_config/gtk-4.0" "$dir/config/gtk-4.0"
  fi
  G_DEBUG=fatal-criticals XDG_CONFIG_HOME="$dir/config" XDG_CACHE_HOME="$dir/cache" \
    FSEARCH_GTK4_SMOKE_ROOT="$dir/indexed" "$@"
}
if [[ -n ${WAYLAND_DISPLAY:-} || -n ${DISPLAY:-} ]]; then
  printf '\n=== Graphical GTK4 smoke test (isolated, no GTK_THEME or user CSS) ===\n'
  smoke_dir="$(mktemp -d)"
  make_fixture "$smoke_dir"
  (ulimit -c 0; clean_run "$smoke_dir" timeout 60 "$app" --ui-smoke-test)
  rm -rf -- "$smoke_dir"
  smoke_dir="$(mktemp -d)"
  make_fixture "$smoke_dir"
  printf '\n=== Graphical GTK4 smoke test (current theme, 50,000 indexed files) ===\n'
  python3 - "$smoke_dir/indexed" <<'PYFILES'
from pathlib import Path
import sys
root = Path(sys.argv[1])
for i in range(50000):
    (root / f"bulk-{i:05d}.txt").touch()
PYFILES
  (ulimit -c 0; themed_run "$smoke_dir" env FSEARCH_SMOKE_BULK_COUNT=50000 timeout 180 "$app" --ui-smoke-test)
else
  printf '\nGraphical smoke test skipped: no desktop display found. Visual validation remains pending.\n'
fi
