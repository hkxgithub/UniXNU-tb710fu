#!/usr/bin/env python3
"""Add the TB710FU desktop identity and empty SysCfg record to a boot ADT.

Origin-Commit: breezeczz/UniXNU-caihong@cc0a82ec2bb4796e007ac712348a45fdab13546a (scripts/pad_adt_identity.py)
"""

import argparse
import re
import struct
from pathlib import Path

from adt_set_defaults import enc_node
from check_adt_identity import name_of, read_nodes


SOC_NAME = b"Qualcomm Snapdragon 8 Gen 3\0"
EMPTY_SYSCFG = struct.pack("<6I", 0x53436667, 24, 24, 0x00020000, 0, 0)


def add_desktop_properties(blob: bytes, serial: str | None = None) -> bytes:
    if serial is not None and not re.fullmatch(r"[A-Z0-9]{8,16}", serial):
        raise ValueError("Expected the board serial as 8–16 uppercase ASCII letters or digits")

    tree = read_nodes(blob)
    if enc_node(tree) != blob:
        raise ValueError("Input ADT does not round-trip unchanged")
    root, children = tree
    if dict(root).get("model", b"").rstrip(b"\0") != b"TB710FU":
        raise ValueError("Input ADT must identify as TB710FU")

    for node_name, key, value in (
        ("product", "product-soc-name", SOC_NAME),
        ("chosen", "syscfg-v2-data", EMPTY_SYSCFG),
    ):
        matches = [child for child in children if name_of(child) == node_name]
        if len(matches) != 1:
            raise ValueError(f"Expected exactly one /{node_name} node")
        add_property(matches[0][0], key, value)

    if serial is not None:
        add_property(root, "serial-number", serial.encode("ascii") + b"\0")
    updated = enc_node(tree)
    if read_nodes(updated) != tree:
        raise ValueError("Updated ADT failed readback")
    return updated


def add_property(props, key: str, value: bytes) -> None:
    existing = [current for name, current in props if name == key]
    if existing == [value]:
        return
    if existing:
        raise ValueError(f"Input ADT contains conflicting {key}")
    props.append((key, value))


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adt", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--serial", help="Verified hardware serial for this tablet")
    args = parser.parse_args()
    updated = add_desktop_properties(args.adt.read_bytes(), args.serial)
    args.out.write_bytes(updated)


if __name__ == "__main__":
    main()
