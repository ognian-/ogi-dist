"""Independent Root-only package original; staged, never executed by authors.

Every future command and its actual failed prefix is retained. No command uses
more than two native jobs; Root reserves the shared native budget before entry.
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
    parser.add_argument("--jobs", type=int, choices=(1, 2), default=2)
    args = parser.parse_args()
    source, consumer = Path(args.source).resolve(), Path(args.consumer).resolve()
    parent = Path(args.work_root).resolve()
    parent.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="byte-owner-package-", dir=parent))
    record = {"status": "RUNNING", "jobs": args.jobs, "work": str(work),
              "commands": [], "inputs": {}}
    for path in (source / "CMakeLists.txt", source / "common/CMakeLists.txt",
                 source / "cmake/OgiConfig.cmake.in", consumer / "CMakeLists.txt",
                 consumer / "main.cpp", Path(__file__).resolve()):
        record["inputs"][str(path)] = hashlib.sha256(path.read_bytes()).hexdigest()

    def save():
        (work / "calls.json").write_text(json.dumps(record, indent=2) + "\n")

    def run(name, argv, negative=None):
        call = {"index": len(record["commands"]) + 1, "name": name,
                "argv": [str(x) for x in argv], "expected": negative or "zero"}
        record["commands"].append(call)
        save()
        try:
            result = subprocess.run(call["argv"], capture_output=True, timeout=600)
            stdout, stderr = result.stdout, result.stderr
            call["returncode"] = result.returncode
        except subprocess.TimeoutExpired as exc:
            stdout, stderr = exc.stdout or b"", exc.stderr or b""
            call.update(returncode=None, timed_out=True)
        out, err = work / f"{call['index']:02d}-{name}.stdout", work / f"{call['index']:02d}-{name}.stderr"
        out.write_bytes(stdout)
        err.write_bytes(stderr)
        call.update(stdout=str(out), stderr=str(err))
        save()
        combined = stdout + stderr
        if negative:
            assert call["returncode"] not in (0, None), call
            if negative == "profile mismatch":
                assert b"C327-PROFILE-CONTRACT-ENTRY" in combined, call
                assert b"C327-PROFILE-SUBDIRECTORY-ACCEPTED" not in combined, call
                assert b"C327-PROFILE-CONTRACT-SUCCESS" not in combined, call
            else:
                assert ("Unsupported Ogi component '" + negative + "'").encode() in combined, call
        else:
            assert call["returncode"] == 0, call
        return stdout.decode(errors="replace")

    def common(build_source, build):
        return [args.cmake, "-S", build_source, "-B", build, "-G", "Ninja",
                f"-DCMAKE_CXX_COMPILER={args.compiler}", "-DCMAKE_BUILD_TYPE=Release",
                "-DCMAKE_CXX_SCAN_FOR_MODULES=OFF"]

    def library(name, memory, natural):
        build, prefix = work / (name + "-build"), work / (name + "-install")
        run(name + "-configure", common(source, build) + [
            f"-DCMAKE_INSTALL_PREFIX={prefix}", "-DCMAKE_INSTALL_LIBDIR=lib",
            "-DBUILD_TESTING=OFF", "-DOGI_BUILD_IO=OFF", "-DOGI_STRICT_RUNTIME=ON",
            f"-DOGI_BUILD_MEMORY={memory}", f"-DOGI_BUILD_NATURAL={natural}",
            "-DOGI_SANITIZER=none", "-DOGI_NATURAL_SANITIZER=none"])
        cache = (build / "CMakeCache.txt").read_text()
        assert f"OGI_BUILD_MEMORY:BOOL={memory}\n" in cache, cache
        assert f"OGI_BUILD_NATURAL:BOOL={natural}\n" in cache, cache
        run(name + "-install", [args.cmake, "--build", build, "--target", "install",
                                "--config", "Release", "--parallel", args.jobs])
        return prefix

    def installed(name, prefix, mode, negative=None, natural=False):
        build = work / name
        run(name + "-configure", common(consumer, build) + [
            f"-DTEST_OGI_PREFIX={prefix}", f"-DTEST_MODE={mode}",
            f"-DTEST_EXPECT_NATURAL={'ON' if natural else 'OFF'}"], negative)
        if not negative:
            run(name + "-build", [args.cmake, "--build", build, "--config", "Release",
                                 "--parallel", args.jobs])
            assert run(name + "-run", [build / "byte_owner_consumer"]) == "C327 installed byte-owner consumer PASS\n"

    def profile(name, memory, natural_profile, memory_profile, expected, negative=False):
        build = work / name
        argv = common(consumer, build) + [
            "-DTEST_PROFILE_PROBE=ON", f"-DTEST_OGI_SOURCE={source}",
            f"-DTEST_EXPECT_PROFILE={expected}", f"-DTEST_EXPECT_MEMORY_CACHE={memory}",
            f"-DOGI_BUILD_MEMORY={memory}", "-DOGI_BUILD_NATURAL=ON",
            "-DOGI_BUILD_IO=OFF", "-DBUILD_TESTING=OFF", "-DOGI_STRICT_RUNTIME=ON",
            "-DOGI_SANITIZER=none", f"-DOGI_NATURAL_SANITIZER={natural_profile}"]
        if memory_profile is not None:
            argv += [f"-DOGI_MEMORY_SANITIZER={memory_profile}"]
        run(name, argv, "profile mismatch" if negative else None)
        if not negative:
            assert (build / "profile-contract.txt").read_text() == (
                f"memory={expected}\nnatural={expected}\nuser-memory={memory}\n")
            cache = (build / "CMakeCache.txt").read_text()
            assert f"OGI_BUILD_MEMORY:BOOL={memory}\n" in cache

    try:
        off = library("both-off", "OFF", "OFF")
        installed("both-off-core", off, "core")
        installed("both-off-memory-denied", off, "missing-memory", "memory")
        installed("both-off-natural-denied", off, "missing-natural", "natural")
        memory = library("memory-only", "ON", "OFF")
        installed("memory-only-consumer", memory, "memory")
        installed("memory-only-natural-denied", memory, "missing-natural", "natural")
        natural = library("natural-only", "OFF", "ON")
        installed("natural-only-consumer", natural, "natural", natural=True)
        installed("natural-only-memory-component", natural, "memory", natural=True)
        profile("implicit-address-alias", "OFF", "ASAN", None, "address")
        profile("implicit-undefined-alias", "OFF", "UBSAN", None, "undefined")
        profile("explicit-normalized-match", "ON", "Address", "asan", "address")
        profile("explicit-none-match", "ON", "NONE", "none", "none")
        profile("implicit-explicit-conflict", "OFF", "address", "none", "address", True)
        profile("both-selected-conflict", "ON", "undefined", "address", "undefined", True)
        record["status"] = "PASS"
        record["completed_commands"] = len(record["commands"])
        save()
        print(f"C327 byte owner package PASS commands={len(record['commands'])}; evidence {work}")
    except BaseException as exc:
        record.update(status="FAILED", exception=type(exc).__name__ + ": " + str(exc))
        save()
        print(f"C327 byte owner package FAILED after actual prefix; evidence {work}")
        raise


if __name__ == "__main__":
    main()
