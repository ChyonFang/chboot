import pathlib
import random
import subprocess
import sys


def payload(version):
    rng = random.Random(0x58500000 + version)
    size = 10731 + version * 3000
    blocks = bytearray(rng.randbytes(4096))
    blocks[512:520] = b"\xa9\xbd\xf9\xf3\xff\xff\xff\xff"
    blocks.extend((index // 23 + version * 31) % 256 for index in range(size - len(blocks)))
    return bytes(blocks)


def main(config, destination):
    destination = pathlib.Path(destination)
    destination.mkdir(parents=True, exist_ok=True)
    for version in (1, 2):
        raw_file = destination / f"v{version}.raw"
        raw_file.write_bytes(payload(version))
        command = [
            sys.executable, "-m", "tools.chboot_tool", "pack", str(raw_file),
            "--config", config, "--version", f"{version}.2.3+{100 + version}",
            "--sec-cnt", str(version),
        ]
        subprocess.run(command + ["-o", str(destination / f"v{version}.chb")], check=True)
        subprocess.run(command + ["--runtime", "-o", str(destination / f"v{version}.img")],
                       check=True)


if __name__ == "__main__":
    main(*sys.argv[1:])
