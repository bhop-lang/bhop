#!/usr/bin/env python3
"""Runs the BunnyHopper build tests (separate compilation) against a compiler.

    python3 tests/build/run.py [scenarios...] [--pattern GLOB] [--compiler PATH] [--milestone N]
                               [--jobs N] [--timeout SECONDS] [--verbose]

The scenario format, the cache and build log flags, and what each step
checks are fixed by docs/test-contract.md section 7. Diagnostics annotations
and expect- directives are read by the conformance runner's code
(tests/run.py, section 3), so both runners read them alike.
"""

import argparse
import hashlib
import importlib.util
import json
import os
import re
import shutil
import sys
import tempfile
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

# Load modules without writing __pycache__ directories into tests/.
sys.dont_write_bytecode = True

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))


def _load_conformance_runner():
    spec = importlib.util.spec_from_file_location(
        "bhop_conformance_run", os.path.join(ROOT, "tests", "run.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


conf = _load_conformance_runner()
Malformed = conf.Malformed
Failure = conf.Failure

DEFAULT_COMPILER = conf.DEFAULT_COMPILER
DEFAULT_SCENARIOS = HERE
SCENARIO_FILE = "scenario.txt"
PROGRAM = "prog"             # the program path passed to the compiler
EXECUTABLE = "prog.exe"
CACHE = "cache"
LOG = "build.log"
RUN_TIMEOUT = conf.RUN_TIMEOUT
COMPILE_TIMEOUT = 120
FIRST_MILESTONE = 7

LOG_KINDS = ("checked", "compiled", "parsed", "interfaces")
OWN = re.compile(r"^// (Step|Command|delete|linked|damage-cache"
                 r"|(?:checked|compiled|parsed|interfaces)"
                 r"(?: at most| at least)?):(.*)$")
OWN_NAMES = {"step", "command", "delete", "linked", "damage-cache"} | {
    k + b for k in LOG_KINDS for b in ("", "atmost", "atleast")}

EVENT_FIELDS = {"parse": ("module", "file"), "interface": ("module",),
                "check": ("module", "decl"), "codegen": ("module", "decl"),
                "link": ()}


class Step:
    def __init__(self, number):
        self.number = number
        self.command = None
        self.deletes = []
        self.damage = []        # [(how, which)] applied to the cache (7.5)
        self.files = {}         # path -> bytes this step adds or replaces
        self.tree = None        # path -> bytes after the step
        self.test = None        # conf.Test holding expectations
        self.run = False        # whether the program is run
        self.expect = {}        # kind -> {"exact"|"most"|"least": set}
        self.linked = None


class Scenario:
    def __init__(self, path):
        self.path = path
        self.name = path.rstrip("/" + os.sep) or path
        self.spec = None
        self.milestone = None
        self.steps = []
        self.error = None


# --------------------------------------------------------------------------
# Reading scenarios

def find_scenarios(paths):
    found = []
    for p in paths:
        if not os.path.isdir(p):
            raise SystemExit("run.py: no such scenario directory: %s" % p)
        if os.path.isfile(os.path.join(p, SCENARIO_FILE)):
            found.append(p)
            continue
        for dirpath, dirnames, _ in os.walk(p):
            dirnames.sort()
            for d in list(dirnames):
                if os.path.isfile(os.path.join(dirpath, d, SCENARIO_FILE)):
                    found.append(os.path.join(dirpath, d))
                    dirnames.remove(d)
    return found


def split_list(text, what):
    """Splits a comma-separated list at bracket depth 0; 'none' is empty."""
    text = text.strip()
    if text == "none":
        return set()
    items, depth, cur = [], 0, ""
    for ch in text:
        if ch == "[":
            depth += 1
        elif ch == "]":
            depth -= 1
            if depth < 0:
                raise Malformed("unbalanced ']' in %s list %r" % (what, text))
        if ch == "," and depth == 0:
            items.append(cur.strip())
            cur = ""
        else:
            cur += ch
    if depth != 0:
        raise Malformed("unbalanced '[' in %s list %r" % (what, text))
    items.append(cur.strip())
    if any(not i for i in items):
        raise Malformed("empty name in %s list %r (write 'none' for an "
                        "empty list)" % (what, text))
    if len(set(items)) != len(items):
        raise Malformed("a name appears twice in %s list %r" % (what, text))
    return set(items)


def safe_relpath(path):
    norm = os.path.normpath(path)
    if (not path or os.path.isabs(path) or norm.startswith("..")
            or norm == "." or "\\" in path):
        raise Malformed("bad path %r: give a path inside the program tree"
                        % path)
    return norm.replace(os.sep, "/")


def read_tree(directory):
    tree = {}
    for dirpath, dirnames, filenames in os.walk(directory):
        dirnames.sort()
        for f in sorted(filenames):
            full = os.path.join(dirpath, f)
            rel = os.path.relpath(full, directory).replace(os.sep, "/")
            with open(full, "rb") as fh:
                tree[rel] = fh.read()
    return tree


def tree_lines(data):
    if data.startswith(b"\xef\xbb\xbf"):
        data = data[3:]
    text = data.decode("utf-8", errors="surrogateescape")
    return [l[:-1] if l.endswith("\r") else l for l in text.split("\n")]


def parse_step_lines(scn, step, lines):
    """Reads this runner's directives of one step and hands the rest to the
    conformance runner's directive reader."""
    rest = []
    in_block = False
    for line in lines:
        if in_block and (line.startswith(conf.BLOCK_LINE)
                         or line == conf.BLOCK_EMPTY):
            rest.append(line)
            continue
        in_block = line in ("// expect-stdout:", "// expect-stderr:")
        m = OWN.match(line)
        if not m:
            near = conf.NEAR_DIRECTIVE.match(line)
            if near and near.group(1).replace(" ", "").lower() in OWN_NAMES:
                raise Malformed("step %d: misspelt directive %r"
                                % (step.number, line))
            rest.append(line)
            continue
        key, value = m.group(1), m.group(2).strip()
        if key == "Step":
            raise AssertionError("steps are split before this")
        if key == "Command":
            if step.command is not None:
                raise Malformed("step %d: more than one Command"
                                % step.number)
            if value not in ("check", "build"):
                raise Malformed("step %d: Command must be 'check' or "
                                "'build', not %r" % (step.number, value))
            step.command = value
        elif key == "delete":
            if step.number == 0:
                raise Malformed("step 0 cannot delete files")
            step.deletes.append(safe_relpath(value))
        elif key == "damage-cache":
            if step.number == 0:
                raise Malformed("step 0 cannot damage the cache")
            words = value.split()
            if len(words) != 2 or words[0] not in DAMAGE_HOW \
                    or words[1] not in DAMAGE_WHICH:
                raise Malformed("step %d: damage-cache takes one of %s and "
                                "one of %s, not %r"
                                % (step.number, ", ".join(DAMAGE_HOW),
                                   ", ".join(DAMAGE_WHICH), value))
            step.damage.append((words[0], words[1]))
        elif key == "linked":
            if step.linked is not None:
                raise Malformed("step %d: more than one 'linked'"
                                % step.number)
            if value not in ("yes", "no"):
                raise Malformed("step %d: 'linked' must be 'yes' or 'no'"
                                % step.number)
            step.linked = value == "yes"
        else:
            words = key.split(" ", 1)
            kind = words[0]
            bound = {"": "exact", "at most": "most",
                     "at least": "least"}[words[1] if len(words) > 1 else ""]
            have = step.expect.setdefault(kind, {})
            if bound in have:
                raise Malformed("step %d: more than one '%s'"
                                % (step.number, key))
            if ("exact" in have) != (bound == "exact") and have:
                raise Malformed("step %d: '%s' has an exact list and a "
                                "bound; give one or the other"
                                % (step.number, kind))
            have[bound] = split_list(value, key)
    test = conf.Test(scn.path)
    conf.parse_directives(test, rest)
    if test.spec is not None or test.milestone is not None:
        raise Malformed("step %d: Spec and Milestone belong before the "
                        "first step" % step.number)
    if test.parse_only:
        raise Malformed("step %d: Mode is not a build test directive"
                        % step.number)
    if test.max_memory is not None:
        raise Malformed("step %d: max-memory is not a build test directive"
                        % step.number)
    if step.command is None:
        raise Malformed("step %d: missing // Command:" % step.number)
    if step.damage and (step.expect or step.linked is not None):
        raise Malformed("step %d damages the cache and has log directives; "
                        "7.3 does not bound the work of such a step"
                        % step.number)
    step.test = test


def finish_step(step):
    """Adds the tree's annotations to the step's expectations and decides
    whether the program runs (section 7.5)."""
    test = step.test
    for path in sorted(step.tree):
        if not path.endswith(".bhop"):
            continue
        lines = tree_lines(step.tree[path])
        for n, line in enumerate(lines, 1):
            if conf.DIRECTIVE.match(line):
                raise Malformed("step %d: %s line %d holds a directive; "
                                "directives belong in %s"
                                % (step.number, path, n, SCENARIO_FILE))
        conf.parse_annotations(test, path, lines)
    running = (test.stdout is not None or test.stderr is not None
               or test.exit is not None or test.panic is not None
               or test.error_text is not None)
    if step.command == "check" or test.diags:
        if running:
            raise Malformed("step %d: expect- directives in a step that does "
                            "not run the program (%s)" % (
                                step.number,
                                "a check" if step.command == "check"
                                else "its tree has diagnostic annotations"))
        test.panic_at = None
        test.trace = {}
        step.run = False
    else:
        step.run = True
    conf.validate(test)


def load(path):
    scn = Scenario(path)
    try:
        lines = conf.read_lines(os.path.join(path, SCENARIO_FILE))
        sections = []
        current = None
        for line in lines:
            m = OWN.match(line)
            if m and m.group(1) == "Step":
                value = m.group(2).strip()
                if not value.isdigit() or int(value) != len(sections):
                    raise Malformed("step %r out of order: steps are numbered "
                                    "0, 1, 2, ... in order" % value)
                current = []
                sections.append(current)
                continue
            if current is None:
                header = conf.DIRECTIVE.match(line)
                if header and header.group(1) == "Spec":
                    if scn.spec is not None:
                        raise Malformed("more than one Spec header")
                    if not header.group(2).strip():
                        raise Malformed("empty Spec header")
                    scn.spec = header.group(2).strip()
                elif header and header.group(1) == "Milestone":
                    value = header.group(2).strip()
                    if scn.milestone is not None:
                        raise Malformed("more than one Milestone header")
                    if not value.isdigit():
                        raise Malformed("Milestone is not a number: %r"
                                        % value)
                    scn.milestone = int(value)
                elif header or OWN.match(line):
                    raise Malformed("%r before the first // Step:" % line)
                else:
                    near = conf.NEAR_DIRECTIVE.match(line)
                    if near:
                        name = near.group(1).replace(" ", "").lower()
                        if name in OWN_NAMES or name in [
                                d.lower() for d in conf.DIRECTIVE_NAMES]:
                            raise Malformed("misspelt directive %r" % line)
                continue
            current.append(line)
        if scn.spec is None:
            raise Malformed("missing the // Spec: header")
        if scn.milestone is None:
            raise Malformed("missing the // Milestone: header")
        if scn.milestone < FIRST_MILESTONE:
            raise Malformed("Milestone %d: build tests start at milestone %d"
                            % (scn.milestone, FIRST_MILESTONE))
        if not sections:
            raise Malformed("no // Step: 0")

        names = set(os.listdir(path)) - {SCENARIO_FILE}
        if "0" not in names or not os.path.isdir(os.path.join(path, "0")):
            raise Malformed("missing the initial tree 0/")
        step_dirs = {str(n) for n in range(len(sections))}
        stray = sorted(names - step_dirs)
        if stray:
            raise Malformed("%s is neither %s nor the directory of a step"
                            % (stray[0], SCENARIO_FILE))
        tree = {}
        for n, section in enumerate(sections):
            step = Step(n)
            parse_step_lines(scn, step, section)
            d = os.path.join(path, str(n))
            if str(n) in names:
                if not os.path.isdir(d):
                    raise Malformed("%s is not a directory" % n)
                step.files = read_tree(d)
            for p in step.deletes:
                if p in step.files:
                    raise Malformed("step %d both deletes and adds %s"
                                    % (n, p))
                if p not in tree:
                    raise Malformed("step %d deletes %s, which the tree does "
                                    "not have" % (n, p))
                del tree[p]
            tree.update(step.files)
            step.tree = dict(tree)
            finish_step(step)
            scn.steps.append(step)
    except Malformed as e:
        scn.error = "malformed scenario: %s" % e
    except OSError as e:
        scn.error = "cannot read scenario: %s" % e
    return scn


# --------------------------------------------------------------------------
# Running steps

DAMAGE_HOW = ("truncate", "garbage", "flip", "swap", "delete")
DAMAGE_WHICH = ("all", "odd", "even")


def damage_cache(cache, how, which):
    """Applies one damage-cache line (section 7.5) to the cache directory."""
    names = []
    for dirpath, _, filenames in os.walk(cache):
        for f in filenames:
            full = os.path.join(dirpath, f)
            if os.path.isfile(full) and not os.path.islink(full):
                names.append(os.path.relpath(full, cache))
    names.sort(key=lambda n: n.encode("utf-8", errors="surrogateescape"))
    chosen = [os.path.join(cache, n) for i, n in enumerate(names, 1)
              if which == "all" or (i % 2 == 1) == (which == "odd")]
    if how == "swap":
        contents = []
        for p in chosen:
            with open(p, "rb") as f:
                contents.append(f.read())
        for i, p in enumerate(chosen):
            with open(p, "wb") as f:
                f.write(contents[(i + 1) % len(contents)])
        return
    for p in chosen:
        if how == "delete":
            os.unlink(p)
            continue
        with open(p, "rb") as f:
            data = f.read()
        if how == "truncate":
            data = data[:len(data) // 2]
        elif how == "garbage":
            data = bytes((i * 167 + 13) % 256 for i in range(len(data)))
        elif how == "flip":
            if not data:
                continue
            b = bytearray(data)
            b[len(b) // 2] ^= 1
            data = bytes(b)
        with open(p, "wb") as f:
            f.write(data)


def write_tree(root, old, new):
    """Makes the files under root equal `new`, writing only what changed
    from `old`."""
    for p in old:
        if p not in new:
            os.remove(os.path.join(root, p))
    for p, data in new.items():
        if old.get(p) == data:
            continue
        full = os.path.join(root, p)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, "wb") as f:
            f.write(data)


def file_key(reported):
    norm = reported.replace(os.sep, "/")
    prefix = PROGRAM + "/"
    return norm[len(prefix):] if norm.startswith(prefix) else reported


def compile_once(compiler, command, workdir, timeout, env=None):
    """Runs one compiler command in workdir. Returns (status, diagnostics as
    (severity, slug, file key, line), canonical diagnostic objects, events).
    Raises Failure for anything section 7.5 says every step must avoid."""
    cmd = compiler + [command, PROGRAM]
    if command == "build":
        cmd += ["-o", EXECUTABLE]
    cmd += ["--diagnostics=json", "--cache=" + CACHE, "--build-log=" + LOG]
    log_path = os.path.join(workdir, LOG)
    if os.path.exists(log_path):
        os.remove(log_path)
    status, _, err, timed_out = conf.run_process(cmd, timeout, cwd=workdir, env=env)
    if timed_out:
        raise Failure("bhopc %s did not finish in %d seconds"
                      % (command, timeout))
    diags, objects, fatal, lines = [], [], [], {}
    text = err.decode("utf-8", errors="replace")
    for raw in text.splitlines():
        if not raw.strip():
            continue
        if conf.is_fatal(raw):
            fatal.append(json.loads(raw))
            continue
        try:
            d = json.loads(raw)
            diags.append((d["severity"], d["slug"], file_key(d["file"]),
                          int(d["line"])))
        except (ValueError, KeyError, TypeError, AttributeError):
            first = text.strip().splitlines()[0] if text.strip() else ""
            raise Failure("bhopc %s wrote a line that is not a JSON "
                          "diagnostic (%s): %s"
                          % (command, conf.describe_status(status),
                             (raw if status in (0, 1) else first)[:160]))
        if d["severity"] not in ("error", "warning"):
            raise Failure("bhopc %s reported severity %r"
                          % (command, d["severity"]))
        problem = conf.range_problem(d, workdir, lines)
        if problem:
            raise Failure("bhopc %s reported %s" % (command, problem))
        objects.append(json.dumps(d, sort_keys=True))
    if fatal:
        raise Failure(conf.describe_fatal(command, fatal, status))
    if status not in (0, 1):
        raise Failure("bhopc %s failed with %s (usage error, internal error "
                      "or crash)" % (command, conf.describe_status(status)))
    has_errors = any(d[0] == "error" for d in diags)
    if status == 1 and not has_errors:
        raise Failure("bhopc %s exited 1 without reporting an error"
                      % command)
    if status == 0 and has_errors:
        raise Failure("bhopc %s reported errors but exited 0" % command)
    events = read_log(log_path, command)
    return status, diags, sorted(objects), events


def read_log(path, command):
    """The events of a build log, checked as section 7.2 requires."""
    try:
        with open(path, "rb") as f:
            data = f.read().decode("utf-8", errors="replace")
    except OSError:
        raise Failure("bhopc %s wrote no build log (--build-log)" % command)
    events = []
    seen = Counter()
    for n, raw in enumerate(data.splitlines(), 1):
        if not raw.strip():
            continue
        try:
            e = json.loads(raw)
        except ValueError:
            raise Failure("build log line %d is not JSON: %s"
                          % (n, raw[:120]))
        if not isinstance(e, dict) or not isinstance(e.get("event"), str):
            raise Failure("build log line %d is not an object with a string "
                          "'event': %s" % (n, raw[:120]))
        kind = e["event"]
        if kind.startswith("x-"):
            continue
        if kind not in EVENT_FIELDS:
            raise Failure("build log line %d has unknown event %r (other "
                          "events must begin with 'x-')" % (n, kind))
        for field in EVENT_FIELDS[kind]:
            if not isinstance(e.get(field), str) or not e[field]:
                raise Failure("build log line %d: %s event without a string "
                              "%r" % (n, kind, field))
        if "args" in e:
            if kind != "codegen" or not isinstance(e["args"], list) or \
                    not all(isinstance(a, str) and a for a in e["args"]):
                raise Failure("build log line %d: 'args' must be a list of "
                              "strings on a codegen event" % n)
        unit = (kind,) + tuple(e[f] for f in EVENT_FIELDS[kind])
        if kind == "codegen" and "args" in e:
            unit += tuple(e["args"])
        seen[unit] += 1
        events.append(e)
    twice = [u for u, c in seen.items() if c > 1]
    if twice:
        raise Failure("build log names one unit more than once: %s"
                      % describe_unit(sorted(twice)[0]))
    if command == "check":
        bad = [e["event"] for e in events if e["event"] in ("codegen", "link")]
        if bad:
            raise Failure("bhopc check logged a %s event" % bad[0])
    return events


def describe_unit(unit):
    kind = unit[0]
    if kind in ("check", "codegen"):
        e = {"module": unit[1], "decl": unit[2]}
        if len(unit) > 3:
            e["args"] = list(unit[3:])
        return "%s %s" % (kind, event_name(e))
    return " ".join(unit)


def own_module(module):
    return module != "std" and not module.startswith("std/")


def event_name(e):
    name = e["decl"] if e["module"] == "." else "%s:%s" % (e["module"],
                                                           e["decl"])
    if "args" in e:
        name += "[%s]" % ", ".join(e["args"])
    return name


def observed(events):
    """kind -> set of names, for the scenario's own modules."""
    out = {k: set() for k in LOG_KINDS}
    for e in events:
        kind = e["event"]
        if kind == "link" or not own_module(e["module"]):
            continue
        if kind == "check":
            out["checked"].add(event_name(e))
        elif kind == "codegen":
            out["compiled"].add(event_name(e))
        elif kind == "parse":
            out["parsed"].add(e["module"])
        elif kind == "interface":
            out["interfaces"].add(e["module"])
    return out


def show(names):
    return ", ".join(sorted(names)) if names else "none"


def check_log(step, events):
    problems = []
    got = observed(events)
    for kind, bounds in sorted(step.expect.items()):
        actual = got[kind]
        if "exact" in bounds:
            want = bounds["exact"]
            if actual != want:
                parts = []
                if want - actual:
                    parts.append("missing %s" % show(want - actual))
                if actual - want:
                    parts.append("unexpected %s" % show(actual - want))
                problems.append("%s: %s (expected %s, got %s)"
                                % (kind, "; ".join(parts), show(want),
                                   show(actual)))
        if "most" in bounds and actual - bounds["most"]:
            problems.append("%s at most %s, but also %s"
                            % (kind, show(bounds["most"]),
                               show(actual - bounds["most"])))
        if "least" in bounds and bounds["least"] - actual:
            problems.append("%s at least %s, but missing %s"
                            % (kind, show(bounds["least"]),
                               show(bounds["least"] - actual)))
    if step.linked is not None:
        linked = any(e["event"] == "link" for e in events)
        if linked != step.linked:
            problems.append("expected %s, got %s"
                            % ("a link" if step.linked else "no link",
                               "a link" if linked else "none"))
    return problems


def show_loc(key, line):
    return "%s:%d" % (key, line)


def check_diagnostics(step, reported):
    counts = Counter(reported)
    seen = set(counts)
    problems = ["%s[%s] reported %d times on %s"
                % (d[0], d[1], n, show_loc(d[2], d[3]))
                for d, n in sorted(counts.items()) if n > 1]
    for d in sorted(step.test.diags - seen, key=lambda d: (d[2], d[3])):
        problems.append("missing %s[%s] on %s"
                        % (d[0], d[1], show_loc(d[2], d[3])))
    for d in sorted(seen - step.test.diags, key=lambda d: (d[2], d[3])):
        problems.append("unexpected %s[%s] on %s"
                        % (d[0], d[1], show_loc(d[2], d[3])))
    return problems


def check_run(test, status, out, err):
    """Compares a program run with run mode of section 3."""
    problems = []
    expected_out = test.stdout if test.stdout is not None else b""
    if out != expected_out:
        problems.append(conf.first_difference("stdout", expected_out, out))
    if test.stderr is not None:
        compared = err
        if test.panic is not None:
            compared = conf.stderr_before_panic(err)
        elif test.error_text is not None:
            found = conf.error_report(err)
            if found is not None:
                compared = err[:found[0]]
        if compared != test.stderr:
            problems.append(conf.first_difference("stderr", test.stderr,
                                                  compared))
    if test.panic is not None:
        found = conf.panic_lines(err)
        key, line = test.panic_at
        if found is None:
            problems.append("expected panic[%s] on %s, but the program did "
                            "not panic" % (test.panic, show_loc(key, line)))
        else:
            kind, file, at = found
            if kind != test.panic:
                problems.append("expected panic[%s], got panic[%s]"
                                % (test.panic, kind))
            if file is None:
                problems.append("panic[%s] has no '  at file:line:col' line"
                                % kind)
            elif (file_key(file), at) != (key, line):
                problems.append("panic reported at %s:%d, expected %s"
                                % (file, at, show_loc(key, line)))
    if test.error_text is not None:
        found = conf.error_report(err)
        if found is None:
            problems.append("expected main to return the error %r, but "
                            "standard error has no 'error: ' line"
                            % test.error_text)
        else:
            _, text, trace, others = found
            if text != test.error_text:
                problems.append("expected error: %r, got error: %r"
                                % (test.error_text, text))
            if others:
                problems.append("standard error has %r after the error "
                                "line, which only '  at' lines may follow"
                                % others[0])
            if test.trace:
                expected = [test.trace[n] for n in sorted(test.trace)]
                got = [(file_key(f), l) for f, l in trace]
                if expected != got:
                    problems.append("error trace: expected %s, got %s" % (
                        ", ".join(show_loc(*x) for x in expected),
                        ", ".join(show_loc(*x) for x in got) or "none"))
    expected_exit = test.exit
    if expected_exit is None:
        expected_exit = (conf.PANIC_EXIT if test.panic is not None
                         else conf.ERROR_EXIT if test.error_text is not None
                         else 0)
    if status != expected_exit:
        problems.append("expected exit status %d, got %s"
                        % (expected_exit, conf.describe_status(status)))
    return problems


def first_byte_difference(a, b):
    for i in range(min(len(a), len(b))):
        if a[i] != b[i]:
            return i
    return min(len(a), len(b))


def run_step(step, compiler, work, clean, timeout, env=None, clean_memo=None):
    """Raises Failure with the step's problems."""
    for how, which in step.damage:
        damage_cache(os.path.join(work, CACHE), how, which)
    # Exercise symbol-file restoration even when the executable is a memo hit.
    pdb_name = os.path.splitext(EXECUTABLE)[0] + ".pdb"
    pdb = os.path.join(work, pdb_name)
    if os.name == "nt" and step.command == "build" and os.path.isfile(pdb):
        os.unlink(pdb)
    status, diags, objects, events = compile_once(compiler, step.command,
                                                  work, timeout, env=env)
    problems = check_diagnostics(step, diags)
    has_errors = any(d[0] == "error" for d in diags)
    exe = os.path.join(work, EXECUTABLE)
    if step.command == "build" and step.run:
        if has_errors or problems:
            raise Failure("build reported " + ", ".join(
                "%s[%s] on %s" % (d[0], d[1], show_loc(d[2], d[3]))
                for d in diags))
        if not os.path.isfile(exe):
            raise Failure("bhopc build exited 0 but wrote no executable")
        rstatus, out, err, timed_out, _ = conf.run_program(
            [exe] + (step.test.args or []),
            RUN_TIMEOUT, cwd=work)
        if timed_out:
            raise Failure("program killed after %d seconds (time limit)"
                          % RUN_TIMEOUT)
        problems += check_run(step.test, rstatus, out, err)
    problems += check_log(step, events)
    if problems:
        raise Failure("; ".join(problems))

    # The same step from scratch, in another directory, with no cached user
    # modules (layered over the read-only std/* seed cache when enabled).
    tree_key = (step.command, tuple(sorted(step.tree.items())))
    if clean_memo is not None and tree_key in clean_memo:
        cstatus, cobjects, theirs, their_pdb = clean_memo[tree_key]
    else:
        write_tree(os.path.join(clean, PROGRAM), {}, step.tree)
        try:
            cstatus, _, cobjects, _ = compile_once(compiler, step.command, clean,
                                                   timeout, env=env)
        except Failure as e:
            raise Failure("the build from scratch failed: %s" % e)
        theirs = None
        their_pdb = None
        if step.command == "build" and cstatus == 0:
            cexe = os.path.join(clean, EXECUTABLE)
            try:
                with open(cexe, "rb") as f:
                    theirs = f.read()
            except OSError:
                raise Failure("the build from scratch wrote no executable")
            if os.name == "nt":
                with open(os.path.join(clean, pdb_name), "rb") as other:
                    their_pdb = other.read()
        if clean_memo is not None:
            clean_memo[tree_key] = (cstatus, cobjects, theirs, their_pdb)

    if cstatus != status:
        raise Failure("exit status %d, but %d when built from scratch"
                      % (status, cstatus))
    if cobjects != objects:
        only = sorted(set(objects) - set(cobjects))
        missing = sorted(set(cobjects) - set(objects))
        raise Failure("diagnostics differ from a build from scratch: %s" % (
            ("this build has %s" % only[0]) if only
            else "the build from scratch has %s" % missing[0] if missing
            else "a diagnostic is repeated a different number of times"))
    if step.command == "build" and status == 0:
        with open(exe, "rb") as f:
            mine = f.read()
        if theirs is None:
            raise Failure("the build from scratch wrote no executable")
        if mine != theirs:
            raise Failure("the executable differs from the one built from "
                          "scratch in another directory (%d and %d bytes, "
                          "first difference at byte %d)"
                          % (len(mine), len(theirs),
                             first_byte_difference(mine, theirs)))
        if os.name == "nt":
            with open(pdb, "rb") as f:
                if f.read() != their_pdb:
                    raise Failure("the PDB differs from the clean build in another directory")


# Immutable content-addressed cache subdirectories safe to share from a
# std-only seed cache (excludes link/exe/dsym/memo/memoidx/stub/msum/cdecl).
STD_SEED_SUBDIRS = ("unit", "code", "cudesc", "obj", "tumemo")
STD_SEED_SOURCE = (
    'import "std/io";\n'
    'import "std/os";\n'
    'pub fn main() { _ = os.args(); io.print(""); }\n'
)


def build_std_seed_cache(compiler, timeout, seed_root):
    """Compiles a minimal std-importing program once to pre-warm std/* cache entries."""
    prog_dir = os.path.join(seed_root, PROGRAM)
    os.makedirs(prog_dir)
    with open(os.path.join(prog_dir, "main.bhop"), "w", encoding="utf-8") as f:
        f.write(STD_SEED_SOURCE)
    env = dict(os.environ)
    env["BHOPC_JOBS"] = str(os.cpu_count() or 1)
    env.pop("BHOPC_READONLY_CACHE", None)
    try:
        status, _, _, _ = compile_once(compiler, "build", seed_root, timeout, env=env)
    except Failure:
        return None
    if status != 0:
        return None
    cache_dir = os.path.join(seed_root, CACHE)
    if not os.path.isdir(cache_dir):
        return None
    # Strip non-std / executable / link memo entries so only immutable content-
    # addressed std artifacts remain in the read-only seed cache.
    for entry in os.listdir(cache_dir):
        if entry not in STD_SEED_SUBDIRS:
            p = os.path.join(cache_dir, entry)
            if os.path.isdir(p):
                shutil.rmtree(p, ignore_errors=True)
            else:
                os.unlink(p)
    return cache_dir


def scenario_uses_empty_cache(scn):
    """Scenarios that mutate cache files or test cold determinism start unseeded."""
    base = os.path.basename(scn.name)
    if base.startswith("determinism-"):
        return True
    return any(step.damage for step in scn.steps)


def execute(scn, compiler, timeout, std_seed=None):
    """Returns None if the scenario passed, else the reason it failed."""
    if scn.error:
        return scn.error
    env = None
    if std_seed is not None and not scenario_uses_empty_cache(scn):
        env = dict(os.environ)
        env["BHOPC_READONLY_CACHE"] = std_seed
    with tempfile.TemporaryDirectory(prefix="bhop-build-") as tmp:
        work = os.path.join(tmp, "work")
        os.makedirs(os.path.join(work, PROGRAM))
        previous = {}
        clean_memo = {}
        for step in scn.steps:
            write_tree(os.path.join(work, PROGRAM), previous, step.tree)
            previous = step.tree
            clean = os.path.join(tmp, "scratch%d" % step.number)
            os.makedirs(clean)
            try:
                run_step(step, compiler, work, clean, timeout,
                         env=env, clean_memo=clean_memo)
            except Failure as e:
                return "step %d (%s): %s" % (step.number, step.command, e)
            except OSError as e:
                return "step %d (%s): cannot run: %s" % (step.number,
                                                         step.command, e)
            shutil.rmtree(clean, ignore_errors=True)
    return None


# --------------------------------------------------------------------------

def compiler_digest(path):
    # The compiler hashes its own executable into every declaration cache
    # key. A rebuild during the suite can invalidate unrelated declarations.
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.digest()


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Run BunnyHopper build tests (docs/test-contract.md 7).")
    ap.add_argument("paths", nargs="*",
                    help="scenario directories, or directories holding them "
                         "(default tests/build)")
    ap.add_argument("--pattern", default="*",
                    help="glob matching a scenario basename or repository-relative path")
    ap.add_argument("--compiler", default=DEFAULT_COMPILER,
                    help="the compiler to test (default build/bhopc)")
    ap.add_argument("--milestone", type=int,
                    help="run only scenarios whose Milestone is at most N")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 1,
                    help="scenarios to run in parallel")
    ap.add_argument("--timeout", type=int, default=COMPILE_TIMEOUT,
                    help="seconds before a compiler run is killed "
                         "(default %d)" % COMPILE_TIMEOUT)
    ap.add_argument("--verbose", action="store_true",
                    help="also list passing and skipped scenarios")
    ap.add_argument("--no-std-seed", action="store_true",
                    help="disable pre-warming a shared std/* seed cache")
    args = ap.parse_args(argv)
    # A cached build compiles its modules in parallel; share the processors
    # among the scenarios running at once.
    os.environ.setdefault("BHOPC_JOBS",
                          str(max(1, (os.cpu_count() or 1) // max(1, args.jobs))))

    default = os.path.relpath(DEFAULT_SCENARIOS)
    paths = args.paths or [DEFAULT_SCENARIOS if default.startswith("..")
                           else default]
    scenarios = [load(p) for p in find_scenarios(paths) if conf.test_matches(p, args.pattern)]
    if not scenarios:
        print("run.py: no scenarios matching %r under %s" % (args.pattern, " ".join(paths)))
        return 1

    skipped = []
    if args.milestone is not None:
        skipped = [s for s in scenarios if s.error is None
                   and s.milestone > args.milestone]
        scenarios = [s for s in scenarios if s not in skipped]

    compiler = conf.compiler_command(args.compiler)
    if compiler is None:
        for s in scenarios:
            if s.error:
                print("FAIL  %s: %s" % (s.name, s.error))
        print("run.py: no compiler at %s (build it, or pass --compiler PATH); "
              "%d scenarios not run" % (args.compiler, len(scenarios)))
        return 2

    try:
        initial = compiler_digest(args.compiler)
    except OSError as e:
        print("run.py: cannot fingerprint compiler: %s" % e)
        return 2

    seed_tmp = None
    std_seed = None
    if not args.no_std_seed and len(scenarios) > 1:
        seed_tmp = tempfile.TemporaryDirectory(prefix="bhop-std-seed-")
        std_seed = build_std_seed_cache(compiler, args.timeout, seed_tmp.name)

    try:
        with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
            results = list(pool.map(
                lambda s: execute(s, compiler, args.timeout, std_seed=std_seed), scenarios))
    finally:
        if seed_tmp is not None:
            seed_tmp.cleanup()

    failed = 0
    for scn, reason in zip(scenarios, results):
        if reason is None:
            if args.verbose:
                print("PASS  %s" % scn.name)
        else:
            failed += 1
            print("FAIL  %s: %s" % (scn.name, reason))
    if args.verbose:
        for s in skipped:
            print("SKIP  %s (milestone %d)" % (s.name, s.milestone))
    summary = "%d passed, %d failed" % (len(scenarios) - failed, failed)
    if skipped:
        summary += ", %d beyond milestone %d not run" % (len(skipped),
                                                          args.milestone)
    print(summary)
    try:
        if compiler_digest(args.compiler) != initial:
            print("INVALID RUN: compiler changed during incremental tests; "
                  "cache keys depend on its contents. Rerun with a fixed compiler.")
            return 2
    except OSError as e:
        print("INVALID RUN: cannot verify compiler after tests: %s" % e)
        return 2
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
