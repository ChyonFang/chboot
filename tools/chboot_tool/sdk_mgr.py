"""Local MounRiver SDK discovery and cache extraction."""

from pathlib import Path, PurePosixPath
import shutil
import stat
from tempfile import TemporaryDirectory
from zipfile import ZipFile


DEFAULT_ARCHIVE = Path(
    "C:/MounRiver/MounRiver_Studio3/resources/app/resources/win32/components/WCH/"
    "SDK/default/RISC-V/CH585/NoneOS/CH585M.zip"
)
DEFAULT_CACHE = Path("~/.chboot/sdk/ch585-1.2")
_SDK_FILES = (
    "Ld/Link.ld",
    "RVMSIS/core_riscv.h",
    "Startup/startup_CH585.S",
    "StdPeriphDriver/inc/ISP585.h",
    "StdPeriphDriver/libISP585.a",
)


def _missing(directory: Path) -> list[str]:
    return [name for name in _SDK_FILES if not (directory / name).is_file()]


def _extract(archive: Path, destination: Path) -> None:
    with ZipFile(archive) as source:
        names = set()
        for entry in source.infolist():
            raw = entry.orig_filename.replace("\\", "/")
            relative = PurePosixPath(raw)
            if (not relative.parts or relative.is_absolute() or "\x00" in raw
                    or any(part == ".." or ":" in part for part in relative.parts)
                    or stat.S_ISLNK(entry.external_attr >> 16)):
                raise ValueError(f"unsafe SDK archive path {entry.orig_filename!r}")
            canonical = relative.as_posix().casefold()
            if canonical in names:
                raise ValueError(f"duplicate SDK archive path {entry.orig_filename!r}")
            names.add(canonical)
            path = destination.joinpath(*relative.parts)
            if raw.endswith("/"):
                path.mkdir(parents=True, exist_ok=True)
            else:
                path.parent.mkdir(parents=True, exist_ok=True)
                with source.open(entry) as input_file, path.open("xb") as output_file:
                    shutil.copyfileobj(input_file, output_file)


def prepare_sdk(archive: Path = DEFAULT_ARCHIVE, cache_dir: Path = DEFAULT_CACHE) -> Path:
    archive = Path(archive).expanduser().resolve()
    cache_dir = Path(cache_dir).expanduser().resolve()
    if not _missing(cache_dir):
        return cache_dir
    cache_dir.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix=".ch585-sdk-", dir=cache_dir.parent) as temporary:
        staging = Path(temporary)
        payload = staging / "sdk"
        payload.mkdir()
        _extract(archive, payload)
        missing = _missing(payload)
        if missing:
            roots = list(payload.iterdir())
            if len(roots) == 1 and roots[0].is_dir() and not _missing(roots[0]):
                payload = roots[0]
            else:
                raise ValueError("incomplete CH585 SDK archive: " + ", ".join(missing))
        if cache_dir.exists():
            if not _missing(cache_dir):
                return cache_dir
            if not cache_dir.is_dir() or any(cache_dir.iterdir()):
                raise ValueError(f"incomplete SDK cache already exists at {cache_dir}")
            cache_dir.rmdir()
        try:
            payload.rename(cache_dir)
        except OSError:
            if _missing(cache_dir):
                raise
    return cache_dir
