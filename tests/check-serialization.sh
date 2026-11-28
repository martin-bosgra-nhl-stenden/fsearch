#!/usr/bin/env bash
set -Eeuo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
python3 - "$here" "$tmp/test.c" <<'PY'
from pathlib import Path
import sys
here=Path(sys.argv[1]); source=(here.parent/'src/fsearch_gtk4_clipboard.c').read_text()
a=source.index('static gboolean\nappend_path(')
b=source.index('\nstatic void\ncollect_worker',a)
Path(sys.argv[2]).write_text('#include <glib.h>\n#include <stdio.h>\n#include <string.h>\n'+source[a:b]+'\n'+(here/'clipboard-serialization-main.c').read_text())
PY
cc -std=c17 -Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $(pkg-config --cflags glib-2.0) "$tmp/test.c" -o "$tmp/test" $(pkg-config --libs glib-2.0)
"$tmp/test"
