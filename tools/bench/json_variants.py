#!/usr/bin/env python3
"""Serial, shuffled A/B timings of existing BunnyHopper JSON benchmark executables."""
import argparse
import json
import math
import os
from pathlib import Path
import random
import statistics
import subprocess
import tempfile

from json_bench import codec_case, fixtures, same_json
from json_compare import machine_state, sha256


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--variant", action="append", required=True, metavar="NAME=EXECUTABLE")
    p.add_argument("--cases", nargs="+", choices=("numbers", "strings", "long-strings", "records"), default=["records"])
    p.add_argument("--record-order", choices=("schema", "reverse", "escaped", "escaped-last"), default="schema")
    p.add_argument("--repeats", type=int, default=7)
    p.add_argument("--batch-ms", type=float, default=500)
    p.add_argument("--seed", type=int, default=1796)
    p.add_argument("--output", type=Path, required=True)
    a = p.parse_args()
    if a.repeats < 1 or not math.isfinite(a.batch_ms) or a.batch_ms <= 0:
        p.error("repeats and batch-ms must be positive and finite")
    if len(set(a.cases)) != len(a.cases):
        p.error("cases must be unique")
    executables = {}
    for item in a.variant:
        name, sep, path = item.partition("=")
        exe = Path(path).resolve()
        if not sep or not name or name in executables or not exe.is_file() or not os.access(exe, os.X_OK):
            p.error("variants require unique NAME=EXECUTABLE entries with executable files")
        executables[name] = exe
    metadata = {"started": machine_state(), "seed": a.seed, "repeats": a.repeats,
                "batch_ms": a.batch_ms, "record_order": a.record_order, "executables": {n: {"path": str(e), "sha256": sha256(e)}
                for n, e in executables.items()}, "fixtures": {}, "order": []}
    samples, units, iterations = {}, {}, {}
    values = fixtures(4000)
    if a.record_order == "reverse":
        def reversed_objects(value):
            if isinstance(value, dict):
                return {key: reversed_objects(item) for key, item in reversed(list(value.items()))}
            if isinstance(value, list):
                return [reversed_objects(item) for item in value]
            return value
        values["records"] = reversed_objects(values["records"])
    with tempfile.TemporaryDirectory(prefix="bhop-json-variants-") as tmp:
        work = Path(tmp)
        for case in a.cases:
            source = work / (case + ".json")
            text = json.dumps(values[case], ensure_ascii=False, separators=(",", ":"))
            if case == "records" and a.record_order in ("escaped", "escaped-last"):
                for name in ("id", "name", "active", "tags", "meta", "body", "score", "city"):
                    at = 0 if a.record_order == "escaped" else len(name) - 1
                    spelling = name[:at] + "\\u%04x" % ord(name[at]) + name[at + 1:]
                    text = text.replace('"' + name + '":', '"' + spelling + '":')
            source.write_text(text, encoding="utf-8")
            metadata["fixtures"][case] = {"bytes": source.stat().st_size, "sha256": sha256(source)}

        def invoke(name, case, rep, mode, count):
            result = subprocess.run([str(executables[name]), codec_case(case), rep, mode,
                                     str(work / (case + ".json")), str(count)],
                                    capture_output=True, check=True, timeout=180)
            if mode == "emit":
                if not same_json(json.loads(result.stdout), values[case]):
                    raise ValueError(f"{name}/{case}/{rep}: output type/value mismatch")
                units[name, case, rep, "encode"] = len(result.stdout)
                units[name, case, rep, "decode"] = len(values[case])
                return
            data = json.loads(result.stdout)
            expected = units[name, case, rep, mode]
            if (any(type(data.get(field)) is not int for field in
                    ("elapsed_ns", "checksum", "units_per_op", "output_bytes")) or data["elapsed_ns"] <= 0
                    or data.get("checksum") != expected * count or data.get("units_per_op") != expected
                    or data.get("output_bytes") != (expected if mode == "encode" else 0)):
                raise ValueError(f"invalid benchmark sample: {data}")
            return data

        cells = [(name, case, rep, mode) for name in executables for case in a.cases
                 for rep in ("typed", "dynamic") for mode in ("encode", "decode")]
        for name in executables:
            for case in a.cases:
                for rep in ("typed", "dynamic"):
                    invoke(name, case, rep, "emit", 1)
        for cell in cells:
            probe = invoke(*cell, 10)
            iterations[cell] = max(1, round(a.batch_ms * 1e6 * 10 / probe["elapsed_ns"]))
            samples[cell] = []
        rng = random.Random(a.seed)
        metadata["measurement_started"] = machine_state()
        for repeat in range(a.repeats):
            order = cells[:]
            rng.shuffle(order)
            metadata["order"].append([list(cell) for cell in order])
            for cell in order:
                data = invoke(*cell, iterations[cell])
                samples[cell].append({"iterations": iterations[cell], **data,
                                      "ms_per_op": data["elapsed_ns"] / iterations[cell] / 1e6})
            print(f"repeat {repeat + 1}/{a.repeats}", flush=True)
    for name, exe in executables.items():
        if sha256(exe) != metadata["executables"][name]["sha256"]:
            raise RuntimeError(f"benchmark executable changed during measurement: {exe}")
    metadata["finished"] = machine_state()
    rows = []
    for cell in cells:
        times = [s["ms_per_op"] for s in samples[cell]]
        median = statistics.median(times)
        row = {"variant": cell[0], "case": cell[1], "representation": cell[2], "mode": cell[3],
               "median_ms": median, "min_ms": min(times), "max_ms": max(times),
               "mad_ms": statistics.median(abs(t - median) for t in times), "samples": samples[cell]}
        rows.append(row)
        print("/".join(cell), f"{median:.4f} ms (MAD {row['mad_ms']:.4f})")
    a.output.write_text(json.dumps({"metadata": metadata, "results": rows}, indent=2) + "\n")


if __name__ == "__main__":
    main()
