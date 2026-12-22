#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Starts a nested KWin in a window, with the effect loaded straight from the
# build directory. Rebuild, close the window, run this again: no logout.
#
#   tests/nested.sh [--size WxH] [--scale S] [--fresh] [COMMAND...]
#
# COMMAND (default: konsole) runs inside the nested session; start games and
# `kupscale` from there. The session has its own D-Bus and its own
# configuration in ~/.cache/kwin-neural-upscaler/nested; your
# ~/.config/kwinneuralupscalerrc is copied in at every start (--fresh also resets
# everything else).
set -euo pipefail

repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build="${KUP_BUILD_DIR:-$repo/build}"
home="${XDG_CACHE_HOME:-$HOME/.cache}/kwin-neural-upscaler/nested"
size=1600x900
scale=1
fresh=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        --size) size="$2"; shift 2 ;;
        --scale) scale="$2"; shift 2 ;;
        --fresh) fresh=1; shift ;;
        -h | --help) sed -n 5,14p "$0"; exit 0 ;;
        --) shift; break ;;
        *) break ;;
    esac
done
[[ $# -gt 0 ]] || set -- konsole

plugin="$build/bin/kwin/effects/plugins/kwin_neural_upscaler.so"
if [[ ! -f "$plugin" ]]; then
    echo "nested.sh: $plugin not found, build first: cmake --build $build" >&2
    exit 1
fi
if [[ -z "${WAYLAND_DISPLAY:-}" ]]; then
    echo "nested.sh: needs to run inside a Wayland session" >&2
    exit 1
fi

[[ $fresh == 1 ]] && rm -rf "$home"
mkdir -p "$home/config" "$home/data" "$home/cache"
user_rc="${XDG_CONFIG_HOME:-$HOME/.config}/kwinneuralupscalerrc"
[[ -f "$user_rc" ]] && cp "$user_rc" "$home/config/kwinneuralupscalerrc"
cat > "$home/config/kwinrc" <<'EOF'
[Plugins]
kwin_neural_upscalerEnabled=true
EOF

# the nested session's own paths; models from the repo and from
# tools/fetch-models.sh (which writes to the real data dir)
export KUP_FRAME_HELPER="$build/bin/kwin-neural-upscaler-frame"
export KUP_MODEL_DIR="$repo/models:${XDG_DATA_HOME:-$HOME/.local/share}/kwin-neural-upscaler/models"
export XDG_CONFIG_HOME="$home/config" XDG_DATA_HOME="$home/data" XDG_CACHE_HOME="$home/cache"
# the plugin in the build tree wins over an installed one
export QT_PLUGIN_PATH="$build/bin${QT_PLUGIN_PATH:+:$QT_PLUGIN_PATH}:$(qtpaths6 --query QT_INSTALL_PLUGINS 2>/dev/null || echo /usr/lib/qt6/plugins)"
# and this checkout's kupscale
export PATH="$repo/scripts:$PATH"
socket="wayland-kup-nested-$$"

echo "nested.sh: plugin $plugin"
echo "nested.sh: inside, try: kupscale status   (logs: $home/kwin.log)"
# own D-Bus session: the nested KWin must not take org.kde.KWin from yours
exec dbus-run-session -- kwin_wayland --xwayland --width "${size%x*}" --height "${size#*x}" --scale "$scale" \
    --socket "$socket" --no-lockscreen --exit-with-session "$(printf "%q " "$@")" 2> >(tee "$home/kwin.log" >&2)
