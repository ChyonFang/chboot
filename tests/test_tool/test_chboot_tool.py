import hashlib
import hmac
import lzma
from pathlib import Path
import re
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest
import zlib

from tools.chboot_tool import compress_pure, crypto_pure
from tools.chboot_tool.mcu_db import get_mcu


PROJECT = Path(__file__).resolve().parents[2]
DEV_KEYS = ("dev_sign_ecdsa.pem", "dev_enc_ecies.pem", "dev_aes128.key")
FIRMWARE = (bytes(range(251)) * 132)[:32769]
HEADER_SIZE = 512
SLOT0_OFFSET = 0x8000
SLOT0_END = 0x3A000
APP_ORIGIN = 0x8200
METADATA = ("--version", "3.14.159+26535", "--sec-cnt", "0x1234")


class CryptoTests(unittest.TestCase):
    def test_ecdsa_p256_rfc6979(self):
        private = bytes.fromhex("c9afa9d845ba75166b5c215767b1d6934e50c3db36e89b127b8a622b120f6721")
        public = bytes.fromhex(
            "60fed4ba255a9d31c961eb74c6356d68c049b8923b61fa6ce669622e60f29fb6"
            "7903fe1008b8bc99a41ae9e95628bc64f2f1b20c2d7e9f5177a3c294d4462299"
        )
        signature = bytes.fromhex(
            "efd48b2aacb6a8fd1140dd9cd45e81d69d2c877b56aaf991c34d0ea84eaf3716"
            "f7cb1c942d657c41d436c7a1b6e29f65f3e900dbb9aff4064dc4ab2f843acda8"
        )
        digest = hashlib.sha256(b"sample").digest()
        self.assertEqual(crypto_pure.p256_public_key(private), public)
        self.assertEqual(crypto_pure.ecdsa_p256_sign(private, digest), signature)
        self.assertTrue(crypto_pure.ecdsa_p256_verify(public, digest, signature))
        changed = signature[:-1] + bytes([signature[-1] ^ 1])
        self.assertFalse(crypto_pure.ecdsa_p256_verify(public, digest, changed))
        self.assertFalse(crypto_pure.ecdsa_p256_verify(public, digest, signature[:-1]))
        self.assertFalse(crypto_pure.ecdsa_p256_verify(public, bytes(32), signature))

    def test_ecies_p256_derives_same_key_on_both_sides(self):
        recipient = (1).to_bytes(32, "big")
        ephemeral = (2).to_bytes(32, "big")
        recipient_public = crypto_pure.p256_public_key(recipient)
        ephemeral_public = crypto_pure.p256_public_key(ephemeral)
        shared = bytes.fromhex("7cf27b188d034f7e8a52380304b51ac3c08969e277f21b35a60b48fc47669978")
        iv = bytes(range(16))
        prk = hmac.digest(iv, shared, "sha256")
        key = hmac.digest(prk, b"CHBOOT-ECIES-AES128\x01", "sha256")[:16]
        self.assertEqual(crypto_pure.ecdh_p256(recipient, ephemeral_public), shared)
        self.assertEqual(crypto_pure.ecies_p256_derive_key(recipient, ephemeral_public, iv), key)
        self.assertEqual(crypto_pure.ecies_p256_derive_key(ephemeral, recipient_public, iv), key)
        with self.assertRaisesRegex(ValueError, "invalid P-256 public point"):
            crypto_pure.ecies_p256_derive_key(recipient, bytes(64), iv)

    def test_p256_accepts_zero_affine_x(self):
        y = pow(crypto_pure.B, (crypto_pure.P + 1) // 4, crypto_pure.P)
        point = bytes(32) + y.to_bytes(32, "big")
        private = (1).to_bytes(32, "big")
        self.assertEqual(crypto_pure.ecdh_p256(private, point), bytes(32))

    def test_aes128_ctr_sp800_38a(self):
        key = bytes.fromhex("2b7e151628aed2a6abf7158809cf4f3c")
        iv = bytes.fromhex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff")
        plain = bytes.fromhex(
            "6bc1bee22e409f96e93d7e117393172a"
            "ae2d8a571e03ac9c9eb76fac45af8e51"
            "30c81c46a35ce411e5fbc1191a0a52ef"
            "f69f2445df4f9b17ad2b417be66c3710"
        )
        cipher = bytes.fromhex(
            "874d6191b620e3261bef6864990db6ce"
            "9806f66b7970fdff8617187bb9fffdff"
            "5ae4df3edbd5d35e5b4f09020db03eab"
            "1e031dda2fbe03d1792170a0f3009cee"
        )
        for size in (0, 1, 15, 16, 17, 63, 64):
            with self.subTest(size=size):
                self.assertEqual(crypto_pure.aes128_ctr_crypt(key, iv, plain[:size]), cipher[:size])
                self.assertEqual(crypto_pure.aes128_ctr_crypt(key, iv, cipher[:size]), plain[:size])


class CompressionTests(unittest.TestCase):
    def test_clz4_frame_has_raw_and_compressed_blocks(self):
        literal = hashlib.shake_256(b"CLZ4 literal block").digest(4096)
        data = literal + b"z" * 4096 + b"tail"
        encoded = compress_pure.lz4_compress(data)
        self.assertEqual(struct.unpack_from("<4sI", encoded), (b"CLZ4", len(data)))
        self.assertEqual(struct.unpack_from("<HH", encoded, 8), (0x9000, 4096))
        self.assertEqual(encoded[12:4108], literal)
        packed_size, raw_size = struct.unpack_from("<HH", encoded, 4108)
        self.assertEqual(raw_size, 4096)
        self.assertTrue(0 < packed_size < raw_size)
        self.assertEqual(encoded[4112 + packed_size:], b"\x04\x80\x04\x00tail\x00\x00\x00\x00")
        self.assertEqual(compress_pure.lz4_decompress(encoded), data)

    def test_clz4_roundtrip(self):
        for size in (0, 1, 4095, 4096, 4097, 32768):
            with self.subTest(size=size):
                data = FIRMWARE[:size]
                self.assertEqual(compress_pure.lz4_decompress(compress_pure.lz4_compress(data)), data)

    def test_clz4_rejects_invalid_framing(self):
        encoded = compress_pure.lz4_compress(FIRMWARE)
        for data in (b"X" + encoded[1:], encoded[:-1], encoded + b"\x00"):
            with self.assertRaises(ValueError):
                compress_pure.lz4_decompress(data)

    def test_lzma_header_and_raw_stream(self):
        filters = [{"id": lzma.FILTER_LZMA1, "dict_size": 16384, "lc": 3, "lp": 0, "pb": 2}]
        for size in (0, 1, 16383, 16384, 16385, 32768):
            with self.subTest(size=size):
                data = FIRMWARE[:size]
                encoded = compress_pure.lzma_compress(data)
                self.assertEqual(struct.unpack("<BIQ", encoded[:13]), (0x5D, 16384, size))
                self.assertEqual(lzma.decompress(encoded[13:], format=lzma.FORMAT_RAW, filters=filters), data)
                self.assertEqual(compress_pure.lzma_decompress(encoded), data)

    def test_lzma_rejects_invalid_framing(self):
        encoded = compress_pure.lzma_compress(FIRMWARE)
        for data in (b"\xff" + encoded[1:], encoded[:-1], encoded + b"\x00"):
            with self.assertRaises(ValueError):
                compress_pure.lzma_decompress(data)


def read_macros(header):
    return dict(re.findall(r"^#define (\w+) (.+)$", header.read_text(encoding="ascii"), re.MULTILINE))


class CommandTests(unittest.TestCase):
    def setUp(self):
        self.temp = Path(self.enterContext(TemporaryDirectory()))
        self.config = self.temp / "board.toml"
        self.app = self.temp / "app.bin"
        self.app.write_bytes(FIRMWARE)
        self.keys = self.temp / "keys"
        self.keys.mkdir()
        for name in DEV_KEYS:
            (self.keys / name).write_bytes((PROJECT / "keys" / name).read_bytes())

    def run_tool(self, *args, expected=0):
        result = subprocess.run(
            [sys.executable, "-B", "-m", "tools.chboot_tool", *map(str, args)],
            cwd=PROJECT, capture_output=True, text=True, timeout=30,
        )
        self.assertEqual(result.returncode, expected, result.stderr)
        return result

    def write_config(self, *, verify="ecdsa_p256", encrypt="none", compression="none",
                     key="dev_enc_ecies.pem", slot0="200K", slot1="200K", medium="internal_flash"):
        self.config.write_text(f'''[target]
mcu = "CH585M"
product_id = 0x58500001

[partition]
mode = "swap"
boot_size = "32K"
slot0_size = "{slot0}"
slot1_size = "{slot1}"
slot1_medium = "{medium}"
scratch_size = "8K"

[security]
allow_dev_keys = true
verify_mode = "{verify}"
sign_private_key = "keys/dev_sign_ecdsa.pem"
encrypt_mode = "{encrypt}"
encrypt_key_source = "keys/{key}"

[compression]
enable = {str(compression != "none").lower()}
algorithm = "{compression}"

[dfu_trigger]
gpio_enable = true
gpio_pin = "PB16"

[transport.uart]
tx_pin = "PA9"
rx_pin = "PA8"

[user]
status_led_pin = "PA0"
error_led_pin = "PA1"
status_led_active_low = true
framed_uart = false
sample_interval_ms = 125
trim = -3
board_label = 'Rev "B"'
''', encoding="ascii")

    def test_keygen_pem_and_der_roundtrip(self):
        output = self.temp / "provisioning"
        self.run_tool("keygen", "--out-dir", output)
        self.assertEqual({path.name for path in output.iterdir()}, {
            "sign_ecdsa.priv.pem", "sign_ecdsa.pub.pem", "enc_ecies.priv.pem", "enc_ecies.pub.pem",
            "aes128.priv.key",
        })
        for name in ("sign_ecdsa", "enc_ecies"):
            with self.subTest(name=name):
                private_path = output / f"{name}.priv.pem"
                public_path = output / f"{name}.pub.pem"
                private = crypto_pure.load_private_key(private_path)
                public = crypto_pure.load_public_key(public_path)
                self.assertEqual(crypto_pure.p256_public_key(private), public)
                self.assertEqual(crypto_pure.load_public_key(private_path), public)
                for pem in (False, True):
                    self.assertEqual(crypto_pure.decode_private_key(crypto_pure.encode_private_key(private, pem=pem)),
                                     private)
                    self.assertEqual(crypto_pure.decode_public_key(crypto_pure.encode_public_key(public, pem=pem)),
                                     public)
        self.assertEqual(len(crypto_pure.load_aes128_key(output / "aes128.priv.key")), 16)

    def test_keygen_development_matches_bundled_keys(self):
        output = self.temp / "development"
        self.run_tool("keygen", "--development", "--out-dir", output)
        self.assertEqual({path.name for path in output.iterdir()}, set(DEV_KEYS))
        for name in DEV_KEYS:
            with self.subTest(name=name):
                self.assertEqual((output / name).read_text(encoding="ascii"),
                                 (self.keys / name).read_text(encoding="ascii"))

    def test_keygen_preserves_existing_keys_on_collision(self):
        output = self.temp / "provisioning"
        output.mkdir()
        existing = output / "sign_ecdsa.pub.pem"
        existing.write_bytes(b"existing public key")
        self.run_tool("keygen", "--out-dir", output, expected=1)
        self.assertEqual(list(output.iterdir()), [existing])
        self.assertEqual(existing.read_bytes(), b"existing public key")

    def assert_app_layout(self, output):
        macros = read_macros(output / "chboot_app_layout.h")
        self.assertEqual(macros["CHBOOT_APP_LOAD_ADDR"], "0x00008200U")
        self.assertEqual(macros["CHBOOT_APP_MAX_SIZE"], "200192U")
        self.assertEqual(macros["CHBOOT_SLOT0_OFFSET"], "32768U")
        linker = (output / "app_linker.ld").read_text(encoding="ascii")
        self.assertIn("FLASH (rx)  : ORIGIN = 0x00008200, LENGTH = 0x30E00", linker)
        self.assertIn("SHARED (rw) : ORIGIN = 0x2001FFE0, LENGTH = 0x20", linker)

    def test_codegen_target_layout_and_user_macros(self):
        mcu = get_mcu("CH585M")
        self.assertEqual((mcu.march, mcu.mabi), ("rv32imc_zba_zbb_zbc_zbs_xw", "ilp32"))
        self.write_config(encrypt="ecies_p256", compression="lzma")
        output = self.temp / "generated"
        result = self.run_tool("codegen", "--config", self.config, "--out-dir", output)
        self.assertEqual(result.stderr, "")
        macros = read_macros(output / "chboot_config.h")
        expected = {
            "CHBOOT_MCU_MARCH": '"rv32imc_zba_zbb_zbc_zbs_xw"',
            "CHBOOT_MCU_MABI": '"ilp32"',
            "CHBOOT_DFU_GPIO_PIN": "0x0110U",
            "CHBOOT_TRANS_UART_TX_PIN": "0x0009U",
            "CHBOOT_TRANS_UART_RX_PIN": "0x0008U",
            "CHBOOT_EXT_FLASH_CS_PIN": "0x000CU",
            "CHBOOT_USER_STATUS_LED_PIN": "0x0000U",
            "CHBOOT_USER_ERROR_LED_PIN": "0x0001U",
            "CHBOOT_USER_STATUS_LED_ACTIVE_LOW": "1",
            "CHBOOT_USER_FRAMED_UART": "0",
            "CHBOOT_USER_SAMPLE_INTERVAL_MS": "125U",
            "CHBOOT_USER_TRIM": "-3",
            "CHBOOT_USER_BOARD_LABEL": r'"Rev \"B\""',
            "CHBOOT_LZMA_DICT_SIZE": "16384U",
        }
        self.assertEqual({name: macros[name] for name in expected}, expected)
        linker = (output / "chboot_linker.ld").read_text(encoding="ascii")
        self.assertIn("FLASH (rx)  : ORIGIN = 0x00000000, LENGTH = 0x8000", linker)
        self.assertIn("? __chboot_stack_size : 8192;", linker)
        self.assert_app_layout(output / "app_export")

        key_header = (output / "chboot_keys.h").read_text(encoding="ascii")
        key_source = (output / "chboot_keys.c").read_text(encoding="ascii")
        for name, key in (
            ("g_chboot_sign_pubkey", crypto_pure.load_public_key(self.keys / DEV_KEYS[0])),
            ("g_chboot_enc_key", crypto_pure.load_private_key(self.keys / DEV_KEYS[1])),
        ):
            self.assertIn(f"extern const uint8_t {name}[{len(key)}];", key_header)
            array = re.search(rf"const uint8_t {name}\[{len(key)}\] = \{{([^}}]+)\}};", key_source)
            self.assertIsNotNone(array, name)
            self.assertEqual(bytes.fromhex("".join(re.findall(r"0x([0-9A-F]{2})", array[1]))), key)

    def test_codegen_warns_on_rom_isp_pin(self):
        self.write_config(slot0="24K", slot1="24K")
        board = self.config.read_text(encoding="ascii").replace('"PB16"', '"PB22"')
        output = self.temp / "generated"
        for mcu, enabled, warns in (
            ("CH585M", True, True),
            ("CH582M", True, True),
            ("CH592F", True, True),
            ("CH585M", False, False),
            ("CH32V307VCT6", True, False),
        ):
            with self.subTest(mcu=mcu, enabled=enabled):
                config = board.replace("CH585M", mcu).replace(
                    "gpio_enable = true", f"gpio_enable = {str(enabled).lower()}")
                self.config.write_text(config, encoding="ascii")
                result = self.run_tool("codegen", "--config", self.config, "--out-dir", output)
                if warns:
                    self.assertIn("PB22, WCH's default ROM ISP boot pin", result.stderr)
                    self.assertIn("power-on reset unless disabled in User Option Bytes", result.stderr)
                else:
                    self.assertEqual(result.stderr, "")

    def test_codegen_defaults_to_pb16_for_ch585(self):
        self.write_config()
        board = self.config.read_text(encoding="ascii").replace('gpio_pin = "PB16"\n', "")
        self.config.write_text(board, encoding="ascii")
        output = self.temp / "generated"
        result = self.run_tool("codegen", "--config", self.config, "--out-dir", output)
        self.assertEqual(result.stderr, "")
        self.assertEqual(read_macros(output / "chboot_config.h")["CHBOOT_DFU_GPIO_PIN"], "0x0110U")

    def test_codegen_rejects_flash_partition_overflow(self):
        for medium, size, message in (
            ("internal_flash", "208K", "internal flash partitions exceed capacity"),
            ("external_spi_flash", "3M", "Slot 1 exceeds external flash capacity"),
        ):
            with self.subTest(medium=medium):
                self.write_config(slot0="208K", slot1=size, medium=medium)
                output = self.temp / "generated"
                self.assertIn(message, self.run_tool("codegen", "--config", self.config,
                                                     "--out-dir", output, expected=1).stderr)
                self.assertFalse(output.exists())

    def test_codegen_rejects_invalid_user_pin(self):
        self.write_config()
        board = self.config.read_text(encoding="ascii").replace('"PA0"', '"PA32"')
        self.config.write_text(board, encoding="ascii")
        self.assertIn("invalid GPIO pin 'PA32'", self.run_tool(
            "codegen", "--config", self.config, "--out-dir", self.temp / "generated", expected=1,
        ).stderr)

    def test_codegen_guards_development_key_paths_and_material(self):
        self.write_config(encrypt="ecies_p256")
        board = self.config.read_text(encoding="ascii").replace("allow_dev_keys = true\n", "")
        output = self.temp / "generated"
        self.config.write_text(board, encoding="ascii")
        self.assertIn("development key", self.run_tool(
            "codegen", "--config", self.config, "--out-dir", output, expected=1,
        ).stderr)
        self.assertFalse(output.exists())

        self.run_tool("keygen", "--out-dir", self.keys)
        provisioned = board.replace(DEV_KEYS[0], "sign_ecdsa.priv.pem")
        production = provisioned.replace(DEV_KEYS[1], "enc_ecies.priv.pem")
        self.config.write_text(production, encoding="ascii")
        self.run_tool("codegen", "--config", self.config, "--out-dir", output)

        sign_pub = crypto_pure.load_public_key(self.keys / DEV_KEYS[0])
        (self.keys / "product_sign.der").write_bytes(crypto_pure.encode_public_key(sign_pub, pem=False))
        (self.keys / "product_aes.key").write_bytes(crypto_pure.load_aes128_key(self.keys / DEV_KEYS[2]))
        for guarded in (
            production.replace('sign_private_key = "keys/sign_ecdsa.priv.pem"',
                               'sign_public_key = "keys/product_sign.der"'),
            production.replace("ecies_p256", "aes128_ctr_psk").replace("enc_ecies.priv.pem", "product_aes.key"),
        ):
            with self.subTest(config=guarded):
                self.config.write_text(guarded, encoding="ascii")
                self.assertIn("development key", self.run_tool(
                    "codegen", "--config", self.config, "--out-dir", output, expected=1,
                ).stderr)

    def test_codegen_checks_stack_reservation_and_ram_budget(self):
        self.write_config(compression="lzma")
        board = self.config.read_text(encoding="ascii")
        output = self.temp / "generated"
        for size, message in (("16K", ""), ("15", "positive multiple of 16"),
                              ("96K", "estimated RAM use")):
            with self.subTest(size=size):
                self.config.write_text(board.replace("[target]", f'[target]\nstack_size = "{size}"'),
                                       encoding="ascii")
                result = self.run_tool("codegen", "--config", self.config, "--out-dir", output,
                                       expected=int(bool(message)))
                if message:
                    self.assertIn(message, result.stderr)
                else:
                    linker = (output / "chboot_linker.ld").read_text(encoding="ascii")
                    self.assertIn("? __chboot_stack_size : 16384;", linker)

    def assert_image(self, image, flags):
        self.assertEqual(struct.unpack_from("<IHHII", image), (0x42484396, 512, 1, 0x05854D00, 0x58500001))
        self.assertEqual(struct.unpack_from("<BBHII", image, 16), (3, 14, 159, 26535, 0x1234))
        actual_flags, raw_size, payload_size, tlv_size, load_addr = struct.unpack_from("<5I", image, 28)
        self.assertEqual((actual_flags, raw_size, load_addr), (flags, len(FIRMWARE), APP_ORIGIN))
        payload_end = HEADER_SIZE + payload_size
        self.assertEqual(len(image), payload_end + tlv_size)
        header = image[:HEADER_SIZE]
        digest = hashlib.sha256(FIRMWARE).digest()
        self.assertEqual(header[48:80], digest)
        self.assertEqual(struct.unpack_from("<II", header, 224), (zlib.crc32(FIRMWARE), zlib.crc32(header[:228])))
        self.assertEqual(header[232:], bytes(280))
        if not flags & 2:
            self.assertEqual(header[160:224], bytes(64))
        if not flags & 3:
            self.assertEqual(header[144:160], bytes(16))

        public = None
        if flags & 0x10:
            public = crypto_pure.load_public_key(self.keys / DEV_KEYS[0])
            canonical = header[:28] + struct.pack("<4I", 0, raw_size, raw_size, 0) + header[44:80]
            self.assertTrue(crypto_pure.ecdsa_p256_verify(public, hashlib.sha256(canonical).digest(), header[80:144]))
        else:
            self.assertEqual(header[80:144], bytes(64))

        if flags & 0x80:
            outer = image[:payload_end]
            outer_digest = hashlib.sha256(outer).digest()
            expected = struct.pack("<HHHHI", 0x6907, tlv_size, 1, 4, zlib.crc32(outer))
            if flags & 0x20:
                expected += struct.pack("<HH", 0x10, 32) + outer_digest
            if public is not None:
                expected += struct.pack("<HH", 0x22, 64)
                self.assertTrue(crypto_pure.ecdsa_p256_verify(public, outer_digest, image[-64:]))
                self.assertEqual(image[payload_end:-64], expected)
            else:
                self.assertEqual(image[payload_end:], expected)
        else:
            self.assertEqual(tlv_size, 0)
        return image[HEADER_SIZE:payload_end]

    def pack(self):
        output = self.temp / "out" / "update.bin"
        self.run_tool("pack", "--config", self.config, "--input", self.app, "--output", output, *METADATA)
        return output.read_bytes()

    def test_pack_raw(self):
        self.write_config(verify="crc32")
        self.assertEqual(self.assert_image(self.pack(), 0xC0), FIRMWARE)

    def test_pack_rejects_unaligned_or_out_of_range_entry(self):
        self.write_config()
        output = self.temp / "update.chb"
        args = ("pack", "--config", self.config, self.app, "-o", output, "--load-addr")
        for address in (APP_ORIGIN - 2, APP_ORIGIN + 1, APP_ORIGIN + len(FIRMWARE) + 1):
            with self.subTest(address=address):
                self.assertIn("within the application image", self.run_tool(
                    *args, hex(address), expected=1,
                ).stderr)
                self.assertFalse(output.exists())
        self.run_tool(*args, hex(APP_ORIGIN + len(FIRMWARE) - 1))
        self.assertEqual(struct.unpack_from("<I", output.read_bytes(), 44)[0],
                         APP_ORIGIN + len(FIRMWARE) - 1)

    def test_pack_psk_lz4(self):
        self.write_config(verify="sha256", encrypt="aes128_ctr_psk", compression="lz4", key=DEV_KEYS[2])
        image = self.pack()
        payload = self.assert_image(image, 0xE5)
        key = crypto_pure.load_aes128_key(self.keys / DEV_KEYS[2])
        decoded = crypto_pure.aes128_ctr_crypt(key, image[144:160], payload)
        self.assertEqual(compress_pure.lz4_decompress(decoded), FIRMWARE)

    def test_pack_ecies_lzma(self):
        recipient = crypto_pure.load_private_key(self.keys / DEV_KEYS[1])
        key_file = self.keys / "recipient.pub.pem"
        key_file.write_bytes(crypto_pure.encode_public_key(crypto_pure.p256_public_key(recipient)))
        self.write_config(encrypt="ecies_p256", compression="lzma", key=key_file.name)
        image = self.pack()
        payload = self.assert_image(image, 0xFA)
        iv = image[144:160]
        key = crypto_pure.ecies_p256_derive_key(recipient, image[160:224], iv)
        self.assertEqual(compress_pure.lzma_decompress(crypto_pure.aes128_ctr_crypt(key, iv, payload)), FIRMWARE)

    def test_merge_binary_and_hex_with_confirmed_slot0(self):
        self.write_config(encrypt="ecies_p256", compression="lzma")
        boot = self.temp / "boot.bin"
        boot_data = bytes(range(239))
        boot.write_bytes(boot_data)
        binary = self.temp / "factory.bin"
        hex_file = self.temp / "factory.hex"
        for output in (binary, hex_file):
            self.run_tool("merge", "--config", self.config, "--boot", boot, "--app", self.app,
                          "--output", output, *METADATA)

        data = binary.read_bytes()
        self.assertEqual(len(data), SLOT0_END)
        self.assertEqual(data[:SLOT0_OFFSET], boot_data.ljust(SLOT0_OFFSET, b"\xff"))
        end = APP_ORIGIN + len(FIRMWARE)
        self.assertEqual(self.assert_image(data[SLOT0_OFFSET:end], 0x70), FIRMWARE)
        self.assertEqual(data[end:-48], b"\xff" * (SLOT0_END - 48 - end))
        self.assertEqual(data[-48:-16], b"\x01".ljust(16, b"\xff") * 2)
        self.assertEqual(data[-16:], b"CTRL".ljust(16, b"\xff"))

        restored = bytearray(b"\xff" * SLOT0_END)
        pages = []
        previous_end = 0
        lines = hex_file.read_text(encoding="ascii").splitlines()
        self.assertEqual(lines[-1], ":00000001FF")
        for line in lines[:-1]:
            self.assertTrue(line.startswith(":"))
            record = bytes.fromhex(line[1:])
            count, offset, kind = struct.unpack_from(">BHB", record)
            self.assertEqual(len(record), count + 5)
            self.assertEqual(sum(record) & 0xFF, 0)
            if kind == 4:
                self.assertEqual((count, offset), (2, 0))
                pages.append(int.from_bytes(record[4:6], "big"))
            else:
                self.assertEqual(kind, 0)
                self.assertTrue(0 < count <= 16 and offset + count <= 65536)
                address = (pages[-1] << 16) + offset
                self.assertTrue(previous_end <= address <= SLOT0_END - count)
                restored[address:address + count] = record[4:-1]
                previous_end = address + count
        self.assertEqual(pages, [0, 1, 3])
        self.assertEqual(restored, data)

    def test_export_app_copies_sdk_and_layout(self):
        self.write_config()
        output = self.temp / "export"
        self.run_tool("export-app", "--config", self.config, "--out-dir", output)
        self.assert_app_layout(output)
        self.assertIn('#include "chboot_app_layout.h"', (output / "chboot_config.h").read_text(encoding="ascii"))
        sources = (
            "app_sdk/src/chboot_app.c", "app_sdk/include/chboot_app.h", "core/include/chboot_image.h",
            "core/include/chboot_error.h", "core/include/chboot_types.h", "ports/include/chboot_port.h",
        )
        for name in sources:
            with self.subTest(file=name):
                source = PROJECT / name
                self.assertEqual((output / source.name).read_bytes(), source.read_bytes())


if __name__ == "__main__":
    unittest.main()
