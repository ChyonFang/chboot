"""Memory geometry and instruction sets for supported targets."""

from dataclasses import dataclass


@dataclass(frozen=True)
class Mcu:
    mcu_id: int
    flash_size: int
    sector_size: int
    write_align: int
    ram_size: int
    march: str
    series: str
    has_ble: bool = False
    has_usbhs: bool = False
    has_hw_aes: bool = False
    flash_base: int = 0
    ram_base: int = 0x20000000
    mabi: str = "ilp32"


KIB = 1024
CH585_ARCH = "rv32imc_zba_zbb_zbc_zbs_xw"

# IDs are image compatibility identifiers. CH32 flash uses its execution alias.
MCU_DB = {
    "CH585M": Mcu(0x05854D00, 448 * KIB, 4096, 4, 128 * KIB, CH585_ARCH,
                  "ch585", has_ble=True, has_usbhs=True, has_hw_aes=True),
    "CH585F": Mcu(0x05854600, 448 * KIB, 4096, 4, 128 * KIB, CH585_ARCH,
                  "ch585", has_ble=True, has_usbhs=True, has_hw_aes=True),
    "CH584M": Mcu(0x05844D00, 448 * KIB, 4096, 4, 96 * KIB, CH585_ARCH,
                  "ch585", has_ble=True, has_hw_aes=True),
    "CH582M": Mcu(0x05824D00, 448 * KIB, 4096, 4, 32 * KIB, "rv32imac",
                  "ch58x", has_ble=True, has_hw_aes=True),
    "CH592F": Mcu(0x05924600, 448 * KIB, 4096, 4, 26 * KIB, "rv32imac",
                  "ch59x", has_ble=True, has_hw_aes=True),
    "CH573F": Mcu(0x05734600, 448 * KIB, 4096, 4, 18 * KIB, "rv32imac",
                  "ch57x", has_ble=True, has_hw_aes=True, ram_base=0x20003800),
    "CH32V203C8T6": Mcu(0x3203C800, 64 * KIB, 4096, 2, 20 * KIB, "rv32imac",
                       "ch32v20x"),
    "CH32V208WBU6": Mcu(0x32085742, 128 * KIB, 4096, 2, 64 * KIB, "rv32imac",
                       "ch32v20x", has_ble=True),
    "CH32V307VCT6": Mcu(0x33075643, 256 * KIB, 4096, 2, 64 * KIB, "rv32imac",
                       "ch32v30x", has_usbhs=True),
    "CH32X035G8U6": Mcu(0x32354738, 62 * KIB, 1024, 4, 20 * KIB, "rv32imac_xw",
                       "ch32x035"),
}


def get_mcu(name: str) -> Mcu:
    if not isinstance(name, str) or name.upper() not in MCU_DB:
        raise ValueError(f"unsupported target MCU {name!r}")
    return MCU_DB[name.upper()]
