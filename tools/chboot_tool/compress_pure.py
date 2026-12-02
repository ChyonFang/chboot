"""Framed LZ4 and LZMA1 streams."""

import lzma
import struct


_CLZ4_HEADER = struct.Struct("<4sI")
_CLZ4_BLOCK = struct.Struct("<HH")
_CLZ4_BLOCK_SIZE = 4096
_CLZ4_RAW = 0x8000
_LZMA_HEADER = struct.Struct("<BIQ")
_LZMA_FILTERS = [{"id": lzma.FILTER_LZMA1, "dict_size": 16384, "lc": 3, "lp": 0, "pb": 2}]


def _emit_length(output: bytearray, length: int) -> None:
    if length >= 15:
        rest = length - 15
        output.extend(b"\xff" * (rest // 255))
        output.append(rest % 255)


def _lz4_compress_block(block: bytes) -> bytes:
    output = bytearray()
    last = {}
    anchor = pos = 0
    while pos + 12 <= len(block):
        sequence = block[pos:pos + 4]
        match = last.get(sequence)
        last[sequence] = pos
        if match is None:
            pos += 1
            continue
        match_end = pos + 4
        while match_end < len(block) - 5 and block[match_end] == block[match + match_end - pos]:
            match_end += 1
        literal_len = pos - anchor
        match_len = match_end - pos - 4
        output.append((min(literal_len, 15) << 4) | min(match_len, 15))
        _emit_length(output, literal_len)
        output.extend(block[anchor:pos])
        output.extend((pos - match).to_bytes(2, "little"))
        _emit_length(output, match_len)
        pos = anchor = match_end
    literal_len = len(block) - anchor
    output.append(min(literal_len, 15) << 4)
    _emit_length(output, literal_len)
    output.extend(block[anchor:])
    return bytes(output)


def _read_length(block: bytes, pos: int, length: int) -> tuple[int, int]:
    if length == 15:
        while pos < len(block):
            byte = block[pos]
            pos += 1
            length += byte
            if byte != 255:
                break
        else:
            raise ValueError("truncated LZ4 length")
    return length, pos


def _lz4_decompress_block(block: bytes, size: int) -> bytes:
    output = bytearray()
    pos = 0
    while pos < len(block):
        token = block[pos]
        literal_len, pos = _read_length(block, pos + 1, token >> 4)
        if pos + literal_len > len(block) or len(output) + literal_len > size:
            raise ValueError("invalid LZ4 literal length")
        output.extend(block[pos:pos + literal_len])
        pos += literal_len
        if pos == len(block):
            if len(output) != size:
                raise ValueError("LZ4 block size mismatch")
            return bytes(output)
        if pos + 2 > len(block):
            raise ValueError("truncated LZ4 match offset")
        offset = int.from_bytes(block[pos:pos + 2], "little")
        match_len, pos = _read_length(block, pos + 2, token & 15)
        match_len += 4
        if not 0 < offset <= len(output) or len(output) + match_len > size:
            raise ValueError("invalid LZ4 match")
        for _ in range(match_len):
            output.append(output[-offset])
    raise ValueError("missing LZ4 final literals")


def lz4_compress(data: bytes) -> bytes:
    output = bytearray(_CLZ4_HEADER.pack(b"CLZ4", len(data)))
    for pos in range(0, len(data), _CLZ4_BLOCK_SIZE):
        raw = data[pos:pos + _CLZ4_BLOCK_SIZE]
        packed = _lz4_compress_block(raw)
        if len(packed) < len(raw):
            output.extend(_CLZ4_BLOCK.pack(len(packed), len(raw)))
            output.extend(packed)
        else:
            output.extend(_CLZ4_BLOCK.pack(_CLZ4_RAW | len(raw), len(raw)))
            output.extend(raw)
    output.extend(_CLZ4_BLOCK.pack(0, 0))
    return bytes(output)


def lz4_decompress(data: bytes) -> bytes:
    if len(data) < _CLZ4_HEADER.size:
        raise ValueError("truncated CLZ4 header")
    magic, total_size = _CLZ4_HEADER.unpack_from(data)
    if magic != b"CLZ4":
        raise ValueError("invalid CLZ4 magic")
    output = bytearray()
    pos = _CLZ4_HEADER.size
    while pos + _CLZ4_BLOCK.size <= len(data):
        length_flags, raw_size = _CLZ4_BLOCK.unpack_from(data, pos)
        pos += _CLZ4_BLOCK.size
        if length_flags == 0 and raw_size == 0:
            if pos != len(data) or len(output) != total_size:
                raise ValueError("CLZ4 frame size mismatch")
            return bytes(output)
        packed_size = length_flags & 0x7FFF
        if not 0 < raw_size <= _CLZ4_BLOCK_SIZE or len(output) + raw_size > total_size:
            raise ValueError("invalid CLZ4 block size")
        if not packed_size or pos + packed_size > len(data):
            raise ValueError("invalid CLZ4 payload length")
        block = data[pos:pos + packed_size]
        pos += packed_size
        if length_flags & _CLZ4_RAW:
            if packed_size != raw_size:
                raise ValueError("CLZ4 raw block size mismatch")
            output.extend(block)
        else:
            output.extend(_lz4_decompress_block(block, raw_size))
    raise ValueError("missing CLZ4 end marker")


def lzma_compress(data: bytes) -> bytes:
    header = _LZMA_HEADER.pack(0x5D, _LZMA_FILTERS[0]["dict_size"], len(data))
    return header + lzma.compress(data, format=lzma.FORMAT_RAW, filters=_LZMA_FILTERS)


def lzma_decompress(data: bytes) -> bytes:
    if len(data) <= _LZMA_HEADER.size:
        raise ValueError("truncated LZMA stream")
    props, dictionary_size, raw_size = _LZMA_HEADER.unpack_from(data)
    if props != 0x5D or dictionary_size != _LZMA_FILTERS[0]["dict_size"]:
        raise ValueError("unsupported LZMA properties")
    decoder = lzma.LZMADecompressor(format=lzma.FORMAT_RAW, filters=_LZMA_FILTERS)
    compressed = data[_LZMA_HEADER.size:]
    output = bytearray()
    try:
        while not decoder.eof:
            output.extend(decoder.decompress(compressed, max_length=min(65536, raw_size - len(output) + 1)))
            if len(output) > raw_size:
                raise ValueError("LZMA output exceeds header size")
            if decoder.needs_input:
                break
            compressed = b""
    except lzma.LZMAError as exc:
        raise ValueError("invalid LZMA payload") from exc
    if not decoder.eof or decoder.unused_data or len(output) != raw_size:
        raise ValueError("LZMA stream size mismatch")
    return bytes(output)
