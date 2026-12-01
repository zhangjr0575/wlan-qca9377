#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""校验 QCA9377 Samsung 固件/board/OTP，并生成 manifest 与 payload 头文件。

只读输入目录；所有输出写入 --output。不会修改 Ath10kMac 或 itlwm。

用法：
  python3 scripts/prepare-firmware.py \
      --firmware-dir ../Ath10kMac/firmware/QCA9377/hw1.0 \
      --reference-manifest ../Ath10kMac/firmware/prepared/QCA9377-144d-4133/manifest.json \
      --output build/generated
"""

import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path
from typing import Optional

BOARD_MAGIC = b"QCA-ATH10K-BOARD\0"
FW_MAGIC = b"QCA-ATH10K\0"
BOARD_SIZE = 8124
SAMSUNG_BOARD_KEY = (
    "bus=pci,vendor=168c,device=0042,"
    "subsystem-vendor=144d,subsystem-device=4133"
)
EXPECTED_FIRMWARE_VERSION = "WLAN.TF.2.1-00021-QCARMSWP-1"
EXPECTED_BOARD_SHA256 = "cb4aa4796ed742722925d82eab92a85d9c400dda05e6f878b492264454b1b81d"
EXPECTED_FIRMWARE_SHA256 = "57cbd474bda6a5e34e5e9e75ec5aba79f426f4a0b35719421c75f941ec693915"
EXPECTED_FIRMWARE_CONTAINER_SHA256 = "8f8b002fccfe81d42238f27dd1f56d189604f180bd4772c7c8e75ae1fef16f01"
EXPECTED_BOARD_CONTAINER_SHA256 = "0fdcc7838f478da81704de88f7b33e28862110c6d5decf7818543f8e37e6cd98"
EXPECTED_OTP_SHA256 = "fac7edbbddb4e1b1a3d846cd55f83c607c31b7a07b0ceee73dc7ec154e8e6988"


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def iter_ies(data: bytes, magic: Optional[bytes] = None):
    pos = 0
    if magic is not None:
        if not data.startswith(magic):
            raise ValueError("incorrect container magic")
        pos = (len(magic) + 3) & ~3
        if len(data) < pos:
            raise ValueError("truncated magic padding")
    while pos < len(data):
        if len(data) - pos < 8:
            raise ValueError("truncated IE header")
        tag, size = struct.unpack_from("<II", data, pos)
        pos += 8
        padded = (size + 3) & ~3
        if padded > len(data) - pos:
            raise ValueError("IE length exceeds container")
        yield tag, data[pos:pos + size]
        pos += padded


def select_board(data: bytes, key: str) -> bytes:
    matches = []
    for tag, block in iter_ies(data, BOARD_MAGIC):
        if tag != 0:
            continue
        names = []
        for subtag, value in iter_ies(block):
            if subtag == 0:
                names.append(value)
            elif subtag == 1:
                if key.encode("ascii") in names:
                    matches.append(value)
                names = []
    if not matches:
        raise ValueError("no exact board match for Samsung subsystem")
    if len(matches) != 1:
        raise ValueError(f"expected exactly one board match, found {len(matches)}")
    if len(matches[0]) != BOARD_SIZE:
        raise ValueError(f"unsupported board size: {len(matches[0])}")
    return matches[0]


def parse_firmware(data: bytes):
    parts = {}
    for tag, value in iter_ies(data, FW_MAGIC):
        if tag in parts:
            raise ValueError(f"duplicate firmware IE {tag}")
        parts[tag] = value
    for tag in (0, 3, 4, 5, 6):
        if not parts.get(tag):
            raise ValueError(f"missing/empty firmware IE {tag}")
    for tag in (5, 6):
        if len(parts[tag]) != 4:
            raise ValueError(f"bad operation-version size for IE {tag}")
    wmi, htt = (struct.unpack("<I", parts[tag])[0] for tag in (5, 6))
    if (wmi, htt) != (4, 3):
        raise ValueError("expected TLV WMI=4 / HTT=3")
    if 7 in parts:
        raise ValueError("code-swap firmware is not supported")
    version = parts[0].rstrip(b"\0").decode("ascii")
    if not version or any(ord(c) < 32 or ord(c) > 126 for c in version):
        raise ValueError("invalid firmware version string")
    return parts, version


def parse_segments(image: bytes):
    if len(image) < 8 or len(image) > 2 * 1024 * 1024:
        raise ValueError("unsupported SGMT image size")
    if struct.unpack_from("<II", image) != (0x544D4753, 0):
        raise ValueError("expected uncompressed SGMT firmware image")
    pos, entry, segments = 8, None, []
    while pos < len(image):
        if len(image) - pos < 8:
            raise ValueError("truncated SGMT metadata")
        address, size = struct.unpack_from("<II", image, pos)
        pos += 8
        if size == 0xFFFFFFFF:
            if pos != len(image) or entry is None or not segments:
                raise ValueError("invalid SGMT end / missing entry point")
            if not any(s["address"] <= entry < s["address"] + s["length"] for s in segments):
                raise ValueError("SGMT entry point is outside data segments")
            return segments, entry
        if size == 0xFFFFFFFD:
            if entry is not None or (address & 3):
                raise ValueError("duplicate/unaligned SGMT entry point")
            entry = address
            continue
        if size & 0x80000000:
            raise ValueError("unsupported SGMT EXEC/BDDATA/metadata")
        if entry is not None or size == 0 or size > len(image) - pos:
            raise ValueError("invalid SGMT data length/order")
        if address & 3 or address + ((size + 3) & ~3) > 0x100000000:
            raise ValueError("invalid SGMT target address range")
        if len(segments) >= 64:
            raise ValueError("too many SGMT segments")
        if any(address < s["address"] + s["length"] and s["address"] < address + size
               for s in segments):
            raise ValueError("overlapping SGMT segments")
        if address < 0x404000 and address + size > 0x400800:
            raise ValueError("SGMT data overlaps Host Interest / board RAM")
        segments.append({"address": address, "offset": pos, "length": size})
        pos += size
    raise ValueError("SGMT DONE marker missing")


def c_array(name: str, data: bytes) -> list[str]:
    lines = [f"static constexpr uint8_t {name}[] = {{"]
    for pos in range(0, len(data), 16):
        chunk = data[pos:pos + 16]
        lines.append("    " + ", ".join(f"0x{b:02x}" for b in chunk) + ",")
    lines.append("};")
    return lines


def emit_header(manifest: dict, board: bytes, firmware: bytes,
                otp: bytes, segments: list[dict], entry: int) -> str:
    lines = [
        "// Generated by scripts/prepare-firmware.py. Do not edit.",
        "#pragma once",
        "#include <stdint.h>",
        "namespace Ath10kFirmware {",
        f'static constexpr char kBoardKey[] = "{SAMSUNG_BOARD_KEY}";',
        f'static constexpr char kBoardSha256[] = "{sha256(board)}";',
        f'static constexpr char kFirmwareVersion[] = "{manifest["firmware_version"]}";',
        f"static constexpr uint32_t kFirmwareSize = {len(firmware)};",
        f'static constexpr char kFirmwareSha256[] = "{sha256(firmware)}";',
        f"static constexpr uint32_t kOtpSize = {len(otp)};",
        f'static constexpr char kOtpSha256[] = "{sha256(otp)}";',
        f"static constexpr uint32_t kTargetVersion = 0x{manifest['target_version']:08x}u;",
        f"static constexpr uint32_t kTargetType = {manifest['target_type']}u;",
        f"static constexpr uint32_t kTargetInfoLength = {manifest['target_info_length']}u;",
    ]
    lines += c_array("kBoard", board)
    lines.append(f"static_assert(sizeof(kBoard) == {len(board)}, \"board size\");")
    lines += c_array("kOtp", otp)
    lines.append(f"static_assert(sizeof(kOtp) == {len(otp)}, \"OTP size\");")
    lines += c_array("kFirmware", firmware)
    lines.append(f"static_assert(sizeof(kFirmware) == {len(firmware)}, \"firmware size\");")
    lines.append("struct FirmwareSegment { uint32_t address; uint32_t offset; uint32_t length; };")
    lines.append("static constexpr FirmwareSegment kFirmwareSegments[] = {")
    for s in segments:
        lines.append(f"    {{0x{s['address']:08x}u, {s['offset']}u, {s['length']}u}},")
    lines.append("};")
    lines.append(f"static constexpr uint32_t kFirmwareSegmentCount = {len(segments)};")
    lines.append(
        f"static constexpr uint32_t kFirmwareSegmentDataBytes = "
        f"{sum(s['length'] for s in segments)};"
    )
    lines.append(f"static constexpr uint32_t kFirmwareEntryAddress = 0x{entry:08x}u;")
    lines.append("} // namespace Ath10kFirmware")
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--firmware-dir", required=True, type=Path)
    parser.add_argument("--reference-manifest", type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()

    board_container = (args.firmware_dir / "board-2.bin").read_bytes()
    firmware_container = (args.firmware_dir / "firmware-6.bin").read_bytes()

    board = select_board(board_container, SAMSUNG_BOARD_KEY)
    parts, version = parse_firmware(firmware_container)
    segments, entry = parse_segments(parts[3])

    checks = {
        "board_container_sha256": (sha256(board_container), EXPECTED_BOARD_CONTAINER_SHA256),
        "firmware_container_sha256": (sha256(firmware_container), EXPECTED_FIRMWARE_CONTAINER_SHA256),
        "board_sha256": (sha256(board), EXPECTED_BOARD_SHA256),
        "firmware_sha256": (sha256(parts[3]), EXPECTED_FIRMWARE_SHA256),
        "otp_sha256": (sha256(parts[4]), EXPECTED_OTP_SHA256),
        "firmware_version": (version, EXPECTED_FIRMWARE_VERSION),
    }
    for name, (actual, expected) in checks.items():
        if actual != expected:
            raise ValueError(f"{name} mismatch: got {actual}, expected {expected}")

    reference = None
    if args.reference_manifest and args.reference_manifest.is_file():
        reference = json.loads(args.reference_manifest.read_text())
        for key in ("board_sha256", "firmware_sha256", "otp_sha256",
                    "firmware_version", "board_bytes", "firmware_bytes"):
            expected = reference.get(key)
            actual = {
                "board_sha256": sha256(board),
                "firmware_sha256": sha256(parts[3]),
                "otp_sha256": sha256(parts[4]),
                "firmware_version": version,
                "board_bytes": len(board),
                "firmware_bytes": len(parts[3]),
            }[key]
            if expected != actual:
                raise ValueError(f"reference manifest {key} mismatch: {actual} != {expected}")

    manifest = {
        "profile": "QCA9377/hw1.1-samsung",
        "board_key": SAMSUNG_BOARD_KEY,
        "board_selection": "board-api2-exact",
        "board_bytes": len(board),
        "board_sha256": sha256(board),
        "board_container_sha256": sha256(board_container),
        "firmware_container_sha256": sha256(firmware_container),
        "firmware_version": version,
        "firmware_bytes": len(parts[3]),
        "firmware_sha256": sha256(parts[3]),
        "otp_bytes": len(parts[4]),
        "otp_sha256": sha256(parts[4]),
        "wmi_op": 4,
        "htt_op": 3,
        "target_version": 0x05020001,
        "target_type": 8,
        "target_info_length": 12,
        "firmware_segments": segments,
        "firmware_entry_address": entry,
        "firmware_segment_data_bytes": sum(s["length"] for s in segments),
        "runtime_policy": (
            "Host Interest + board + OTP + WLAN readback + BMI_DONE + HTC READY + "
            "WMI/HTT runtime; verified reset on failure"
        ),
    }

    args.output.mkdir(parents=True, exist_ok=True)
    manifest_path = args.output / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n")

    header = emit_header(manifest, board, parts[3], parts[4], segments, entry)
    header_path = args.output / "Ath10kPayload.hpp"
    header_path.write_text(header)

    if reference:
        print(f"Reference manifest matched: {args.reference_manifest}")
    print(f"Prepared QCA9377/hw1.1-samsung")
    print(f"  board    {len(board)} bytes  sha256 {sha256(board)}")
    print(f"  firmware {len(parts[3])} bytes  sha256 {sha256(parts[3])}")
    print(f"  version  {version}  target 0x05020001  WMI/HTT 4/3")
    print(f"  otp      {len(parts[4])} bytes  sha256 {sha256(parts[4])}")
    print(f"  segments {len(segments)}  entry 0x{entry:08x}")
    print(f"Wrote {manifest_path}")
    print(f"Wrote {header_path}")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        print(f"prepare-firmware FAILED: {error}", file=sys.stderr)
        sys.exit(1)