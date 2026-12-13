#!/usr/bin/env python3
"""Bundle the compatibility report and independent VDPAU captures in one archive."""
import argparse
import os
from pathlib import Path
import re
import resource
import shutil
import subprocess
import sys
import tarfile
import tempfile


VIDEO_SUFFIXES = {".ts", ".ivf", ".m4v", ".h264", ".hevc", ".vc1", ".mkv", ".mp4", ".webm"}
SETUP = re.compile(rb"\s*picture setup va=\S+ bytes=[1-9]")


def positive(value):
    number = int(value)
    if number <= 0:
        raise argparse.ArgumentTypeError("expected a positive integer")
    return number


def client_command(client, frames, video):
    if client == "mpv":
        return ["mpv", "--no-config", "-v", "--no-ytdl", "--no-audio", "--no-sub",
                "--vo=vdpau", "--hwdec=vdpau", "--hwdec-codecs=all",
                "--hwdec-software-fallback=no", "--untimed", f"--frames={frames}",
                "--", video]
    return ["ffmpeg", "-nostdin", "-loglevel", "verbose", "-xerror", "-abort_on",
            "empty_output", "-hwaccel", "vdpau", "-hwaccel_output_format", "vdpau",
            "-i", video, "-map", "0:v:0", "-an", "-sn", "-dn", "-frames:v", str(frames),
            "-c:v", "wrapped_avframe", "-pix_fmt", "+vdpau", "-f", "null", "-"]


def run(command, log, timeout, env=None):
    with log.open("wb") as output:
        try:
            process = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=output,
                                     stderr=subprocess.STDOUT, timeout=timeout, env=env)
            return process.returncode
        except subprocess.TimeoutExpired:
            output.write(f"\nTimed out after {timeout} seconds\n".encode())
            return 124
        except OSError as error:
            output.write(f"Cannot launch client: {error}\n".encode())
            return 127


def capture(args, tracer, video, directory):
    directory.mkdir()
    rm = directory / "rmtrace.log"
    nvdec = directory / "nvdec.log"
    rm.touch()
    nvdec.touch()
    env = dict(os.environ, VDPAU_DRIVER="nvidia", LD_PRELOAD=str(tracer),
               RMTRACE_OUT=str(rm), RMTRACE_NVDEC=str(nvdec))
    status = run(client_command(args.client, args.frames, video), directory / "vdpau.log",
                 args.timeout, env)
    submissions = pictures = 0
    with nvdec.open("rb") as log:
        for line in log:
            submissions += line.startswith(b"submission=")
            pictures += bool(SETUP.match(line))
    rm_bytes = rm.stat().st_size
    # A successful client exit alone can also mean software decoding.
    ok = status == 0 and rm_bytes > 0 and submissions > 0 and pictures > 0
    line = (f"{directory.name} {'PASS' if ok else 'INCOMPLETE'} {video.name!r} "
            f"exit={status} pushbuffers={submissions} picture_setups={pictures}")
    (directory / "capture.txt").write_text(
        f"{line}\nrm_log_bytes={rm_bytes} nvdec_log_bytes={nvdec.stat().st_size}\n")
    return ok, line


def collect(args, videos, build, stream):
    with tempfile.TemporaryDirectory(prefix="nvdec-vdpau-") as temp:
        root = Path(temp).resolve()
        report = root / "report.txt"
        command = [build / "nvdec_compat", "--samples", args.samples]
        if args.info_only:
            command.append("--info-only")
        if args.minor is not None:
            command.extend(["--minor", str(args.minor)])
        report_status = run(command, report, args.timeout)
        print(report.read_text(errors="replace"), end="", flush=True)
        summary = [f"client={args.client} VDPAU_DRIVER=nvidia max_frames={args.frames} "
                   f"timeout_seconds={args.timeout} report_exit={report_status}"]
        passed = 0
        with tarfile.open(fileobj=stream, mode="w:gz") as archive:
            archive.add(report, "report.txt")
            for index, video in enumerate(videos, 1):
                directory = root / f"{index:03}"
                ok, line = capture(args, build / "rmtrace.so", video, directory)
                print(line, flush=True)
                summary.append(line)
                passed += ok
                archive.add(directory, directory.name)
                shutil.rmtree(directory)
            summary.append(f"captures={len(videos)} passed={passed} incomplete={len(videos) - passed}")
            (root / "capture.txt").write_text("\n".join(summary) + "\n")
            archive.add(root / "capture.txt", "capture.txt")
        return report_status == 0 and passed == len(videos), passed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("-o", "--output", required=True, type=Path, help="new .tar.gz archive")
    parser.add_argument("--client", choices=("ffmpeg", "mpv"), default="ffmpeg")
    parser.add_argument("--frames", type=positive, default=16, help="output frames per video (16)")
    parser.add_argument("--timeout", type=positive, default=60, help="seconds per process (60)")
    parser.add_argument("--minor", type=int, help="filter the report only, DISPLAY selects VDPAU")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--info-only", action="store_true",
                      help="collect inventory without rerunning compatibility tests")
    mode.add_argument("--full-report", action="store_true",
                      help="include enabled compatibility tests (default)")
    parser.add_argument("--samples", type=Path, default=Path("samples/compat"),
                        help="fixture directory (default samples/compat)")
    parser.add_argument("videos", type=Path, nargs="*", help="local files, default all fixture videos")
    args = parser.parse_args()
    build = Path(__file__).resolve().parent
    if not (build / "rmtrace.so").is_file():
        parser.error("run meson compile -C build and use the script beside rmtrace.so")
    if args.minor is not None and not 0 <= args.minor <= 0xffffffff:
        parser.error("invalid GPU minor")
    if not shutil.which(args.client):
        parser.error(f"{args.client} is not in PATH")
    videos = args.videos or sorted(p for p in args.samples.iterdir()
                                   if p.is_file() and p.suffix.lower() in VIDEO_SUFFIXES)
    if not videos:
        parser.error("no videos found, provide files or run meson compile -C build compat-samples")
    for video in videos:
        if not video.is_file():
            parser.error(f"not a local video file: {video}")
    videos = [video.absolute() for video in videos]
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    os.umask(0o077)
    with args.output.open("xb") as stream:
        try:
            ok, passed = collect(args, videos, build, stream)
        except BaseException:
            args.output.unlink()
            raise
    print(f"VDPAU batch {'PASS' if ok else 'INCOMPLETE'} ({passed}/{len(videos)} captured) {args.output}")
    return 0 if ok else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except OSError as error:
        sys.exit(f"trace-vdpau: {error}")
