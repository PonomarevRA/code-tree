"""Inspect decoded index rows independently so compression cannot hide a failing test."""
from io import BytesIO
from pathlib import Path
import re


# Decode only the revision declared by this SDK, independent of checkout line endings.
HEADER = Path(__file__).resolve().parents[1] / 'include/code_tree.h'
INDEX = re.search(rb'^#define CT_INDEX_SIGNATURE "(CTI[0-9]{3})"\r?$', HEADER.read_bytes(), re.M)[1]


def number(stream, size=4):
    """Read an unsigned little-endian integer from a test stream.

    Consume exactly size bytes and reject truncated fields.
    """
    data = stream.read(size)
    if len(data) != size:
        raise ValueError("truncated field")
    return int.from_bytes(data, 'little')


def expand(block, stored):
    """Return decoded bytes from a compressed test block of the given stored length.

    A reference may overlap the output being written, so copy one byte per step.
    """
    result = bytearray()
    while block.tell() < stored:
        tag = number(block, 1)
        if tag < 128:
            result.extend(block.read(tag+1))
        else:
            distance = number(block, 2)
            for _ in range(tag-128+4):
                result.append(result[-distance])
    return result


def decode(payload):
    """Decode one file record from its blocks and check all declared sizes.

    Return the concatenated bytes. Uncompressed blocks have equal sizes.
    """
    decoded = bytearray()
    while payload.tell() < len(payload.getbuffer()):
        size, stored = number(payload, 2), number(payload, 2)
        block = BytesIO(payload.read(stored))
        result = block.read() if stored == size else expand(block, stored)
        if len(result) != size:
            raise ValueError('wrong decoded length')
        decoded.extend(result)
    return decoded


def rows(folder):
    """Yield each decoded facts record in the supplied snapshot directory.

    The CLI checks the final checksum. This reader checks block boundaries
    and page padding independently on trusted test fixtures.
    """
    data = (folder/'facts.cti').read_bytes()[:-8]
    cache = BytesIO(data)
    version = cache.read(number(cache))
    if len(version) != 8 or version[:6] != INDEX or version[7] & 0x70:
        raise ValueError('unexpected cache format')
    if version[7] & 0x80:
        cache.read(number(cache))  # Optional canonical language registry.
    # Incremental indexes end in a paged directory outside the records.
    if version[6] & 0x10:
        size = int.from_bytes(data[-8:], 'little')
        data = data[:-8-size]
    number(cache, 8)
    for _ in range(number(cache)):
        cache.read(number(cache))
    start = cache.tell()
    count = 0
    while cache.tell() < len(data):
        payload = BytesIO(cache.read(number(cache)))
        count += 1
        padding = (start-cache.tell()) % 2048 if count % 64 == 0 else 0
        if cache.read(padding) != bytes(padding):
            raise ValueError('invalid padding')
        yield decode(payload)
