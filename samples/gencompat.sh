#!/bin/sh
set -eu
dir=$(CDPATH= cd -- "$(dirname -- "$0")/compat" && pwd)
ffmpeg=${FFMPEG:-ffmpeg}
vdpau=false
av1_variants=false
for option in "$@"; do
    case "$option" in
        --vdpau) vdpau=true ;;
        --av1-variants) av1_variants=true ;;
        *) echo "Usage: $0 [--vdpau] [--av1-variants]" >&2; exit 2 ;;
    esac
done

mpeg2() {
    name=$1
    bframes=$2
    "$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
        -frames:v 36 -an -c:v mpeg2video -pix_fmt yuv420p -g 12 -bf "$bframes" \
        -q:v 4 -f mpegts "$dir/$name.ts"
    "$ffmpeg" -v error -nostdin -y -c:v mpeg2video -i "$dir/$name.ts" \
        -map 0:v:0 -an -fps_mode passthrough -pix_fmt nv12 -f rawvideo "$dir/$name.nv12"
    if "$vdpau"; then
        "$ffmpeg" -v error -nostdin -y -hwaccel vdpau -hwaccel_output_format vdpau \
            -i "$dir/$name.ts" -map 0:v:0 -an -vf hwdownload,format=nv12 \
            -fps_mode passthrough -f rawvideo "$dir/$name.vdpau.nv12"
    fi
}

mpeg2 mpeg2-ip 0
mpeg2 mpeg2-ipb 2
"$ffmpeg" -v error -nostdin -y -c:v libdav1d -i "$dir/av1-key.ivf" \
    -frames:v 1 -pix_fmt nv12 -f rawvideo "$dir/av1-key.nv12"

"$ffmpeg" -v error -nostdin -y -c:v libdav1d -i "$dir/av1-key-10bit.ivf" \
    -frames:v 1 -pix_fmt p010le -f rawvideo "$dir/av1-key-10bit.p010"

# Moving AV1 samples for future independent inter-frame and high-depth emitters.
if "$av1_variants"; then
    for depth in 8 10; do
        if [ "$depth" -eq 8 ]; then
            pixel_format=yuv420p
            reference_format=nv12
        else
            pixel_format=yuv420p10le
            reference_format=p010le
        fi
        name=av1-inter-${depth}bit
        "$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
            -frames:v 24 -an -c:v libaom-av1 -cpu-used 8 -g 12 -pix_fmt "$pixel_format" \
            -f ivf "$dir/$name.ivf"
        "$ffmpeg" -v error -nostdin -y -c:v libdav1d -i "$dir/$name.ivf" \
            -pix_fmt "$reference_format" -f rawvideo "$dir/$name.raw"
    done
fi
