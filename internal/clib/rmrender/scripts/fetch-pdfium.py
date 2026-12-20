#!/usr/bin/env python3
# Copyright 2026 ALTESSA SOLUTIONS INC.
# Use of this source code is governed by an MIT-style license that can be
# found in the LICENSE file.
"""Fetch the pinned, checksum-verified PDFium test SDK. Never run by CMake."""
import argparse
import hashlib
import io
import platform
import subprocess
from pathlib import Path
import tarfile
import urllib.request

REVISION = "8206"
HASHES = {
    "win-x64": "6b24b1d1247e2471ef90042546ec8500bffc3d6948b03c367bc148e87dd45489",
    "win-arm64": "3cc5480ae11832940b54d974b7f1030fb42503361ae8d9ffd235673d3c6cf93d",
    "mac-arm64": "ff8b91a67548f723170700a4b6ca68d4facf40c12996b503f33b7a8b440fbc45",
    "mac-x64": "db2e919b147fb3135ee7a8c4ee6266facf0639c29c15f4b057b13d57a0101122",
    "linux-x64": "d9a0530e58ba813240eb699ad47c1c699e4dd6f967941b4a76ca1e9e61f38d89",
    "linux-arm64": "f45c3e58b3d1a478533ac19fd8a508e19c6bb847a98de6b320c0e51b14628971",
}
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--platform", choices=HASHES, required=True)
parser.add_argument("--output", type=Path, required=True)
args = parser.parse_args()
if args.output.exists() and any(args.output.iterdir()):
    parser.error("output directory must be empty")
url = ("https://github.com/bblanchon/pdfium-binaries/releases/download/"
       f"chromium/{REVISION}/pdfium-{args.platform}.tgz")
with urllib.request.urlopen(url, timeout=120) as response:
    data = response.read(128 * 1024 * 1024 + 1)
if hashlib.sha256(data).hexdigest() != HASHES[args.platform]:
    raise SystemExit("PDFium checksum mismatch")
args.output.mkdir(parents=True, exist_ok=True)
with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as archive:
    archive.extractall(args.output, filter="data")
if args.platform.startswith("mac-") and platform.system() == "Darwin":
    library = args.output / "lib" / "libpdfium.dylib"
    # The upstream archive uses ./libpdfium.dylib. Use a relocatable install
    # name and restore an ad-hoc signature after editing the Mach-O header.
    subprocess.run(["install_name_tool", "-id", "@rpath/libpdfium.dylib", str(library)], check=True)
    subprocess.run(["codesign", "--force", "--sign", "-", str(library)], check=True)
print(f"PDFium chromium/{REVISION}: {args.output}")
