#!/usr/bin/env bash
# Downloads the upstream model weights and converts them to .vnm.
#
#   tools/fetch-models.sh [--dest DIR] [--all] [--only artcnn|cunny|nene2x|compact]
#
# Without --all it makes exactly the set shipped in models/; to update that
# set after bumping a pinned revision below:  tools/fetch-models.sh --dest models
# --all adds the larger and in-between ArtCNN and CuNNy models.
# --only compact downloads Sirosky's Compact models (Ani4K v2, AniScale 2,
# AniSD, OpenProteus). They are CC BY-NC(-SA) 4.0 (free for non-commercial
# use), so they are not shipped: install them for yourself with
#   tools/fetch-models.sh --only compact
# Default destination: ~/.local/share/kwin-neural-upscaler/models (found by the
# effect without reinstalling).
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
dest="${XDG_DATA_HOME:-$HOME/.local/share}/kwin-neural-upscaler/models"
cache="${XDG_CACHE_HOME:-$HOME/.cache}/kwin-neural-upscaler"
all=0
only=
while [[ $# -gt 0 ]]; do
    case "$1" in
        --dest) dest="$2"; shift 2 ;;
        --all) all=1; shift ;;
        --only) only="$2"; shift 2 ;;
        -h|--help) sed -n 2,10p "$0"; exit 0 ;;
        *) echo "unknown option $1" >&2; exit 2 ;;
    esac
done

# pinned upstream revisions (verified with tools/convert_*.py --check)
ARTCNN_URL=https://github.com/Artoriuz/ArtCNN.git
ARTCNN_REV=0837e5326e710f49e2ab0a8d995da0708047442e
CUNNY_URL=https://github.com/funnyplanter/CuNNy.git
CUNNY_REV=906031bb00c15dd6a6bbbaa21c0eb0b724ca8437
NENE_URL=https://github.com/Oomfievroomfie/nene2x.git
NENE_REV=01f99ec8c88b31ff51b719ba27911f4993ceffa4

case "$only" in
    "" | artcnn | cunny | nene2x | compact) ;;
    *) echo "--only: artcnn, cunny, nene2x or compact" >&2; exit 2 ;;
esac
# compact models only on request (not shipped)
want() { [[ ( -z "$only" && "$1" != compact ) || "$only" == "$1" ]]; }

mkdir -p "$cache/src" "$dest"

fetch() { # name url rev
    local dir="$cache/src/$1"
    if [[ ! -d "$dir/.git" ]]; then
        git init -q "$dir"
        git -C "$dir" remote add origin "$2"
    fi
    if [[ "$(git -C "$dir" rev-parse -q --verify HEAD 2>/dev/null)" != "$3" ]]; then
        echo ":: fetching $1 @ ${3:0:12}"
        git -C "$dir" fetch -q --depth 1 origin "$3"
        git -C "$dir" checkout -q --detach FETCH_HEAD
    fi
}

if [[ ! -x "$cache/venv/bin/python" ]]; then
    echo ":: creating python venv in $cache/venv"
    python3 -m venv "$cache/venv"
    "$cache/venv/bin/pip" install -q -r "$here/requirements.txt"
fi
py=("$cache/venv/bin/python" -I)

convert() { # converter src name
    echo ":: $3"
    "${py[@]}" "$here/convert_$1.py" "$2" "$dest/$3.vnm" --name "$3" >/dev/null
}

if want artcnn; then
fetch ArtCNN "$ARTCNN_URL" "$ARTCNN_REV"
a="$cache/src/ArtCNN/ONNX"
convert artcnn "$a/ArtCNN_C4F16.onnx" artcnn-c4f16
convert artcnn "$a/ArtCNN_C4F32.onnx" artcnn-c4f32
convert artcnn "$a/ArtCNN_R8F64.onnx" artcnn-r8f64
if [[ $all == 1 ]]; then
    convert artcnn "$a/ArtCNN_C4F32_DS.onnx" artcnn-c4f32-ds
    convert artcnn "$a/ArtCNN_R16F96.onnx" artcnn-r16f96
fi
fi

if want cunny; then
fetch CuNNy "$CUNNY_URL" "$CUNNY_REV"
c="$cache/src/CuNNy/pretrained"
for m in veryfast fast 4x16 8x32; do
    convert cunny "$c/$m-NVL.pickle" "cunny-$m"
done
if [[ $all == 1 ]]; then
    for m in faster 3x12 4x12 4x24 4x32; do
        convert cunny "$c/$m-NVL.pickle" "cunny-$m"
    done
fi
fi

# nene2x: CC0 / 0BSD / Unlicense (readme of the pinned revision); all shipped
if want nene2x; then
    fetch nene2x "$NENE_URL" "$NENE_REV"
    n="$cache/src/nene2x/pretrained"
    for s in pico nano micro mini small medium big big2 silly mega; do
        f=("$n"/nene2x_"${s}"_*.safetensors)
        convert nene2x "${f[0]}" "nene2x-$s"
    done
fi

# Sirosky's Compact (SRVGGNetCompact) models: pinned files and their sha256
if want compact; then
    hub=https://github.com/Sirosky/Upscale-Hub/releases/download
    mkdir -p "$cache/compact"
    while read -r name file sum; do
        f="$cache/compact/$(basename "$file")"
        if [[ ! -f "$f" ]] || ! echo "$sum  $f" | sha256sum -c --quiet - 2>/dev/null; then
            echo ":: downloading $(basename "$file")"
            curl -fsSL -o "$f.part" "$hub/$file"
            if ! echo "$sum  $f.part" | sha256sum -c --quiet -; then
                echo "checksum mismatch for $file" >&2
                rm -f "$f.part"
                exit 1
            fi
            mv "$f.part" "$f"
        fi
        convert compact "$f" "$name"
    done <<'LIST'
ani4kv2-compact Ani4K-v2/2x_Ani4Kv2_G6i2_Compact_107500.pth fe99290e9e4f95424219566dbe159184a123587622cc00bc632b1eecbd07d7a4
ani4kv2-ultracompact Ani4K-v2/2x_Ani4Kv2_G6i2_UltraCompact_105K.pth 98b0821fc3603933c37657b2142b800c64bed2ad5591de6d0f4587004c7570cb
aniscale2-compact AniScale2/2x_AniScale2S_Compact_i8_60K.pth 916ddf99eac77008834a8aeb3dc74b64b17eee02932c18bca93cfa093106e85d
anisd-compact AniSD/2x_AniSD_G6i1b_Compact_102500.pth 886004a9cf1fcf757c9213c484cbba4dbf5f2a41041b9384c238984760c0f48c
openproteus-compact OpenProteus/2x_OpenProteus_Compact_i2_70K.pth a943566242a830ace576b768921a63ddde2baf826b90712e869d937603008708
LIST
fi

echo ":: models in $dest:"
ls "$dest"

# the effect re-reads the model folder when it reloads its settings
reloaded=0
for q in qdbus6 qdbus; do
    if command -v "$q" >/dev/null 2>&1 \
        && "$q" org.kde.KWin /NeuralUpscaler org.kde.kwin.NeuralUpscaler.Reload >/dev/null 2>&1; then
        reloaded=1
        break
    fi
done
if [ "$reloaded" = 1 ]; then
    echo ":: the upscaler in KWin now knows the new models"
else
    echo ":: the upscaler is not running: the models are used once it is enabled"
fi
echo ":: if the KWin Neural Upscaler settings window is open, close and reopen it"
echo "   to see the new models in its list"
