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


def squares(side, small, dense, short, long):
    """One matched background, with a row of bars and rows of small rectangular strokes."""
    paper = bytearray(side * side)
    for y in range(side):
        for x in range(side):
            # Procedural marks, not a valid linear barcode or a text font.
            bars = y < side // 5 and (x % 31 < 7 or x % 19 < 4)
            strokes = (side // 4 < y and y % 39 < 17 and x % 23 < 13 and
                       (x % 23 < 3 or y % 39 < 3 or 7 <= y % 39 < 10))
            paper[y * side + x] = (47 if bars or strokes else 216) + (3 * x + y) % 17

    def stamp(frame, grid, scale, cx, cy, blur=False):
        width = scale * (len(grid.read_bytes().splitlines()[1:]) + 8)
        tile = raster(width, width, (grid, scale, 4 * scale, 4 * scale))
        if blur:
            original = tile[:]
            for y in range(2, width - 2):
                for x in range(2, width - 2):
                    pos = y * width + x
                    tile[pos] = sum(sum(original[i - 2:i + 3]) for i in
                                    range(pos - 2 * width, pos + 3 * width, width)) // 25
        left, top = cx - width // 2, cy - width // 2
        if min(top, left) < 0 or max(top, left) + width > side:
            raise ValueError("symbol outside frame")
        for y in range(width):
            dest = (top + y) * side + left
            frame[dest:dest + width] = tile[y * width:(y + 1) * width]

    yield "absent", paper, []
    for state in ("clear", "small", "blur", "two"):
        frame = paper[:]
        if state == "two":
            stamp(frame, small, 3, side // 4, side // 3)
            stamp(frame, dense, side // 240, 3 * side // 4, 2 * side // 3)
            yield state, frame, [short, long]
        else:
            scale = 2 if state == "small" else side // 80
            stamp(frame, small, scale, side // 2, side // 2, state == "blur")
            yield state, frame, [short]


def cases(folder, include_limits=False, include_squares=False):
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
    if include_squares:
        for side in (480, 720, 1024, 1080):
            for name, pixels, expected in squares(side, small, dense, short, long):
                yield image(f"{name}-{side}", side, side, pixels, expected,
                            error="none" if expected else "not_found")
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
    observed = result.pop("repeat")
    if (type(result["ok"]) is not bool or type(result["work_limit_reached"]) is not bool
            or process.returncode != (0 if result["ok"] else 2)
            or type(observed) is not int or observed != repeat):
        raise RuntimeError(f"{executable} failed for {path.name}")
    elapsed = result.pop("runtime_ms")
    result.pop("peak_rss_kib")
    if type(elapsed) not in (float, int) or not math.isfinite(elapsed) or elapsed <= 0:
        raise RuntimeError(f"Invalid timing for {path.name}")
    return result, elapsed


def same_json(a, b):
    # Python equates False with 0 and True with 1, even inside lists and dicts.
    # Preserve JSON types while accepting equivalent numeric spellings (1, 1.0).
    if isinstance(a, dict):
        return isinstance(b, dict) and a.keys() == b.keys() and all(same_json(a[k], b[k]) for k in a)
    if isinstance(a, list):
        return (isinstance(b, list) and len(a) == len(b)
                and all(same_json(x, y) for x, y in zip(a, b)))
    if isinstance(a, bool) or isinstance(b, bool):
        return a is b
    if isinstance(a, float) and not math.isfinite(a):
        return False
    return a == b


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


def probe_input(path, flags):
    """Binary input shared by the optional allocation and WebAssembly tools."""
    if flags not in ((), ("--invert",)):
        raise ValueError("Unsupported benchmark options")
    if path.suffix == ".grid":
        dimension, *rows = path.read_bytes().splitlines()
        width = height = int(dimension)
        channels = 0
        pixels = bytes(value - ord("0") for value in b"".join(rows))
    else:
        # Only the P5 and P6 files written by cases() are inputs here.
        magic, shape, value, pixels = path.read_bytes().split(b"\n", 3)
        width, height = map(int, shape.split())
        channels = {b"P5": 1, b"P6": 3}[magic]
        if value != b"255":
            raise ValueError("Invalid benchmark fixture")
    header = f"{width} {height} {channels} {int('--invert' in flags)}\n".encode()
    return header + pixels


def allocation_sample(probe, path, flags, expected):
    """Count a single call in a separate executable, outside the timed series."""
    with tempfile.TemporaryDirectory() as folder:
        sample = Path(folder) / "input"
        sample.write_bytes(probe_input(path, flags))
        result = json.loads(subprocess.check_output([str(probe), str(sample)], timeout=120))
    if (type(result["work_limit_reached"]) is not bool
            or result["symbols"] != [s["bytes_hex"] for s in expected["symbols"]]
            or result["error"] != expected["error"]
            or result["work_limit_reached"] != expected["work_limit_reached"]):
        raise RuntimeError(f"Allocation probe disagreed with CLI for {path.name}")
    counts = {key: result[key] for key in ("calls", "requested_bytes", "peak_live_bytes")}
    if (any(type(x) is not int or x < 0 for x in counts.values())
            or (result["symbols"] and not counts["calls"])
            or bool(counts["calls"]) != bool(counts["requested_bytes"])
            or bool(counts["requested_bytes"]) != bool(counts["peak_live_bytes"])
            or counts["peak_live_bytes"] > counts["requested_bytes"]):
        raise RuntimeError(f"Invalid allocation measurements for {path.name}")
    return counts


def wasm_samples(modules, path, flags, expected, rounds):
    tool = Path(__file__).with_name("benchmark_wasm.mjs")
    command = ["node", str(tool), *(str(m) for m in modules), str(rounds)]
    responses = json.loads(subprocess.check_output(command, input=probe_input(path, flags), timeout=120))
    if not isinstance(responses, list) or len(responses) != 2:
        raise RuntimeError("Expected two Wasm observations")
    observed = {}
    for label, target, response in zip(("baseline", "candidate"), expected, responses):
        if not same_json(response["result"], target):
            raise RuntimeError(f"{label} Wasm disagreed with CLI for {path.name}")
        samples, heap = response["samples_ms"], response["heap_bytes"]
        if (not isinstance(samples, list) or len(samples) != rounds or type(heap) is not int or heap <= 0
                or any(type(t) not in (float, int) or not math.isfinite(t) or t <= 0 for t in samples)):
            raise RuntimeError(f"Invalid Wasm measurements for {path.name}")
        observed[label + "_wasm"] = dict(median_ms=statistics.median(samples), samples_ms=samples,
                                         heap_bytes=heap)
    return observed


def compare(executables, case, rounds, allow_search_changes=False, allocation_probes=None, wasm=None):
    name, path, expected, flags, error = case
    # Before timing, check all reported fields, including diagnostics, corner
    # order and work limits. An empty result cannot count as a faster read.
    reference, warm = run(executables[0], path, (*flags, "--trace"), 1)
    candidate, _ = run(executables[1], path, (*flags, "--trace"), 1)
    grid = path.suffix == ".grid"
    flexible = allow_search_changes and not grid
    changed = not same_json(candidate, reference)
    if changed and (not flexible or not same_json(stable_fields(reference), stable_fields(candidate))):
        raise RuntimeError(f"{name}: output or diagnostics differ")
    differences = {}
    if allow_search_changes:
        differences = {
            "changed_fields": sorted(k for k in reference if not same_json(reference[k], candidate[k])),
            "baseline_limit": reference["work_limit_reached"],
            "candidate_limit": candidate["work_limit_reached"],
            "baseline_message": reference["message"], "candidate_message": candidate["message"],
            "baseline_trace": reference["trace"], "candidate_trace": candidate["trace"],
            "baseline_symbol_traces": [s["trace"] for s in reference["symbols"]],
            "candidate_symbol_traces": [s["trace"] for s in candidate["symbols"]],
        }
    checked = (reference, candidate)
    if wasm:
        differences.update(wasm_samples(wasm, path, flags, checked, rounds))
    # Only image searches have a separate flag for incomplete work.
    expected_limit = not grid and error == "resource_limit"
    for item in checked:
        if (item["ok"] != bool(expected) or item["error"] != error
                or ((grid or not expected) and item["work_limit_reached"] != expected_limit)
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
            if not same_json(result, checked[side]):
                raise RuntimeError(f"{name}: output changed during timed run")
            samples[side].append(elapsed)
    before, after = map(statistics.median, samples)
    if allocation_probes:
        for label, probe, expected_result in zip(("baseline", "candidate"), allocation_probes, checked):
            differences[label + "_allocations"] = allocation_sample(probe, path, flags, expected_result)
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
    parser.add_argument("--squares", action="store_true",
                        help="also test five matching scenes at each of four square sizes")
    parser.add_argument("--allocation-probes", nargs=2, type=Path, metavar=("BASE", "NEW"),
                        help="compare ordinary C++ new requests in separately linked test executables")
    parser.add_argument("--wasm", nargs=2, type=Path, metavar=("BASE_MJS", "NEW_MJS"),
                        help="also compare two local specqr.mjs modules in Node.js against the CLIs")
    parser.add_argument("--allow-search-changes", action="store_true",
                        help="allow and record image traces and successful partial-status differences")
    parser.add_argument("--json", type=Path)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    binaries = (args.baseline.resolve(), args.candidate.resolve())
    probes = [path.resolve() for path in args.allocation_probes] if args.allocation_probes else None
    wasm = [path.resolve() for path in args.wasm] if args.wasm else None
    rows = []
    print("case               baseline ms  candidate ms  speedup  symbols  limit  error")
    with tempfile.TemporaryDirectory() as folder:
        for case in cases(Path(folder), args.include_limits, args.squares):
            row = compare(binaries, case, args.rounds, args.allow_search_changes, probes, wasm)
            rows.append(row)
            print(f"{row['case']:18} {row['baseline_ms']:11.6f} {row['candidate_ms']:13.6f}"
                  f" {row['speedup']:7.2f}x {row['symbols']:7}  {str(row['work_limit_reached']):5}"
                  f"  {row['error']}", flush=True)
            if probes:
                a, b = (row[label + "_allocations"] for label in ("baseline", "candidate"))
                print("  " + ", ".join(f"{k} {a[k]} -> {b[k]}" for k in a))
            if wasm:
                a, b = (row[label + "_wasm"] for label in ("baseline", "candidate"))
                print(f"  Wasm {a['median_ms']:.3f} -> {b['median_ms']:.3f} ms, "
                      f"linear memory {a['heap_bytes']} -> {b['heap_bytes']} bytes")
    if args.json:
        args.json.write_text(json.dumps({"rounds": args.rounds, "allow_search_changes": args.allow_search_changes, "cases": rows}, indent=2) + "\n")


if __name__ == "__main__":
    main()
