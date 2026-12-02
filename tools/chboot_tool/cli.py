"""CHBoot command line."""

import argparse
from pathlib import Path
import sys
from zipfile import BadZipFile

from . import codegen, flasher, packager, sdk_mgr


def _config(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--config", type=Path, default=codegen.DEFAULT_CONFIG, help="board TOML file")


def _integer(text: str) -> int:
    try:
        return int(text, 0)
    except ValueError as exc:
        raise argparse.ArgumentTypeError("expected a decimal or 0x-prefixed integer") from exc


def _version(text: str) -> packager.Version:
    try:
        return packager.Version.parse(text)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(str(exc)) from exc


def _image_metadata(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--version", type=_version, default=packager.Version(),
                        metavar="MAJOR.MINOR.REVISION[+BUILD]")
    parser.add_argument("--sec-cnt", "--security-counter", type=_integer, default=0)
    parser.add_argument("--load-addr", type=_integer)


def _output_dir(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--out-dir", type=Path, required=True)


def _serve_web(host: str, port: int, no_open: bool) -> None:
    from functools import partial
    from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer

    if not 0 <= port <= 65535:
        raise ValueError("HTTP port must be in the range 0 to 65535")
    directory = Path(__file__).resolve().parents[1] / "web_updater"
    if not (directory / "index.html").is_file():
        raise FileNotFoundError(f"Web Updater is missing from {directory}")
    handler = partial(SimpleHTTPRequestHandler, directory=directory)
    with ThreadingHTTPServer((host, port), handler) as server:
        browser_host = "127.0.0.1" if host in ("", "0.0.0.0") else host
        url = f"http://{browser_host}:{server.server_port}/"
        print(url, flush=True)
        if not no_open:
            from threading import Thread
            import webbrowser

            Thread(target=webbrowser.open, args=(url,), daemon=True).start()
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="chboot_tool", description="CHBoot image and configuration tools")
    sub = parser.add_subparsers(dest="command", required=True)

    keys = sub.add_parser("keygen", help="create P-256 and AES-128 keys")
    keys.add_argument("--out-dir", type=Path, default=Path("keys"))
    keys.add_argument("--development", action="store_true", help="create reproducible public development keys")

    generate = sub.add_parser("codegen", help="validate the board and emit C and linker files")
    _config(generate)
    _output_dir(generate)

    pack = sub.add_parser("pack", help="build a signed and encoded firmware image")
    _config(pack)
    _image_metadata(pack)
    inputs = pack.add_mutually_exclusive_group(required=True)
    inputs.add_argument("app", type=Path, nargs="?", help="raw application binary")
    inputs.add_argument("--input", type=Path, help="raw application binary")
    pack.add_argument("-o", "--output", type=Path, required=True)
    pack.add_argument("--runtime", action="store_true", help="emit a plaintext Slot 0 image without a trailer")

    merge = sub.add_parser("merge", help="combine boot and application binaries into a factory image")
    _config(merge)
    _image_metadata(merge)
    merge.add_argument("--boot", type=Path, required=True)
    merge.add_argument("--app", type=Path, required=True)
    merge.add_argument("-o", "--output", type=Path, required=True, help="factory .bin or .hex path")

    app = sub.add_parser("export-app", help="export the application SDK and partition layout")
    _config(app)
    _output_dir(app)

    sdk = sub.add_parser("sdk", help="prepare a local CH585 SDK archive")
    sdk.add_argument("--archive", type=Path, default=sdk_mgr.DEFAULT_ARCHIVE)
    sdk.add_argument("--cache-dir", type=Path, default=sdk_mgr.DEFAULT_CACHE)

    flash = sub.add_parser("flash", help="transfer an image to a device")
    flasher.add_flash_arguments(flash)

    web = sub.add_parser("web", help="serve the Web Updater locally")
    web.add_argument("--host", default="127.0.0.1", help="HTTP bind address (default: %(default)s)")
    web.add_argument("--port", type=int, default=8765, help="HTTP port (default: %(default)s)")
    web.add_argument("--no-open", action="store_true", help="skip opening the default browser")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = _parser()
    args = parser.parse_args(argv)
    try:
        match args.command:
            case "keygen":
                for path in packager.keygen(args.out_dir, development=args.development):
                    print(path)
            case "codegen":
                codegen.generate(codegen.load_config(args.config), args.out_dir)
            case "pack":
                image = packager.build_image(
                    (args.app or args.input).read_bytes(), codegen.load_config(args.config), version=args.version,
                    sec_cnt=args.sec_cnt, load_addr=args.load_addr, runtime=args.runtime,
                )
                args.output.parent.mkdir(parents=True, exist_ok=True)
                args.output.write_bytes(image)
            case "merge":
                packager.merge(
                    args.boot.read_bytes(), args.app.read_bytes(), codegen.load_config(args.config),
                    args.output, version=args.version, sec_cnt=args.sec_cnt, load_addr=args.load_addr,
                )
            case "export-app":
                packager.export_app(codegen.load_config(args.config), args.out_dir)
            case "sdk":
                print(sdk_mgr.prepare_sdk(args.archive, args.cache_dir))
            case "flash":
                flasher.flash(args.image, transport=args.transport, device=args.device, port=args.port,
                              baud=args.baud, vid=args.vid, pid=args.pid, mount=args.mount,
                              protocol=args.protocol)
            case "web":
                _serve_web(args.host, args.port, args.no_open)
    except (ValueError, OSError, BadZipFile) as exc:
        print(f"{parser.prog}: {exc}", file=sys.stderr)
        return 1
    return 0
