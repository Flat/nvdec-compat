#!/bin/sh
set -eu

dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)/compat
mkdir -p "$dir"
work=$(mktemp -d "$dir/.vc1.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
trap 'exit 1' HUP INT TERM

source=${VC1_FATE_SAMPLE:-$work/SA00050.vc1}
if [ -z "${VC1_FATE_SAMPLE:-}" ]; then
    curl --fail --silent --show-error --location --max-time 60 \
        https://fate-suite.ffmpeg.org/vc1/SA00050.vc1 -o "$source"
fi
printf '%s  %s\n' 29cf8bebc87be73a1b7a6169aff4c1c36d8891a20c200da7676560fefe3e461c "$source" \
    | sha256sum --check --status

ffmpeg=${FFMPEG:-ffmpeg}
"$ffmpeg" -v error -nostdin -y -f vc1 -i "$source" \
    -map 0:v:0 -c:v copy -frames:v 12 -f vc1 "$work/vc1-ip.vc1"
"$ffmpeg" -v error -nostdin -y -f vc1 -c:v vc1 -i "$work/vc1-ip.vc1" \
    -pix_fmt nv12 -fps_mode passthrough -f rawvideo "$work/vc1-ip.nv12"
mv -- "$work/vc1-ip.vc1" "$work/vc1-ip.nv12" "$dir/"
