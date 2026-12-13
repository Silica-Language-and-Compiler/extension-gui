#!/usr/bin/env bash
# Builds and runs wrapper_test.c: the C wrapper on its own, with AddressSanitizer and
# UndefinedBehaviorSanitizer, driven from a C main that the wrapper's constructor moves onto a
# thread of its own, as it does Silica's. Needs a Mac with a display: windows appear briefly.
# Works in a new folder.
#   tools/wrapper_test.sh [seed]      # the seed chooses the damage to the requests
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
wrapper="$root/src/dangerous_exposure_source/gui/silica_gui.c"
work="$(mktemp -d "${TMPDIR:-/tmp}/silica-gui-test.XXXXXX")"
trap 'rm -rf "$work"' EXIT
"${CC:-clang}" -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined \
  -mmacosx-version-min="${MACOS_MIN_VERSION:-26.0}" \
  -DSILICA_GUI_C="\"$wrapper\"" -DSILICA_GUI_ENTRY="\"_main\"" -DSILICA_GUI_TEST_HOOKS \
  -o "$work/wrapper_test" "$root/tools/wrapper_test.c"
mkdir "$work/run"
cd "$work/run"
# Without a display every operation answers :no_display, and the program runs on the main thread.
SILICA_GUI_NO_DISPLAY=1 "$work/wrapper_test" --no-display
"$work/wrapper_test" "$@"
