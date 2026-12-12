#!/usr/bin/env python3
"""Build and install a relocatable protobuf prefix for CI caching.

The source tree must already be checked out (the workflow uses actions/checkout
with the v35.1 tag). Abseil is taken from AbseilPin via
protobuf_ABSL_PROVIDER=package; never from protobuf's bundled module.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path


def run(cmd: list[str]) -> None:
    print("+", " ".join(cmd), flush=True)
    subprocess.check_call(cmd, env=os.environ.copy())


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", required=True, type=Path, help="protobuf checkout")
    parser.add_argument("--prefix", required=True, type=Path, help="install prefix")
    parser.add_argument("--abseil-prefix", required=True, type=Path, help="AbseilPin prefix")
    parser.add_argument("--build-dir", type=Path, default=None)
    parser.add_argument("--config", default="Release")
    parser.add_argument(
        "--shared",
        action="store_true",
        help="build libprotobuf as a shared library (matches MPS_BUILD_SHARED)",
    )
    args = parser.parse_args()

    source = args.source.resolve()
    prefix = args.prefix.resolve()
    abseil = args.abseil_prefix.resolve()
    build = (args.build_dir or (prefix.parent / "protobuf-build")).resolve()

    if not (source / "CMakeLists.txt").is_file():
        raise SystemExit(f"error: not a protobuf checkout: {source}")
    if not (abseil / "lib/cmake/absl/abslConfig.cmake").is_file():
        raise SystemExit(f"error: AbseilPin prefix not found: {abseil}")

    configure = [
        "cmake",
        "-S",
        str(source),
        "-B",
        str(build),
        "-G",
        "Ninja",
        f"-DCMAKE_BUILD_TYPE={args.config}",
        f"-DCMAKE_INSTALL_PREFIX={prefix}",
        f"-DCMAKE_PREFIX_PATH={abseil}",
        "-Dprotobuf_BUILD_TESTS=OFF",
        "-Dprotobuf_BUILD_EXAMPLES=OFF",
        "-Dprotobuf_BUILD_CONFORMANCE=OFF",
        "-Dprotobuf_BUILD_PROTOC_BINARIES=ON",
        "-Dprotobuf_BUILD_LIBPROTOC=ON",
        "-Dprotobuf_MSVC_STATIC_RUNTIME=OFF",
        "-Dprotobuf_WITH_ZLIB=OFF",
        "-Dprotobuf_ABSL_PROVIDER=package",
        "-Dprotobuf_FORCE_FETCH_DEPENDENCIES=OFF",
        "-DABSL_PROPAGATE_CXX_STD=ON",
        "-DABSL_MSVC_STATIC_RUNTIME=OFF",
        "-DABSL_BUILD_TESTING=OFF",
        "-Dutf8_range_ENABLE_TESTS=OFF",
    ]
    configure.append(f"-Dprotobuf_BUILD_SHARED_LIBS={'ON' if args.shared else 'OFF'}")
    run(configure)
    run(["cmake", "--build", str(build), "--config", args.config, "--parallel"])
    run(["cmake", "--install", str(build), "--config", args.config])

    # protoc and libprotobuf need the AbseilPin runtime beside them; protobuf's
    # install does not copy an external Abseil package's DLLs.
    if os.name == "nt":
        abseil_bin = abseil / "bin"
        prefix_bin = prefix / "bin"
        prefix_bin.mkdir(parents=True, exist_ok=True)
        for dll in abseil_bin.glob("*.dll"):
            shutil.copy2(dll, prefix_bin / dll.name)

    print(f"OK: protobuf prefix installed at {prefix}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
