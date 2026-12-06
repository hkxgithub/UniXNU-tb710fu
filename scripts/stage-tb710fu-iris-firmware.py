#!/usr/bin/env python3
"""Verify and stage the Lenovo Iris VPU firmware from the pinned stock archive."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = "MeteoricmeteorLL/tb710fu-linux@16e800d4f6e5cf4a8517900a9e11eec0ebc91bd3"
ARCHIVE_SHA256 = "b01f91de0544dac9389f35390e6ac0e8afbc84b35c0997c4ad2b4243643bb6c8"
FIRMWARE = "lib/firmware/qcom/sm8650/xiaoxin/gt/vpu33_4v.mbn"
FIRMWARE_SHA256 = "55a609c982d0c9da2066ad38e8bf858ea48ee80d3c3f4a63bdb776883f2d9f7f"
FIRMWARE_BYTES = 2_339_528


def read_firmware(archive):
    with archive.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != ARCHIVE_SHA256:
            raise ValueError("TB710FU firmware archive SHA-256 mismatch")
        stream.seek(0)
        with tarfile.open(fileobj=stream, mode="r:gz") as tar:
            matches = [entry for entry in tar if entry.name.removeprefix("./") == FIRMWARE]
            if len(matches) != 1 or not matches[0].isfile() or matches[0].size != FIRMWARE_BYTES:
                raise ValueError(f"expected one regular {FIRMWARE} member of {FIRMWARE_BYTES} bytes")
            with tar.extractfile(matches[0]) as member:
                data = member.read()
    if hashlib.sha256(data).hexdigest() != FIRMWARE_SHA256:
        raise ValueError("TB710FU Iris firmware SHA-256 mismatch")
    return data


def verify_layout(firmware, work_dir):
    parser = ROOT / "package/Tb710fuAdsp"
    iris = ROOT / "package/Tb710fuIris"
    checker = work_dir / "check-iris-firmware"
    compiler = os.environ.get("CC", "cc")
    subprocess.run(
        [compiler, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-I", str(parser),
         "-I", str(iris), str(ROOT / "scripts/tests/tb710fu_iris_firmware_check.c"),
         str(iris / "Tb710fuIrisFirmware.c"), str(parser / "QcomMdt.c"), "-o", str(checker)],
        check=True,
    )
    return json.loads(subprocess.check_output([checker, firmware], text=True))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--receipt", type=Path, required=True)
    args = parser.parse_args()
    if args.receipt.resolve().is_relative_to(args.output_dir.resolve()):
        parser.error("--receipt must be outside the addon input directory")
    try:
        data = read_firmware(args.archive)
        with tempfile.TemporaryDirectory(prefix="tb710fu-iris-") as tmp:
            work_dir = Path(tmp)
            firmware = work_dir / Path(FIRMWARE).name
            firmware.write_bytes(data)
            layout = verify_layout(firmware, work_dir)
            args.output_dir.mkdir(parents=True, exist_ok=True)
            with tempfile.TemporaryDirectory(dir=args.output_dir) as staging:
                candidate = Path(staging) / firmware.name
                shutil.copyfile(firmware, candidate)
                candidate.replace(args.output_dir / firmware.name)
        receipt = {
            "source": SOURCE,
            "archive_sha256": ARCHIVE_SHA256,
            "firmware": FIRMWARE,
            "firmware_sha256": FIRMWARE_SHA256,
            "firmware_bytes": FIRMWARE_BYTES,
            "mdt": layout,
            "hardware_verified": False,
        }
        args.receipt.parent.mkdir(parents=True, exist_ok=True)
        args.receipt.write_text(json.dumps(receipt, indent=2) + "\n")
    except (OSError, ValueError, tarfile.TarError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"Iris firmware staging failed: {error}") from error
    print(f"Staged {FIRMWARE_BYTES} bytes of verified TB710FU Iris firmware")


if __name__ == "__main__":
    main()
