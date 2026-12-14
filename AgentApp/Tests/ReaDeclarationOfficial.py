"""Inert API declaration fixtures for the official REA metadata summaries."""
import base64
import struct


def _protobuf_sample():
    """A static metadata fixture for dummy.proto. Never load or run this image."""
    from ReaManagedChecks import api_sample

    # FileDescriptorProto for syntax = "proto3"; package HIDDEN; message Omitted {}.
    # The existing receipt checks reject both canaries even on saved results.
    def field(number, data):
        return bytes([(number << 3) | 2, len(data)]) + data

    descriptor = (field(1, b"dummy.proto") + field(2, b"HIDDEN")
                  + field(4, field(1, b"Omitted")) + field(12, b"proto3"))
    literal = base64.b64encode(descriptor).decode("ascii").encode("utf-16le") + b"\0"
    assert len(literal) < 128  # Single-byte compressed #US length.
    strings = bytearray(b"\0")

    def name(value):
        index = len(strings)
        strings.extend(value.encode("ascii") + b"\0")
        return index

    # ECMA-335 metadata for one reflection type and its static initializer.
    # Signature 1 is void (); signature 5 is byte[] (string).
    rows = {0: 1, 1: 2, 2: 2, 6: 1, 10: 1, 32: 1, 35: 1}
    tables = struct.pack("<IBBBBQQ", 0, 2, 0, 0, 1, sum(1 << i for i in rows), 0)
    tables += b"".join(struct.pack("<I", n) for n in rows.values())
    tables += struct.pack("<5H", 0, name("Dummy.dll"), 1, 0, 0)
    tables += struct.pack("<3H", 6, name("Object"), name("System"))
    tables += struct.pack("<3H", 6, name("Convert"), name("System"))
    tables += struct.pack("<I5H", 0, name("<Module>"), 0, 0, 1, 1)
    tables += struct.pack("<I5H", 0x181, name("DummyReflection"), name("Demo"), 5, 1, 1)
    tables += struct.pack("<I5H", 0x1300, 0, 0x1891, name(".cctor"), 1, 1)
    tables += struct.pack("<3H", (2 << 3) | 1, name("FromBase64String"), 5)
    tables += struct.pack("<I4HI3H", 0x8004, 1, 0, 0, 0, 0, 0, name("Dummy"), 0)
    tables += struct.pack("<4HI4H", 4, 0, 0, 0, 0, 0, name("mscorlib"), 0, 0)
    streams = {b"#~": tables, b"#Strings": strings, b"#GUID": bytes(range(16)),
               b"#Blob": bytes.fromhex("00 03 00 00 01 05 00 01 1d 05 0e"),
               b"#US": bytes([0, len(literal)]) + literal}
    header = struct.pack("<4sHHII12sHH", b"BSJB", 1, 1, 0, 12, b"v4.0.30319", 0, len(streams))
    start = len(header) + sum(8 + (len(key) + 4) // 4 * 4 for key in streams)
    body = bytearray()
    for key, value in streams.items():
        header += struct.pack("<II", start + len(body), len(value)) + key + bytes(4 - len(key) % 4)
        body.extend(value)
        body.extend(bytes(-len(value) % 4))
    metadata = header + body

    # Reuse the empty API fixture's PE and CLR headers. Remove its old
    # metadata and resources. The tiny initializer only references the literal
    # and Convert.FromBase64String, then drops the result. No entry point.
    data = bytearray(api_sample())
    data[0x218:] = bytes(len(data) - 0x218)
    assert len(metadata) <= 0x280 and len(data) >= 0x510
    struct.pack_into("<I", data, 0x20c, len(metadata))
    data[0x280:0x280 + len(metadata)] = metadata
    data[0x500:0x50d] = bytes.fromhex("32 72 01 00 00 70 28 01 00 00 0a 26 2a")
    return bytes(data)


def cases():
    from ReaInspection import sample
    from ReaManagedChecks import api_sample

    # A data export with a UniFFI-style name, no function body or entry point.
    # Only counts may reach the receipt, even for the namespace name.
    native = bytearray(sample())
    name = b"uniffi_HIDDEN_fn_func_ping\0"
    native[0x250:0x250 + len(name)] = name
    managed = api_sample()
    return {
        "inspect_managed_native_boundaries": (managed, None, "原生或运行时声明 6"),
        "recover_protobuf_descriptors": (_protobuf_sample(), None, "描述符文件 1 · 缺失依赖 0 · 未采纳 0"),
        "inspect_uniffi_library": (bytes(native), None, "命名空间 1 · 函数 1"),
    }
