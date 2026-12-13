#!/bin/sh
set -eu
samples=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
dir=$samples/compat
mkdir -p "$dir"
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

# Verify the external VC-1 sample before spending time encoding the other videos.
if "$vdpau"; then
    sh "$samples/genvc1.sh" --vdpau
else
    sh "$samples/genvc1.sh"
fi

vdpau_reference() {
    "$ffmpeg" -v error -nostdin -y -hwaccel vdpau -hwaccel_output_format vdpau \
        -i "$dir/$1.$2" -map 0:v:0 -an -vf hwdownload,format=nv12 \
        -fps_mode passthrough -f rawvideo "$dir/$1.vdpau.nv12"
}

mpeg12() {
    name=$1
    bframes=$2
    codec=$3
    "$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
        -frames:v 36 -an -c:v "$codec" -pix_fmt yuv420p -g 12 -bf "$bframes" \
        -q:v 4 -f mpegts "$dir/$name.ts"
    "$ffmpeg" -v error -nostdin -y -c:v "$codec" -i "$dir/$name.ts" \
        -map 0:v:0 -an -fps_mode passthrough -pix_fmt nv12 -f rawvideo "$dir/$name.nv12"
    if "$vdpau"; then
        if [ "$codec" = mpeg1video ]; then
            (
                cd "$dir/../.."
                meson compile -C "${BUILD_DIR:-build}" mpeg1_vdpau_ref
                "${BUILD_DIR:-build}/mpeg1_vdpau_ref" "$dir/$name.ts" "$dir/$name.vdpau.nv12"
            )
        else
            vdpau_reference "$name" ts
        fi
    fi
}

mpeg12 mpeg1-ipb 2 mpeg1video
mpeg12 mpeg2-ip 0 mpeg2video
mpeg12 mpeg2-ipb 2 mpeg2video

mpeg4() {
    name=$1
    profile=$2
    frames=$3
    bframes=$4
    quantizer=$5
    "$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
        -frames:v "$frames" -an -c:v mpeg4 -profile:v "$profile" -pix_fmt yuv420p \
        -g 12 -bf "$bframes" -q:v "$quantizer" -ps 0 -f m4v "$dir/$name.m4v"
    "$ffmpeg" -v error -nostdin -y -c:v mpeg4 -idct xvid -i "$dir/$name.m4v" \
        -pix_fmt nv12 -fps_mode passthrough -f rawvideo "$dir/$name.nv12"
    if "$vdpau"; then
        vdpau_reference "$name" m4v
    fi
}

mpeg4 mpeg4-ip 0 12 0 4
mpeg4 mpeg4-ipb 15 16 2 3

# Progressive Baseline, one slice per picture and a single past reference.
"$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
    -frames:v 12 -an -c:v libx264 -profile:v baseline -pix_fmt yuv420p \
    -x264-params 'ref=1:bframes=0:keyint=12:min-keyint=12:scenecut=0:aud=1:slices=1' \
    -f h264 "$dir/h264-ip.h264"
"$ffmpeg" -v error -nostdin -y -c:v h264 -i "$dir/h264-ip.h264" \
    -pix_fmt nv12 -fps_mode passthrough -f rawvideo "$dir/h264-ip.nv12"
if "$vdpau"; then
    vdpau_reference h264-ip h264
fi

# Progressive Main with one slice and one active past reference.
"$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
    -frames:v 12 -an -c:v libx265 -profile:v main -pix_fmt yuv420p \
    -x265-params 'pools=none:frame-threads=1:log-level=error:ref=1:bframes=0:keyint=12:min-keyint=12:scenecut=0:aud=1:weightp=0:wpp=0:slices=1' \
    -f hevc "$dir/hevc-ip.hevc"
"$ffmpeg" -v error -nostdin -y -c:v hevc -i "$dir/hevc-ip.hevc" \
    -pix_fmt nv12 -fps_mode passthrough -f rawvideo "$dir/hevc-ip.nv12"
if "$vdpau"; then
    vdpau_reference hevc-ip hevc
fi

# One VP8 keyframe followed by visible inter frames with one token partition.
"$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
    -frames:v 12 -an -c:v libvpx -pix_fmt yuv420p -crf 20 -b:v 1M -g 12 \
    -auto-alt-ref 0 -lag-in-frames 0 -f ivf "$dir/vp8-ip.ivf"
"$ffmpeg" -v error -nostdin -y -c:v libvpx -i "$dir/vp8-ip.ivf" \
    -pix_fmt nv12 -fps_mode passthrough -f rawvideo "$dir/vp8-ip.nv12"

av1_keyframe() {
    name=$1
    pixel_format=$2
    reference_format=$3
    crf=$4
    cpu_used=$5
    shift 5
    "$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
        -frames:v 1 -an -c:v libaom-av1 -cpu-used "$cpu_used" -crf "$crf" -pix_fmt "$pixel_format" "$@" \
        -f ivf "$dir/$name.ivf"
    "$ffmpeg" -v error -nostdin -y -c:v libdav1d -i "$dir/$name.ivf" \
        -frames:v 1 -pix_fmt "$reference_format" -f rawvideo "$dir/$name.${reference_format%le}"
}

# Keep separate tests for NVDEC default CDF categories 2 and 3.
# Tile cropped testsrc2 frames so the 8-bit keyframe still exercises IntraBC.
av1_keyframe av1-key yuv420p nv12 28 4 -vf 'crop=160:120,tile=4x3' -usage allintra \
    -aom-params tune-content=screen:enable-intrabc=1:enable-cdef=0:enable-restoration=0
av1_keyframe av1-key-10bit yuv420p10le p010le 28 8
av1_keyframe av1-key-10bit-q3 yuv420p10le p010le 55 8

"$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
    -frames:v 1 -an -c:v libvpx-vp9 -pix_fmt yuv420p -crf 32 -b:v 0 -tile-columns 0 \
    -f ivf "$dir/vp9-key.ivf"
"$ffmpeg" -v error -nostdin -y -c:v libvpx-vp9 -i "$dir/vp9-key.ivf" \
    -frames:v 1 -pix_fmt nv12 -f rawvideo "$dir/vp9-key.nv12"

"$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
    -frames:v 24 -an -c:v libvpx-vp9 -pix_fmt yuv420p -crf 32 -b:v 0 -g 12 \
    -tile-columns 0 -frame-parallel 0 -auto-alt-ref 0 -f ivf "$dir/vp9-inter.ivf"
"$ffmpeg" -v error -nostdin -y -c:v libvpx-vp9 -i "$dir/vp9-inter.ivf" \
    -pix_fmt nv12 -fps_mode passthrough -f rawvideo "$dir/vp9-inter.nv12"

for depth in 10 12; do
    name=vp9-inter-${depth}bit
    reference_format=p0${depth}
    "$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
        -frames:v 24 -an -c:v libvpx-vp9 -profile:v 2 -pix_fmt "yuv420p${depth}le" -crf 32 -b:v 0 -g 12 \
        -tile-columns 0 -frame-parallel 0 -auto-alt-ref 0 -f ivf "$dir/$name.ivf"
    "$ffmpeg" -v error -nostdin -y -c:v libvpx-vp9 -i "$dir/$name.ivf" \
        -pix_fmt "${reference_format}le" -fps_mode passthrough -f rawvideo "$dir/$name.$reference_format"
done

# Variance AQ updates the segment map on selected pictures and reuses it in between.
"$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
    -frames:v 24 -an -c:v libvpx-vp9 -pix_fmt yuv420p -crf 32 -b:v 0 -g 12 \
    -tile-columns 0 -frame-parallel 0 -auto-alt-ref 0 -aq-mode 1 -f ivf "$dir/vp9-segmentation.ivf"
"$ffmpeg" -v error -nostdin -y -c:v libvpx-vp9 -i "$dir/vp9-segmentation.ivf" \
    -pix_fmt nv12 -fps_mode passthrough -f rawvideo "$dir/vp9-segmentation.nv12"

# libvpx suppresses tile rows when tile columns and multiple encoder threads are enabled.
"$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
    -frames:v 24 -an -threads 1 -c:v libvpx-vp9 -pix_fmt yuv420p -crf 32 -b:v 0 -g 12 \
    -tile-columns 1 -tile-rows 1 -frame-parallel 0 -auto-alt-ref 0 -f ivf "$dir/vp9-tiles.ivf"
"$ffmpeg" -v error -nostdin -y -c:v libvpx-vp9 -i "$dir/vp9-tiles.ivf" \
    -pix_fmt nv12 -fps_mode passthrough -f rawvideo "$dir/vp9-tiles.nv12"

vp9_display_order() (
    pass_dir=$(mktemp -d)
    trap 'rm -rf -- "$pass_dir"' 0
    trap 'exit 1' HUP INT TERM
    name=vp9-display-order
    # Two-pass hierarchical ALTREF generates hidden pictures and redisplays.
    set -- -frames:v 24 -an -c:v libvpx-vp9 -pix_fmt yuv420p -crf 32 -b:v 0 -g 48 \
        -tile-columns 0 -frame-parallel 0 -auto-alt-ref 4 -lag-in-frames 25 \
        -passlogfile "$pass_dir/vp9"
    "$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
        "$@" -pass 1 -f null -
    "$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
        "$@" -pass 2 -f ivf "$dir/$name.ivf"
    "$ffmpeg" -v error -nostdin -y -c:v libvpx-vp9 -i "$dir/$name.ivf" \
        -pix_fmt nv12 -fps_mode passthrough -f rawvideo "$dir/$name.nv12"
)
vp9_display_order
if "$vdpau"; then
    for name in vp9-key vp9-inter vp9-display-order vp9-segmentation vp9-tiles; do
        vdpau_reference "$name" ivf
    done
fi

# Moving AV1 samples for the direct inter-frame tests.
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

    # Variance AQ builds non-uniform segment maps and reuses them on inter frames.
    name=av1-segmentation
    "$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
        -frames:v 24 -an -threads 4 -g 24 -pix_fmt yuv420p -c:v libaom-av1 \
        -cpu-used 6 -aq-mode 1 -f ivf "$dir/$name.ivf"
    "$ffmpeg" -v error -nostdin -y -c:v libdav1d -i "$dir/$name.ivf" \
        -fps_mode passthrough -pix_fmt nv12 -f rawvideo "$dir/$name.raw"

    # A shorter lookahead produces displayed temporal updates in a chain.
    name=av1-segmentation-temporal
    "$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
        -frames:v 20 -an -threads 4 -g 20 -pix_fmt yuv420p -c:v libaom-av1 \
        -cpu-used 4 -aq-mode 1 -crf 35 -lag-in-frames 8 -aom-params enable-restoration=0 \
        -f ivf "$dir/$name.ivf"
    "$ffmpeg" -v error -nostdin -y -c:v libdav1d -i "$dir/$name.ivf" \
        -fps_mode passthrough -pix_fmt nv12 -f rawvideo "$dir/$name.raw"

    name=av1-restoration
    "$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
        -frames:v 24 -an -threads 4 -g 24 -pix_fmt yuv420p -c:v libaom-av1 \
        -cpu-used 4 -aq-mode 1 -crf 35 -aom-params enable-restoration=1 \
        -f ivf "$dir/$name.ivf"
    "$ffmpeg" -v error -nostdin -y -c:v libdav1d -i "$dir/$name.ivf" \
        -fps_mode passthrough -pix_fmt nv12 -f rawvideo "$dir/$name.raw"

    name=av1-superres
    "$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
        -frames:v 24 -an -threads 4 -g 12 -pix_fmt yuv420p -c:v libsvtav1 -preset 8 -crf 40 \
        -svtav1-params superres-mode=1:superres-denom=13:superres-kf-denom=13:enable-restoration=1 \
        -f ivf "$dir/$name.ivf"
    "$ffmpeg" -v error -nostdin -y -c:v libdav1d -i "$dir/$name.ivf" \
        -fps_mode passthrough -pix_fmt nv12 -f rawvideo "$dir/$name.raw"

    av1_grain() {
        name=$1
        pixel_format=$2
        reference_format=$3
        grain_preset=$4
        "$ffmpeg" -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
            -frames:v 24 -an -threads 4 -g 12 -pix_fmt "$pixel_format" -c:v libaom-av1 -cpu-used 8 \
            -aom-params "film-grain-test=$grain_preset" -f ivf "$dir/$name.ivf"
        "$ffmpeg" -v error -nostdin -y -c:v libdav1d -filmgrain 1 -i "$dir/$name.ivf" \
            -fps_mode passthrough -pix_fmt "$reference_format" -f rawvideo "$dir/$name.raw"
        "$ffmpeg" -v error -nostdin -y -c:v libdav1d -filmgrain 0 -i "$dir/$name.ivf" \
            -fps_mode passthrough -pix_fmt "$reference_format" -f rawvideo "$dir/$name-clean.raw"
    }

    av1_grain av1-grain yuv420p nv12 1
    # Preset 2 signals overlap at the grain block boundaries.
    av1_grain av1-grain-10bit yuv420p10le p010le 2
fi
