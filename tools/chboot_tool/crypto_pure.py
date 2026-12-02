"""P-256, HKDF-SHA256 and AES-128-CTR for image tooling."""

import base64
import binascii
import hashlib
import hmac
from pathlib import Path
import secrets


P = 0xFFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF
N = 0xFFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551
B = 0x5AC635D8AA3A93E7B3EBBD55769886BC651D06B0CC53B0F63BCE3C3E27D2604B
G = (
    0x6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296,
    0x4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5,
    1,
)
INFINITY = (0, 1, 0)
ECIES_INFO = b"CHBOOT-ECIES-AES128"

Jacobian = tuple[int, int, int]


def _double(point: Jacobian) -> Jacobian:
    x, y, z = point
    if not z or not y:
        return INFINITY
    delta = z * z % P
    gamma = y * y % P
    beta = x * gamma % P
    alpha = 3 * (x - delta) * (x + delta) % P
    x2 = (alpha * alpha - 8 * beta) % P
    y2 = (alpha * (4 * beta - x2) - 8 * gamma * gamma) % P
    z2 = (2 * y * z) % P
    return x2, y2, z2


def _add(first: Jacobian, second: Jacobian) -> Jacobian:
    x1, y1, z1 = first
    x2, y2, z2 = second
    if not z1:
        return second
    if not z2:
        return first
    zz1 = z1 * z1 % P
    zz2 = z2 * z2 % P
    u1 = x1 * zz2 % P
    u2 = x2 * zz1 % P
    s1 = y1 * z2 * zz2 % P
    s2 = y2 * z1 * zz1 % P
    h = (u2 - u1) % P
    r = (s2 - s1) % P
    if not h:
        return INFINITY if r else _double(first)
    hh = h * h % P
    hhh = h * hh % P
    uhh = u1 * hh % P
    x3 = (r * r - hhh - 2 * uhh) % P
    y3 = (r * (uhh - x3) - s1 * hhh) % P
    z3 = z1 * z2 * h % P
    return x3, y3, z3


def _multiply(scalar: int, point: Jacobian) -> Jacobian:
    result = INFINITY
    for bit in range(scalar.bit_length() - 1, -1, -1):
        result = _double(result)
        if (scalar >> bit) & 1:
            result = _add(result, point)
    return result


def _affine(point: Jacobian) -> tuple[int, int]:
    x, y, z = point
    if not z:
        raise ValueError("P-256 point at infinity")
    inverse = pow(z, -1, P)
    inverse2 = inverse * inverse % P
    return x * inverse2 % P, y * inverse2 * inverse % P


def _encode_int(value: int) -> bytes:
    return value.to_bytes(32, "big")


def _private_scalar(private_key: bytes) -> int:
    if len(private_key) != 32:
        raise ValueError("P-256 private key must be 32 bytes")
    scalar = int.from_bytes(private_key, "big")
    if not 1 <= scalar < N:
        raise ValueError("P-256 private scalar out of range")
    return scalar


def _public_point(public_key: bytes) -> Jacobian:
    if len(public_key) != 64:
        raise ValueError("P-256 public key must be 64 bytes")
    x = int.from_bytes(public_key[:32], "big")
    y = int.from_bytes(public_key[32:], "big")
    if not (0 <= x < P and 0 <= y < P) or (y * y - x * x * x + 3 * x - B) % P:
        raise ValueError("invalid P-256 public point")
    return x, y, 1


def p256_public_key(private_key: bytes) -> bytes:
    x, y = _affine(_multiply(_private_scalar(private_key), G))
    return _encode_int(x) + _encode_int(y)


def p256_keygen() -> tuple[bytes, bytes]:
    private_key = _encode_int(secrets.randbelow(N - 1) + 1)
    return private_key, p256_public_key(private_key)


def _rfc6979(private_key: bytes, digest_value: int):
    key = bytes(32)
    value = b"\x01" * 32
    seed = private_key + _encode_int(digest_value % N)
    for separator in (b"\x00", b"\x01"):
        key = hmac.digest(key, value + separator + seed, "sha256")
        value = hmac.digest(key, value, "sha256")
    while True:
        value = hmac.digest(key, value, "sha256")
        candidate = int.from_bytes(value, "big")
        if 1 <= candidate < N:
            yield candidate
        key = hmac.digest(key, value + b"\x00", "sha256")
        value = hmac.digest(key, value, "sha256")


def ecdsa_p256_sign(private_key: bytes, digest: bytes) -> bytes:
    scalar = _private_scalar(private_key)
    if len(digest) != 32:
        raise ValueError("ECDSA requires a 32-byte SHA-256 digest")
    digest_value = int.from_bytes(digest, "big")
    for nonce in _rfc6979(private_key, digest_value):
        x, _ = _affine(_multiply(nonce, G))
        r = x % N
        s = pow(nonce, -1, N) * (digest_value + r * scalar) % N
        if r and s:
            return _encode_int(r) + _encode_int(s)


def ecdsa_p256_verify(public_key: bytes, digest: bytes, signature: bytes) -> bool:
    if len(digest) != 32 or len(signature) != 64:
        return False
    r = int.from_bytes(signature[:32], "big")
    s = int.from_bytes(signature[32:], "big")
    if not (1 <= r < N and 1 <= s < N):
        return False
    try:
        point = _public_point(public_key)
        inverse = pow(s, -1, N)
        u1 = int.from_bytes(digest, "big") * inverse % N
        u2 = r * inverse % N
        x, _ = _affine(_add(_multiply(u1, G), _multiply(u2, point)))
    except ValueError:
        return False
    return x % N == r


def ecdh_p256(private_key: bytes, peer_public_key: bytes) -> bytes:
    point = _multiply(_private_scalar(private_key), _public_point(peer_public_key))
    x, _ = _affine(point)
    return _encode_int(x)


def hkdf_sha256(ikm: bytes, salt: bytes, info: bytes, length: int) -> bytes:
    if not 0 <= length <= 255 * 32:
        raise ValueError("HKDF-SHA256 output length out of range")
    prk = hmac.digest(salt or bytes(32), ikm, "sha256")
    output = bytearray()
    block = b""
    for counter in range(1, (length + 31) // 32 + 1):
        block = hmac.digest(prk, block + info + bytes([counter]), "sha256")
        output.extend(block)
    return bytes(output[:length])


def ecies_p256_derive_key(private_key: bytes, peer_public_key: bytes, iv: bytes) -> bytes:
    if len(iv) != 16:
        raise ValueError("ECIES IV must be 16 bytes")
    return hkdf_sha256(ecdh_p256(private_key, peer_public_key), iv, ECIES_INFO, 16)


_EC_PUBLIC_KEY = bytes.fromhex("2a8648ce3d0201")
_PRIME256V1 = bytes.fromhex("2a8648ce3d030107")


class _Der:
    def __init__(self, data: bytes):
        self.data = data

    def take(self, tag: int) -> bytes:
        if len(self.data) < 2 or self.data[0] != tag:
            raise ValueError(f"expected DER tag 0x{tag:02x}")
        length = self.data[1]
        start = 2
        if length >= 128:
            count = length & 0x7F
            if not count or count > 4 or len(self.data) < start + count or self.data[start] == 0:
                raise ValueError("invalid DER length")
            length = int.from_bytes(self.data[start:start + count], "big")
            if length < 128:
                raise ValueError("non-minimal DER length")
            start += count
        end = start + length
        if end > len(self.data):
            raise ValueError("truncated DER value")
        value = self.data[start:end]
        self.data = self.data[end:]
        return value

    def child(self, tag: int) -> "_Der":
        return _Der(self.take(tag))

    def at(self, tag: int) -> bool:
        return self.data.startswith(bytes([tag]))

    def end(self) -> None:
        if self.data:
            raise ValueError("trailing DER fields")


def _der_value(tag: int, value: bytes) -> bytes:
    length = len(value)
    if length < 128:
        encoded_length = bytes([length])
    else:
        size = (length.bit_length() + 7) // 8
        encoded_length = bytes([0x80 | size]) + length.to_bytes(size, "big")
    return bytes([tag]) + encoded_length + value


def _der_sequence(data: bytes) -> _Der:
    reader = _Der(data)
    sequence = reader.child(0x30)
    reader.end()
    return sequence


def _pem_data(data: bytes) -> tuple[bytes, bytes | None]:
    if not data.lstrip().startswith(b"-----BEGIN "):
        return data, None
    lines = data.strip().splitlines()
    label = lines[0].removeprefix(b"-----BEGIN ").removesuffix(b"-----")
    if len(lines) < 3 or lines[0] != b"-----BEGIN " + label + b"-----":
        raise ValueError("invalid PEM header")
    if lines[-1] != b"-----END " + label + b"-----":
        raise ValueError("invalid PEM footer")
    try:
        return base64.b64decode(b"".join(line.strip() for line in lines[1:-1]), validate=True), label
    except binascii.Error as exc:
        raise ValueError("invalid PEM base64") from exc


def _pem_encode(label: bytes, payload: bytes) -> bytes:
    body = base64.b64encode(payload)
    lines = [b"-----BEGIN " + label + b"-----"]
    lines.extend(body[i:i + 64] for i in range(0, len(body), 64))
    lines.append(b"-----END " + label + b"-----")
    return b"\n".join(lines) + b"\n"


def _expect_curve(reader: _Der) -> None:
    if reader.take(0x06) != _PRIME256V1:
        raise ValueError("expected prime256v1 curve")
    reader.end()


def _read_algorithm(reader: _Der) -> None:
    algorithm = reader.child(0x30)
    if algorithm.take(0x06) != _EC_PUBLIC_KEY:
        raise ValueError("expected id-ecPublicKey algorithm")
    _expect_curve(algorithm)


def _point_bit_string(data: bytes) -> bytes:
    if len(data) == 66 and data.startswith(b"\x00\x04"):
        key = data[2:]
    elif len(data) == 34 and data[0] == 0 and data[1] in (2, 3):
        x = int.from_bytes(data[2:], "big")
        y = pow((x * x * x - 3 * x + B) % P, (P + 1) // 4, P)
        if (y & 1) != (data[1] & 1):
            y = P - y
        key = data[2:] + _encode_int(y)
    else:
        raise ValueError("invalid SEC1 public point encoding")
    _public_point(key)
    return key


def _read_sec1(reader: _Der, curve_known: bool) -> bytes:
    key = reader.take(0x04)
    _private_scalar(key)
    if reader.at(0xA0):
        _expect_curve(reader.child(0xA0))
        curve_known = True
    if not curve_known:
        raise ValueError("SEC1 private key does not identify its curve")
    if reader.at(0xA1):
        public = reader.child(0xA1)
        if _point_bit_string(public.take(0x03)) != p256_public_key(key):
            raise ValueError("public point does not match private key")
        public.end()
    reader.end()
    return key


def decode_private_key(data: bytes) -> bytes:
    der, label = _pem_data(data)
    reader = _der_sequence(der)
    version = reader.take(0x02)
    if version == b"\x01" and label in (None, b"EC PRIVATE KEY"):
        return _read_sec1(reader, curve_known=False)
    if version == b"\x00" and label in (None, b"PRIVATE KEY"):
        _read_algorithm(reader)
        sec1 = _der_sequence(reader.take(0x04))
        if sec1.take(0x02) != b"\x01":
            raise ValueError("invalid EC private key version")
        if reader.at(0xA0):
            reader.take(0xA0)
        reader.end()
        return _read_sec1(sec1, curve_known=True)
    raise ValueError("expected an unencrypted SEC1 or PKCS#8 private key")


def decode_public_key(data: bytes) -> bytes:
    der, label = _pem_data(data)
    if label not in (None, b"PUBLIC KEY"):
        raise ValueError("expected a SubjectPublicKeyInfo public key")
    reader = _der_sequence(der)
    _read_algorithm(reader)
    key = _point_bit_string(reader.take(0x03))
    reader.end()
    return key


def encode_private_key(private_key: bytes, *, pem: bool = True) -> bytes:
    public_key = p256_public_key(private_key)
    content = _der_value(0x02, b"\x01") + _der_value(0x04, private_key)
    content += _der_value(0xA0, _der_value(0x06, _PRIME256V1))
    content += _der_value(0xA1, _der_value(0x03, b"\x00\x04" + public_key))
    der = _der_value(0x30, content)
    return _pem_encode(b"EC PRIVATE KEY", der) if pem else der


def encode_public_key(public_key: bytes, *, pem: bool = True) -> bytes:
    _public_point(public_key)
    algorithm = _der_value(0x30, _der_value(0x06, _EC_PUBLIC_KEY) + _der_value(0x06, _PRIME256V1))
    der = _der_value(0x30, algorithm + _der_value(0x03, b"\x00\x04" + public_key))
    return _pem_encode(b"PUBLIC KEY", der) if pem else der


def load_private_key(path: Path) -> bytes:
    try:
        return decode_private_key(path.read_bytes())
    except ValueError as exc:
        raise ValueError(f"{path}: {exc}") from exc


def load_public_key(path: Path) -> bytes:
    data = path.read_bytes()
    try:
        der, label = _pem_data(data)
        if label in (b"EC PRIVATE KEY", b"PRIVATE KEY") or (
            label is None and _der_sequence(der).at(0x02)
        ):
            return p256_public_key(decode_private_key(data))
        return decode_public_key(data)
    except ValueError as exc:
        raise ValueError(f"{path}: {exc}") from exc


def load_aes128_key(path: Path) -> bytes:
    data = path.read_bytes()
    if len(data) == 16:
        return data
    try:
        text = data.strip()
        if len(text) == 32:
            return binascii.unhexlify(text)
    except binascii.Error:
        pass
    raise ValueError(f"{path}: AES-128 key must be 16 raw bytes or 32 hexadecimal digits")


_SBOX = bytes.fromhex(
    "637c777bf26b6fc53001672bfed7ab76"
    "ca82c97dfa5947f0add4a2af9ca472c0"
    "b7fd9326363ff7cc34a5e5f171d83115"
    "04c723c31896059a071280e2eb27b275"
    "09832c1a1b6e5aa0523bd6b329e32f84"
    "53d100ed20fcb15b6acbbe394a4c58cf"
    "d0efaafb434d338545f9027f503c9fa8"
    "51a3408f929d38f5bcb6da2110fff3d2"
    "cd0c13ec5f974417c4a77e3d645d1973"
    "60814fdc222a908846eeb814de5e0bdb"
    "e0323a0a4906245cc2d3ac629195e479"
    "e7c8376d8dd54ea96c56f4ea657aae08"
    "ba78252e1ca6b4c6e8dd741f4bbd8b8a"
    "703eb5664803f60e613557b986c11d9e"
    "e1f8981169d98e949b1e87e9ce5528df"
    "8ca1890dbfe6426841992d0fb054bb16"
)
_SHIFT_ROWS = (0, 5, 10, 15, 4, 9, 14, 3, 8, 13, 2, 7, 12, 1, 6, 11)
_DOUBLE = bytes((value << 1) ^ (0x11B if value & 0x80 else 0) for value in range(256))


def _aes128_schedule(key: bytes) -> bytes:
    if len(key) != 16:
        raise ValueError("AES-128 key must be 16 bytes")
    schedule = bytearray(key)
    rcon = 1
    for offset in range(16, 176, 4):
        word = schedule[-4:]
        if offset % 16 == 0:
            word = bytearray(_SBOX[value] for value in word[1:] + word[:1])
            word[0] ^= rcon
            rcon = _DOUBLE[rcon]
        schedule.extend(old ^ new for old, new in zip(schedule[offset - 16:offset - 12], word))
    return bytes(schedule)


def _aes128_block(schedule: bytes, block: bytes) -> bytes:
    state = [a ^ b for a, b in zip(block, schedule)]
    for round_offset in range(16, 176, 16):
        state = [_SBOX[state[i]] for i in _SHIFT_ROWS]
        if round_offset != 160:
            for col in range(0, 16, 4):
                a, b, c, d = state[col:col + 4]
                mix = a ^ b ^ c ^ d
                state[col] = a ^ mix ^ _DOUBLE[a ^ b]
                state[col + 1] = b ^ mix ^ _DOUBLE[b ^ c]
                state[col + 2] = c ^ mix ^ _DOUBLE[c ^ d]
                state[col + 3] = d ^ mix ^ _DOUBLE[d ^ a]
        state = [a ^ b for a, b in zip(state, schedule[round_offset:round_offset + 16])]
    return bytes(state)


def aes128_ctr_crypt(key: bytes, iv: bytes, data: bytes) -> bytes:
    if len(iv) != 16:
        raise ValueError("AES-CTR counter must be 16 bytes")
    schedule = _aes128_schedule(key)
    counter = int.from_bytes(iv, "big")
    mask = (1 << 128) - 1
    output = bytearray()
    for offset in range(0, len(data), 16):
        keystream = _aes128_block(schedule, counter.to_bytes(16, "big"))
        output.extend(a ^ b for a, b in zip(data[offset:offset + 16], keystream))
        counter = (counter + 1) & mask
    return bytes(output)
