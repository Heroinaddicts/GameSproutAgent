"""Synthetic local reports with no addresses, hardware properties or executable data."""

import struct


def _tree():
    # Version 17 FDT with one root and one child, both without properties.
    tree = struct.pack(">II", 1, 0) + struct.pack(">I8sIII", 1, b"HIDDEN", 2, 2, 9)
    size = 56 + len(tree)
    header = struct.pack(">10I", 0xd00dfeed, size, 56, size, 40, 17, 16, 0, 0, len(tree))
    return header + bytes(16) + tree


def cases():
    ips = (b'{"bug_type":"309"}\n'
           b'{"procName":"HIDDEN","threads":[{"frames":[]}],"usedImages":[]}\n')
    return {
        "inspect_apple_ips": (ips, None, "threads=1"),
        "inspect_devicetree": (_tree(), None, "version=17 nodes=2"),
    }
