"""Firmware container, factory image and application export."""

from dataclasses import dataclass
import hashlib
import os
from pathlib import Path
import re
import secrets
import shutil
import struct
import zlib

from .codegen import Config, HEADER_SIZE, write_app_layout
from .compress_pure import lz4_compress, lzma_compress
from .crypto_pure import (
    N, aes128_ctr_crypt, ecdsa_p256_sign, ecies_p256_derive_key, encode_private_key,
    encode_public_key, load_aes128_key, load_private_key, load_public_key, p256_keygen,
    p256_public_key,
)


IMAGE_MAGIC = 0x42484396
IMAGE_HEADER_VERSION = 1
TLV_INFO_MAGIC = 0x6907
TRAILER_MAGIC = 0x4C525443
FLAG_ENCRYPTED_PSK = 1 << 0
FLAG_ENCRYPTED_ECIES = 1 << 1
FLAG_COMPRESSED_LZ4 = 1 << 2
FLAG_COMPRESSED_LZMA = 1 << 3
FLAG_SIGNED_ECDSA = 1 << 4
FLAG_HAS_SHA256 = 1 << 5
FLAG_HAS_CRC32 = 1 << 6
FLAG_CONTAINER = 1 << 7
TLV_CRC32 = 0x0001
TLV_SHA256 = 0x0010
TLV_ECDSA256 = 0x0022
_VERSION = struct.Struct("<BBHI")
_PREFIX = struct.Struct("<IHHII8sIIIIII")
_TLV = struct.Struct("<HH")
_WORD = struct.Struct("<I")
_PROJECT = Path(__file__).resolve().parents[2]


@dataclass(frozen=True)
class Version:
    major: int = 0
    minor: int = 0
    revision: int = 0
    build_num: int = 0

    @classmethod
    def parse(cls, text: str) -> "Version":
        match = re.fullmatch(r"([0-9]+)\.([0-9]+)\.([0-9]+)(?:\+([0-9]+))?", text)
        if not match:
            raise ValueError("version must be major.minor.revision[+build]")
        version = cls(*(int(field or 0) for field in match.groups()))
        version.encode()
        return version

    def encode(self) -> bytes:
        try:
            return _VERSION.pack(self.major, self.minor, self.revision, self.build_num)
        except struct.error as exc:
            raise ValueError("version fields must fit in 8, 8, 16 and 32 bits") from exc


def _dev_scalar(label: bytes) -> bytes:
    digest = hashlib.sha256(b"CHBoot development key v1: " + label).digest()
    return (int.from_bytes(digest, "big") % (N - 1) + 1).to_bytes(32, "big")


def _open_key(path, flags):
    return os.open(path, flags, 0o600)


def keygen(out_dir: Path, *, development: bool = False) -> list[Path]:
    out_dir = Path(out_dir)
    if development:
        signing = _dev_scalar(b"signing")
        encryption = _dev_scalar(b"ECIES")
        aes = hashlib.sha256(b"CHBoot development key v1: AES-128").digest()[:16]
        files = {
            "dev_sign_ecdsa.pem": encode_private_key(signing),
            "dev_enc_ecies.pem": encode_private_key(encryption),
            "dev_aes128.key": aes.hex().encode("ascii") + b"\n",
        }
    else:
        signing, signing_public = p256_keygen()
        encryption, encryption_public = p256_keygen()
        files = {
            "sign_ecdsa.priv.pem": encode_private_key(signing),
            "sign_ecdsa.pub.pem": encode_public_key(signing_public),
            "enc_ecies.priv.pem": encode_private_key(encryption),
            "enc_ecies.pub.pem": encode_public_key(encryption_public),
            "aes128.priv.key": secrets.token_hex(16).encode("ascii") + b"\n",
        }
    out_dir.mkdir(parents=True, exist_ok=True)
    created = []
    try:
        for name, data in files.items():
            path = out_dir / name
            with open(path, "xb", opener=_open_key) as stream:
                created.append(path)
                stream.write(data)
    except BaseException:
        for path in created:
            path.unlink(missing_ok=True)
        raise
    return created


def _check_u32(value: int, name: str) -> None:
    if type(value) is not int or not 0 <= value <= 0xFFFFFFFF:
        raise ValueError(f"{name} must be an unsigned 32-bit integer")


def _signing_key(config: Config) -> bytes | None:
    if config.verify != "ecdsa_p256":
        return None
    if config.sign_private_key is None:
        raise ValueError("ECDSA packaging requires [security].sign_private_key")
    key = load_private_key(config.sign_private_key)
    if config.sign_public_key and p256_public_key(key) != load_public_key(config.sign_public_key):
        raise ValueError("signing public key does not match signing private key")
    return key


def _encode_payload(raw: bytes, config: Config) -> tuple[bytes, int, bytes, bytes]:
    payload = raw
    flags = 0
    if config.compress == "lz4":
        payload = lz4_compress(raw)
        flags |= FLAG_COMPRESSED_LZ4
    elif config.compress == "lzma":
        payload = lzma_compress(raw)
        flags |= FLAG_COMPRESSED_LZMA

    iv = bytes(16)
    ephemeral_public = bytes(64)
    if config.encrypt == "aes128_ctr_psk":
        iv = secrets.token_bytes(16)
        payload = aes128_ctr_crypt(load_aes128_key(config.encrypt_key), iv, payload)
        flags |= FLAG_ENCRYPTED_PSK
    elif config.encrypt == "ecies_p256":
        iv = secrets.token_bytes(16)
        ephemeral_private, ephemeral_public = p256_keygen()
        recipient = load_public_key(config.encrypt_key)
        key = ecies_p256_derive_key(ephemeral_private, recipient, iv)
        payload = aes128_ctr_crypt(key, iv, payload)
        flags |= FLAG_ENCRYPTED_ECIES
    return payload, flags, iv, ephemeral_public


def _build_tlvs(outer: bytes, flags: int, key: bytes | None, total_size: int) -> bytes:
    tlvs = bytearray(_TLV.pack(TLV_INFO_MAGIC, total_size))
    if flags & FLAG_HAS_CRC32:
        tlvs.extend(_TLV.pack(TLV_CRC32, 4) + _WORD.pack(zlib.crc32(outer)))
    if flags & FLAG_HAS_SHA256:
        digest = hashlib.sha256(outer).digest()
        tlvs.extend(_TLV.pack(TLV_SHA256, len(digest)) + digest)
        if key is not None:
            signature = ecdsa_p256_sign(key, digest)
            tlvs.extend(_TLV.pack(TLV_ECDSA256, len(signature)) + signature)
    return bytes(tlvs)


def build_image(raw: bytes, config: Config, *, version: Version = Version(),
                sec_cnt: int = 0, load_addr: int | None = None, runtime: bool = False) -> bytes:
    if not 0 < len(raw) <= config.app_length:
        raise ValueError(f"firmware must contain 1 to {config.app_length} bytes")
    _check_u32(sec_cnt, "security counter")
    if load_addr is None:
        load_addr = config.app_origin
    _check_u32(load_addr, "load address")
    if load_addr % 2 or not config.app_origin <= load_addr < config.app_origin + len(raw):
        raise ValueError("load address must be halfword-aligned and within the application image")

    signing_key = _signing_key(config)
    flags = 0
    if config.verify != "none":
        flags |= FLAG_HAS_CRC32
    if config.verify in ("sha256", "ecdsa_p256"):
        flags |= FLAG_HAS_SHA256
    if signing_key is not None:
        flags |= FLAG_SIGNED_ECDSA

    payload = raw
    iv = bytes(16)
    ephemeral_public = bytes(64)
    tlv_size = 0
    if not runtime:
        payload, encoding_flags, iv, ephemeral_public = _encode_payload(raw, config)
        flags |= FLAG_CONTAINER | encoding_flags
        tlv_size = _TLV.size
        tlv_size += _TLV.size + 4 if flags & FLAG_HAS_CRC32 else 0
        tlv_size += _TLV.size + 32 if flags & FLAG_HAS_SHA256 else 0
        tlv_size += _TLV.size + 64 if flags & FLAG_SIGNED_ECDSA else 0
        if config.mode == "overwrite":
            capacity = config.layout.slot1_size - config.layout.slot1_sector_size
            if HEADER_SIZE + len(payload) + tlv_size > capacity:
                raise ValueError(f"container exceeds the {capacity}-byte Slot 1 data area")

    prefix = (IMAGE_MAGIC, HEADER_SIZE, IMAGE_HEADER_VERSION, config.mcu.mcu_id,
              config.product_id, version.encode(), sec_cnt)
    digest = hashlib.sha256(raw).digest()
    raw_signature = bytes(64)
    if signing_key is not None:
        canonical = _PREFIX.pack(*prefix, 0, len(raw), len(raw), 0, load_addr) + digest
        raw_signature = ecdsa_p256_sign(signing_key, hashlib.sha256(canonical).digest())

    header = _PREFIX.pack(*prefix, flags, len(raw), len(payload), tlv_size, load_addr)
    header += digest + raw_signature + iv + ephemeral_public + _WORD.pack(zlib.crc32(raw))
    header += _WORD.pack(zlib.crc32(header)) + bytes(280)
    outer = header + payload
    return outer if runtime else outer + _build_tlvs(outer, flags, signing_key, tlv_size)


def _hex_record(address: int, record_type: int, data: bytes) -> str:
    record = struct.pack(">BHB", len(data), address, record_type) + data
    return ":" + (record + bytes([(-sum(record)) & 0xFF])).hex().upper()


def _intel_hex(segments: list[tuple[int, bytes]]) -> str:
    lines = []
    upper = None
    for address, data in segments:
        offset = 0
        while offset < len(data):
            absolute = address + offset
            page, lower = divmod(absolute, 65536)
            if page != upper:
                lines.append(_hex_record(0, 4, page.to_bytes(2, "big")))
                upper = page
            length = min(16, len(data) - offset, 65536 - lower)
            lines.append(_hex_record(lower, 0, data[offset:offset + length]))
            offset += length
    lines.append(_hex_record(0, 1, b""))
    return "\n".join(lines) + "\n"


def merge(boot: bytes, raw: bytes, config: Config, output: Path, *,
          version: Version = Version(), sec_cnt: int = 0, load_addr: int | None = None) -> None:
    output = Path(output)
    if output.suffix.lower() not in (".bin", ".hex"):
        raise ValueError("factory image output must have a .bin or .hex extension")
    if not 0 < len(boot) <= config.layout.boot_size:
        raise ValueError(f"boot image must contain 1 to {config.layout.boot_size} bytes")
    image = build_image(raw, config, version=version, sec_cnt=sec_cnt, load_addr=load_addr, runtime=True)
    slot0_end = config.layout.slot0_offset + config.layout.slot0_size
    flag_cell = b"\x01" + b"\xff" * 15
    trailer = flag_cell + flag_cell + _WORD.pack(TRAILER_MAGIC) + b"\xff" * 12
    segments = [(0, boot), (config.layout.slot0_offset, image), (slot0_end - len(trailer), trailer)]
    output.parent.mkdir(parents=True, exist_ok=True)
    if output.suffix.lower() == ".hex":
        base = config.mcu.flash_base
        output.write_text(_intel_hex([(base + offset, data) for offset, data in segments]),
                          encoding="ascii", newline="\n")
    else:
        binary = bytearray(b"\xff" * slot0_end)
        for offset, data in segments:
            binary[offset:offset + len(data)] = data
        output.write_bytes(binary)


def export_app(config: Config, out_dir: Path) -> None:
    out_dir = Path(out_dir)
    sources = {
        "chboot_app.c": _PROJECT / "app_sdk/src/chboot_app.c",
        "chboot_app.h": _PROJECT / "app_sdk/include/chboot_app.h",
        "chboot_image.h": _PROJECT / "core/include/chboot_image.h",
        "chboot_error.h": _PROJECT / "core/include/chboot_error.h",
        "chboot_types.h": _PROJECT / "core/include/chboot_types.h",
        "chboot_port.h": _PROJECT / "ports/include/chboot_port.h",
    }
    missing = [str(source) for source in sources.values() if not source.is_file()]
    if missing:
        raise ValueError("application SDK files are missing: " + ", ".join(missing))
    write_app_layout(config, out_dir)
    for name, source in sources.items():
        target = out_dir / name
        if source.resolve() != target.resolve():
            shutil.copyfile(source, target)
    (out_dir / "chboot_config.h").write_text(
        '#ifndef CHBOOT_CONFIG_H\n#define CHBOOT_CONFIG_H\n\n'
        '#include "chboot_app_layout.h"\n\n#endif\n',
        encoding="ascii", newline="\n",
    )
