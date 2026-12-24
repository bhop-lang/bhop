"""Build options shared by comparison runners."""
import platform
import sys
from contextlib import contextmanager
from pathlib import Path
from tempfile import TemporaryDirectory


def add_style_option(parser):
    parser.add_argument("--style", choices=("baseline", "functional", "enterprise"), default="baseline",
                        help="BunnyHopper implementation (default: baseline)")


def styled_source(family, baseline, style):
    if style == "baseline":
        return baseline
    return Path(__file__).with_name("styles") / family / f"{style}.bhop"


def add_build_options(parser, default="native"):
    add_style_option(parser)
    parser.add_argument("--backend", choices=("c", "native", "both"), default=default,
                        help="BunnyHopper backend(s) to compare with Rust")
    parser.add_argument("--build-only", type=Path, metavar="DIR",
                        help="build executables under DIR/FAMILY without measuring")


@contextmanager
def benchmark_directory(family, output):
    if output is None:
        with TemporaryDirectory(prefix=f"bhop-{family}-compare-") as directory:
            yield Path(directory)
    else:
        work = output.resolve() / family
        work.mkdir(parents=True, exist_ok=True)
        yield work


def selected_backends(parser, selection):
    native_hosts = {("darwin", "arm64"), ("linux", "aarch64"), ("linux", "x86_64"), ("win32", "arm64")}
    if selection != "c" and (sys.platform, platform.machine().lower()) not in native_hosts:
        parser.error("native requires macOS ARM64, Linux AArch64/x86-64 or Windows ARM64")
    return ("c", "native") if selection == "both" else (selection,)


def bhop_commands(compiler, source, work, backends, opt="3"):
    """Preserve the historical 'bhop' C result key and keep native builds uncached."""
    commands = {}
    for backend in backends:
        name = "bhop" if backend == "c" else "bhop-native"
        command = [str(compiler), "build", str(source), f"--opt={opt}", f"--backend={backend}",
                   "-o", str(work / (name + ".exe" if sys.platform == "win32" else name))]
        if backend == "c":
            command.append(f"--cache={work / 'bhop-cache'}")
        commands[name] = command
    return commands
