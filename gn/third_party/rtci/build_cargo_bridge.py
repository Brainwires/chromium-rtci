#!/usr/bin/env python3
"""GN action helper: builds `librtci_chromium_bridge.a` via Cargo."""

import argparse
import os
import shutil
import subprocess
import sys


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--manifest-path", required=True)
    parser.add_argument("--out-file", required=True)
    parser.add_argument("--target-dir", required=True)
    parser.add_argument("--profile", default="release")
    args = parser.parse_args()

    cmd = [
        "cargo",
        "build",
        "--manifest-path",
        args.manifest_path,
        "--target-dir",
        args.target_dir,
        "--lib",
    ]
    if args.profile == "release":
        cmd.append("--release")

    env = os.environ.copy()
    env.setdefault("CARGO_BUILD_JOBS", "1")
    subprocess.check_call(cmd, env=env)

    lib_name = os.path.basename(args.out_file)
    built = os.path.join(args.target_dir, args.profile, lib_name)
    if not os.path.exists(built):
        sys.stderr.write(f"Expected staticlib not found: {built}\n")
        return 1
    os.makedirs(os.path.dirname(args.out_file), exist_ok=True)
    shutil.copy2(built, args.out_file)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
