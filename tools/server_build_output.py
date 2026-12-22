"""Show Windows server build progress on the console."""

from collections import deque
import ctypes
import os
from pathlib import Path
import re
import subprocess
import sys
import time


def suggested_jobs(processors):
    class MemoryStatus(ctypes.Structure):
        _fields_ = [
            ("length", ctypes.c_uint32), ("load", ctypes.c_uint32),
            ("physical", ctypes.c_uint64), ("available", ctypes.c_uint64),
            ("other_counters", ctypes.c_uint64 * 5)
        ]

    memory = MemoryStatus()
    memory.length = ctypes.sizeof(memory)
    if not ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(memory)):
        return processors, "available memory unknown"

    # Reserve 1 GiB and allow 1.5 GiB per compiler process.
    available_mib = memory.available // (1024 * 1024)
    memory_jobs = max(1, (available_mib - 1024) // 1536)
    return min(processors, memory_jobs), f"{available_mib} MiB available"


def valid_job_count(value, maximum):
    return len(value) <= len(str(maximum)) and value.isascii() and value.isdecimal() and 1 <= int(value) <= maximum


def build_jobs(prompt=False):
    processors = getattr(os, "process_cpu_count", os.cpu_count)() or 1
    if prompt:
        print(f"Maximum parallel jobs: {processors} (logical CPUs)", file=sys.stderr)

    override = os.environ.get("BUILD_JOBS") or os.environ.get("CMAKE_BUILD_PARALLEL_LEVEL")
    if override:
        if not valid_job_count(override, processors):
            sys.exit(f"ERROR: BUILD_JOBS or CMAKE_BUILD_PARALLEL_LEVEL must be between 1 and {processors}.")
        return int(override), "manual override"

    suggested, memory = suggested_jobs(processors)
    if not prompt:
        return suggested, f"{processors} logical CPUs, {memory}"

    # The batch script reads the result from stdout.
    print(f"Suggested jobs: {suggested} ({memory})", file=sys.stderr)
    while True:
        print(f"Parallel jobs (1 to {processors}) [{suggested}]: ", file=sys.stderr, end="", flush=True)
        choice = sys.stdin.readline().strip()
        if not choice:
            return suggested, memory
        if valid_job_count(choice, processors):
            return int(choice), "user selection"
        print(f"Enter a whole number from 1 to {processors}.", file=sys.stderr)


def enable_color():
    if not sys.stdout.isatty() or "NO_COLOR" in os.environ or os.environ.get("TERM") == "dumb":
        return None

    import msvcrt
    handle = ctypes.c_void_p(msvcrt.get_osfhandle(sys.stdout.fileno()))
    mode = ctypes.c_uint32()
    kernel = ctypes.windll.kernel32
    if kernel.GetConsoleMode(handle, ctypes.byref(mode)) and kernel.SetConsoleMode(handle, mode.value | 4):
        return handle, mode.value
    return None


WARNING = re.compile(r"\bwarning(?:\s+at\b|:|\s+\[|\s*\(dev\))", re.I)
ERROR = re.compile(r"\berror(?:\s+at\b|:)|^FAILED:|^ninja: (?:error|build stopped)|^make.*\*\*\*", re.I)
PROGRESS = re.compile(r"^\[\d+/\d+\] |^(?:gcc|g\+\+|ar|ranlib) ")


def show_build(folder, color):
    verbose = os.environ["BUILD_OUTPUT"] == "verbose"
    start = time.monotonic()
    stage_start = start
    stage = ""
    warnings = 0
    hidden = deque(maxlen=6)
    unchanged = False
    diagnostic = False
    libraries = False

    def display(text, tint=""):
        if color and tint:
            text = f"\033[{tint}m{text}\033[0m"
        print(text, flush=True)

    def report(text, tint):
        display(text, tint)

    def finish_stage():
        result = "Up to date" if unchanged else "Finished"
        report(f"    {result} in {time.monotonic() - stage_start:.1f}s", "92")

    command = [os.environ["COMSPEC"], "/d", "/c", "build-windows.bat", "--build-steps"]
    with subprocess.Popen(command, cwd=folder, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          stdin=subprocess.DEVNULL, text=True, errors="replace") as process:
        for raw in process.stdout:
            line = raw.rstrip("\n")
            if line == "-- Server libraries":
                libraries = True
                report(line[3:], "96")
                continue
            if libraries and line.startswith("    | "):
                report(line, "")
                continue
            libraries = False
            if line.startswith("==> "):
                if stage:
                    finish_stage()
                hidden.clear()
                unchanged = False
                diagnostic = False
                stage_start = time.monotonic()
                stage = line[4:]
                report(stage, "96")
                continue

            if line.startswith(("ninja: no work to do.", "make: Nothing to be done for ")):
                unchanged = True
                if not verbose:
                    continue
            if diagnostic and not line.startswith((" ", "\t")):
                diagnostic = False
            if ERROR.search(line):
                diagnostic = True
                display(line, "91")
            elif WARNING.search(line):
                diagnostic = True
                warnings += 1
                display(line, "93")
            elif line.startswith("    Output ") or line.startswith("    Browser "):
                display(line, "92")
            elif verbose:
                display(line, "36" if PROGRESS.match(line) else "")
            elif diagnostic or line.startswith(("ninja:", "make:", "CMake ")) or re.search(r": (?:note|remark):", line):
                display(line)
            elif line.strip():
                hidden.append(line)
        status = process.wait()

    elapsed = time.monotonic() - start
    if status:
        for line in hidden:
            display(line)
        report(f"Build failed during {stage or 'setup'} after {elapsed:.1f}s.", "91")
    else:
        finish_stage()
        report(f"Build succeeded in {elapsed:.1f}s.", "92")
    report(f"Warnings: {warnings}", "93" if warnings else "36")
    return status


def main():
    if sys.argv[1:] in (["--jobs"], ["--choose-jobs"]):
        print(*build_jobs(prompt=sys.argv[1] == "--choose-jobs"))
        return 0

    folder = Path(os.environ["ROOT_DIRECTORY"])
    color = enable_color()
    try:
        return show_build(folder, color)
    except OSError as error:
        print(f"ERROR: Cannot run the server build. {error}", file=sys.stderr)
        return 1
    finally:
        if color:
            ctypes.windll.kernel32.SetConsoleMode(*color)


if __name__ == "__main__":
    sys.exit(main())
