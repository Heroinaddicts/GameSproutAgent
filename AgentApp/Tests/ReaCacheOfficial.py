"""One empty, synthetic V8 container for metadata-only inspection."""
import struct


def cases():
    container = struct.pack("<8I",0xc0de0000,0,0,0,0,8,0,0)+bytes(8)
    return {"inspect_v8_code_cache": (container, None, "V8")}
