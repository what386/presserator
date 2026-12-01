#!/usr/bin/env python3
"""Flash Presserator and provision its Bluetooth pairing code."""

import argparse
import getpass
from pathlib import Path
import re
import secrets
import struct
import subprocess
import sys
import tempfile
import warnings


PARTITION_ENTRY = struct.Struct("<HBBII16sI")
PAIRING_MAGIC = b"PRSPIN01"


def pairing_offset(table_path):
    for magic, kind, subtype, offset, size, label, flags in PARTITION_ENTRY.iter_unpack(
        table_path.read_bytes()
    ):
        if magic != 0x50AA:
            break
        if label.rstrip(b"\0") == b"pairing" and kind == 1 and subtype == 0x40:
            if offset % 0x1000 or size < 0x1000 or flags != 0:
                raise ValueError("Unexpected pairing partition layout")
            return offset
    raise ValueError("Pairing partition missing. Reconfigure the ESP32-S3 build and rebuild.")


def read_code():
    if not sys.stdin.isatty():
        raise ValueError("Enter the pairing code from an interactive terminal")
    with warnings.catch_warnings():
        warnings.simplefilter("error", getpass.GetPassWarning)
        code = getpass.getpass("New six-digit Bluetooth pairing code: ")
        if not re.fullmatch(r"[0-9]{6}", code):
            raise ValueError("The pairing code must be exactly six digits")
        if code != getpass.getpass("Confirm pairing code: "):
            raise ValueError("Pairing codes did not match")
    return code.encode("ascii")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="ESP32-S3 bootloader serial port")
    parser.add_argument("--firmware-dir", type=Path, default=Path.cwd(),
                        help="directory containing flash_args (default: current directory)")
    parser.add_argument("--keep-code", action="store_true", help="keep the board's existing code and bonds")
    args = parser.parse_args()

    try:
        offset = pairing_offset(args.firmware_dir / "partition_table" / "partition-table.bin")
        command = [sys.executable, "-m", "esptool", "--chip", "esp32s3", "--port", args.port,
                   "--before", "no-reset", "--after", "watchdog-reset", "write-flash", "@flash_args"]
        if args.keep_code:
            return subprocess.run(command, cwd=args.firmware_dir, check=False).returncode

        record = PAIRING_MAGIC + read_code() + secrets.token_bytes(8)
        with tempfile.TemporaryDirectory(prefix="presserator-") as directory:
            provisioning_file = Path(directory) / "pairing.bin"
            provisioning_file.write_bytes(record)
            return subprocess.run(command + [hex(offset), str(provisioning_file)],
                                  cwd=args.firmware_dir, check=False).returncode
    except (OSError, ValueError, getpass.GetPassWarning) as error:
        parser.exit(1, f"Flash failed: {error}\n")
    except (EOFError, KeyboardInterrupt):
        parser.exit(1, "Flash canceled.\n")


if __name__ == "__main__":
    sys.exit(main())
