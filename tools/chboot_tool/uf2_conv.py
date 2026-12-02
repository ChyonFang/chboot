"""UF2 packing for CHBoot image streams."""

from struct import Struct


_HEADER = Struct("<8I")
_END = Struct("<I").pack(0x0AB16F30)
_PAYLOAD_SIZE = 256
_PAYLOAD_CAPACITY = 476


def pack_uf2(image: bytes, *, family_id: int | None = None) -> bytes:
    """Pack a container with stream offsets and exact payload lengths."""
    if not 0 < len(image) <= 0xFFFFFFFF:
        raise ValueError("UF2 image size must fit in an unsigned 32-bit offset")
    if family_id is not None and not 0 <= family_id <= 0xFFFFFFFF:
        raise ValueError("UF2 family ID must fit in 32 bits")

    count = (len(image) + _PAYLOAD_SIZE - 1) // _PAYLOAD_SIZE
    flags = 0x2000 if family_id is not None else 0
    blocks = bytearray()
    for index, offset in enumerate(range(0, len(image), _PAYLOAD_SIZE)):
        payload = image[offset:offset + _PAYLOAD_SIZE]
        blocks += _HEADER.pack(0x0A324655, 0x9E5D5157, flags, offset, len(payload),
                               index, count, family_id or 0)
        blocks += payload.ljust(_PAYLOAD_CAPACITY, b"\0")
        blocks += _END
    return bytes(blocks)
