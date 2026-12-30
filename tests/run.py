#!/usr/bin/env python3
"""Runs the BunnyHopper conformance tests against a compiler.

    python3 tests/run.py [paths...] [--pattern GLOB] [--compiler PATH] [--milestone N]
                         [--jobs N] [--sanitize | --sanitize=thread]
                         [--opt LEVEL] [--cache] [--verbose]

The test format, the modes and the compiler interface are fixed by
docs/test-contract.md; this runner implements its sections 3 and 4 and
knows nothing about any particular compiler.
"""

import argparse
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from contextlib import contextmanager
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from fnmatch import fnmatchcase

# Load modules without writing __pycache__ directories into tests/.
sys.dont_write_bytecode = True

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_COMPILER = os.path.join(ROOT, "build", "bhopc.exe" if os.name == "nt" else "bhopc")
DEFAULT_TESTS = os.path.join(ROOT, "tests", "conformance")

RUN_TIMEOUT = 20
# ThreadSanitizer slows a program by 5 to 15 times (contract section 3).
RUN_TIMEOUT_TSAN = 60
# The compiler gets more room than the program: a hang is still caught, but
# a slow machine running many jobs is not mistaken for one.
COMPILE_TIMEOUT = 60
PANIC_EXIT = 101
ERROR_EXIT = 1

DIRECTIVE = re.compile(r"^// (Spec|Milestone|Mode|max-memory|args|c-options|workers|requires|not-under"
                       r"|expect-[A-Za-z-]+)"
                       r":(.*)$")
# A comment line that looks like a directive: '// Name:' with any case and
# any spaces before the ':' (also '//Mode:'). It must then be spelled exactly
# (section 3).
NEAR_DIRECTIVE = re.compile(r"^// *([A-Za-z][A-Za-z -]*?) *:")
DIRECTIVE_NAMES = ("Spec", "Milestone", "Mode", "max-memory", "args",
                   "c-options", "workers", "requires", "not-under",
                   "expect-stdout", "expect-stderr", "expect-exit",
                   "expect-panic", "expect-error")
BLOCK_LINE = "//   "
BLOCK_EMPTY = "//"
ANNOTATION = re.compile(r"(error|warning)\[([a-z0-9]+(?:-[a-z0-9]+)*)\]|panic"
                        r"|trace\[([1-9][0-9]*)\]")
PANIC_LINE = re.compile(r"^panic\[([^\]]*)\]: ")
ERROR_LINE = "error: "
AT_LINE = re.compile(r"^  at (.*):(\d+):(\d+)$")


class Malformed(Exception):
    """The test file itself is wrong; it fails without running the compiler."""


class Test:
    def __init__(self, path):
        self.path = path            # as passed to the compiler
        self.name = path
        self.spec = None
        self.milestone = None
        self.parse_only = False
        self.stdout = None          # expected bytes, or None
        self.stderr = None
        self.exit = None
        self.panic = None           # expected panic kind
        self.panic_at = None        # (file key, line)
        self.error_text = None      # expected text of main's error
        self.max_memory = None      # MiB of peak resident memory allowed
        self.args = None            # command-line arguments of the program
        self.workers = None         # BHOP_WORKERS for the program
        self.c_options = None       # bhopc's <c-options>, before expansion
        self.requires_file_symlink = False
        self.not_under = set()      # sanitizer modes the test is not run in
        self.trace = {}             # {N: (file key, line)}
        self.diags = set()          # {(severity, slug, file key, line)}
        self.error = None           # why the test is malformed


# --------------------------------------------------------------------------
# Finding and reading tests

def find_tests(paths):
    found = []
    for p in paths:
        if os.path.isfile(p):
            found.append(p)
        elif os.path.isdir(p):
            if os.path.isfile(os.path.join(p, "main.bhop")):
                found.append(p)
                continue
            for dirpath, dirnames, filenames in os.walk(p):
                dirnames.sort()
                # A directory holding main.bhop is one test; its other files
                # are modules, not tests.
                for d in list(dirnames):
                    if os.path.isfile(os.path.join(dirpath, d, "main.bhop")):
                        found.append(os.path.join(dirpath, d))
                        dirnames.remove(d)
                found.extend(os.path.join(dirpath, f)
                             for f in sorted(filenames) if f.endswith(".bhop"))
        else:
            raise SystemExit("run.py: no such test or directory: %s" % p)
    return found


def test_matches(path, pattern):
    """Match the discovered test's basename or repository-relative path."""
    path = os.path.normpath(path)
    return (fnmatchcase(os.path.basename(path), pattern)
            or fnmatchcase(os.path.relpath(path, ROOT).replace(os.sep, "/"), pattern.replace(os.sep, "/")))


def read_lines(path):
    """Source lines numbered as the spec numbers them (LF or CRLF endings)."""
    with open(path, "rb") as f:
        data = f.read()
    if data.startswith(b"\xef\xbb\xbf"):
        data = data[3:]
    # Bytes that are not UTF-8 (a lexical test may hold some) must not stop
    # the runner from reading the directives around them.
    text = data.decode("utf-8", errors="surrogateescape")
    return [l[:-1] if l.endswith("\r") else l for l in text.split("\n")]


def source_files(test_path):
    """(file key, path) for every source file of a test."""
    if os.path.isfile(test_path):
        return [("", test_path)]
    out = []
    for dirpath, dirnames, filenames in os.walk(test_path):
        dirnames.sort()
        for f in sorted(filenames):
            if f.endswith(".bhop"):
                full = os.path.join(dirpath, f)
                out.append((os.path.relpath(full, test_path), full))
    return out


def parse_directives(test, lines):
    i = 0
    while i < len(lines):
        line = lines[i]
        m = DIRECTIVE.match(line)
        i += 1
        if not m:
            near = NEAR_DIRECTIVE.match(line)
            if near:
                name = near.group(1).replace(" ", "").lower()
                for d in DIRECTIVE_NAMES:
                    if d.lower() == name:
                        raise Malformed("misspelt directive %r (write "
                                        "'// %s:')" % (line, d))
                if name == "expect" or name.startswith("expect-") or name.startswith("expect_"):
                    raise Malformed("unknown expectation directive %r (use '// expect-exit:', '// expect-stdout:', '// expect-stderr:', '// expect-panic:', or '// expect-error:')" % line)
            continue
        key, value = m.group(1), m.group(2).strip()
        if key == "Spec":
            if test.spec is not None:
                raise Malformed("more than one Spec header")
            if not value:
                raise Malformed("empty Spec header")
            test.spec = value
        elif key == "Milestone":
            if test.milestone is not None:
                raise Malformed("more than one Milestone header")
            if not value.isdigit():
                raise Malformed("Milestone is not a number: %r" % value)
            test.milestone = int(value)
        elif key == "Mode":
            if value != "parse":
                raise Malformed("unknown Mode %r (only 'parse' exists)" % value)
            test.parse_only = True
        elif key in ("expect-stdout", "expect-stderr"):
            if value:
                raise Malformed("%s: takes its lines from the comment block "
                                "below it, not the same line" % key)
            block = []
            while i < len(lines):
                if lines[i].startswith(BLOCK_LINE):
                    block.append(lines[i][len(BLOCK_LINE):] + "\n")
                elif lines[i] == BLOCK_EMPTY:
                    block.append("\n")
                else:
                    break
                i += 1
            data = "".join(block).encode("utf-8", errors="surrogateescape")
            attr = "stdout" if key == "expect-stdout" else "stderr"
            if getattr(test, attr) is not None:
                raise Malformed("more than one %s" % key)
            setattr(test, attr, data)
        elif key == "requires":
            if value != "file-symlink" or test.requires_file_symlink:
                raise Malformed("requires: expected a single file-symlink prerequisite")
            test.requires_file_symlink = True
        elif key == "not-under":
            words = value.split()
            if not words or words[0] != "thread-sanitizer":
                raise Malformed("not-under: only 'thread-sanitizer' exists, "
                                "followed by the reason: %r" % value)
            if len(words) < 2:
                raise Malformed("not-under: give the reason after "
                                "'thread-sanitizer'")
            test.not_under.add("thread")
        elif key == "max-memory":
            if test.max_memory is not None:
                raise Malformed("more than one max-memory")
            if not value.isdigit() or int(value) == 0:
                raise Malformed("max-memory is not a positive number of "
                                "MiB: %r" % value)
            test.max_memory = int(value)
        elif key == "args":
            if test.args is not None:
                raise Malformed("more than one args")
            if not value:
                raise Malformed("args: needs at least one argument")
            test.args = value.split()
        elif key == "workers":
            if test.workers is not None:
                raise Malformed("more than one workers")
            if not value.isdigit() or not 1 <= int(value) <= 256:
                raise Malformed("workers is not a number from 1 to 256: %r"
                                % value)
            test.workers = int(value)
        elif key == "c-options":
            if test.c_options is not None:
                raise Malformed("more than one c-options")
            if not value:
                raise Malformed("c-options: needs at least one option")
            test.c_options = value.split()
        elif key == "expect-exit":
            if test.exit is not None:
                raise Malformed("more than one expect-exit")
            if not value.isdigit() or int(value) > 255:
                raise Malformed("expect-exit is not an exit status: %r" % value)
            test.exit = int(value)
        elif key == "expect-panic":
            if test.panic is not None:
                raise Malformed("more than one expect-panic")
            if not re.fullmatch(r"[a-z0-9]+(?:-[a-z0-9]+)*", value):
                raise Malformed("expect-panic is not a panic kind: %r" % value)
            test.panic = value
        elif key == "expect-error":
            if test.error_text is not None:
                raise Malformed("more than one expect-error")
            if not value:
                raise Malformed("expect-error: needs the error's text")
            test.error_text = value
        else:
            raise Malformed("unknown directive // %s:" % key)


def parse_annotations(test, key, lines):
    for lineno, line in enumerate(lines, 1):
        pos = line.find("//~")
        if pos < 0:
            continue
        words = line[pos + 3:].split()
        if not words:
            raise Malformed("empty //~ annotation on line %d" % lineno)
        for w in words:
            m = ANNOTATION.fullmatch(w)
            if not m:
                raise Malformed("malformed annotation %r on line %d"
                                % (w, lineno))
            if w == "panic":
                if test.panic_at is not None:
                    raise Malformed("more than one //~ panic")
                test.panic_at = (key, lineno)
            elif m.group(3):
                n = int(m.group(3))
                if n in test.trace:
                    raise Malformed("trace[%d] annotated twice" % n)
                test.trace[n] = (key, lineno)
            else:
                d = (m.group(1), m.group(2), key, lineno)
                if d in test.diags:
                    raise Malformed("%s[%s] annotated twice on line %d"
                                    % (m.group(1), m.group(2), lineno))
                test.diags.add(d)


def load(path):
    test = Test(path)
    try:
        files = source_files(path)
        main_key = "" if os.path.isfile(path) else "main.bhop"
        for key, full in files:
            lines = read_lines(full)
            if key == main_key:
                parse_directives(test, lines)
            parse_annotations(test, key, lines)
        # Standalone package examples predate the language conformance metadata.
        # Keep all execution/diagnostic assertions and strict conformance checks.
        if (test.spec is None and test.milestone is None
                and os.path.relpath(path, ROOT).replace(os.sep, '/').startswith('tests/packages/')):
            test.spec = 'package'
            test.milestone = 0
        if test.spec is None:
            raise Malformed("missing the // Spec: header")
        if test.milestone is None:
            raise Malformed("missing the // Milestone: header")
        validate(test)
    except Malformed as e:
        test.error = "malformed test: %s" % e
    except OSError as e:
        test.error = "cannot read test: %s" % e
    return test


def validate(test):
    """Checks that a test's directives and annotations fit together
    (section 3); raises Malformed if not."""
    running = needs_executable(test)
    if running and test.diags:
        raise Malformed("has both expect- directives and //~ diagnostic "
                        "annotations; a test is either run or checked")
    if running and test.parse_only:
        raise Malformed("Mode: parse with expect- directives")
    if test.args is not None and not running:
        raise Malformed("args without an expect- directive; they are "
                        "passed to a program the test runs")
    if test.workers is not None and not running:
        raise Malformed("workers without an expect- directive; it sets the "
                        "worker threads of a program the test runs")
    if test.max_memory is not None and not running:
        raise Malformed("max-memory without an expect- directive; it "
                        "bounds a program the test runs")
    if (test.panic is None) != (test.panic_at is None):
        raise Malformed("expect-panic and //~ panic must come together")
    if test.panic is not None and test.exit not in (None, PANIC_EXIT):
        raise Malformed("expect-panic with expect-exit %d; a panic exits "
                        "%d" % (test.exit, PANIC_EXIT))
    if test.error_text is not None and test.panic is not None:
        raise Malformed("expect-error with expect-panic")
    if test.error_text is not None and test.exit not in (None, ERROR_EXIT):
        raise Malformed("expect-error with expect-exit %d; an error from "
                        "main exits %d" % (test.exit, ERROR_EXIT))
    if test.trace and test.error_text is None:
        raise Malformed("//~ trace annotations without expect-error")
    if sorted(test.trace) != list(range(1, len(test.trace) + 1)):
        raise Malformed("//~ trace numbers do not run from 1 without "
                        "gaps: %s" % sorted(test.trace))


# --------------------------------------------------------------------------
# Running the compiler and the program

def run_windows_process(cmd, timeout, cwd=None, env=None):
    """Run a Windows process in its own job and measure its peak working set."""
    import _winapi as win
    import ctypes as ct
    from ctypes import wintypes as wt
    from contextlib import ExitStack
    import msvcrt

    kernel = ct.WinDLL("kernel32", use_last_error=True)

    def api(name, result, *args):
        fn = getattr(kernel, name)
        fn.restype = result
        fn.argtypes = args
        return fn

    create_job = api("CreateJobObjectW", wt.HANDLE, wt.LPVOID, wt.LPCWSTR)
    assign_job = api("AssignProcessToJobObject", wt.BOOL, wt.HANDLE, wt.HANDLE)
    terminate_job = api("TerminateJobObject", wt.BOOL, wt.HANDLE, wt.UINT)
    resume = api("ResumeThread", wt.DWORD, wt.HANDLE)

    class MemoryCounters(ct.Structure):
        _fields_ = [("cb", wt.DWORD), ("faults", wt.DWORD), ("peak_working_set", ct.c_size_t),
                    ("remaining", ct.c_size_t * 7)]

    get_memory = api("K32GetProcessMemoryInfo", wt.BOOL, wt.HANDLE, ct.POINTER(MemoryCounters), wt.DWORD)
    with ExitStack() as cleanup:
        job = create_job(None, None)
        if not job:
            raise ct.WinError(ct.get_last_error())
        cleanup.callback(win.CloseHandle, job)
        with ExitStack() as child_files:
            stdin = child_files.enter_context(open(os.devnull, "rb"))

            def output_pipe():
                r, w = os.pipe()
                reader = cleanup.enter_context(os.fdopen(r, "rb"))
                writer = child_files.enter_context(os.fdopen(w, "wb"))
                return reader, writer

            stdout, out_write = output_pipe()
            stderr, err_write = output_pipe()
            handles = []
            for stream in (stdin, out_write, err_write):
                handle = msvcrt.get_osfhandle(stream.fileno())
                os.set_handle_inheritable(handle, True)
                handles.append(handle)
            startup = subprocess.STARTUPINFO(lpAttributeList={"handle_list": handles})
            startup.dwFlags = subprocess.STARTF_USESTDHANDLES
            startup.hStdInput, startup.hStdOutput, startup.hStdError = handles
            # Assign the suspended process before it can create any descendants.
            proc, thread, _, _ = win.CreateProcess(None, subprocess.list2cmdline(cmd),
                None, None, True, 0x4, env, cwd, startup)
            cleanup.callback(win.CloseHandle, proc)
            try:
                if not assign_job(job, proc):
                    error = ct.WinError(ct.get_last_error())
                    win.TerminateProcess(proc, 1)
                    win.WaitForSingleObject(proc, win.INFINITE)
                    raise error
                cleanup.callback(terminate_job, job, 1)
                if resume(thread) == 0xffffffff:
                    raise ct.WinError(ct.get_last_error())
            finally:
                win.CloseHandle(thread)

        chunks = {}

        def drain(key, stream):
            chunks[key] = stream.read()

        readers = [threading.Thread(target=drain, args=(k, stream))
                   for k, stream in (("out", stdout), ("err", stderr))]
        for reader in readers:
            reader.start()
        end = time.monotonic() + timeout
        expired = win.WaitForSingleObject(proc, int(timeout * 1000)) == win.WAIT_TIMEOUT
        for reader in readers:
            reader.join(max(0, end - time.monotonic()))
            expired |= reader.is_alive()
        if expired:
            if not terminate_job(job, 1):
                raise ct.WinError(ct.get_last_error())
            win.WaitForSingleObject(proc, win.INFINITE)
            for reader in readers:
                reader.join()
        memory = MemoryCounters()
        memory.cb = ct.sizeof(memory)
        if not get_memory(proc, ct.byref(memory), memory.cb):
            raise ct.WinError(ct.get_last_error())
        return win.GetExitCodeProcess(proc), chunks["out"], chunks["err"], expired, memory.peak_working_set


# Set to {"BHOPC_JOBS": "1"} overlay when the runner itself runs multiple
# compiler jobs in parallel, avoiding N x N CPU oversubscription.
COMPILER_ENV = None


def run_process(cmd, timeout, cwd=None, env=None):
    """(status, stdout, stderr, timed_out); kills the whole process group on
    timeout, so a program's children cannot keep the pipes open."""
    if os.name == "nt":
        return run_windows_process(cmd, timeout, cwd, env=env)[:4]
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            start_new_session=True, cwd=cwd, env=env)
    try:
        out, err = proc.communicate(timeout=timeout)
        return proc.returncode, out, err, False
    except subprocess.TimeoutExpired:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        out, err = proc.communicate()
        return proc.returncode, out, err, True


def program_env(workers=None):
    """The environment of a program the runner runs: the runner's own, with
    the test variables from section 3, and BHOP_WORKERS when the test sets
    `workers` (section 2.2)."""
    env = dict(os.environ)
    env["BHOP_TEST_ENV"] = "1"
    env["BHOP_TEST_PYTHON"] = sys.executable.replace(os.sep, "/")
    env["PATH"] = os.path.dirname(sys.executable) + os.pathsep + env.get("PATH", "")
    if workers is not None:
        env["BHOP_WORKERS"] = str(workers)
    return env


def run_program(cmd, timeout, cwd=None, workers=None, stack_fault=False):
    """(status, stdout, stderr, timed_out, peak resident bytes) of a built
    program, as run_process, also measuring the program's peak resident
    memory (section 3, max-memory) from the rusage of its own wait."""
    env = program_env(workers)
    if stack_fault:
        # Let the OS report the guard-page fault even in an instrumented run.
        options = env.get("ASAN_OPTIONS", "")
        env["ASAN_OPTIONS"] = ":".join(filter(None, (options, "handle_segv=0", "handle_sigbus=0")))
    if os.name == "nt":
        return run_windows_process(cmd, timeout, cwd, env)
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            start_new_session=True, cwd=cwd, env=env)
    chunks = {}

    def drain(name, stream):
        chunks[name] = stream.read()
        stream.close()

    readers = [threading.Thread(target=drain, args=(n, s), daemon=True)
               for n, s in (("out", proc.stdout), ("err", proc.stderr))]
    for r in readers:
        r.start()
    timed_out = threading.Event()

    def kill():
        timed_out.set()
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass

    timer = threading.Timer(timeout, kill)
    timer.start()
    try:
        _, wstatus, usage = os.wait4(proc.pid, 0)
    finally:
        timer.cancel()
    # The pid is reaped here, so the Popen object must not wait for it.
    proc.returncode = os.waitstatus_to_exitcode(wstatus)
    for r in readers:
        r.join(timeout)
        if r.is_alive():
            # Something the program started still holds a pipe open.
            kill()
            r.join()
    # ru_maxrss is in KiB on Linux and in bytes on macOS.
    peak = usage.ru_maxrss * (1 if sys.platform == "darwin" else 1024)
    return (proc.returncode, chunks.get("out", b""), chunks.get("err", b""),
            timed_out.is_set(), peak)


def describe_status(status):
    if status < 0:
        try:
            return "killed by %s" % signal.Signals(-status).name
        except ValueError:
            return "killed by signal %d" % -status
    return "exit status %d" % status


def file_key(test, reported):
    """Maps a file path reported by the compiler to the test's file key."""
    rep = os.path.abspath(reported)
    base = os.path.abspath(test.path)
    if os.path.isfile(test.path):
        return "" if rep == base else reported
    rel = os.path.relpath(rep, base)
    return reported if rel.startswith("..") else rel


def show_loc(test, key, line):
    if os.path.isfile(test.path):
        return "line %d" % line
    return "%s:%d" % (key, line)


def compile_step(test, compiler, command, extra):
    """Runs the compiler; returns (diagnostics, status) or raises Failure."""
    cmd = compiler + [command, test.path, "--diagnostics=json"] + extra
    status, _, err, timed_out = run_process(cmd, COMPILE_TIMEOUT, env=COMPILER_ENV)
    if timed_out:
        raise Failure("bhopc %s did not finish in %d seconds"
                      % (command, COMPILE_TIMEOUT))
    diags, fatal, lines = [], [], {}
    for raw in err.decode("utf-8", errors="replace").splitlines():
        if not raw.strip():
            continue
        if is_fatal(raw):
            fatal.append(json.loads(raw))
            continue
        try:
            d = json.loads(raw)
            diags.append((d["severity"], d["slug"],
                          file_key(test, d["file"]), int(d["line"])))
        except (ValueError, KeyError, TypeError):
            raise Failure("bhopc %s wrote a line that is not a JSON "
                          "diagnostic (%s): %s"
                          % (command, describe_status(status), raw[:120]))
        if d["severity"] not in ("error", "warning"):
            raise Failure("bhopc %s reported severity %r"
                          % (command, d["severity"]))
        problem = range_problem(d, None, lines)
        if problem:
            raise Failure("bhopc %s reported %s" % (command, problem))
    if fatal:
        raise Failure(describe_fatal(command, fatal, status))
    if status not in (0, 1):
        raise Failure("bhopc %s failed with %s (internal error or crash)"
                      % (command, describe_status(status)))
    has_errors = any(d[0] == "error" for d in diags)
    if status == 1 and not has_errors:
        raise Failure("bhopc %s exited 1 without reporting an error" % command)
    if status == 0 and has_errors:
        raise Failure("bhopc %s reported errors but exited 0" % command)
    return diags, status


class Failure(Exception):
    pass


# Tool failures (test-contract 1, docs/diagnostics.md "Tool failures").
FATAL_SLUGS = ("usage", "cannot-read", "cannot-write", "not-implemented",
               "c-compiler-failed", "libclang-unavailable", "internal-error")


def is_fatal(raw):
    """Whether a line of standard error is a JSON tool failure record."""
    try:
        d = json.loads(raw)
    except ValueError:
        return False
    return isinstance(d, dict) and d.get("severity") == "fatal"


def describe_fatal(command, records, status):
    """A test failure for the tool failures a run reported."""
    shown = []
    for d in records:
        where = ""
        if isinstance(d.get("file"), str):
            where = " at %s" % d["file"]
            if "line" in d:
                where += ":%s" % d["line"]
                if "col" in d:
                    where += ":%s" % d["col"]
        slug = d.get("slug")
        if slug not in FATAL_SLUGS:
            slug = "%r, not a tool failure slug" % (slug,)
        msg = str(d.get("message", "")).replace("\n", " | ")
        shown.append("fatal[%s]%s: %s" % (slug, where, msg[:300]))
    return ("bhopc %s failed (%s, tool failure): %s"
            % (command, describe_status(status), "; ".join(shown)))


def file_lines(path, cache):
    """The lines of a reported file as bytes, without their line feeds, or
    None if it cannot be read."""
    if path not in cache:
        try:
            with open(path, "rb") as f:
                data = f.read()
        except OSError:
            cache[path] = None
        else:
            if data.endswith(b"\n"):
                data = data[:-1]
            cache[path] = data.split(b"\n")
    return cache[path]


def range_problem(d, cwd, cache):
    """Checks the optional range of a JSON diagnostic (test-contract 1):
    end_line and end_col come together, are integers, end after line and
    col, and lie in the file. Returns None, or what is wrong with it."""
    has_line, has_col = "end_line" in d, "end_col" in d
    if not has_line and not has_col:
        return None
    what = "%s[%s] on line %s" % (d.get("severity"), d.get("slug"),
                                  d.get("line"))
    if has_line != has_col:
        return ("%s with %s but not %s"
                % (what, "end_line" if has_line else "end_col",
                   "end_col" if has_line else "end_line"))
    vals = (d.get("line"), d.get("col"), d["end_line"], d["end_col"])
    if any(type(v) is not int for v in vals):
        return ("%s with a range whose line, col, end_line and end_col are "
                "not all integers: %r" % (what, vals))
    line, col, end_line, end_col = vals
    span = "%d:%d to %d:%d" % vals
    if line < 1 or col < 1 or end_col < 1:
        return "%s with the range %s, which has a position below 1" % (
            what, span)
    if end_line < line or (end_line == line and end_col <= col):
        return ("%s with the range %s, whose end is not after its start "
                "(the end is exclusive, and a range is never empty)"
                % (what, span))
    path = d.get("file")
    if not isinstance(path, str):
        return "%s with a range but no file" % what
    lines = file_lines(os.path.join(cwd, path) if cwd else path, cache)
    if lines is None:
        return "%s with a range in %s, which cannot be read" % (what, path)
    for (ln, cl, name) in ((line, col, "start"), (end_line, end_col, "end")):
        if ln > len(lines):
            return ("%s with the range %s, whose %s is past the last line "
                    "(%d) of %s" % (what, span, name, len(lines), path))
        if cl > len(lines[ln - 1]) + 1:
            return ("%s with the range %s, whose %s is past the end of line "
                    "%d (%d bytes) of %s"
                    % (what, span, name, ln, len(lines[ln - 1]), path))
    return None


def c_options(test, libdir):
    """The c-options of a test, with {dir} and {lib} expanded (section 3)."""
    if test.c_options is None:
        return []
    d = os.path.abspath(test.path)
    if not os.path.isdir(d):
        d = os.path.dirname(d)
    return [o.replace("{dir}", d).replace("{lib}", libdir)
            for o in test.c_options]


def build_c_libraries(test, libdir):
    """Builds a static library in libdir from each clib/<name>/ of a test
    directory, with the system C compiler (section 3)."""
    root = os.path.join(test.path, "clib")
    if not os.path.isdir(root):
        return
    windows = os.name == "nt"
    compiler = os.environ.get("CC", "clang" if windows else "cc")
    cc = [compiler] if os.path.isfile(compiler) else compiler.split()
    ar = os.environ.get("AR", "llvm-ar" if windows else "ar")
    cflags = ["-c", "-O1"] if windows else ["-c", "-O1", "-fPIC"]
    for name in sorted(os.listdir(root)):
        src = os.path.join(root, name)
        if not os.path.isdir(src):
            continue
        objs = []
        for f in sorted(os.listdir(src)):
            if not f.endswith(".c"):
                continue
            obj = os.path.join(libdir, "%s-%s.o" % (name, f[:-2]))
            status, _, err, _ = run_process(
                cc + cflags + ["-o", obj, os.path.join(src, f)],
                COMPILE_TIMEOUT)
            if status != 0:
                raise Failure("cannot compile clib/%s/%s: %s"
                              % (name, f, err.decode(errors="replace")[:200]))
            objs.append(obj)
        archive = name + ".lib" if windows else "lib%s.a" % name
        status, _, err, _ = run_process(
            [ar, "rcs", os.path.join(libdir, archive)] + objs,
            COMPILE_TIMEOUT)
        if status != 0:
            raise Failure("cannot archive clib/%s: %s"
                          % (name, err.decode(errors="replace")[:200]))


def check_test(test, compiler):
    extra = ["--stop-after=parse"] if test.parse_only else []
    # check links nothing, so {lib} need not exist (section 3).
    extra += c_options(test, os.path.join(tempfile.gettempdir(), "no-lib"))
    reported, _ = compile_step(test, compiler, "check", extra)
    counts = Counter(reported)
    seen = set(counts)
    problems = ["%s[%s] reported %d times on %s"
                % (d[0], d[1], n, show_loc(test, d[2], d[3]))
                for d, n in sorted(counts.items(), key=lambda x: x[0][2:])
                if n > 1]
    for d in sorted(test.diags - seen, key=lambda d: (d[2], d[3])):
        problems.append("missing %s[%s] on %s"
                        % (d[0], d[1], show_loc(test, d[2], d[3])))
    for d in sorted(seen - test.diags, key=lambda d: (d[2], d[3])):
        problems.append("unexpected %s[%s] on %s"
                        % (d[0], d[1], show_loc(test, d[2], d[3])))
    if problems:
        raise Failure("; ".join(problems))


def first_difference(what, expected, actual):
    exp = expected.splitlines(keepends=True)
    act = actual.splitlines(keepends=True)
    for n in range(max(len(exp), len(act))):
        e = exp[n] if n < len(exp) else None
        a = act[n] if n < len(act) else None
        if e != a:
            def show(x):
                return "end of output" if x is None else repr(
                    x.decode("utf-8", errors="replace"))
            return ("%s line %d: expected %s, got %s"
                    % (what, n + 1, show(e), show(a)))
    return "%s differs" % what


def panic_lines(stderr):
    """(kind, file, line) of the first panic report on stderr, or None."""
    lines = stderr.decode("utf-8", errors="replace").split("\n")
    for i, line in enumerate(lines):
        m = PANIC_LINE.match(line)
        if m:
            at = AT_LINE.match(lines[i + 1]) if i + 1 < len(lines) else None
            if not at:
                return m.group(1), None, None
            return m.group(1), at.group(1), int(at.group(2))
    return None


def stderr_before_panic(stderr):
    """Standard error up to the first line that starts a panic report (all
    of it when there is none)."""
    pos = 0
    for line in stderr.splitlines(keepends=True):
        if PANIC_LINE.match(line.decode("utf-8", errors="replace")):
            return stderr[:pos]
        pos += len(line)
    return stderr


def error_report(stderr):
    """(position, text, [(file, line)], [other line]) of the error main
    returned: the last line of stderr that starts with 'error: ', the '  at'
    lines after it, and any other lines after it. None when there is no such
    line."""
    lines = stderr.splitlines(keepends=True)
    pos = len(stderr)
    for i in range(len(lines) - 1, -1, -1):
        pos -= len(lines[i])
        text = lines[i].decode("utf-8", errors="replace").rstrip("\r\n")
        if text.startswith(ERROR_LINE):
            trace = []
            others = []
            for raw in lines[i + 1:]:
                after = raw.decode("utf-8", errors="replace").rstrip("\r\n")
                at = AT_LINE.match(after)
                if at:
                    trace.append((at.group(1), int(at.group(2))))
                else:
                    others.append(after)
            return pos, text[len(ERROR_LINE):], trace, others
    return None


def check_error(test, err, problems):
    """Compares main's error and its trace (section 3, expect-error)."""
    found = error_report(err)
    if found is None:
        problems.append("expected main to return the error %r, but standard "
                        "error has no 'error: ' line" % test.error_text)
        return
    _, text, trace, others = found
    if text != test.error_text:
        problems.append("expected error: %r, got error: %r"
                        % (test.error_text, text))
    if others:
        problems.append("standard error has %r after the error line, which "
                        "only '  at' lines may follow" % others[0])
    if not test.trace:
        return
    expected = [test.trace[n] for n in sorted(test.trace)]
    got = [(file_key(test, f), line) for f, line in trace]
    for n in range(max(len(expected), len(got))):
        e = expected[n] if n < len(expected) else None
        g = got[n] if n < len(got) else None
        if e != g:
            def show(x):
                return "no line" if x is None else show_loc(test, x[0], x[1])
            problems.append("error trace entry %d: expected %s, got %s"
                            % (n + 1, show(e), show(g)))
            return


# The sanitizer modes of `bhopc build` (contract section 1), passed through.
SANITIZE_FLAGS = {None: [], "address": ["--sanitize"],
                  "thread": ["--sanitize=thread"]}


# The optimization levels of `bhopc build` (contract section 1).
OPT_LEVELS = ("1", "2", "3", "debug")


def run_test(test, compiler, sanitize, workdir, opt=None, cache=None, backend=None):
    exe = os.path.join(workdir, "prog")
    libdir = os.path.join(workdir, "lib")
    os.mkdir(libdir)
    build_c_libraries(test, libdir)
    flags = SANITIZE_FLAGS[sanitize][:]
    if backend:
        flags.append("--backend=" + backend)
    if opt is not None:
        flags.append("--opt=" + opt)
    flags += c_options(test, libdir)
    if cache is not None:
        flags.append("--cache=" + cache)
    reported, _ = compile_step(test, compiler, "build", ["-o", exe] + flags)
    errors = [d for d in reported if d[0] == "error"]
    if errors:
        raise Failure("build reported " + ", ".join(
            "error[%s] on %s" % (d[1], show_loc(test, d[2], d[3]))
            for d in errors))
    if not os.path.isfile(exe):
        raise Failure("bhopc build exited 0 but wrote no executable")
    if cache is not None:
        # The same build again from the cache the first one filled must
        # report the same and make the same executable (contract 7.4).
        os.mkdir(os.path.join(workdir, "warm"))
        warm = os.path.join(workdir, "warm", "prog")
        again, _ = compile_step(test, compiler, "build", ["-o", warm] + flags)
        if Counter(again) != Counter(reported):
            raise Failure("the warm build reported %s, the cold one %s"
                          % (sorted(again), sorted(reported)))
        with open(exe, "rb") as a, open(warm, "rb") as b:
            if a.read() != b.read():
                raise Failure("the warm build made another executable "
                              "than the cold one")
    # The program runs in a new, empty directory of its own (section 3).
    cwd = os.path.join(workdir, "cwd")
    os.mkdir(cwd)
    limit = RUN_TIMEOUT_TSAN if sanitize == "thread" else RUN_TIMEOUT
    status, out, err, timed_out, peak = run_program(
        [exe] + (test.args or []), limit, cwd=cwd, workers=test.workers,
        stack_fault=sanitize == "address" and test.panic == "stack-overflow")
    check_run_output(test, status, out, err, timed_out, peak, limit, sanitize)


def check_run_output(test, status, out, err, timed_out, peak, limit, sanitize,
                     reported_path=None):
    if timed_out:
        raise Failure("program killed after %d seconds (time limit)"
                      % limit)

    problems = []
    if test.max_memory is not None and peak > test.max_memory << 20:
        problems.append("peak resident memory %d MiB, more than max-memory "
                        "%d MiB" % (peak >> 20, test.max_memory))
    expected_out = test.stdout if test.stdout is not None else b""
    if out != expected_out:
        problems.append(first_difference("stdout", expected_out, out))
    overflow_report = b"fatal runtime error: stack overflow\n"
    reported_overflow = status == -signal.SIGABRT and err.endswith(overflow_report)
    stack_faults = (0xc00000fd,) if os.name == "nt" else (-signal.SIGSEGV, -signal.SIGBUS)
    native_overflow = (test.panic == "stack-overflow" and test.exit is None
                       and (reported_overflow or status in stack_faults))
    kind_expected = None if native_overflow else test.panic
    if test.stderr is not None:
        # Beside expect-panic, expect-stderr is the standard error before
        # the panic[...] line (section 3); the panic lines are checked below.
        compared = err
        if native_overflow and reported_overflow:
            compared = err[:-len(overflow_report)]
        elif test.panic is not None:
            compared = stderr_before_panic(err)
        elif test.error_text is not None:
            found = error_report(err)
            if found is not None:
                compared = err[:found[0]]
        if compared != test.stderr:
            problems.append(first_difference("stderr", test.stderr, compared))
    if kind_expected is not None:
        found = panic_lines(err)
        key, line = test.panic_at
        if found is None:
            problems.append("expected panic[%s] on %s, but the program did "
                            "not panic" % (kind_expected,
                                           show_loc(test, key, line)))
        else:
            kind, file, at = found
            if kind != kind_expected:
                problems.append("expected panic[%s], got panic[%s]"
                                % (kind_expected, kind))
            if file is None:
                problems.append("panic[%s] has no '  at file:line:col' line"
                                % kind)
            else:
                if reported_path is not None:
                    rep_key = "" if os.path.abspath(file) == os.path.abspath(reported_path) else file
                else:
                    rep_key = file_key(test, file)
                if (rep_key, at) != (key, line):
                    problems.append("panic reported at %s:%d, expected %s"
                                    % (file, at, show_loc(test, key, line)))
    if test.error_text is not None:
        check_error(test, err, problems)
    expected_exit = test.exit
    if expected_exit is None:
        expected_exit = (PANIC_EXIT if test.panic is not None
                         else ERROR_EXIT if test.error_text is not None
                         else 0)
    if not native_overflow and status != expected_exit:
        problems.append("expected exit status %d, got %s"
                        % (expected_exit, describe_status(status)))
    if problems:
        raise Failure("; ".join(problems))


BATCH_MAIN_RE = re.compile(r"^(\s*)(?:pub\s+)?fn\s+main\s*\(\s*\)\s*\{", re.MULTILINE)
BATCH_MAIN_CALL_RE = re.compile(r"\bmain\s*\(")
BATCH_TOPLEVEL_VAR_RE = re.compile(r"^(?:pub\s+)?var\s+", re.MULTILINE)
BATCH_TOPLEVEL_LET_CALL_RE = re.compile(r"^(?:pub\s+)?let\s+[^\n]*\(", re.MULTILINE)


def prepare_batched_source(test):
    """Returns rewritten source for batching, or None if test must run standalone."""
    if not os.path.isfile(test.path):
        return None
    if test.error or test.parse_only or test.diags or not needs_executable(test):
        return None
    if (test.c_options is not None or test.args is not None
            or test.error_text is not None or test.requires_file_symlink):
        return None
    try:
        with open(test.path, "rb") as f:
            raw = f.read()
        src = raw.decode("utf-8")
    except (OSError, UnicodeDecodeError):
        return None
    for forbidden in ("extern ", "@export", "@link_name", "@embed_", "asm(", "asm (",
                      "os.args", "__bhop_batch_entry"):
        if forbidden in src:
            return None
    if BATCH_TOPLEVEL_VAR_RE.search(src) or BATCH_TOPLEVEL_LET_CALL_RE.search(src):
        return None
    matches = list(BATCH_MAIN_RE.finditer(src))
    if len(matches) != 1:
        return None
    # Avoid tests that call main() recursively or take main as a function value.
    if len(BATCH_MAIN_CALL_RE.findall(src)) != 1:
        return None
    m = matches[0]
    rewritten = src[:m.start()] + m.group(1) + "@noinline pub fn __bhop_batch_entry() {" + src[m.end():]
    return rewritten


def run_batch(batch_items, compiler, sanitize, opt=None, backend=None):
    """Compiles a batch of (orig_idx, test, src) into one dispatched binary and runs each test.

    Returns a list of (orig_idx, reason_or_None). If the batch fails to compile,
    falls back to standalone execution so each failing test reports its own error.
    """
    with execution_directory() as workdir:
        pkg_dir = os.path.join(workdir, "pkg")
        os.mkdir(pkg_dir)
        mod_paths = []
        imports = ['import "std/os";']
        cases = []
        for slot, (_, test, src) in enumerate(batch_items):
            mod_name = "t%03d" % slot
            mod_dir = os.path.join(pkg_dir, mod_name)
            os.mkdir(mod_dir)
            mod_path = os.path.join(mod_dir, os.path.basename(test.path))
            with open(mod_path, "wb") as f:
                f.write(src.encode("utf-8"))
            mod_paths.append(mod_path)
            imports.append('import "%s";' % mod_name)
            cond = "if" if slot == 0 else "else if"
            cases.append('    %s (idx == "%d") { %s.__bhop_batch_entry(); }' % (cond, slot, mod_name))
        main_src = (
            "\n".join(imports) + "\n\n"
            "pub fn main() {\n"
            "    if let (idx = os.arg(1)) {\n"
            + "\n".join("    " + c for c in cases) + "\n"
            "        else { os.exit(2); }\n"
            "    } else { os.exit(2); }\n"
            "}\n"
        )
        with open(os.path.join(pkg_dir, "main.bhop"), "wb") as f:
            f.write(main_src.encode("utf-8"))

        exe = os.path.join(workdir, "batch_runner")
        flags = SANITIZE_FLAGS[sanitize][:]
        if backend:
            flags.append("--backend=" + backend)
        if opt is not None:
            flags.append("--opt=" + opt)
        cmd = compiler + ["build", pkg_dir, "--diagnostics=json", "-o", exe] + flags
        status, _, _, timed_out = run_process(cmd, COMPILE_TIMEOUT * 2, env=COMPILER_ENV)
        if timed_out or status != 0 or not os.path.isfile(exe):
            # Fallback to standalone execution for exact per-test diagnostics.
            return [
                (orig_idx, execute(test, compiler, sanitize, opt, None, backend, False))
                for orig_idx, test, _ in batch_items
            ]

        limit = RUN_TIMEOUT_TSAN if sanitize == "thread" else RUN_TIMEOUT
        out_results = []
        for slot, (orig_idx, test, _) in enumerate(batch_items):
            cwd = os.path.join(workdir, "cwd_%03d" % slot)
            os.mkdir(cwd)
            try:
                st, out, err, to, peak = run_program(
                    [exe, str(slot)], limit, cwd=cwd, workers=test.workers,
                    stack_fault=sanitize == "address" and test.panic == "stack-overflow")
                check_run_output(test, st, out, err, to, peak, limit, sanitize,
                                 reported_path=mod_paths[slot])
                out_results.append((orig_idx, None))
            except Failure as e:
                out_results.append((orig_idx, str(e)))
            except OSError as e:
                out_results.append((orig_idx, "cannot run: %s" % e))
        return out_results


def needs_executable(test):
    return any(value is not None for value in (test.stdout, test.stderr, test.exit,
                                                test.panic, test.error_text))


@contextmanager
def execution_directory():
    directory = tempfile.TemporaryDirectory(prefix="bhop-test-")
    try:
        yield directory.name
    finally:
        # Windows crash reporting can briefly hold the mapped executable
        # after its process handle is signalled (e.g. a stack overflow).
        end = time.monotonic() + 2
        while True:
            try:
                directory.cleanup()
                break
            except PermissionError as err:
                if getattr(err, "winerror", None) not in (5, 32) or time.monotonic() >= end:
                    raise
                time.sleep(0.025)


def execute(test, compiler, sanitize, opt=None, cache=None, backend=None, frontend_only=False):
    """Returns None if the test passed, else the reason it failed.

    cache, if not None, is a directory that does not exist yet: the test's
    build cache, which this function removes when the test is done."""
    if test.error:
        return test.error
    try:
        if frontend_only or not needs_executable(test):
            check_test(test, compiler)
        else:
            with execution_directory() as d:
                run_test(test, compiler, sanitize, d, opt, cache, backend)
    except Failure as e:
        return str(e)
    except OSError as e:
        return "cannot run: %s" % e
    finally:
        if cache is not None and os.path.isdir(cache):
            shutil.rmtree(cache, ignore_errors=True)
    return None


# --------------------------------------------------------------------------

def compiler_command(path):
    path = os.path.abspath(path)
    if not os.path.isfile(path):
        return None
    if os.access(path, os.X_OK):
        return [path]
    if path.endswith(".py"):
        return [sys.executable, path]
    return None


def lacks_windows_symlink_privilege():
    if os.name != "nt":
        return False
    with tempfile.TemporaryDirectory(prefix="bhop-symlink-") as directory:
        try:
            os.symlink("target", os.path.join(directory, "link"), target_is_directory=False)
        except OSError as exc:
            # For other failures run the fixture and report its result normally.
            return exc.winerror == 1314  # ERROR_PRIVILEGE_NOT_HELD
    return False


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Run BunnyHopper conformance tests (docs/test-contract.md).")
    ap.add_argument("paths", nargs="*",
                    help="test files or directories (default tests/conformance)")
    ap.add_argument("--pattern", default="*",
                    help="glob matching a test basename or repository-relative path")
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--frontend-only", action="store_true",
                      help="check the source of every fixture, including executable cases")
    mode.add_argument("--check-only", action="store_true",
                    help="run parsing and checking cases that do not execute a compiled program")
    ap.add_argument("--backend", choices=("c", "native"), help="backend for executable conformance cases")
    ap.add_argument("--compiler", default=DEFAULT_COMPILER,
                    help="the compiler to test (default build/bhopc)")
    ap.add_argument("--milestone", type=int,
                    help="run only tests whose Milestone is at most N")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 1,
                    help="tests to run in parallel")
    ap.add_argument("--sanitize", nargs="?", const="address",
                    choices=("address", "thread"), metavar="=thread",
                    help="build programs with --sanitize "
                    "(or --sanitize=thread)")
    ap.add_argument("--opt", choices=OPT_LEVELS, metavar="LEVEL",
                    help="build programs with --opt=LEVEL: 1 (the "
                    "compiler's default), 2, 3 or debug")
    ap.add_argument("--cache", action="store_true",
                    help="build each program twice with --cache=DIR, cold "
                    "and then warm, in a fresh cache of its own; the warm "
                    "build must report the same and make the same "
                    "executable. A cache per test, not per worker, keeps "
                    "each failure reproducible on its own")
    ap.add_argument("--batch-size", type=int, default=64,
                    help="compile up to N eligible runnable tests into one dispatched "
                    "binary (default 64; 0 disables batching)")
    ap.add_argument("--standalone", action="store_true",
                    help="compile and run every executable test as its own binary "
                    "(disables batching)")
    ap.add_argument("--verbose", action="store_true",
                    help="also list passing and skipped tests")
    argv = list(sys.argv[1:] if argv is None else argv)
    for i, a in enumerate(argv):
        # Only `--sanitize` and `--sanitize=thread` exist; a bare
        # `--sanitize` must not take the next argument as its value.
        if a == "--sanitize":
            argv[i] = "--sanitize=address"
        elif a.startswith("--sanitize=") and a != "--sanitize=thread":
            ap.error("unknown sanitizer mode %r; use --sanitize or "
                     "--sanitize=thread" % a)
    args = ap.parse_args(argv)

    default = os.path.relpath(DEFAULT_TESTS)
    paths = args.paths or [DEFAULT_TESTS if default.startswith("..")
                           else default]
    tests = [load(p) for p in find_tests(paths) if test_matches(p, args.pattern)]
    if args.check_only:
        tests = [t for t in tests if t.error or not needs_executable(t)]
    if not tests:
        print("run.py: no tests matching %r under %s" % (args.pattern, " ".join(paths)))
        return 1

    skipped = []
    if args.milestone is not None:
        # A malformed test is never skipped: it is reported whatever is run.
        skipped = [t for t in tests if t.error is None
                   and t.milestone > args.milestone]
        tests = [t for t in tests if t not in skipped]
    # A test marked `not-under: thread-sanitizer` is not run in that mode.
    not_under = [t for t in tests if t.error is None
                 and args.sanitize in t.not_under]
    tests = [t for t in tests if t not in not_under]

    symlink_skips = [t for t in tests if t.error is None and t.requires_file_symlink]
    if symlink_skips and lacks_windows_symlink_privilege():
        tests = [t for t in tests if t not in symlink_skips]
    else:
        symlink_skips = []

    compiler = compiler_command(args.compiler)
    if compiler is None:
        # The test files can still be judged on their own.
        for t in tests:
            if t.error:
                print("FAIL  %s: %s" % (t.name, t.error))
        print("run.py: no compiler at %s (build it, or pass --compiler PATH); "
              "%d tests not run" % (args.compiler, len(tests)))
        return 2

    # The caches of --cache live under a directory of the runner's own,
    # removed here whatever happens.
    cache_root = tempfile.mkdtemp(prefix="bhop-cache-") if args.cache \
        else None

    def cache_of(i):
        if cache_root is None:
            return None
        return os.path.join(cache_root, "t%05d" % i)

    use_batch = (not args.standalone and args.batch_size > 1
                 and not args.cache and not args.frontend_only
                 and not args.check_only and args.sanitize is None)
    results = [None] * len(tests)
    standalone_items = []
    batchable_items = []
    if use_batch:
        for i, t in enumerate(tests):
            src = prepare_batched_source(t)
            if src is not None:
                batchable_items.append((i, t, src))
            else:
                standalone_items.append((i, t))
        if len(batchable_items) < 2:
            for i, t, _ in batchable_items:
                standalone_items.append((i, t))
            batchable_items = []
    else:
        standalone_items = list(enumerate(tests))

    batches = [batchable_items[k:k + args.batch_size]
               for k in range(0, len(batchable_items), args.batch_size)]

    global COMPILER_ENV
    if args.jobs > 1 and "BHOPC_JOBS" not in os.environ:
        env = dict(os.environ)
        env["BHOPC_JOBS"] = "1"
        COMPILER_ENV = env
    else:
        COMPILER_ENV = None

    try:
        with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
            futs = []
            for batch in batches:
                futs.append(("batch", pool.submit(
                    run_batch, batch, compiler, args.sanitize, args.opt, args.backend)))
            for i, t in standalone_items:
                futs.append(("single", i, pool.submit(
                    execute, t, compiler, args.sanitize, args.opt,
                    cache_of(i), args.backend, args.frontend_only)))
            for item in futs:
                if item[0] == "batch":
                    for orig_idx, reason in item[1].result():
                        results[orig_idx] = reason
                else:
                    results[item[1]] = item[2].result()
    finally:
        if cache_root is not None:
            shutil.rmtree(cache_root, ignore_errors=True)

    failed = 0
    for test, reason in zip(tests, results):
        if reason is None:
            if args.verbose:
                print("PASS  %s" % test.name)
        else:
            failed += 1
            print("FAIL  %s: %s" % (test.name, reason))
    if args.verbose:
        for t in skipped:
            print("SKIP  %s (milestone %d)" % (t.name, t.milestone))
        for t in symlink_skips:
            print("SKIP  %s (Windows file-symlink privilege unavailable)" % t.name)
        for t in not_under:
            print("SKIP  %s (not under --sanitize=%s)" % (t.name, args.sanitize))

    summary = "%d passed, %d failed" % (len(tests) - failed, failed)
    if skipped:
        summary += ", %d beyond milestone %d not run" % (len(skipped),
                                                          args.milestone)
    if symlink_skips:
        summary += ", %d skipped (Windows file-symlink privilege unavailable)" % len(symlink_skips)
    if not_under:
        summary += ", %d not run under --sanitize=%s" % (len(not_under),
                                                          args.sanitize)
    if args.frontend_only:
        summary = "Front-end checks: " + summary
    print(summary)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
