#!/usr/bin/env python3
"""
Generate a complete public HTTP/HTTPS OTA + ESP Web Tools release bundle from PlatformIO outputs:
  - firmware.bin           (OTA app binary)
  - manifest.json          (HTTP/HTTPS OTA manifest with SHA-256)
  - firmware.factory.bin   (full merged flash image @ 0x0 for ESP Web Tools, if available)
  - esp-web-manifest.json  (ESP Web Tools USB flasher manifest, if factory bin available)

Usage:
  python3 scripts/make_ota_release.py \
      --input .pio/build/heltec_paper/firmware.bin \
      --factory .pio/build/heltec_paper/firmware.factory.bin \
      --version 200 \
      --version-string iohc-matter-2.0.0 \
      --base-url https://zales.github.io/iohc-matter \
      --out-dir dist/release
"""

import argparse
import hashlib
import json
import os
import shutil
import sys


def main() -> int:
    ap = argparse.ArgumentParser(description="Build HTTP/HTTPS OTA + ESP Web Tools release bundle")
    ap.add_argument("--input", default=".pio/build/heltec_paper/firmware.bin", help="Compiled OTA firmware.bin")
    ap.add_argument("--factory", default=".pio/build/heltec_paper/firmware.factory.bin", help="Merged factory bin @ 0x0")
    ap.add_argument("--version", type=int, required=True, help="Integer firmware version (must exceed running FW_VERSION_NUM)")
    ap.add_argument("--version-string", required=True, help="Human-readable version string (e.g. iohc-matter-2.0.0)")
    ap.add_argument("--base-url", required=True, help="Public base URL where firmware.bin will be hosted")
    ap.add_argument("--filename", default="firmware.bin", help="Hosted OTA firmware filename (default: firmware.bin)")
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

    if args.factory and os.path.isfile(args.factory):
        out_factory = os.path.join(args.out_dir, "firmware.factory.bin")
        shutil.copyfile(args.factory, out_factory)
        ewt_manifest = {
            "name": "iohc-matter (Somfy 2W Matter Bridge)",
            "version": args.version_string,
            "home_assistant_domain": "matter",
            "new_install_prompt_erase": True,
            "builds": [
                {
                    "chipFamily": "ESP32-S3",
                    "parts": [
                        {"path": "firmware.factory.bin", "offset": 0}
                    ],
                }
            ],
        }
        out_ewt = os.path.join(args.out_dir, "esp-web-manifest.json")
        with open(out_ewt, "w", encoding="utf-8") as f:
            json.dump(ewt_manifest, f, indent=2)
            f.write("\n")
        print(f"  firmware.factory.bin + esp-web-manifest.json (ESP Web Tools @ 0x0)")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
