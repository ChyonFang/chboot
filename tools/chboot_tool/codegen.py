"""TOML validation and C and linker outputs."""

from dataclasses import dataclass
import hashlib
from pathlib import Path
import re
import sys
import tomllib

from .crypto_pure import load_aes128_key, load_private_key, load_public_key, p256_public_key
from .mcu_db import Mcu, get_mcu


HEADER_SIZE = 512
SHARED_RAM_SIZE = 32
DEFAULT_STACK_SIZE = 8192
EXT_SECTOR_SIZE = 4096
LZMA_DICT_SIZE = 16384
DEFAULT_CONFIG = Path("chboot_config.toml")

MODES = {"single": 0, "overwrite": 1, "swap": 2}
MEDIA = {"internal_flash": 0, "external_spi_flash": 1}
VERIFY_MODES = {"none": 0, "crc32": 1, "sha256": 2, "ecdsa_p256": 3}
ENCRYPT_MODES = {"none": 0, "aes128_ctr_psk": 1, "ecies_p256": 2}
COMPRESS_MODES = {"none": 0, "lz4": 1, "lzma": 2}

_SIZE = re.compile(r"([0-9]+)\s*([KkMm]?)")
_GPIO = re.compile(r"P([A-Z])([0-9]{1,2})")
_IDENTIFIER = re.compile(r"[A-Za-z_][A-Za-z_0-9]*")
_MISSING = object()
_DEV_KEY_FINGERPRINTS = {
    "359083a837553cf4d33dafdb188ebc6f81bd467895a27d02794be616cafc17a4",
    "ab4028afa37e36eb09ce3d67147b380f5ae0682ed56d569317688efd1b918065",
    "ecb1e26c69f3157c61bb1b8e558b402a3df8290d3366d95b6369b645f56ab241",
}


def parse_size(value: str | int) -> int:
    if type(value) is int and 0 <= value <= 0xFFFFFFFF:
        return value
    if isinstance(value, str):
        matched = _SIZE.fullmatch(value.strip())
        if matched:
            number, unit = matched.groups()
            size = int(number) * {"": 1, "K": 1024, "M": 1024 * 1024}[unit.upper()]
            if size <= 0xFFFFFFFF:
                return size
    raise ValueError(f"invalid size {value!r}")


def gpio_pin(value: str) -> int:
    matched = _GPIO.fullmatch(value) if isinstance(value, str) else None
    if matched:
        port, pin = matched.groups()
        if int(pin) < 32:
            return ((ord(port) - ord("A")) << 8) | int(pin)
    raise ValueError(f"invalid GPIO pin {value!r}")


class _Table:
    def __init__(self, root: dict, name: str):
        self.name = name
        self.values = root.get(name, {})
        if not isinstance(self.values, dict):
            raise ValueError(f"[{name}] must be a table")

    def value(self, key: str, default=_MISSING):
        value = self.values.get(key, default)
        if value is _MISSING:
            raise ValueError(f"[{self.name}].{key} is required")
        return value

    def string(self, key: str, default=_MISSING) -> str:
        value = self.value(key, default)
        if not isinstance(value, str) or "\x00" in value:
            raise ValueError(f"[{self.name}].{key} must be a string without NUL")
        return value

    def boolean(self, key: str, default: bool) -> bool:
        value = self.value(key, default)
        if type(value) is not bool:
            raise ValueError(f"[{self.name}].{key} must be a boolean")
        return value

    def integer(self, key: str, default=_MISSING, *, minimum=0, maximum=0xFFFFFFFF) -> int:
        value = self.value(key, default)
        if type(value) is not int or not minimum <= value <= maximum:
            raise ValueError(f"[{self.name}].{key} must be an integer from {minimum} to {maximum}")
        return value

    def choice(self, key: str, values: dict, default: str) -> str:
        value = self.string(key, default)
        if value not in values:
            raise ValueError(f"[{self.name}].{key} must be one of {', '.join(values)}")
        return value

    def size(self, key: str, default=_MISSING) -> int:
        try:
            return parse_size(self.value(key, default))
        except ValueError as exc:
            raise ValueError(f"[{self.name}].{key}: {exc}") from exc


@dataclass(frozen=True)
class Layout:
    boot_size: int
    slot0_size: int
    slot1_size: int
    slot1_offset: int
    slot1_sector_size: int
    scratch_size: int
    scratch_offset: int

    @property
    def slot0_offset(self) -> int:
        return self.boot_size


@dataclass(frozen=True)
class Config:
    mcu_name: str
    mcu: Mcu
    product_id: int
    mode: str
    medium: str
    layout: Layout
    verify: str
    encrypt: str
    compress: str
    sign_private_key: Path | None
    sign_public_key: Path | None
    encrypt_key: Path | None
    defines: dict[str, str]
    stack_size: int = DEFAULT_STACK_SIZE

    @property
    def app_origin(self) -> int:
        return self.mcu.flash_base + self.layout.slot0_offset + HEADER_SIZE

    @property
    def app_length(self) -> int:
        return self.layout.slot0_size - self.mcu.sector_size - HEADER_SIZE


def _layout(partition: _Table, mode: str, medium: str, mcu: Mcu, ext_size: int,
            anti_rollback: bool) -> Layout:
    sector = mcu.sector_size
    slot1_sector = EXT_SECTOR_SIZE if medium == "external_spi_flash" else sector
    boot = partition.size("boot_size")
    slot0 = partition.size("slot0_size")
    slot1 = partition.size("slot1_size", 0) if mode != "single" else 0
    scratch = partition.size("scratch_size", 0) if mode == "swap" else 0

    for key, size, alignment in (
        ("boot_size", boot, sector),
        ("slot0_size", slot0, sector),
        ("slot1_size", slot1, slot1_sector),
        ("scratch_size", scratch, sector),
    ):
        if size % alignment:
            raise ValueError(f"[partition].{key} must align to {alignment} bytes")
    if not boot or slot0 <= sector + HEADER_SIZE:
        raise ValueError("boot and Slot 0 must have room for boot code and a runtime image")
    if mode != "single" and slot1 <= slot1_sector + HEADER_SIZE:
        raise ValueError("Slot 1 must have room for an image and its trailer sector")
    if mode == "swap":
        if slot1_sector != sector:
            raise ValueError("swap requires matching Slot 0 and Slot 1 sector sizes")
        if slot1 < slot0:
            raise ValueError("swap requires Slot 1 to hold the full Slot 0 image")
        if scratch < 2 * sector:
            raise ValueError("swap scratch requires separate data and journal sectors")

    internal_end = boot + slot0
    if medium == "internal_flash":
        slot1_offset = internal_end if slot1 else 0
        internal_end += slot1
    else:
        slot1_offset = 0
        if slot1 > ext_size:
            raise ValueError(f"Slot 1 exceeds external flash capacity ({ext_size} bytes)")
    usable = mcu.flash_size - (sector if anti_rollback else 0)
    if internal_end + scratch > usable:
        raise ValueError(f"internal flash partitions exceed capacity ({usable} bytes)")
    return Layout(boot, slot0, slot1, slot1_offset, slot1_sector, scratch, internal_end)


def _c_string(value: str) -> str:
    encoded = []
    for byte in value.encode("utf-8"):
        if byte in (34, 92):
            encoded.append("\\" + chr(byte))
        elif 32 <= byte <= 126 and byte != 63:
            encoded.append(chr(byte))
        else:
            encoded.append(f"\\{byte:03o}")
    return '"' + "".join(encoded) + '"'


def _c_value(value: str | int | bool) -> str:
    if isinstance(value, str):
        return _c_string(value)
    if isinstance(value, bool):
        return str(int(value))
    return f"{value}U" if value >= 0 else str(value)


def _user_defines(table: _Table) -> dict[str, str]:
    macros = {}
    for key, value in table.values.items():
        if not _IDENTIFIER.fullmatch(key):
            raise ValueError(f"[user].{key} is not a C identifier")
        name = "CHBOOT_USER_" + key.upper()
        if name in macros:
            raise ValueError(f"[user].{key} duplicates macro {name}")
        if isinstance(value, str) and (_GPIO.fullmatch(value) or key.lower().endswith("_pin")):
            macros[name] = f"0x{gpio_pin(value):04X}U"
        elif type(value) in (bool, str) or type(value) is int and -0x80000000 <= value <= 0xFFFFFFFF:
            macros[name] = _c_value(value)
        else:
            raise ValueError(f"[user].{key} must be a string, boolean or 32-bit integer")
    return macros


def _key_path(security: _Table, key: str, directory: Path, allow_dev_keys: bool) -> Path | None:
    value = security.string(key, "")
    if not value:
        return None
    path = directory / Path(value).expanduser()
    resolved = path.resolve()
    if not allow_dev_keys:
        for candidate in (path, resolved):
            if candidate.parent.name.casefold() == "keys" and candidate.name.casefold().startswith("dev_"):
                raise ValueError(f"development key in [security].{key} requires allow_dev_keys")
    return resolved


def _check_key_fingerprint(path: Path, key: bytes) -> None:
    if hashlib.sha256(key).hexdigest() in _DEV_KEY_FINGERPRINTS:
        raise ValueError(f"development key {path} requires [security].allow_dev_keys")


def _check_ram(mcu: Mcu, stack_size: int, compress: str, board: dict) -> None:
    # Core state, flash buffers and RAM-resident port code.
    static_ram = 8 * 1024
    uart = board["CHBOOT_TRANS_UART_ENABLE"]
    uart_proto = board["CHBOOT_TRANS_UART_PROTOCOL"]
    usb = board["CHBOOT_TRANS_USB_ENABLE"]
    usb_class = board["CHBOOT_TRANS_USB_CLASS"]
    ble = board["CHBOOT_TRANS_BLE_ENABLE"]
    if (uart and uart_proto != 1) or (usb and usb_class != 1) or ble:
        static_ram += 13 * 1024
    if uart and uart_proto != 0:
        static_ram += 2 * 1024
    if usb and usb_class != 1:
        static_ram += 3 * 1024
    if usb and usb_class != 0:
        static_ram += 7 * 1024
    if ble:
        static_ram += 20 * 1024
    if compress == "lzma":
        static_ram += LZMA_DICT_SIZE + 16 * 1024
    elif compress == "lz4":
        static_ram += 5 * 1024
    required = static_ram + stack_size + SHARED_RAM_SIZE
    if required > mcu.ram_size:
        raise ValueError(f"estimated RAM use ({required} bytes) exceeds capacity ({mcu.ram_size} bytes)")


def _board_defines(document: dict, mcu: Mcu, stack_size: int, compress: str) -> dict[str, str]:
    reliability = _Table(document, "reliability")
    trigger = _Table(document, "dfu_trigger")
    transport = _Table(document, "transport").values
    uart = _Table(transport, "uart")
    usb = _Table(transport, "usb")
    ble = _Table(transport, "ble")
    external = _Table(document, "external_flash")

    log_levels = {"none": 0, "error": 1, "info": 2, "debug": 3}
    uart_protocols = {"chboot_dfu": 0, "ymodem": 1, "both": 2}
    usb_controllers = {"usbfs": 0, "usbhs": 1}
    usb_classes = {"hid": 0, "uf2_msc": 1, "both": 2}
    usb_enable = usb.boolean("enable", False)
    usb_controller = usb.choice("controller", usb_controllers, "usbfs")
    ble_enable = ble.boolean("enable", False)
    if usb_enable and usb_controller == "usbhs" and not mcu.has_usbhs:
        raise ValueError("the target does not have USBHS")
    if ble_enable and not mcu.has_ble:
        raise ValueError("the target does not support BLE")

    values = {
        "CHBOOT_BOOT_WRITE_PROTECT": reliability.boolean("boot_write_protect", True),
        "CHBOOT_WATCHDOG_ENABLE": reliability.boolean("watchdog_enable", True),
        "CHBOOT_WATCHDOG_TIMEOUT_MS": reliability.integer("watchdog_timeout_ms", 5000, minimum=1),
        "CHBOOT_LOG_LEVEL": log_levels[reliability.choice("log_level", log_levels, "info")],
        "CHBOOT_LOG_UART_PORT": reliability.integer("log_uart_port", 1, maximum=255),
        "CHBOOT_LOG_UART_BAUD": reliability.integer("log_uart_baud", 115200, minimum=1),
        "CHBOOT_DFU_GPIO_ENABLE": trigger.boolean("gpio_enable", False),
        "CHBOOT_DFU_GPIO_ACTIVE_LOW": trigger.boolean("gpio_active_low", True),
        "CHBOOT_DFU_GPIO_HOLD_MS": trigger.integer("gpio_hold_ms", 50),
        "CHBOOT_DFU_WAIT_WINDOW_MS": trigger.integer("wait_window_ms", 0),
        "CHBOOT_DFU_AUTO_ENTER_ON_INVALID_APP": trigger.boolean("auto_enter_on_invalid_app", True),
        "CHBOOT_TRANS_UART_ENABLE": uart.boolean("enable", False),
        "CHBOOT_TRANS_UART_PROTOCOL": uart_protocols[uart.choice("protocol", uart_protocols, "chboot_dfu")],
        "CHBOOT_TRANS_UART_PORT": uart.integer("port", 1, maximum=255),
        "CHBOOT_TRANS_UART_BAUDRATE": uart.integer("baudrate", 921600, minimum=1),
        "CHBOOT_TRANS_USB_ENABLE": usb_enable,
        "CHBOOT_TRANS_USB_CONTROLLER": usb_controllers[usb_controller],
        "CHBOOT_TRANS_USB_CLASS": usb_classes[usb.choice("class", usb_classes, "hid")],
        "CHBOOT_UF2_ALLOW_READBACK": usb.boolean("allow_readback", False),
        "CHBOOT_TRANS_USB_VID": usb.integer("vid", 0x1A86, maximum=0xFFFF),
        "CHBOOT_TRANS_USB_PID": usb.integer("pid", 0x5850, maximum=0xFFFF),
        "CHBOOT_TRANS_USB_PRODUCT_NAME": usb.string("product_name", "CHBoot DFU Device"),
        "CHBOOT_TRANS_BLE_ENABLE": ble_enable,
        "CHBOOT_TRANS_BLE_DEVICE_NAME": ble.string("device_name", "CHBoot-OTA"),
        "CHBOOT_TRANS_BLE_ADV_INTERVAL_MS": ble.integer("adv_interval_ms", 100, minimum=1),
        "CHBOOT_TRANS_BLE_TX_POWER_DBM": ble.integer("tx_power_dbm", 0, minimum=-128, maximum=127),
        "CHBOOT_EXT_FLASH_SPI_BUS": external.integer("spi_bus", 0, maximum=255),
        "CHBOOT_EXT_FLASH_CLK_HZ": external.integer("clk_hz", 24000000, minimum=1),
        "CHBOOT_EXT_FLASH_SIZE": external.size("flash_size", "2M"),
        "CHBOOT_EXT_FLASH_SECTOR_SIZE": EXT_SECTOR_SIZE,
    }
    pins = {
        "CHBOOT_DFU_GPIO_PIN": trigger.string("gpio_pin", "PB16" if mcu.series == "ch585" else "PB22"),
        "CHBOOT_TRANS_UART_TX_PIN": uart.string("tx_pin", "PA9"),
        "CHBOOT_TRANS_UART_RX_PIN": uart.string("rx_pin", "PA8"),
        "CHBOOT_EXT_FLASH_CS_PIN": external.string("cs_pin", "PA12"),
    }
    if (mcu.series == "ch585" and usb_enable and usb_controller == "usbhs"
            and values["CHBOOT_TRANS_UART_ENABLE"] and values["CHBOOT_TRANS_UART_PORT"] == 1
            and pins["CHBOOT_TRANS_UART_TX_PIN"] == "PB13" and pins["CHBOOT_TRANS_UART_RX_PIN"] == "PB12"):
        raise ValueError("USBHS uses PB12/PB13; configure UART1 on PA8/PA9")
    _check_ram(mcu, stack_size, compress, values)
    macros = {key: _c_value(value) for key, value in values.items()}
    macros.update({key: f"0x{gpio_pin(value):04X}U" for key, value in pins.items()})
    macros.update(_user_defines(_Table(document, "user")))
    if (mcu.series in ("ch585", "ch58x", "ch59x") and values["CHBOOT_DFU_GPIO_ENABLE"]
            and pins["CHBOOT_DFU_GPIO_PIN"] == "PB22"):
        print("warning: [dfu_trigger].gpio_pin uses PB22, WCH's default ROM ISP boot pin "
              "at power-on reset unless disabled in User Option Bytes.", file=sys.stderr)
    return macros


def load_config(path: Path = DEFAULT_CONFIG) -> Config:
    path = Path(path).resolve()
    with path.open("rb") as stream:
        document = tomllib.load(stream)
    target = _Table(document, "target")
    mcu_name = target.string("mcu").upper()
    mcu = get_mcu(mcu_name)
    product_id = target.integer("product_id")
    stack_size = target.size("stack_size", DEFAULT_STACK_SIZE)
    if stack_size == 0 or stack_size % 16:
        raise ValueError("[target].stack_size must be a positive multiple of 16 bytes")
    partition = _Table(document, "partition")
    mode = partition.choice("mode", MODES, "single")
    medium = partition.choice("slot1_medium", MEDIA, "internal_flash")
    if mode == "single":
        medium = "internal_flash"
    ext_size = _Table(document, "external_flash").size("flash_size", "2M")
    security = _Table(document, "security")
    anti_rollback = security.boolean("anti_rollback", True)
    layout = _layout(partition, mode, medium, mcu, ext_size, anti_rollback)

    verify = security.choice("verify_mode", VERIFY_MODES, "sha256")
    encrypt = security.choice("encrypt_mode", ENCRYPT_MODES, "none")
    allow_dev_keys = security.boolean("allow_dev_keys", False)
    sign_private_key = _key_path(security, "sign_private_key", path.parent, allow_dev_keys)
    sign_public_key = _key_path(security, "sign_public_key", path.parent, allow_dev_keys)
    encrypt_key = _key_path(security, "encrypt_key_source", path.parent, allow_dev_keys)
    if verify == "ecdsa_p256" and sign_private_key is None and sign_public_key is None:
        raise ValueError("ECDSA verification requires a signing public or private key")
    if encrypt != "none" and encrypt_key is None:
        raise ValueError("encryption requires [security].encrypt_key_source")
    if not allow_dev_keys:
        if verify == "ecdsa_p256":
            for key in (sign_private_key, sign_public_key):
                if key is not None:
                    _check_key_fingerprint(key, load_public_key(key))
        if encrypt == "ecies_p256":
            _check_key_fingerprint(encrypt_key, load_public_key(encrypt_key))
        elif encrypt == "aes128_ctr_psk":
            _check_key_fingerprint(encrypt_key, load_aes128_key(encrypt_key))
    compression = _Table(document, "compression")
    algorithm = compression.choice("algorithm", COMPRESS_MODES, "lzma")
    compress = algorithm if compression.boolean("enable", False) else "none"

    defines = {
        "CHBOOT_TARGET_MCU_NAME": _c_string(mcu_name),
        "CHBOOT_MCU_NAME": _c_string(mcu_name),
        "CHBOOT_MCU_SERIES": _c_string(mcu.series),
        "CHBOOT_MCU_MARCH": _c_string(mcu.march),
        "CHBOOT_MCU_MABI": _c_string(mcu.mabi),
        "CHBOOT_MCU_ID": f"0x{mcu.mcu_id:08X}U",
        "CHBOOT_PRODUCT_ID": f"0x{product_id:08X}U",
        "CHBOOT_CLOCK_HZ": target.integer("clock_hz", 60000000, minimum=1),
        "CHBOOT_FLASH_BASE": f"0x{mcu.flash_base:08X}U",
        "CHBOOT_FLASH_SIZE": mcu.flash_size,
        "CHBOOT_FLASH_SECTOR_SIZE": mcu.sector_size,
        "CHBOOT_FLASH_WRITE_ALIGN": mcu.write_align,
        "CHBOOT_RAM_BASE": f"0x{mcu.ram_base:08X}U",
        "CHBOOT_RAM_SIZE": mcu.ram_size,
        "CHBOOT_SHARED_RAM_ADDR": f"0x{mcu.ram_base + mcu.ram_size - SHARED_RAM_SIZE:08X}U",
        "CHBOOT_SHARED_RAM_SIZE": SHARED_RAM_SIZE,
        "CHBOOT_MCU_HAS_BLE": mcu.has_ble,
        "CHBOOT_MCU_HAS_USBHS": mcu.has_usbhs,
        "CHBOOT_MCU_HAS_HW_AES": mcu.has_hw_aes,
        "CHBOOT_UPGRADE_MODE": MODES[mode],
        "CHBOOT_BOOT_OFFSET": 0,
        "CHBOOT_BOOT_SIZE": layout.boot_size,
        "CHBOOT_SLOT0_OFFSET": layout.slot0_offset,
        "CHBOOT_SLOT0_SIZE": layout.slot0_size,
        "CHBOOT_SLOT1_OFFSET": layout.slot1_offset,
        "CHBOOT_SLOT1_SIZE": layout.slot1_size,
        "CHBOOT_SLOT1_MEDIUM": MEDIA[medium],
        "CHBOOT_SLOT1_SECTOR_SIZE": layout.slot1_sector_size,
        "CHBOOT_SCRATCH_OFFSET": layout.scratch_offset,
        "CHBOOT_SCRATCH_SIZE": layout.scratch_size,
        "CHBOOT_APP_OFFSET": layout.slot0_offset + HEADER_SIZE,
        "CHBOOT_APP_LOAD_ADDR": f"0x{mcu.flash_base + layout.slot0_offset + HEADER_SIZE:08X}U",
        "CHBOOT_APP_MAX_SIZE": layout.slot0_size - mcu.sector_size - HEADER_SIZE,
        "CHBOOT_VERIFY_MODE": VERIFY_MODES[verify],
        "CHBOOT_ENCRYPT_MODE": ENCRYPT_MODES[encrypt],
        "CHBOOT_USE_HW_CRYPTO": security.boolean("use_hw_crypto", False) and mcu.has_hw_aes,
        "CHBOOT_ANTI_ROLLBACK": anti_rollback,
        "CHBOOT_ROLLBACK_OFFSET": mcu.flash_size - mcu.sector_size if anti_rollback else 0,
        "CHBOOT_COMPRESS_ENABLE": compress != "none",
        "CHBOOT_COMPRESS_ALGO": COMPRESS_MODES[compress],
        "CHBOOT_LZMA_DICT_SIZE": LZMA_DICT_SIZE,
    }
    macros = {key: value if isinstance(value, str) else _c_value(value) for key, value in defines.items()}
    macros.update(_board_defines(document, mcu, stack_size, compress))
    return Config(mcu_name, mcu, product_id, mode, medium, layout, verify, encrypt, compress,
                  sign_private_key, sign_public_key, encrypt_key, macros, stack_size)


_OVERRIDE_MACROS = {"CHBOOT_UPGRADE_MODE", "CHBOOT_SLOT1_MEDIUM", "CHBOOT_LOG_LEVEL",
                    "CHBOOT_UF2_ALLOW_READBACK"}


def _header(guard: str, macros: dict[str, str]) -> str:
    lines = [f"#ifndef {guard}", f"#define {guard}", ""]
    for key, value in macros.items():
        if key in _OVERRIDE_MACROS:
            lines.extend((f"#ifndef {key}", f"#define {key} {value}", "#endif"))
        else:
            lines.append(f"#define {key} {value}")
    lines.extend(("", "#endif", ""))
    return "\n".join(lines)


def render_config_header(config: Config) -> str:
    return _header("CHBOOT_CONFIG_H", config.defines)


_KEY_HEADER = """#ifndef CHBOOT_KEYS_H
#define CHBOOT_KEYS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

extern const uint8_t g_chboot_sign_pubkey[64];
extern const uint8_t g_chboot_enc_key[32];

#ifdef __cplusplus
}
#endif

#endif
"""


def _c_array(name: str, data: bytes) -> str:
    lines = []
    for offset in range(0, len(data), 8):
        lines.append("    " + ", ".join(f"0x{byte:02X}" for byte in data[offset:offset + 8]) + ",")
    return f"const uint8_t {name}[{len(data)}] = {{\n" + "\n".join(lines) + "\n};\n"


def _key_source(config: Config) -> str:
    signing = bytes(64)
    if config.verify == "ecdsa_p256":
        signing = load_public_key(config.sign_public_key or config.sign_private_key)
        if config.sign_public_key and config.sign_private_key:
            if signing != p256_public_key(load_private_key(config.sign_private_key)):
                raise ValueError("signing public key does not match signing private key")
    encryption = bytes(32)
    if config.encrypt == "ecies_p256":
        encryption = load_private_key(config.encrypt_key)
    elif config.encrypt == "aes128_ctr_psk":
        encryption = load_aes128_key(config.encrypt_key) + bytes(16)
    return ('#include "chboot_keys.h"\n\n' + _c_array("g_chboot_sign_pubkey", signing)
            + "\n" + _c_array("g_chboot_enc_key", encryption))


_SECTIONS = """SECTIONS
{
    .init :
    {
        _sinit = .;
        KEEP(*(.init))
        . = ALIGN(4);
        _einit = .;
    } > FLASH

    .highcode_init ALIGN(ORIGIN(RAM), 1024) :
    {
        _highcode_init_vma_start = .;
        . = ALIGN(1024);
        KEEP(*(.vector .vector.*))
        KEEP(*(.vector_handler .vector_handler.*))
        *(.highcode_init .highcode_init.*)
        . = ALIGN(4);
        _highcode_init_vma_end = .;
    } > RAM AT > FLASH
    _highcode_init_lma = LOADADDR(.highcode_init);

    .highcode :
    {
        . = ALIGN(4);
        _highcode_vma_start = .;
        *(.highcode .highcode.* .highcode_lp .highcode_lp.*)
        . = ALIGN(4);
        _highcode_vma_end = .;
    } > RAM AT > FLASH
    _highcode_lma = LOADADDR(.highcode);

    .text :
    {
        KEEP(*(.handle_reset))
        *(.text .text.* .gnu.linkonce.t.*)
        *(.rodata .rodata.* .sdata2.*)
        *(.glue_7 .glue_7t)
        . = ALIGN(4);
    } > FLASH

    .fini :
    {
        KEEP(*(.fini))
        . = ALIGN(4);
    } > FLASH
    PROVIDE(_etext = .);
    PROVIDE(_eitcm = .);

    .preinit_array :
    {
        PROVIDE_HIDDEN(__preinit_array_start = .);
        KEEP(*(.preinit_array))
        PROVIDE_HIDDEN(__preinit_array_end = .);
    } > FLASH

    .init_array :
    {
        PROVIDE_HIDDEN(__init_array_start = .);
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*) SORT_BY_INIT_PRIORITY(.ctors.*)))
        KEEP(*(.init_array EXCLUDE_FILE (*crtbegin.o *crtbegin?.o *crtend.o *crtend?.o) .ctors))
        PROVIDE_HIDDEN(__init_array_end = .);
    } > FLASH

    .fini_array :
    {
        PROVIDE_HIDDEN(__fini_array_start = .);
        KEEP(*(SORT_BY_INIT_PRIORITY(.fini_array.*) SORT_BY_INIT_PRIORITY(.dtors.*)))
        KEEP(*(.fini_array EXCLUDE_FILE (*crtbegin.o *crtbegin?.o *crtend.o *crtend?.o) .dtors))
        PROVIDE_HIDDEN(__fini_array_end = .);
    } > FLASH

    .data :
    {
        . = ALIGN(4);
        _data_vma = .;
        *(.data .data.* .gnu.linkonce.d.* .gnu.linkonce.r.*)
        . = ALIGN(8);
        PROVIDE(__global_pointer$ = . + 0x800);
        *(.sdata .sdata.* .gnu.linkonce.s.*)
        *(.srodata .srodata.* .got .got.*)
        . = ALIGN(4);
        _edata = .;
    } > RAM AT > FLASH
    _data_lma = LOADADDR(.data);

    .bss (NOLOAD) :
    {
        . = ALIGN(4);
        _sbss = .;
        *(.sbss .sbss.* .gnu.linkonce.sb.*)
        *(.bss .bss.* .gnu.linkonce.b.* COMMON)
        . = ALIGN(4);
        _ebss = .;
    } > RAM
    PROVIDE(_end = _ebss);
    PROVIDE(end = _ebss);

    .stack ORIGIN(RAM) + LENGTH(RAM) - __stack_size (NOLOAD) :
    {
        _susrstack = .;
        . += __stack_size;
        _eusrstack = .;
    } > RAM

    .noinit.chboot_shared (NOLOAD) :
    {
        __chboot_shared_start = .;
        KEEP(*(.noinit.chboot_shared .noinit.chboot_shared.*))
        . = ORIGIN(SHARED) + LENGTH(SHARED);
        __chboot_shared_end = .;
    } > SHARED
}

ASSERT(_ebss <= _susrstack, "RAM sections overlap the stack")
ASSERT((__stack_size & 15) == 0, "stack size must be a multiple of 16")
"""


def render_linker(mcu: Mcu, origin: int, length: int, stack_size: int = DEFAULT_STACK_SIZE) -> str:
    ram_usable = mcu.ram_size - SHARED_RAM_SIZE
    return (
        "ENTRY(_start)\n"
        f"__stack_size = DEFINED(__chboot_stack_size) ? __chboot_stack_size : {stack_size};\n"
        "PROVIDE(_stack_size = __stack_size);\n\n"
        "MEMORY\n{\n"
        f"    FLASH (rx)  : ORIGIN = 0x{origin:08X}, LENGTH = 0x{length:X}\n"
        f"    RAM (xrw)   : ORIGIN = 0x{mcu.ram_base:08X}, LENGTH = 0x{ram_usable:X}\n"
        f"    SHARED (rw) : ORIGIN = 0x{mcu.ram_base + ram_usable:08X}, LENGTH = 0x{SHARED_RAM_SIZE:X}\n"
        "}\n\n" + _SECTIONS
    )


def _write(path: Path, data: str) -> None:
    if not path.exists() or path.read_bytes() != data.encode("utf-8"):
        path.write_text(data, encoding="utf-8", newline="\n")


def write_app_layout(config: Config, out_dir: Path) -> None:
    app_macros = {
        key: value for key, value in config.defines.items()
        if key.startswith(("CHBOOT_FLASH_", "CHBOOT_RAM_", "CHBOOT_SHARED_RAM_", "CHBOOT_BOOT_",
                           "CHBOOT_SLOT", "CHBOOT_SCRATCH_", "CHBOOT_APP_"))
        or key in ("CHBOOT_MCU_ID", "CHBOOT_PRODUCT_ID", "CHBOOT_UPGRADE_MODE")
    }
    out_dir.mkdir(parents=True, exist_ok=True)
    _write(out_dir / "chboot_app_layout.h", _header("CHBOOT_APP_LAYOUT_H", app_macros))
    _write(out_dir / "app_linker.ld",
           render_linker(config.mcu, config.app_origin, config.app_length, config.stack_size))


def generate(config: Config, out_dir: Path) -> None:
    keys = _key_source(config)
    out_dir.mkdir(parents=True, exist_ok=True)
    _write(out_dir / "chboot_config.h", render_config_header(config))
    _write(out_dir / "chboot_keys.h", _KEY_HEADER)
    _write(out_dir / "chboot_keys.c", keys)
    _write(out_dir / "chboot_linker.ld",
           render_linker(config.mcu, config.mcu.flash_base, config.layout.boot_size, config.stack_size))
    write_app_layout(config, out_dir / "app_export")
