#!/usr/bin/env python3
"""Build libdsh-chroot.so (root chroot launcher) for the Android APK.

Compiles runtime/chroot/dsh_chroot.c with Android NDK clang into 16 KiB
page-aligned PIE executables for arm64-v8a and x86_64.
Output: runtime/out-chroot/jniLibs/<abi>/libdsh-chroot.so (+ manifest.json),
picked up by app/android/app/build.gradle.kts. Without it the app still builds
and the root-chroot launch option reports itself unavailable.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
RUNTIME = HERE.parent
sys.path.insert(0, str(RUNTIME / "lib"))
from rtbuild import Elf  # noqa: E402

NDK_VERSION = "28.2.13676358"
ANDROID_API = 26
ABIS = {
    "arm64-v8a": ("aarch64", 183),
    "x86_64": ("x86_64", 62),
}
COMPILE_FLAGS = [
    "-O2",
    "-fPIE",
    "-fvisibility=hidden",
    "-fno-asynchronous-unwind-tables",
    "-Wall",
    "-Wextra",
    "-Werror",
]
LINK_FLAGS = [
    "-pie",
    "-fuse-ld=lld",
    "-Wl,--build-id=none",
    "-Wl,--as-needed",
    "-Wl,-z,noexecstack",
    "-Wl,-z,relro",
    "-Wl,-z,now",
    "-Wl,-z,max-page-size=16384",
    "-Wl,-soname,libdsh-chroot.so",
]
HOSTS = {"linux": "linux-x86_64", "darwin": "darwin-x86_64", "win32": "windows-x86_64"}


def toolchain(ndk):
    host = HOSTS.get(sys.platform)
    if host is None or platform.machine().lower() not in ("x86_64", "amd64", "arm64"):
        raise ValueError(f"unsupported build host {sys.platform}/{platform.machine()}")
    ndk = Path(ndk).resolve()
    binary = ndk / "toolchains/llvm/prebuilt" / host / "bin"
    suffix = ".exe" if sys.platform == "win32" else ""
    tools = {name: binary / (name + suffix) for name in ("clang", "llvm-strip")}
    for path in tools.values():
        if not path.is_file():
            raise ValueError("missing NDK tool: " + str(path))
    return tools


def default_ndk():
    if os.environ.get("ANDROID_NDK_HOME"):
        return os.environ["ANDROID_NDK_HOME"]
    sdk = os.environ.get("ANDROID_HOME") or os.environ.get("ANDROID_SDK_ROOT")
    if not sdk:
        return None
    return str(Path(sdk) / "ndk" / NDK_VERSION)


def audit_artifact(path, abi):
    data = path.read_bytes()
    elf = Elf(data)
    _, machine = ABIS[abi]
    if elf.bits != 64 or elf.type != 3 or elf.machine != machine:
        raise ValueError(abi + ": expected a 64-bit ET_DYN for this ABI")
    loads = [segment for segment in elf.phdrs if segment["type"] == 1]
    if not loads or any(segment["align"] < 16384 or
                        segment["align"] % 16384 or
                        (segment["vaddr"] - segment["offset"]) % 16384
                        for segment in loads):
        raise ValueError(abi + ": PT_LOAD is not 16 KiB aligned")
    return {"abi": abi, "path": f"jniLibs/{abi}/libdsh-chroot.so",
            "sha256": hashlib.sha256(data).hexdigest(), "bytes": len(data)}


def build(runtime, ndk, output=None):
    tools = toolchain(ndk)
    output = output or runtime / "out-chroot"
    work = runtime / ".work"
    work.mkdir(parents=True, exist_ok=True)
    source = runtime / "chroot" / "dsh_chroot.c"
    if not source.is_file():
        raise ValueError("runtime/chroot/dsh_chroot.c is missing")
    with tempfile.TemporaryDirectory(prefix="chroot-", dir=work) as scratch:
        scratch = Path(scratch)
        staged = scratch / "out"
        artifacts = []
        for abi, (arch, _syscall) in ABIS.items():
            obj = scratch / f"{abi}.o"
            artifact = staged / "jniLibs" / abi / "libdsh-chroot.so"
            artifact.parent.mkdir(parents=True)
            subprocess.run([str(tools["clang"]), f"--target={arch}-linux-android{ANDROID_API}",
                            *COMPILE_FLAGS, "-c", str(source), "-o", str(obj)], check=True)
            subprocess.run([str(tools["clang"]), f"--target={arch}-linux-android{ANDROID_API}",
                            *LINK_FLAGS, str(obj), "-o", str(artifact)], check=True)
            subprocess.run([str(tools["llvm-strip"]), str(artifact)], check=True)
            artifacts.append(audit_artifact(artifact, abi))
        manifest = {"schema": 1, "ndkVersion": NDK_VERSION, "artifacts": artifacts}
        (staged / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
        previous = output.with_name(output.name + ".previous")
        shutil.rmtree(previous, ignore_errors=True)
        if output.exists():
            os.replace(output, previous)
        try:
            os.replace(staged, output)
        except BaseException:
            if previous.exists() and not output.exists():
                os.replace(previous, output)
            raise
        shutil.rmtree(previous, ignore_errors=True)
    return output


def main():
    parser = argparse.ArgumentParser(description="Build libdsh-chroot.so (root chroot launcher)")
    parser.add_argument("--ndk", default=default_ndk(),
                        help=f"NDK {NDK_VERSION} (default: ANDROID_NDK_HOME, else the Android SDK's ndk/)")
    args = parser.parse_args()
    if not args.ndk:
        parser.error("no NDK: pass --ndk, or set ANDROID_NDK_HOME or ANDROID_HOME")
    try:
        output = build(RUNTIME, args.ndk)
    except (OSError, ValueError, struct.error, subprocess.CalledProcessError) as error:
        print("chroot build failed: " + str(error), file=sys.stderr)
        return 1
    print("chroot: " + str(output))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
