"""Build and run the host interoperability checks with temporary binary vectors."""

import argparse
import hashlib
from pathlib import Path
import shutil
import struct
import subprocess
from tempfile import TemporaryDirectory
import zlib

from tools.chboot_tool import compress_pure, crypto_pure


PROJECT = Path(__file__).resolve().parents[2]


def write_vectors(path: Path) -> None:
    sign_private = hashlib.sha256(b"CHBoot interoperability signing").digest()
    recipient_private = hashlib.sha256(b"CHBoot interoperability recipient").digest()
    ephemeral_private = hashlib.sha256(b"CHBoot interoperability ephemeral").digest()
    recipient_public = crypto_pure.p256_public_key(recipient_private)
    literals = hashlib.shake_256(b"CLZ4 literal block").digest(4096)
    pattern = literals + b"\xa5" * 4096 + literals + bytes(range(256)) * 16
    payloads = (b"", b"\x91", literals, literals + b"\x91", pattern * 2,
                hashlib.shake_256(b"CHBoot full size data").digest(32768))

    with path.open("wb") as stream:
        stream.write(bytes([len(payloads)]))
        stream.write(crypto_pure.p256_public_key(sign_private))
        stream.write(recipient_private)
        stream.write(crypto_pure.p256_public_key(ephemeral_private))
        for index, raw in enumerate(payloads):
            iv = bytes([index]) * 14 + b"\xff\xfe"
            key = crypto_pure.ecies_p256_derive_key(ephemeral_private, recipient_public, iv)
            digest = hashlib.sha256(raw).digest()
            signature = crypto_pure.ecdsa_p256_sign(sign_private, digest)
            cipher = crypto_pure.aes128_ctr_crypt(key, iv, raw)
            clz4 = compress_pure.lz4_compress(raw)
            lzma = compress_pure.lzma_compress(raw)
            stream.write(struct.pack("<4I", len(raw), len(clz4), len(lzma), zlib.crc32(raw)))
            for data in (iv, key, digest, signature, raw, cipher, clz4, lzma):
                stream.write(data)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", help="C compiler (defaults to gcc or cc on PATH)")
    args = parser.parse_args()
    cc = args.cc or shutil.which("gcc") or shutil.which("cc")
    if cc is None:
        parser.error("no C compiler found on PATH; specify --cc")
    sources = [Path(__file__).with_name("test_crypto_compress.c").resolve()]
    includes = []
    for module in ("crypto", "compress"):
        sources.extend(sorted((PROJECT / module).glob("chboot_*.c")))
        includes.extend(("-I", str(PROJECT / module / "include")))
    includes.extend(("-I", str(PROJECT / "core/include")))

    with TemporaryDirectory(prefix="chboot-interop-") as temporary:
        output = Path(temporary)
        vectors = output / "vectors.bin"
        executable = output / "test_crypto_compress.exe"
        write_vectors(vectors)
        build = subprocess.run(
            [cc, "-std=c99", "-Wall", "-Wextra", "-Werror", "-O2",
             *includes, *map(str, sources), "-o", str(executable)],
            cwd=PROJECT, timeout=60,
        )
        print(f"C build exit code {build.returncode}", flush=True)
        if build.returncode != 0:
            return build.returncode
        result = subprocess.run([str(executable), str(vectors)], cwd=output, timeout=60)
        print(f"C interoperability exit code {result.returncode}", flush=True)
        return result.returncode


if __name__ == "__main__":
    raise SystemExit(main())
