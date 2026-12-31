#!/usr/bin/env python3
"""Compare two Reader CLIs on identical offline inputs. Requires Python 3.8+."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import statistics
import subprocess
import tempfile


GRIDS = Path(__file__).resolve().parents[1] / "fixtures" / "grids"


def raster(width, height, *symbols):
    pixels = bytearray([255]) * (width * height)
    for grid, scale, left, top in symbols:
        for y, row in enumerate(grid.read_bytes().splitlines()[1:]):
            line = b"".join((b"\0" if value == ord("1") else b"\xff") * scale for value in row)
            for dy in range(scale):
                start = (top + y * scale + dy) * width + left
                pixels[start:start + len(line)] = line
    return pixels


def perspective(grid):
    # Resample a tilted symbol with a deterministic intensity ramp and noise.
    source = raster(640, 480, (grid, 4, 126, 46))
    pixels = bytearray(640 * 480)
    for i in range(len(pixels)):
        row, column = divmod(i, 640)
        x, y = column - 320, row - 240
        denominator = 8 * (15000 + x + y)
        u = 320 + ((8 * x + y) * 15000 + denominator // 2) // denominator
        v = 240 + ((8 * y - x) * 15000 + denominator // 2) // denominator
        light = not (0 <= u < 640 and 0 <= v < 480) or source[v * 640 + u]
        noise = (x + 7 * row + 53 * x * row) % 33
        pixels[i] = (196 if light else 43) + noise - 30 * column // 640
    return pixels


def cases(folder, include_limits=False):
    small = GRIDS / "segno-v01-H-m0.grid"
    dense = GRIDS / "specqr-v20-M-m3.grid"
    short = "c879d793d7"
    long = bytes((37 * i + 171) % 256 for i in range(510)).hex()

    def image(name, width, height, pixels, expected, *flags, error="none"):
        rgb = len(pixels) == width * height * 3
        path = folder / (name + (".ppm" if rgb else ".pgm"))
        with path.open("wb") as output:
            output.write(f"P{6 if rgb else 5}\n{width} {height}\n255\n".encode())
            output.write(pixels)
        return name, path, expected, flags, error

    yield "grid-v1", small, [short], (), "none"
    yield "grid-v20", dense, [long], (), "none"
    gray = raster(640, 480, (small, 8, 236, 156))
    yield image("gray-640x480", 640, 480, gray, [short])
    yield image("inverted", 640, 480, bytearray(255 - p for p in gray), [short], "--invert")
    rgb = raster(1920, 1080, (small, 24, 708, 288))
    rgb = rgb.replace(b"\xff", b"\xeb\xe1\xc8").replace(b"\0", b"\x10\x20\x40")
    yield image("rgb-1920x1080", 1920, 1080, rgb, [short])
    yield image("gray-3840x2160", 3840, 2160, raster(3840, 2160, (small, 48, 1416, 576)), [short])
    yield image("dense-v20", 420, 420, raster(420, 420, (dense, 4, 16, 16)), [long])
    yield image("tilted-v20", 640, 480, perspective(dense), [long])
    three = raster(1280, 720, (small, 7, 60, 50), (small, 8, 500, 410), (small, 10, 930, 130))
    yield image("three-symbols", 1280, 720, three, [short] * 3)
    shaded = raster(605, 595, (small, 20, 85, 85))
    for i, value in enumerate(shaded):
        shaded[i] = 16 + 150 * (i % 605) // 605 + (50 if value else 0)
    yield image("shaded", 605, 595, shaded, [short])
    yield image("uniform", 1920, 1080, bytearray([127]) * (1920 * 1080), [], error="not_found")
    yield image("stripes", 1280, 720, b"\0\xff" * (640 * 720), [], error="not_found")
    if include_limits:
        clipped = raster(420, 420, (dense, 4, 16, 16))
        for y in range(420):
            clipped[420 * y:420 * y + 40] = b"\xff" * 40
        yield image("clipped-v20", 420, 420, clipped, [], error="resource_limit")


def run(executable, path, flags, repeat):
    mode = "grid" if path.suffix == ".grid" else "image"
    process = subprocess.run([executable, mode, path, *flags, "--repeat", str(repeat)],
                             capture_output=True, timeout=120)
    result = json.loads(process.stdout)
    if process.returncode != (0 if result["ok"] else 2) or result.pop("repeat") != repeat:
        raise RuntimeError(f"{executable} failed for {path.name}")
    elapsed = result.pop("runtime_ms")
    result.pop("peak_rss_kib")
    if not math.isfinite(elapsed) or elapsed <= 0:
        raise RuntimeError(f"Invalid timing for {path.name}")
    return result, elapsed


def stable_fields(result):
    # Only image-search diagnostics and the successful partial-search
    # status may differ. Preserve error codes, order, corners, metadata,
    # correction counts, raw bytes and all grid-decoder diagnostics.
    def filtered(item):
        return dict(item, trace=[entry for entry in item["trace"]
                                if not entry["stage"].startswith("image.")])

    fields = filtered(result)
    fields["symbols"] = [filtered(symbol) for symbol in result["symbols"]]
    if result["ok"]:
        del fields["message"], fields["work_limit_reached"]
    return fields


def compare(executables, case, rounds, allow_search_changes=False):
    name, path, expected, flags, error = case
    # Before timing, check all reported fields, including diagnostics, corner
    # order and work limits. An empty result cannot count as a faster read.
    reference, warm = run(executables[0], path, (*flags, "--trace"), 1)
    candidate, _ = run(executables[1], path, (*flags, "--trace"), 1)
    flexible = allow_search_changes and path.suffix != ".grid"
    changed = candidate != reference
    if changed and (not flexible or stable_fields(reference) != stable_fields(candidate)):
        raise RuntimeError(f"{name}: output or diagnostics differ")
    differences = {}
    if allow_search_changes:
        differences = {
            "changed_fields": sorted(k for k in reference if reference[k] != candidate[k]),
            "baseline_limit": reference["work_limit_reached"],
            "candidate_limit": candidate["work_limit_reached"],
            "baseline_message": reference["message"], "candidate_message": candidate["message"],
            "baseline_trace": reference["trace"], "candidate_trace": candidate["trace"],
            "baseline_symbol_traces": [s["trace"] for s in reference["symbols"]],
            "candidate_symbol_traces": [s["trace"] for s in candidate["symbols"]],
        }
    checked = (reference, candidate)
    for item in checked:
        if (item["ok"] != bool(expected) or item["error"] != error
                or sorted(s["bytes_hex"] for s in item["symbols"]) != sorted(expected)):
            raise RuntimeError(f"{name}: unexpected result ({item['error']})")
        if flexible and (not item["trace"] or item["trace"][-1]["stage"] != "image.work"):
            raise RuntimeError(f"{name}: missing image diagnostics")
        item["trace"] = []
        for symbol in item["symbols"]:
            symbol["trace"] = []

    repeat = min(10000, max(1, math.ceil(30 / warm)))
    samples = [[], []]
    for index in range(rounds):
        for side in ((0, 1) if index % 2 == 0 else (1, 0)):
            result, elapsed = run(executables[side], path, flags, repeat)
            if result != checked[side]:
                raise RuntimeError(f"{name}: output changed during timed run")
            samples[side].append(elapsed)
    before, after = map(statistics.median, samples)
    return {"case": name, "input_sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            "symbols": len(expected), "error": error, "work_limit_reached": candidate["work_limit_reached"],
            **differences,
            "repeat": repeat, "baseline_ms": before, "candidate_ms": after,
            "speedup": before / after, "baseline_samples_ms": samples[0],
            "candidate_samples_ms": samples[1]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--rounds", type=int, default=7)
    parser.add_argument("--include-limits", action="store_true",
                        help="also time a slow, incomplete symbol that exhausts the search budget")
    parser.add_argument("--allow-search-changes", action="store_true",
                        help="allow and record image traces and successful partial-status differences")
    parser.add_argument("--json", type=Path)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    binaries = (args.baseline.resolve(), args.candidate.resolve())
    rows = []
    print("case               baseline ms  candidate ms  speedup  symbols  limit  error")
    with tempfile.TemporaryDirectory() as folder:
        for case in cases(Path(folder), args.include_limits):
            row = compare(binaries, case, args.rounds, args.allow_search_changes)
            rows.append(row)
            print(f"{row['case']:18} {row['baseline_ms']:11.6f} {row['candidate_ms']:13.6f}"
                  f" {row['speedup']:7.2f}x {row['symbols']:7}  {str(row['work_limit_reached']):5}"
                  f"  {row['error']}", flush=True)
    if args.json:
        args.json.write_text(json.dumps({"rounds": args.rounds, "allow_search_changes": args.allow_search_changes, "cases": rows}, indent=2) + "\n")


if __name__ == "__main__":
    main()
