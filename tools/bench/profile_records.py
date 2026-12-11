#!/usr/bin/env python3
"""Local record profile driver; keeps raw artifacts in --work for inspection."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import time
import shutil
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/bench"))
from json_bench import fixtures, same_json

p = argparse.ArgumentParser(description=__doc__)
p.add_argument("--work", type=Path, required=True)
p.add_argument("--prepare", action="store_true")
p.add_argument("--cell", nargs=2, choices=None, metavar=("REP", "MODE"))
p.add_argument("--repeat", type=int, default=1)
a = p.parse_args()
if sys.platform != "darwin":
    p.error("this driver uses the macOS sample profiler")
w = a.work.resolve()
w.mkdir(parents=True, exist_ok=True)
env = dict(os.environ, CC="/usr/bin/cc", BHOPC_STD=str(ROOT / "lib/std"), BHOPC_RUNTIME=str(ROOT / "runtime"))
exe = w / "bhop-json-bench"
source = w / "records.json"
if a.prepare:
    # Build normally, never with --emit-c: that changes compilation mode.
    with tempfile.TemporaryDirectory(prefix="bhop-json-compare-") as directory:
        build_work = Path(directory)
        built = build_work / "bhop-json-bench"
        command = [str(ROOT / "bootstrap/build/bhopc"), "build", str(ROOT / "tools/bench/json_codec"),
                   "-o", str(built), f"--cache={build_work / 'bhop-cache'}", "--opt=3"]
        subprocess.run(command, cwd=ROOT, env=env, check=True, capture_output=True, timeout=600)
        shutil.copy2(built, exe)
        shutil.copytree(str(built)+".dSYM", str(exe)+".dSYM", dirs_exist_ok=True)
    value = fixtures(4000)["records"]
    source.write_text(json.dumps(value, ensure_ascii=False, separators=(",", ":")))
    manifest = {"build_command":command, "fixture_sha256":hashlib.sha256(source.read_bytes()).hexdigest(),
                "executable_sha256":hashlib.sha256(exe.read_bytes()).hexdigest(),
                "compiler_sha256":hashlib.sha256((ROOT / "bootstrap/build/bhopc").read_bytes()).hexdigest(),
                "git_head":subprocess.check_output(["git","rev-parse","HEAD"],cwd=ROOT,text=True).strip(),
                "probes":{}}
    for rep in ("typed", "dynamic"):
        emitted = subprocess.check_output([str(exe),"records",rep,"emit",str(source),"1"],env=env)
        assert same_json(json.loads(emitted),value)
        for mode in ("encode", "decode"):
            raw = subprocess.check_output([str(exe),"records",rep,mode,str(source),"10"],env=env)
            manifest["probes"][rep+"-"+mode] = json.loads(raw)
    (w / "manifest.json").write_text(json.dumps(manifest,indent=2)+"\n")
    print(w, flush=True)
    sys.exit(0)
if not a.cell or a.cell[0] not in ("typed","dynamic") or a.cell[1] not in ("encode","decode"):
    p.error("--cell requires typed/dynamic encode/decode")
rep, mode = a.cell
manifest = json.loads((w / "manifest.json").read_text())
if hashlib.sha256(exe.read_bytes()).hexdigest() != manifest["executable_sha256"]:
    raise SystemExit("executable changed since preparation")
ns = manifest["probes"][rep+"-"+mode]["elapsed_ns"] / 10
iterations = max(1,round(18e9/ns))
stem = f"{rep}-{mode}-{a.repeat}"
command = [str(exe),"records",rep,mode,str(source),str(iterations)]
with (w / (stem+".stdout.json")).open("w") as out, (w / (stem+".stderr.log")).open("w") as err:
    app = subprocess.Popen(command,env=env,stdout=out,stderr=err)
    try:
        # Keep file I/O, encode-source decode and warmup out of sampled window.
        time.sleep(1)
        sample_command = ["/usr/bin/sample",str(app.pid),"8","1","-mayDie","-fullPaths","-file",str(w / (stem+".sample.txt"))]
        sampled = subprocess.run(sample_command,capture_output=True,text=True,timeout=90)
        (w / (stem+".sampler.log")).write_text(sampled.stdout+sampled.stderr)
        status = app.wait(timeout=120)
        if sampled.returncode or status:
            print(sampled.stdout+sampled.stderr, file=sys.stderr)
            raise SystemExit(f"sampler={sampled.returncode}, app={status}, artifacts={w}")
    finally:
        if app.poll() is None:
            app.kill()
            app.wait()
data = json.loads((w / (stem+".stdout.json")).read_text())
units = data["units_per_op"]
assert data["checksum"] == iterations * units
assert units == (4000 if mode=="decode" else len(subprocess.check_output([str(exe),"records",rep,"emit",str(source),"1"],env=env)))
metadata = {"app_command":command,"sample_command":sample_command,"iterations":iterations,
            "timing":data,"ms_per_op_profiled":data["elapsed_ns"]/iterations/1e6}
(w / (stem+".metadata.json")).write_text(json.dumps(metadata,indent=2)+"\n")
print(json.dumps(metadata),flush=True)
