#!/usr/bin/env python3
"""Compare two gpu_frame_capture output directories.

Reads <dir>/manifest.txt of both runs ("track camera profile hash" lines,
'#' lines are header data), lists frames present on one side only, and for
every frame whose hash differs decodes both PNGs and reports the number of
differing pixels and their bounding box. A diff PNG is written for each
differing frame (differing pixels red over a dimmed copy of the first image).

Exit code: 0 only when both manifests list the same frames with the same
hashes; 1 when anything differs; 2 on usage or input errors.

Optional tolerance (default off, exact): --max-delta D treats pixels whose
channels differ by at most D as equal (yellow in the diff image), and
--max-pixels N accepts a frame with at most N pixels above D. Accepted frames
are listed as TOLERATED and do not fail the comparison. Any tolerance can hide
a real change of the same size, so use it only for known noise.

Standard library only (zlib for PNG decoding).
"""

from __future__ import annotations

import argparse
import struct
import sys
import zlib
from pathlib import Path

PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}


class CompareError(Exception):
    pass


def read_manifest(directory: Path) -> tuple[dict[str, str], dict[tuple[str, str, str], str]]:
    path = directory / "manifest.txt"
    try:
        lines = path.read_text(encoding="ascii").splitlines()
    except (OSError, UnicodeError) as error:
        raise CompareError(f"cannot read {path}: {error}") from error
    header: dict[str, str] = {}
    frames: dict[tuple[str, str, str], str] = {}
    for number, line in enumerate(lines, start=1):
        line = line.strip()
        if not line:
            continue
        if line.startswith("#"):
            parts = line[1:].strip().split(None, 1)
            if parts:
                header[parts[0]] = parts[1] if len(parts) > 1 else ""
            continue
        fields = line.split()
        if len(fields) != 4:
            raise CompareError(f"{path}:{number}: expected 'track camera profile hash'")
        key = (fields[0], fields[1], fields[2])
        if key in frames:
            raise CompareError(f"{path}:{number}: duplicate frame {' '.join(key)}")
        frames[key] = fields[3].lower()
    return header, frames


def png_path(directory: Path, key: tuple[str, str, str]) -> Path:
    track, camera, profile = key
    return directory / track / f"{camera}-{profile}.png"


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def decode_png(path: Path) -> tuple[int, int, bytes]:
    """Decode an 8-bit non-interlaced PNG to (width, height, RGBA bytes)."""
    try:
        data = path.read_bytes()
    except OSError as error:
        raise CompareError(f"cannot read {path}: {error}") from error
    if not data.startswith(PNG_SIGNATURE):
        raise CompareError(f"{path}: not a PNG file")
    offset = len(PNG_SIGNATURE)
    width = height = 0
    bit_depth = color_type = interlace = -1
    palette = b""
    transparency = b""
    idat = bytearray()
    while offset + 8 <= len(data):
        length, chunk_type = struct.unpack(">I4s", data[offset:offset + 8])
        body = data[offset + 8:offset + 8 + length]
        if len(body) != length:
            raise CompareError(f"{path}: truncated chunk")
        offset += 12 + length
        if chunk_type == b"IHDR":
            width, height, bit_depth, color_type, _, _, interlace = struct.unpack(
                ">IIBBBBB", body)
        elif chunk_type == b"PLTE":
            palette = body
        elif chunk_type == b"tRNS":
            transparency = body
        elif chunk_type == b"IDAT":
            idat += body
        elif chunk_type == b"IEND":
            break
    if bit_depth != 8 or color_type not in CHANNELS or interlace != 0:
        raise CompareError(
            f"{path}: unsupported PNG (bit depth {bit_depth}, colour type "
            f"{color_type}, interlace {interlace}); only 8-bit non-interlaced")
    channels = CHANNELS[color_type]
    stride = width * channels
    try:
        raw = zlib.decompress(bytes(idat))
    except zlib.error as error:
        raise CompareError(f"{path}: bad image data: {error}") from error
    if len(raw) != (stride + 1) * height:
        raise CompareError(f"{path}: image data has the wrong size")

    pixels = bytearray(stride * height)
    previous = bytearray(stride)
    for y in range(height):
        start = y * (stride + 1)
        filter_type = raw[start]
        line = bytearray(raw[start + 1:start + 1 + stride])
        if filter_type == 1:
            for i in range(channels, stride):
                line[i] = (line[i] + line[i - channels]) & 0xFF
        elif filter_type == 2:
            for i in range(stride):
                line[i] = (line[i] + previous[i]) & 0xFF
        elif filter_type == 3:
            for i in range(stride):
                left = line[i - channels] if i >= channels else 0
                line[i] = (line[i] + ((left + previous[i]) >> 1)) & 0xFF
        elif filter_type == 4:
            for i in range(stride):
                left = line[i - channels] if i >= channels else 0
                up_left = previous[i - channels] if i >= channels else 0
                line[i] = (line[i] + _paeth(left, previous[i], up_left)) & 0xFF
        elif filter_type != 0:
            raise CompareError(f"{path}: unknown filter type {filter_type}")
        pixels[y * stride:(y + 1) * stride] = line
        previous = line

    if color_type == 6:
        return width, height, bytes(pixels)
    rgba = bytearray(width * height * 4)
    for i in range(width * height):
        if color_type == 2:
            rgba[i * 4:i * 4 + 3] = pixels[i * 3:i * 3 + 3]
            rgba[i * 4 + 3] = 255
        elif color_type == 0:
            value = pixels[i]
            rgba[i * 4:i * 4 + 4] = bytes((value, value, value, 255))
        elif color_type == 4:
            value = pixels[i * 2]
            rgba[i * 4:i * 4 + 4] = bytes((value, value, value, pixels[i * 2 + 1]))
        else:
            index = pixels[i]
            if index * 3 + 3 > len(palette):
                raise CompareError(f"{path}: palette index {index} out of range")
            rgba[i * 4:i * 4 + 3] = palette[index * 3:index * 3 + 3]
            rgba[i * 4 + 3] = transparency[index] if index < len(transparency) else 255
    return width, height, bytes(rgba)


def _chunk(chunk_type: bytes, body: bytes) -> bytes:
    crc = zlib.crc32(chunk_type + body) & 0xFFFFFFFF
    return struct.pack(">I", len(body)) + chunk_type + body + struct.pack(">I", crc)


def encode_png(path: Path, width: int, height: int, rgba: bytes) -> None:
    stride = width * 4
    raw = bytearray()
    for y in range(height):
        raw.append(0)
        raw += rgba[y * stride:(y + 1) * stride]
    data = (PNG_SIGNATURE
            + _chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
            + _chunk(b"IDAT", zlib.compress(bytes(raw), 6))
            + _chunk(b"IEND", b""))
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)


def diff_frames(width: int, height: int, first: bytes, second: bytes,
                max_delta: int = 0
                ) -> tuple[int, int, tuple[int, int, int, int] | None, bytes]:
    """Return (differing pixel count, count above max_delta, bounding box of
    the pixels above max_delta as x0 y0 x1 y1, diff RGBA).

    A pixel is above max_delta when any channel differs by more than
    max_delta. Pixels that differ but stay within max_delta are drawn yellow
    in the diff image, pixels above it red."""
    count = 0
    above = 0
    min_x = min_y = None
    max_x = max_y = -1
    diff = bytearray(width * height * 4)
    for y in range(height):
        row = y * width * 4
        if first[row:row + width * 4] == second[row:row + width * 4]:
            for x in range(width):
                i = row + x * 4
                diff[i] = first[i] >> 2
                diff[i + 1] = first[i + 1] >> 2
                diff[i + 2] = first[i + 2] >> 2
                diff[i + 3] = 255
            continue
        for x in range(width):
            i = row + x * 4
            if first[i:i + 4] != second[i:i + 4]:
                count += 1
                delta = max(abs(first[i + c] - second[i + c]) for c in range(4))
                if delta <= max_delta:
                    diff[i:i + 4] = b"\xff\xff\x00\xff"
                    continue
                above += 1
                min_x = x if min_x is None or x < min_x else min_x
                min_y = y if min_y is None else min_y
                max_x = max(max_x, x)
                max_y = y
                diff[i:i + 4] = b"\xff\x00\x00\xff"
            else:
                diff[i] = first[i] >> 2
                diff[i + 1] = first[i + 1] >> 2
                diff[i + 2] = first[i + 2] >> 2
                diff[i + 3] = 255
    box = None if min_x is None else (min_x, min_y, max_x, max_y)
    return count, above, box, bytes(diff)


def compare(dir_a: Path, dir_b: Path, diff_dir: Path | None,
            max_delta: int = 0, max_pixels: int = 0) -> int:
    header_a, frames_a = read_manifest(dir_a)
    header_b, frames_b = read_manifest(dir_b)
    for key in sorted(set(header_a) | set(header_b)):
        if header_a.get(key) != header_b.get(key):
            print(f"warning: header '{key}' differs: "
                  f"A={header_a.get(key)!r} B={header_b.get(key)!r}")

    only_a = sorted(set(frames_a) - set(frames_b))
    only_b = sorted(set(frames_b) - set(frames_a))
    common = sorted(set(frames_a) & set(frames_b))
    differing = [key for key in common if frames_a[key] != frames_b[key]]

    for key in only_a:
        print(f"only in A: {' '.join(key)}")
    for key in only_b:
        print(f"only in B: {' '.join(key)}")

    errors = 0
    failing = 0
    tolerated = 0
    for key in differing:
        name = " ".join(key)
        try:
            width_a, height_a, pixels_a = decode_png(png_path(dir_a, key))
            width_b, height_b, pixels_b = decode_png(png_path(dir_b, key))
        except CompareError as error:
            print(f"DIFF {name}: hashes differ, PNG not comparable: {error}")
            errors += 1
            continue
        if (width_a, height_a) != (width_b, height_b):
            print(f"DIFF {name}: size {width_a}x{height_a} vs {width_b}x{height_b}")
            failing += 1
            continue
        count, above, box, diff = diff_frames(width_a, height_a, pixels_a,
                                              pixels_b, max_delta)
        if count == 0:
            print(f"DIFF {name}: hashes differ but the PNG pixels are equal")
            failing += 1
            continue
        if above <= max_pixels and (max_delta or max_pixels):
            tolerated += 1
            print(f"TOLERATED {name}: {count} pixels differ, {above} by more "
                  f"than {max_delta}")
        else:
            failing += 1
            if max_delta or max_pixels:
                print(f"DIFF {name}: {count} pixels differ, {above} by more than "
                      f"{max_delta}, box x{box[0]}-{box[2]} y{box[1]}-{box[3]}")
            else:
                print(f"DIFF {name}: {count} pixels differ, "
                      f"box x{box[0]}-{box[2]} y{box[1]}-{box[3]}")
        if diff_dir is not None:
            track, camera, profile = key
            encode_png(diff_dir / track / f"{camera}-{profile}.diff.png",
                       width_a, height_a, diff)

    print(f"compared {len(common)} frames: {len(differing)} differ "
          f"({tolerated} within tolerance --max-delta {max_delta} "
          f"--max-pixels {max_pixels}), "
          f"{len(only_a)} only in A, {len(only_b)} only in B")
    if failing or only_a or only_b or errors:
        return 1
    return 0


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("dir_a", type=Path, help="first capture directory (before)")
    parser.add_argument("dir_b", type=Path, help="second capture directory (after)")
    parser.add_argument("--diff-dir", type=Path,
                        help="where to write diff PNGs (default: <dir_b>/diff)")
    parser.add_argument("--no-diff-png", action="store_true",
                        help="do not write diff PNGs")
    parser.add_argument(
        "--max-delta", type=int, default=0,
        help="treat a pixel as equal when no channel differs by more than "
             "this (default 0: exact)")
    parser.add_argument(
        "--max-pixels", type=int, default=0,
        help="accept a frame when at most this many pixels differ by more "
             "than --max-delta (default 0: exact)")
    args = parser.parse_args(argv)
    if args.max_delta < 0 or args.max_pixels < 0:
        parser.error("tolerances must not be negative")
    return args


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    diff_dir = None if args.no_diff_png else (args.diff_dir or args.dir_b / "diff")
    try:
        return compare(args.dir_a, args.dir_b, diff_dir, args.max_delta,
                       args.max_pixels)
    except CompareError as error:
        print(f"compare_gpu_frames: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
