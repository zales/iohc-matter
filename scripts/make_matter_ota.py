#!/usr/bin/env python3
"""
Pack an ESP32 PlatformIO firmware.bin into a standard Matter 1.4 OTA image (.ota)
and generate a matching Home Assistant Matter Server OTA Provider JSON descriptor.

Usage:
  python3 scripts/make_matter_ota.py \
      --input .pio/build/heltec_paper/firmware.bin \
      --version 201 \
      --version-string iohc-matter-2.0.1 \
      --out-dir dist/ota
"""

import argparse
import base64
import hashlib
import json
import os
import struct
import sys

OTA_MAGIC = 0x1BEEF11E
DIGEST_TYPE_SHA256 = 1

DEFAULT_VID = 0xFFF1  # 65521 (Arduino-ESP32 Matter default Vendor ID)
DEFAULT_PID = 0x8000  # 32768 (Arduino-ESP32 Matter default Product ID)


def tlv_uint8(tag: int, val: int) -> bytes:
    return struct.pack("<BBB", 0x24, tag, val & 0xFF)


def tlv_uint16(tag: int, val: int) -> bytes:
    return struct.pack("<BBH", 0x25, tag, val & 0xFFFF)


def tlv_uint32(tag: int, val: int) -> bytes:
    return struct.pack("<BBI", 0x26, tag, val & 0xFFFFFFFF)


def tlv_uint64(tag: int, val: int) -> bytes:
    return struct.pack("<BBQ", 0x27, tag, val & 0xFFFFFFFFFFFFFFFF)


def tlv_utf8(tag: int, text: str) -> bytes:
    raw = text.encode("utf-8")
    if len(raw) > 255:
        raise ValueError(f"TLV UTF-8 string too long ({len(raw)} bytes)")
    return struct.pack("<BBB", 0x2C, tag, len(raw)) + raw


def tlv_bytes(tag: int, data: bytes) -> bytes:
    if len(data) > 255:
        raise ValueError(f"TLV octet string too long ({len(data)} bytes)")
    return struct.pack("<BBB", 0x30, tag, len(data)) + data


def build_matter_ota(
    payload: bytes,
    vid: int,
    pid: int,
    version: int,
    version_str: str,
    min_ver: int,
    max_ver: int,
    release_notes_url: str = "",
) -> bytes:
    payload_sha256 = hashlib.sha256(payload).digest()

    tlv_parts = [
        b"\x15",  # Anonymous Structure
        tlv_uint16(0, vid),
        tlv_uint16(1, pid),
        tlv_uint32(2, version),
        tlv_utf8(3, version_str),
        tlv_uint64(4, len(payload)),
        tlv_uint32(5, min_ver),
        tlv_uint32(6, max_ver),
    ]
    if release_notes_url:
        tlv_parts.append(tlv_utf8(7, release_notes_url))
    tlv_parts.append(tlv_uint8(8, DIGEST_TYPE_SHA256))
    tlv_parts.append(tlv_bytes(9, payload_sha256))
    tlv_parts.append(b"\x18")  # End of Structure

    header_tlv = b"".join(tlv_parts)
    total_size = 16 + len(header_tlv) + len(payload)
    fixed_hdr = struct.pack("<IQI", OTA_MAGIC, total_size, len(header_tlv))
    return fixed_hdr + header_tlv + payload


def main() -> int:
    ap = argparse.ArgumentParser(description="Build Matter .ota firmware image + HA OTA Provider JSON")
    ap.add_argument("--input", default=".pio/build/heltec_paper/firmware.bin", help="Input ESP32 firmware.bin")
    ap.add_argument("--vid", type=lambda x: int(x, 0), default=DEFAULT_VID, help="Matter Vendor ID (default 0xFFF1)")
    ap.add_argument("--pid", type=lambda x: int(x, 0), default=DEFAULT_PID, help="Matter Product ID (default 0x8000)")
    ap.add_argument("--version", type=int, required=True, help="Integer SoftwareVersion (must exceed running version)")
    ap.add_argument("--version-string", required=True, help="Human-readable SoftwareVersionString (e.g. iohc-matter-2.0.1)")
    ap.add_argument("--min-version", type=int, default=0, help="MinApplicableSoftwareVersion (default 0)")
    ap.add_argument("--max-version", type=int, default=None, help="MaxApplicableSoftwareVersion (default version - 1)")
    ap.add_argument("--release-notes", default="", help="Optional ReleaseNotesURL")
    ap.add_argument("--out-dir", default="dist/ota", help="Output directory")
    ap.add_argument("--ha-dir-prefix", default="file:///updates", help="otaUrl directory prefix inside HA Matter Server container")
    args = ap.parse_args()

    if not os.path.isfile(args.input):
        print(f"ERROR: input file not found: {args.input}", file=sys.stderr)
        return 1

    max_ver = args.max_version if args.max_version is not None else max(0, args.version - 1)
    with open(args.input, "rb") as f:
        payload = f.read()

    if len(payload) < 32 or payload[0] != 0xE9:
        print(f"ERROR: {args.input} does not look like a valid ESP32 firmware image (missing 0xE9 magic)", file=sys.stderr)
        return 1

    ota_blob = build_matter_ota(
        payload=payload,
        vid=args.vid,
        pid=args.pid,
        version=args.version,
        version_str=args.version_string,
        min_ver=args.min_version,
        max_ver=max_ver,
        release_notes_url=args.release_notes,
    )

    os.makedirs(args.out_dir, exist_ok=True)
    base_name = f"0x{args.vid:04X}-0x{args.pid:04X}-v{args.version}-iohc-matter"
    ota_filename = f"{base_name}.ota"
    json_filename = f"{base_name}.json"
    ota_path = os.path.join(args.out_dir, ota_filename)
    json_path = os.path.join(args.out_dir, json_filename)

    with open(ota_path, "wb") as f:
        f.write(ota_blob)

    ota_sha256_b64 = base64.b64encode(hashlib.sha256(ota_blob).digest()).decode("ascii")
    descriptor = {
        "modelVersion": {
            "vid": args.vid,
            "pid": args.pid,
            "softwareVersion": args.version,
            "softwareVersionString": args.version_string,
            "cdVersionNumber": 1,
            "softwareVersionValid": True,
            "otaUrl": f"{args.ha_dir_prefix.rstrip('/')}/{ota_filename}",
            "otaFileSize": len(ota_blob),
            "otaChecksum": ota_sha256_b64,
            "otaChecksumType": DIGEST_TYPE_SHA256,
            "minApplicableSoftwareVersion": args.min_version,
            "maxApplicableSoftwareVersion": max_ver,
            "releaseNotesUrl": args.release_notes,
        }
    }
    with open(json_path, "w", encoding="utf-8") as f:
        json.dump(descriptor, f, indent=2)
        f.write("\n")

    print(f"Created Matter OTA image: {ota_path} ({len(ota_blob)} bytes, payload {len(payload)} bytes)")
    print(f"Created HA Provider JSON: {json_path}")
    print(f"  VID=0x{args.vid:04X} ({args.vid})  PID=0x{args.pid:04X} ({args.pid})  ver={args.version} ({args.version_string})")
    print("Next step: copy both files into Home Assistant Matter Server '/addon_configs/core_matter_server/updates/' and restart Matter Server.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
