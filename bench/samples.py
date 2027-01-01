"""Validate the native protocol before deriving any timing or upload totals."""
from collections import defaultdict
from hashlib import sha256
import json
from math import ceil
from pathlib import Path
from statistics import median

COUNTS = (1, 64, 1024, 4096, 16384)
MODES = ("individual", "merged", "instanced")
WARMUP, MEASURED = 12, 60
PAIRS = 120


def require(condition, message):
    if not condition:
        raise ValueError(message)


def frames(rounds):
    for count in COUNTS:
        for dynamic in (0, 1):
            for step in range(rounds):
                for j in range(3):
                    yield (count, dynamic, step, (j + step) % 3)


def counters(n, dynamic, step, mode):
    draws = n if mode == 0 else 1
    stream = (0, 120, 48)[mode] * n if dynamic or not step else 0
    return draws, 64 * draws, stream


def parse(lines, driver, timed=False):
    """All inputs, rotated order, upload counters and timestamps are mandatory."""
    require(lines and lines[0].startswith(f"adapter {driver} "), lines[:1])
    require(lines[-1] == "batches ok", lines[-1])
    rate = 0
    if timed:
        label, hz = lines[1].split()
        rate = int(hz)
        require(driver == "hardware" and label == "qpc" and rate > 0, lines[:2])
    rounds = WARMUP + MEASURED if timed else 2
    rows = lines[2 if timed else 1:-1]
    samples = []
    for line, key in zip(rows, frames(rounds), strict=True):
        label, *values = line.split()
        row = tuple(map(int, values))
        require(label == ("sample" if timed else "checked"), line)
        require(len(row) == (11 if timed else 7) and row[:4] == key, line)
        require(row[-3:] == counters(*key), f"unexpected draw or upload count: {line}")
        if timed:
            prep, submit, ticks, gpu_hz = row[4:8]
            require(prep >= 0 and submit >= 0 and ticks >= 0 and gpu_hz > 0,
                    f"unusable or disjoint timestamp: {line}")
            if key[2] >= WARMUP:
                samples.append(row)
    return dict(adapter=lines[0], qpcHz=rate, frames=len(rows), samples=samples)


def stats(values):
    data = sorted(values)
    return dict(median=round(median(data), 6), p95=round(data[ceil(0.95 * len(data)) - 1], 6))


def summarize(runs):
    """Pool samples, retaining one median per process to expose clock drift."""
    groups = defaultdict(list)
    for run in runs:
        require(run["adapter"] == runs[0]["adapter"], "adapter changed")
        rate = run["qpcHz"]
        inputs = (k for k in frames(WARMUP + MEASURED) if k[2] >= WARMUP)
        for row, key in zip(run["samples"], inputs, strict=True):
            require(tuple(row[:4]) == key and tuple(row[-3:]) == counters(*key), row)
            n, dynamic, _, mode, a, b, ticks, hz, *_ = row
            groups[n, dynamic, mode].append((a * 1e6 / rate, b * 1e6 / rate,
                                             (a + b) * 1e6 / rate, ticks * 1e6 / hz))
    output = []
    for key, rows in sorted(groups.items()):
        n, dynamic, mode = key
        draws, constants, stream = counters(n, dynamic, 1, mode)
        item = dict(count=n, dynamic=bool(dynamic), mode=MODES[mode], draws=draws,
                    constantBytes=constants, streamBytes=stream, samples=len(rows))
        for label, values in zip(("prepareUs", "submitUs", "cpuUs", "gpuUs"), zip(*rows), strict=True):
            item[label] = stats(values)
            item[label]["runMedians"] = [round(median(values[i:i + MEASURED]), 6)
                                         for i in range(0, len(values), MEASURED)]
        output.append(item)
    return output


def paired(lines):
    values = list(map(int, lines))
    size = 3 * (WARMUP + PAIRS)
    require(len(values) == size * len(COUNTS[2:]) and min(values) > 0, "incomplete fill trial")
    out = {}
    for group, count in enumerate(COUNTS[2:]):
        start = group * size + WARMUP * 3
        out[str(count)] = [values[i:i + 3] for i in range(start, start + PAIRS * 3, 3)]
    return out


def summarize_pairs(runs):
    output = []
    for count in COUNTS[2:]:
        rows = [pair for run in runs for pair in run[str(count)]]
        require(len(rows) == PAIRS * len(runs), "incomplete paired measurements")
        output.append(dict(count=count, pairs=len(rows),
                           directUs=stats(a / 1000 for a, b, c in rows),
                           callbackUs=stats(b / 1000 for a, b, c in rows),
                           columnsUs=stats(c / 1000 for a, b, c in rows),
                           callbackOverDirect=stats(b / a for a, b, c in rows),
                           columnsOverCallback=stats(c / b for a, b, c in rows)))
    return output


def replay(path):
    """Recompute the published timing tables on any host, without a GPU."""
    report = json.loads(path.read_bytes())
    data = path.with_name(report["raw"]["file"]).read_bytes()
    require(sha256(data).hexdigest() == report["raw"]["sha256"], "sample digest differs")
    raw = json.loads(data)
    runs = raw["runs"]
    require(tuple(raw["modes"]) == MODES and len(runs) == report["timing"]["trialCount"] > 0, "trials")
    require(runs[0]["adapter"] == report["checks"]["hardware"]["adapter"], "different adapter")
    require(summarize(runs) == report["timing"]["cases"], "timing summary differs")
    for stage, result in report["fill"].items():
        pairs = raw["fillPairsNs"][stage]
        require(len(pairs) == len(runs) and summarize_pairs(pairs) == result["cases"], stage)
    print(f"Verified {sum(len(run['samples']) for run in runs)} frames and both fill tables")


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description="Validate a saved XFrame measurement")
    parser.add_argument("summary", type=Path)
    replay(parser.parse_args().summary)
