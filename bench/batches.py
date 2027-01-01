#!/usr/bin/env python3
"""Check identical D3D11 workloads before measuring submission on a real GPU."""
import argparse
from datetime import date
import json
import os
from pathlib import Path
import platform
import struct
import subprocess
import sys
import tempfile

from samples import MEASURED, MODES, WARMUP, paired, parse, require, summarize, summarize_pairs

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
from verify_gpu import CFLAGS, invoke, png, sanitized, sha

SCENE = ROOT / "bench/batches.xts"
PROBE = ROOT / "bench/batch_probe.c"
LIFETIME = ROOT / "tests/batches.xts"
FILL = ROOT / "bench/fill.xts"
TILES = ROOT / "examples/tiles.xts"
CAPTURE = ROOT / "tests/tiles_probe.c"
SOURCES = (SCENE, PROBE, LIFETIME, FILL, TILES, CAPTURE, Path(__file__).resolve(),
           ROOT / "bench/samples.py", ROOT / "bench/grid.xts", ROOT / "src/window.xts",
           ROOT / "src/gpu.xts", ROOT / "src/win/gpu.xts", ROOT / "src/win/gpu.c",
           ROOT / "tests/gpu_probe.c", ROOT / "tests/verify_gpu.py")


def features(*names):
    return [word for name in names for word in ("--feature", name)]


def tiles(work, exe, save=None, visible=False):
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        path = Path(tmp)
        lines = invoke(path, exe)
        require(lines == (["Individual", "CPU merged"] if visible else ["tiles ok"]), lines)
        images = {}
        for mode in MODES:
            raw = (path / (mode + ".rgba")).read_bytes()
            w, h = struct.unpack_from("<II", raw)
            rgba = raw[8:]
            require((w, h) == (1020, 660) and len(rgba) == 4 * w * h, (w, h))
            require(rgba[3::4] == b"\xff" * (w * h), mode)
            for color in ((255, 196, 92), (255, 107, 96), (98, 237, 216), (40, 150, 203)):
                require(rgba.count(bytes((*color, 255))) > 10000, (mode, color))
            images[mode] = rgba
        if visible:
            return  # Real-time input changes the transforms between captures.
        base = images["instanced"]
        deltas = {}
        for mode in MODES[:2]:
            other = images[mode]
            delta = sum(base[i:i + 4] != other[i:i + 4] for i in range(0, len(base), 4))
            # Rotated edges can move across a sample center. The axis-aligned
            # benchmark below separately requires exact RGBA for every pixel.
            require(delta <= w * h // 1000, (mode, delta))
            deltas[mode] = delta
        if save:
            save.parent.mkdir(parents=True, exist_ok=True)
            save.write_bytes(png(w, h, base))
        return dict(instancedSha256=sha(base), changedPixels=deltas)


def check(work, scene, lifetime, demo, driver, save=None):
    result = parse(invoke(work, scene), driver)
    lines = invoke(work, lifetime)
    require(lines == ["tracked 8 live 0", "batch lifetime ok"], lines)
    frames = result["frames"]
    print(f'{result["adapter"]}: {frames} exact frames, counters and lifetime OK', flush=True)
    return dict(adapter=result["adapter"], frames=frames, rgbaPixels=frames * 1024**2,
                trackedObjects=8, retainedObjects=0, tiles=tiles(work, demo, save))


def profiled(work, exe):
    p = subprocess.run([exe], cwd=work, capture_output=True, timeout=90)
    require(p.returncode == 0, (exe, p.returncode, p.stderr[:1000]))
    stats = json.loads(p.stderr)
    require(stats["gc"]["cycles"] == 0 and not any(stats["resources"].values()), stats)
    return p.stdout.decode("utf8").splitlines(), stats["memory"]


def verify(args, work, stage):
    compiler = args.bundle / stage / "xtsc.exe"
    clang = args.bundle / "toolchain/bin/clang.exe"
    flags = ["--no-cache"] if stage == "stage2" else ["--incremental", "--cache-dir", work / "cache"]
    probes = {}
    for source in (PROBE, CAPTURE):
        obj = work / (source.stem + ".o")
        invoke(work, clang, *CFLAGS, "-Wall", "-Wextra", "-Werror", "-pedantic-errors",
               "-c", source, "-o", obj)
        probes[source] = obj

    def build(source, name, tags, *, metrics=False, bridge=None):
        exe = work / (name + ".exe")
        # For timing, compile the native source with the same xtsc --release
        # invocation as an application. Check builds use the warnings-as-errors objects.
        if bridge is None:
            bridge = PROBE if metrics or "measure" in tags else probes[CAPTURE if source == TILES else PROBE]
        invoke(work, compiler, source, "--release", *flags, *features(*tags),
               *(["--metrics"] if metrics else []), "--link", bridge, "-o", exe)
        return exe

    results = {}
    print(stage, "whole" if stage == "stage2" else "incremental", flush=True)
    for driver in (["WARP", "hardware"] if args.hardware else ["WARP"]):
        tags = ["hardware"] if driver == "hardware" else []
        demo = ["smoke"] + (["warp"] if driver == "WARP" else [])
        save = args.capture if stage == "stage2" and driver == "WARP" else None
        results[driver] = check(work, build(SCENE, "scene", tags), build(LIFETIME, "lifetime", tags),
                                build(TILES, "tiles", demo), driver, save)
    if args.visible and stage == "stage2":
        tiles(work, build(TILES, "controls", ["warp"]), visible=True)
        print("two clicks and Escape OK", flush=True)
    if args.sanitize:
        def clean(source, *tags):
            return sanitized(work, args.bundle, compiler, clang, source, features(*tags),
                             CAPTURE if source == TILES else PROBE)

        run = check(work, clean(SCENE), clean(LIFETIME), clean(TILES, "smoke", "warp"), "WARP")
        require(run == results["WARP"], "sanitizer result differs from release")
        print("WARP ASan and UBSan OK", flush=True)
    if stage == "stage2":
        # Exercise the portable finite check on the same machine as SSE2.
        scalar = work / "scalar.o"
        invoke(work, clang, *CFLAGS, "-U__SSE2__", "-c", PROBE, "-o", scalar)
        fallback = build(SCENE, "scalar", [], bridge=scalar)
        require(parse(invoke(work, fallback), "WARP")["adapter"] == results["WARP"]["adapter"], "fallback")
        print("WARP scalar matrix validation OK", flush=True)
    if not args.measure:
        return results, None, None
    lines, memory = profiled(work, build(SCENE, "audit", ["audit"], metrics=True))
    setup = int(lines.pop(-2))
    require(parse(lines, "WARP")["adapter"] == results["WARP"]["adapter"], lines[:1])
    require(setup == memory["allocatedBytes"] and memory["objectAllocations"] == 0, memory)
    print(f"XTS setup {setup} bytes, render loop 0 bytes, GC 0", flush=True)
    audit = json.loads("".join(invoke(work, compiler, "--explain-alloc", "--json", FILL)))
    kinds = {site["kind"] for site in audit["sites"] if Path(site["path"]) == FILL
             and site["storage"] == "stack" and site["allocation"] == "none"}
    require(audit["success"] and {"closure", "capture"} <= kinds, kinds)
    fill = build(FILL, stage + "-fill", [], metrics=True)
    if stage == "stage2":
        build(SCENE, "measure", ["hardware", "measure"])
    return results, fill, dict(setupBytes=setup, renderBytes=0, gcCycles=0)


def cpu_name():
    import winreg
    with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as key:
        return winreg.QueryValueEx(key, "ProcessorNameString")[0].strip()


def measure(work, fills, repeats, report):
    runs = []
    pairs = {stage: [] for stage in fills}
    metrics = {stage: [] for stage in fills}
    # Finish all compilation, pixel comparisons and sanitizer runs before timing.
    for index in range(repeats):
        run = parse(invoke(work, work / "measure.exe"), "hardware", timed=True)
        require(run["adapter"] == report["checks"]["hardware"]["adapter"], run["adapter"])
        runs.append(run)
        for stage in (reversed(fills) if index % 2 else fills):
            lines, memory = profiled(work, fills[stage])
            require(memory["allocatedBytes"] == memory["objectAllocations"] == 0, memory)
            metrics[stage].append(memory)
            pairs[stage].append(paired(lines))
        print(f"trial {index + 1}/{repeats}: {len(run['samples'])} timed frames and paired fill OK", flush=True)
    report["timing"] = dict(stage="stage2", trialCount=repeats, warmup=WARMUP, measured=MEASURED,
                            unit="microseconds", p95="nearest rank", cases=summarize(runs))
    report["fill"] = {stage: dict(closure="stack", gcCycles=0, memory=metrics[stage], cases=summarize_pairs(data))
                      for stage, data in pairs.items()}
    for item in report["timing"]["cases"]:
        if item["dynamic"]:
            print(f'{item["count"]:5} {item["mode"]:10} CPU {item["cpuUs"]["median"]:8.2f} us  '
                  f'GPU {item["gpuUs"]["median"]:8.2f} us')
    raw = dict(columns="count dynamic round mode prepQpc submitQpc gpuTicks gpuHz draws constantBytes streamBytes",
               modes=MODES, runs=runs, fillColumns="direct callback columns", fillPairsNs=pairs)
    return (json.dumps(raw, separators=(",", ":")) + "\n").encode()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bundle", required=True, type=Path)
    parser.add_argument("--hardware", action="store_true", help="also require a hardware adapter")
    parser.add_argument("--sanitize", action="store_true", help="run both WARP builds under ASan and UBSan")
    parser.add_argument("--visible", action="store_true", help="check two clicks and Escape on the demo")
    parser.add_argument("--measure", action="store_true", help="also time hardware and paired fill (xtsc Windows v116 or later)")
    parser.add_argument("--runs", type=int, default=3, help="number of measured processes")
    parser.add_argument("--capture", type=Path, help="save a deterministic WARP PNG")
    parser.add_argument("--output", type=Path, help="write summary and, when timing, a .samples.json sidecar")
    args = parser.parse_args()
    if os.name != "nt" or platform.machine().lower() not in ("amd64", "x86_64") or args.runs < 1:
        parser.error("requires Windows x64 and a positive run count")
    args.bundle = args.bundle.resolve(strict=True)
    args.hardware |= args.measure
    os.environ["PATH"] = str(args.bundle / "toolchain/bin") + os.pathsep + os.environ["PATH"]
    report = dict(date=date.today().isoformat(), windows=platform.version(), cpu=cpu_name(),
                  xframe=(ROOT / "VERSION").read_text().strip(),
                  sourceSha256={p.relative_to(ROOT).as_posix(): sha(p.read_bytes()) for p in SOURCES},
                  compilers={}, visibleControls=args.visible, warpSanitizers=args.sanitize)
    with tempfile.TemporaryDirectory(prefix="XFrame batches ") as tmp:
        work = Path(tmp).resolve()
        fills = {}
        for stage in ("stage2", "stage3"):
            report["compilers"][stage] = sha((args.bundle / stage / "xtsc.exe").read_bytes())
            checks, fills[stage], memory = verify(args, work, stage)
            require(report.setdefault("checks", checks) == checks, "stage2 and stage3 disagree")
            if memory:
                report.setdefault("warpMemory", {})[stage] = memory
        if args.measure:
            raw = measure(work, fills, args.runs, report)
        if args.output:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            if args.measure:
                path = args.output.with_suffix(".samples.json")
                path.write_bytes(raw)
                report["raw"] = dict(file=path.name, sha256=sha(raw))
            args.output.write_bytes((json.dumps(report, indent=2, ensure_ascii=False) + "\n").encode("utf8"))


if __name__ == "__main__":
    main()
