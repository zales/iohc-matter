#!/usr/bin/env python3
"""
Generate a complete public HTTP/HTTPS OTA release bundle (firmware.bin + manifest.json)
from PlatformIO's compiled firmware.bin, ready to upload to GitHub Releases or any web server.

Usage:
  python3 scripts/make_ota_release.py \
      --input .pio/build/heltec_paper/firmware.bin \
      --version 201 \
      --version-string iohc-matter-2.0.1 \
      --base-url https://github.com/OWNER/REPO/releases/download/v2.0.1 \
      --out-dir dist/release
"""

import argparse
import hashlib
import json
import os
import shutil
import sys


def main() -> int:
    ap = argparse.ArgumentParser(description="Build public HTTP/HTTPS OTA release (firmware.bin + manifest.json)")
    ap.add_argument("--input", default=".pio/build/heltec_paper/firmware.bin", help="Compiled firmware.bin")
    ap.add_argument("--version", type=int, required=True, help="Integer firmware version (must exceed running FW_VERSION_NUM)")
    ap.add_argument("--version-string", required=True, help="Human-readable version string (e.g. iohc-matter-2.0.1)")
    ap.add_argument("--base-url", required=True, help="Public base URL where firmware.bin will be hosted")
    ap.add_argument("--filename", default="firmware.bin", help="Hosted firmware filename (default: firmware.bin)")
    ap.add_argument("--notes", default="", help="Optional release notes")
    ap.add_argument("--out-dir", default="dist/release", help="Output directory")
    args = ap.parse_args()

    if not os.path.isfile(args.input):
        print(f"ERROR: input not found: {args.input}", file=sys.stderr)
        return 1

    with open(args.input, "rb") as f:
        payload = f.read()

    if len(payload) < 65536 or payload[0] != 0xE9:
        print(f"ERROR: {args.input} is not a valid ESP32 firmware image", file=sys.stderr)
        return 1

    sha256_hex = hashlib.sha256(payload).hexdigest()
    os.makedirs(args.out_dir, exist_ok=True)

    out_bin = os.path.join(args.out_dir, args.filename)
    shutil.copyfile(args.input, out_bin)

    fw_url = f"{args.base_url.rstrip('/')}/{args.filename}"
    manifest = {
        "version": args.version,
        "version_str": args.version_string,
        "url": fw_url,
        "sha256": sha256_hex,
        "size": len(payload),
    }
    if args.notes:
        manifest["notes"] = args.notes

    out_manifest = os.path.join(args.out_dir, "manifest.json")
    with open(out_manifest, "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")

    print(f"Release ready in {args.out_dir}/:")
    print(f"  {args.filename}: {len(payload)} bytes (SHA-256: {sha256_hex})")
    print(f"  manifest.json -> {fw_url}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
