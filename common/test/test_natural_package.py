"""Independent R-only optional-component/package HOST original: NOT RUN.

ROOT alone executes this after the all-three production source-first and
independent original commit gates. Every command and actual failed prefix is
retained in a new work directory. Nested native builds use at most two jobs.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", required=True)
    parser.add_argument("--consumer", required=True)
    parser.add_argument("--work-root", required=True)
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--cmake", default="cmake")
    parser.add_argument("--generator", choices=("Ninja",), default="Ninja")
    parser.add_argument("--jobs", type=int, choices=(1, 2), default=2)
    args = parser.parse_args()
    source = Path(args.source).resolve()
    consumer = Path(args.consumer).resolve()
    parent = Path(args.work_root).resolve()
    parent.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="natural-package-R-", dir=parent))
    commands = []
    record = {"status": "RUNNING", "profile": "Release/none", "jobs": args.jobs,
              "work": str(work), "commands": commands, "source_inputs": {}}
    for path in (source / "CMakeLists.txt", source / "common/CMakeLists.txt",
                 source / "cmake/OgiConfig.cmake.in", consumer / "CMakeLists.txt",
                 consumer / "main.cpp", Path(__file__).resolve()):
        record["source_inputs"][str(path)] = hashlib.sha256(path.read_bytes()).hexdigest()

    def save():
        (work / "calls.json").write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")

    def run(name, argv, negative=False):
        entry = {"index": len(commands) + 1, "name": name, "argv": [str(x) for x in argv],
                 "expected": "nonzero unsupported natural component" if negative else "zero"}
        commands.append(entry)
        save()
        try:
            result = subprocess.run(entry["argv"], capture_output=True, timeout=600)
            stdout, stderr = result.stdout, result.stderr
            entry["returncode"] = result.returncode
        except subprocess.TimeoutExpired as exc:
            stdout, stderr = exc.stdout or b"", exc.stderr or b""
            entry["returncode"] = None
            entry["timed_out"] = True
        out = work / f"{entry['index']:02d}-{name}.stdout"
        err = work / f"{entry['index']:02d}-{name}.stderr"
        out.write_bytes(stdout)
        err.write_bytes(stderr)
        entry.update(stdout=str(out), stderr=str(err))
        save()
        if negative:
            assert entry["returncode"] not in (None, 0), entry
            assert b"Unsupported Ogi component 'natural'" in stdout + stderr, entry
        else:
            assert entry["returncode"] == 0, entry
        return stdout.decode("utf-8", errors="replace")

    def configure(build, prefix, enabled):
        argv = [args.cmake, "-S", source, "-B", build, "-G", args.generator,
                f"-DCMAKE_CXX_COMPILER={args.compiler}", "-DCMAKE_BUILD_TYPE=Release",
                "-DCMAKE_CXX_SCAN_FOR_MODULES=OFF",
                f"-DCMAKE_INSTALL_PREFIX={prefix}", "-DCMAKE_INSTALL_LIBDIR=lib",
                "-DBUILD_TESTING=OFF", "-DOGI_STRICT_RUNTIME=ON",
                "-DOGI_BUILD_IO=OFF", "-DOGI_SANITIZER=none"]
        # OFF deliberately uses the advertised default, not an explicit OFF.
        if enabled:
            argv += ["-DOGI_BUILD_NATURAL=ON", "-DOGI_NATURAL_SANITIZER=none"]
        run("on-configure" if enabled else "default-off-configure", argv)
        cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
        expected = "ON" if enabled else "OFF"
        assert f"OGI_BUILD_NATURAL:BOOL={expected}\n" in cache, expected

    def consume(name, prefix, mode, negative=False):
        build = work / name
        run(name, [args.cmake, "-S", consumer, "-B", build, "-G", args.generator,
                   f"-DCMAKE_CXX_COMPILER={args.compiler}", "-DCMAKE_BUILD_TYPE=Release",
                   "-DCMAKE_CXX_SCAN_FOR_MODULES=OFF",
                   f"-DTEST_OGI_PREFIX={prefix}", f"-DTEST_NATURAL_MODE={mode}"], negative)
        return build

    try:
        off, off_install = work / "off-build", work / "off-install"
        configure(off, off_install, False)
        run("off-install", [args.cmake, "--build", off, "--config", "Release",
                            "--target", "install", "--parallel", args.jobs])
        consume("off-core-consumer", off_install, "core")
        consume("off-required-natural", off_install, "natural", True)
        on, on_install = work / "on-build", work / "on-install"
        configure(on, on_install, True)
        run("on-install", [args.cmake, "--build", on, "--config", "Release",
                           "--target", "install", "--parallel", args.jobs])
        installed = consume("on-natural-consumer", on_install, "natural")
        run("consumer-build", [args.cmake, "--build", installed, "--config", "Release",
                               "--parallel", args.jobs])
        stdout = run("consumer-run", [installed / "natural_consumer"])
        assert stdout == "installed natural component literal PASS\n", stdout
        assert len(commands) == 9, len(commands)
        record["status"] = "PASS"
        record["completed_host_commands"] = 9
        save()
        print(f"natural package R-only HOST: 9 commands; evidence {work}")
    except BaseException as exc:
        record["status"] = "FAILED"
        record["exception"] = type(exc).__name__ + ": " + str(exc)
        save()
        print(f"natural package HOST failed after actual prefix; evidence {work}")
        raise


if __name__ == "__main__":
    main()
