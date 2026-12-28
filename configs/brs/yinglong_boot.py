"""Check the flash layout used by the Yinglong SAU regression boot ROM."""
import os
import struct


def validate_images(imem, dmem):
    with open(imem, "rb") as stream:
        header = stream.read(8)
    if len(header) != 8:
        raise ValueError("Missing Yinglong code/data length header")
    code, data = struct.unpack("<II", header)
    if not (16 <= code <= 4096 and code % 16 == 0
            and code <= os.path.getsize(imem) <= 65536):
        raise ValueError("ROM boot expects a 16-byte aligned code segment of "
                         "16..4096 bytes inside the instruction flash bank")
    if not (32 <= data <= os.path.getsize(dmem) <= 3 * 65536 and data % 32 == 0):
        raise ValueError("ROM boot expects 32-byte aligned data within the "
                         "three 64 KiB data banks")
