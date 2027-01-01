"""Compare compiler revisions using the same XFrame source, Clang and runtime."""
import argparse
import json
import os
from pathlib import Path
import tempfile

from batches import FILL, PROBE, ROOT, cpu_name, invoke, profiled, sha
from samples import PAIRS, WARMUP, paired, require, summarize_pairs


def compare(baseline, bundle, runs, folder):
    clang = bundle / "toolchain/bin/clang.exe"
    os.environ["PATH"] = str(clang.parent) + os.pathsep + os.environ["PATH"]
    flags = ["--release", "--metrics", "--link", PROBE, "--cc", clang,
             "--std", bundle / "sources/stdlib/std.xts", "--runtime-dir", bundle / "sources/src"]
    programs = {}
    compilers = {}
    for prefix, root in (("baseline", baseline), ("candidate", bundle)):
        compiler = root / "stage2/xtsc.exe"
        compilers[prefix] = sha(compiler.read_bytes())
        for split in (False, True):
            name = prefix + ("Split" if split else "Whole")
            exe = folder / (name + ".exe")
            invoke(folder, compiler, FILL, *flags, "--no-cache", *(["--incremental"] if split else []), "-o", exe)
            programs[name] = exe
    require(programs["baselineWhole"].read_bytes() == programs["candidateWhole"].read_bytes(),
            "whole program bytes differ, review the baseline before using a shared control")
    probes = {"candidateSplit": programs["candidateSplit"], "whole": programs["candidateWhole"],
              "baselineSplit": programs["baselineSplit"]}
    samples = {key: [] for key in probes}
    order = tuple(probes)
    for i in range(runs):
        for key in (order if i % 2 == 0 else reversed(order)):
            lines, memory = profiled(folder, probes[key])
            require(memory["allocatedBytes"] == 0, memory)
            samples[key].append(paired(lines))
    files = [FILL, PROBE, ROOT / "bench/grid.xts", ROOT / "bench/samples.py", ROOT / "src/window.xts",
             ROOT / "tests/gpu_probe.c", ROOT / "tests/verify_gpu.py", ROOT / "bench/batches.py",
             ROOT / "src/gpu.xts", ROOT / "src/win/gpu.xts", ROOT / "src/win/gpu.c"]
    report = dict(cpu=cpu_name(), xframe=(ROOT / "VERSION").read_text().strip(), compilers=compilers,
                  sourceSha256={p.relative_to(ROOT).as_posix(): sha(p.read_bytes()) for p in files},
                  exeSha256={name: sha(exe.read_bytes()) for name, exe in programs.items()},
                  runs=runs, warmup=WARMUP, pairsPerRun=PAIRS, timing=summarize(samples, runs))
    return report, samples


def summarize(samples, runs):
    require(set(samples) == {"candidateSplit", "whole", "baselineSplit"}, "fill variants")
    require(runs > 0 and all(len(row) == runs for row in samples.values()), "trial count")
    return {key: summarize_pairs(row) for key, row in samples.items()}


def replay(path):
    report = json.loads(path.read_bytes())
    data = path.with_name(report["raw"]["file"]).read_bytes()
    require(sha(data) == report["raw"]["sha256"], "sample digest differs")
    require(summarize(json.loads(data), report["runs"]) == report["timing"], "timing summary differs")
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--bundle", type=Path)
    parser.add_argument("--runs", type=int, default=10)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--replay", type=Path)
    args = parser.parse_args()
    if args.replay:
        report = replay(args.replay)
    else:
        if not args.baseline or not args.bundle or args.runs < 1:
            parser.error("provide --baseline, --bundle and a positive run count")
        with tempfile.TemporaryDirectory(prefix="XFrame fill ") as work:
            report, samples = compare(args.baseline.resolve(), args.bundle.resolve(), args.runs, Path(work))
        if args.output:
            path = args.output.with_suffix(".samples.json")
            data = json.dumps(samples, separators=(",", ":")).encode("utf-8")
            args.output.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
            report["raw"] = dict(file=path.name, sha256=sha(data))
            args.output.write_bytes((json.dumps(report, indent=2) + "\n").encode("utf-8"))
            replay(args.output)
    for name, cases in report["timing"].items():
        row = cases[-1]
        print(name, row["count"], row["callbackUs"], row["columnsUs"], row["columnsOverCallback"])
