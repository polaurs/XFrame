#!/usr/bin/env python3
"""Windows x64 GPU acceptance with the two compilers in an xtsc bootstrap bundle."""
import argparse
from datetime import date
import hashlib
import json
import os
from pathlib import Path
import platform
import struct
import subprocess
import tempfile
import zlib


ROOT = Path(__file__).resolve().parents[1]
TEST = ROOT / "tests/gpu.xts"
PROBE = ROOT / "tests/gpu_probe.c"
DEMO = ROOT / "examples/island.xts"
SOURCES = (TEST, PROBE, DEMO, Path(__file__).resolve(), ROOT / "src/window.xts",
           ROOT / "src/gpu.xts", ROOT / "src/win/gpu.xts", ROOT / "src/win/gpu.c")
SIZES = [(328, 184)] * 8 + [(184, 328)] * 3 + [(200, 120), (184, 328)]
CFLAGS = ["-std=c11", "-O1", "-D_WIN32_WINNT=0x0A00"]


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def invoke(work, *args):
    result = subprocess.run(args, cwd=work, capture_output=True, timeout=90)
    require(not result.returncode and not result.stderr,
            f"{args} exited {result.returncode}\n{result.stdout[-1000:]!r}\n{result.stderr[:2500]!r}")
    return result.stdout.decode("utf8").splitlines()


def resources(work, exe, driver):
    # The native probe checks every byte against its independent RGBA oracle.
    lines = invoke(work, exe)
    adapters = [s for s in lines if s.startswith("adapter " + driver + " ")]
    require(len(adapters) == 2 and adapters[0] == adapters[1], lines)
    require(lines[2:] == [f"frame {i} {w}x{h} ok" for i, (w, h) in enumerate(SIZES)]
            + ["tracked 26 live 0", "gpu resources ok"], lines)
    return dict(adapter=adapters[0], frames=len(SIZES), rgbaPixels=sum(w * h for w, h in SIZES),
                trackedObjects=26, retainedObjects=0)


def png(width, height, rgba):
    def chunk(name, data):
        return struct.pack(">I", len(data)) + name + data + struct.pack(">I", zlib.crc32(name + data))

    header = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    stride = width * 4
    rows = b"".join(b"\0" + rgba[i:i + stride] for i in range(0, len(rgba), stride))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(rows, 9))
            + chunk(b"IEND", b""))


def island(work, exe, capture_dir=None, controls=False, images=None):
    # An earlier executable's files can never satisfy a failed run.
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        folder = Path(tmp)
        lines = invoke(folder, exe)
        require(lines == ([] if controls else ["island day and night ok"]), lines)
        hashes = {}
        for mode in ("day", "night"):
            raw = (folder / (mode + ".rgba")).read_bytes()
            w, h = struct.unpack_from("<II", raw)
            rgba = raw[8:]
            require((w, h) == (960, 648) and len(rgba) == 4 * w * h, f"{mode} extent")
            require(rgba[3::4] == b"\xff" * (w * h), f"{mode} alpha")
            # Check the sky gradient, lighthouse lamp and red stripes independently.
            top = rgba[0:4 * w:4]
            require((sum(top) / w > 120) == (mode == "day"), f"{mode} palette")
            lamp = (255, 225, 113, 255) if mode == "day" else (255, 252, 147, 255)
            roof = (240, 71, 54, 255) if mode == "day" else (182, 55, 86, 255)
            require(rgba.count(bytes(lamp)) > 500 and rgba.count(bytes(roof)) > 300,
                    f"{mode} lighthouse")
            hashes[mode] = sha(rgba)
            if images is not None:
                images[mode] = rgba
            if capture_dir:
                capture_dir.mkdir(parents=True, exist_ok=True)
                name = "island.png" if mode == "day" else "island-night.png"
                (capture_dir / name).write_bytes(png(w, h, rgba))
        require(hashes["day"] != hashes["night"], "palette update had no effect")
        return hashes


def compare_images(a, b):
    # Programmable shading and mesh edges may round differently across devices.
    # The 13 axis-aligned resource frames must still match the exact C oracle.
    require(len(a) == len(b) == 960 * 648 * 4, "different capture sizes")
    errors = [abs(i - j) for i, j in zip(a, b)]
    outliers = sum(max(errors[i:i + 3]) > 2 for i in range(0, len(a), 4))
    mean = sum(errors) / (960 * 648 * 3)
    require(outliers < 960 * 648 // 100 and mean < 0.5, (outliers, mean))
    return dict(pixelsOverTwo=outliers, meanAbsoluteRgbError=round(mean, 6), maxError=max(errors))


def sanitized(work, bundle, compiler, clang, source, features, probe=PROBE):
    name = f"{source.parent.name}-{source.stem}"
    c = work / f"{name}.c"
    exe = work / f"{name}-checked.exe"
    invoke(work, compiler, source, "--release", *features, "--emit=c", "--no-cache", "-o", c)
    rt = bundle / "sources/src"
    invoke(work, clang, *CFLAGS, "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
           "-fno-omit-frame-pointer", "-I", rt, "-I", rt / "runtime", c, probe,
           "-lws2_32", "-lbcrypt", "-lwinpthread", "-o", exe)
    return exe


def verify(args, stage, clang, work):
    compiler = args.bundle / stage / "xtsc.exe"
    probe = work / "gpu_probe.o"
    invoke(work, clang, *CFLAGS, "-Wall", "-Wextra", "-Werror", "-pedantic-errors", "-c", PROBE, "-o", probe)
    mode = ["--no-cache"] if stage == "stage2" else ["--incremental", "--cache-dir", "cache"]

    def build(source, name, *features):
        exe = work / (name + ".exe")
        flags = [arg for feature in features for arg in ("--feature", feature)]
        invoke(work, compiler, source, "--release", *mode, *flags, "--link", probe, "-o", exe)
        return exe

    runs = {}
    images = {}
    for driver in (["WARP", "hardware"] if args.hardware else ["WARP"]):
        flags = ["hardware"] if driver == "hardware" else []
        exe = build(TEST, driver, *flags)
        result = resources(work, exe, driver)
        flags = ["warp"] if driver == "WARP" else []
        demo = build(DEMO, driver + "-island", "capture", "smoke", *flags)
        capture = args.capture_dir if stage == "stage2" and driver == "WARP" else None
        images[driver] = {}
        result["islandRgbaSha256"] = island(work, demo, capture, images=images[driver])
        runs[driver] = result
        print(stage, result["adapter"], "resources and island OK", flush=True)
    if args.hardware:
        runs["hardwareVsWarp"] = {m: compare_images(images["hardware"][m], images["WARP"][m])
                                  for m in ("day", "night")}
        print(stage, "hardware vs. WARP", runs["hardwareVsWarp"], flush=True)
    if args.visible and stage == "stage2":
        driver = "hardware" if args.hardware else "WARP"
        flags = ["hardware"] if args.hardware else []
        exe = build(TEST, "visible", "visible", *flags)
        runs["visible"] = resources(work, exe, driver)
        # The probe sends one click, then Escape to the island HWND.
        island(work, build(DEMO, "controls", "warp", "capture"), controls=True)
        runs["clickAndEscape"] = True
        print(stage, "visible resize, minimize, restore, click and Escape OK", flush=True)
    if args.sanitize:
        exe = sanitized(work, args.bundle, compiler, clang, TEST, [])
        result = resources(work, exe, "WARP")
        demo = sanitized(work, args.bundle, compiler, clang, DEMO,
                         ["--feature", "smoke", "--feature", "warp", "--feature", "capture"])
        result["islandRgbaSha256"] = island(work, demo)
        require(result == runs["WARP"], f"{stage} sanitizer mismatch")
        runs["asanUbsan"] = True
        print(stage, "WARP ASan + UBSan OK", flush=True)
    return runs


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bundle", required=True, type=Path)
    parser.add_argument("--hardware", action="store_true", help="require a hardware adapter in addition to WARP")
    parser.add_argument("--visible", action="store_true", help="exercise real minimize/restore and demo controls")
    parser.add_argument("--sanitize", action="store_true", help="also run the emitted C with ASan and UBSan")
    parser.add_argument("--capture-dir", type=Path, help="save stage2 WARP day/night frames as PNG")
    parser.add_argument("--output", type=Path, help="save verification JSON")
    args = parser.parse_args()
    if os.name != "nt" or platform.machine().lower() not in ("amd64", "x86_64"):
        parser.error("requires Windows x64")
    args.bundle = args.bundle.resolve(strict=True)
    clang = args.bundle / "toolchain/bin/clang.exe"
    os.environ["PATH"] = str(clang.parent) + os.pathsep + os.environ["PATH"]
    report = dict(date=date.today().isoformat(), platform=platform.version(),
                  xframe=(ROOT / "VERSION").read_text().strip(),
                  sourceSha256={p.relative_to(ROOT).as_posix(): sha(p.read_bytes()) for p in SOURCES},
                  compilers={}, stages={})
    for stage in ("stage2", "stage3"):
        report["compilers"][stage] = sha((args.bundle / stage / "xtsc.exe").read_bytes())
        with tempfile.TemporaryDirectory(prefix="XFrame GPU ") as tmp:
            report["stages"][stage] = verify(args, stage, clang, Path(tmp).resolve())
    for name, result in report["stages"]["stage3"].items():
        require(result == report["stages"]["stage2"][name], f"compiler mismatch for {name}")
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_bytes((json.dumps(report, indent=2, ensure_ascii=False) + "\n").encode("utf8"))


if __name__ == "__main__":
    main()
