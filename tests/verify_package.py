"""Consume public XFrame entries as an external app without manual linker flags."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CANVAS = {"graphics.c", "-ld2d1", "-ldwrite", "-lgdi32"}
GPU = {"gpu.c"}
CASES = (
    ("tests/window.xts", (), set(), "window only ok"),
    ("tests/unsupported.xts", ("noBackend",), set(), "no backend ok"),
    ("tests/gpuUnsupported.xts", ("noBackend",), set(), "gpu no backend ok"),
    ("examples/hello.xts", ("smoke",), CANVAS, "hello frame ok"),
    ("examples/tiles.xts", ("smoke", "warp"), GPU, "tiles ok"),
    ("tests/mixed.xts", (), CANVAS | GPU, "canvas and gpu ok"),
)


def invoke(*args, cwd):
    result = subprocess.run(args, cwd=cwd, capture_output=True, timeout=120)
    if result.returncode:
        raise RuntimeError((args, result.returncode, result.stdout[:600], result.stderr[:1000]))
    return result.stdout.decode("utf-8", errors="replace").strip()


def check(compiler, objdump, work, split):
    version = (ROOT / "VERSION").read_text().strip()
    relative = os.path.relpath(ROOT, work)
    invoke(compiler, "add", relative, cwd=work)
    manifest = json.loads((work / "xts.json").read_bytes())
    if manifest["dependencies"]["xframe"] != dict(path=Path(relative).as_posix(), version=version):
        raise ValueError(manifest)
    invoke(compiler, "lock", cwd=work)
    invoke(compiler, "lock", "--check", cwd=work)
    source = work / "main.xts"
    exe = work / "consumer.exe"
    mode = ["--incremental", "--cache-dir", work / "cache"] if split else ["--no-cache"]
    for file, features, expected, line in CASES:
        text = (ROOT / file).read_text(encoding="utf-8")
        source.write_text(text.replace('from "../src/', 'from "xframe/'), encoding="utf-8")
        flags = [word for tag in features for word in ("--feature", tag)]
        plan = json.loads(invoke(compiler, "deps", source, "--json", "--release", *flags, cwd=work))
        links = [Path(link).name for link in plan["links"]]
        if set(links) != expected or len(links) != len(expected) or plan["packages"][1]["version"] != version:
            raise ValueError((file, plan))
        invoke(compiler, source, "--release", "--locked", *mode, *flags, "-o", exe, cwd=work)
        pe = invoke(objdump, "-p", exe, cwd=work).lower()
        for dll in ("d2d1", "dwrite", "gdi32"):
            if bool(re.search(r"(?m)dll name:\s+" + dll + r"\.dll\s*$", pe)) != (CANVAS <= expected):
                raise ValueError((file, dll))
        actual = invoke(exe, cwd=work)
        if actual != line:
            raise ValueError((file, actual))
        print(compiler.parent.name, file, actual, links, flush=True)
    invoke(compiler, "remove", "xframe", cwd=work)
    if json.loads((work / "xts.json").read_bytes())["dependencies"]:
        raise ValueError("remove left an unexpected dependency")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bundle", type=Path, required=True)
    args = parser.parse_args()
    bundle = args.bundle.resolve()
    (ROOT / "build").mkdir(exist_ok=True)
    for stage in ("stage2", "stage3"):
        with tempfile.TemporaryDirectory(prefix="依赖 consumer ", dir=ROOT / "build") as tmp:
            check(bundle / stage / "xtsc.exe", bundle / "toolchain/bin/llvm-objdump.exe",
                  Path(tmp), stage == "stage3")
