"""Host protocols and transports for CHBoot image updates."""

from abc import ABC, abstractmethod
import argparse
import asyncio
from binascii import crc_hqx
from contextlib import closing, suppress
import ctypes
from ctypes import wintypes as win
from enum import IntEnum
from math import ceil
import os
from pathlib import Path
from struct import pack, unpack, unpack_from
import sys
from threading import Thread
from time import monotonic, sleep
from zlib import crc32

from .uf2_conv import pack_uf2


class TransportAdapter(ABC):
    """Reopenable byte stream with timeouts in seconds."""

    @abstractmethod
    def open(self) -> None:
        """Connect to the endpoint."""

    @abstractmethod
    def close(self) -> None:
        """Release the connection. Safe to call after a disconnect."""

    @abstractmethod
    def read(self, size: int, timeout: float) -> bytes:
        """Read up to size bytes, or return empty on timeout."""

    @abstractmethod
    def write(self, data: bytes, timeout: float) -> None:
        """Send the complete byte sequence or raise OSError."""

    def __enter__(self):
        self.open()
        return self

    def __exit__(self, exc_type, exc, traceback):
        self.close()


class _Command(IntEnum):
    PING = 0x01
    BEGIN = 0x02
    DATA = 0x03
    WIN_SYNC = 0x04
    SYNC_OFFSET = 0x05
    FINISH = 0x06
    REBOOT = 0x07
    ABORT = 0x08
    INFO = 0x09


_SYNC = b"\x55\xaa"
_CHUNK_SIZE = 1024
_WINDOW_SIZE = 4096
_IMAGE_LIMIT = 0xFFFFFFFF
_INFO_FIELDS = ("product_id", "boot_offset", "boot_size", "slot0_offset", "slot0_size",
                "slot1_offset", "slot1_size", "scratch_offset", "scratch_size")
_REPLY_SIZES = {_Command.WIN_SYNC: 8, _Command.SYNC_OFFSET: 8, _Command.INFO: 4 * len(_INFO_FIELDS)}
_MAX_REPLY_PAYLOAD = 1 + max(_REPLY_SIZES.values())


def _check_image_size(image: bytes) -> None:
    if not 0 < len(image) <= _IMAGE_LIMIT:
        raise ValueError("image size must fit in an unsigned 32-bit offset")


def _dfu_frame(sequence: int, command: _Command, payload: bytes) -> bytes:
    body = pack("<BBH", sequence, command, len(payload)) + payload
    return _SYNC + body + pack("<H", crc_hqx(body, 0xFFFF))


class _ReplyTimeout(TimeoutError):
    pass


class DfuRejected(ValueError):
    def __init__(self, command: _Command, status: int):
        super().__init__(f"DFU {command.name} rejected with status {status}")
        self.command = command
        self.status = status


class DfuFlasher:
    """CHBoot framed DFU sender."""

    def __init__(self, adapter: TransportAdapter, *, timeout: float = 1.5,
                 attempts: int = 4, reconnects: int = 4, reconnect_delay: float = 1.1,
                 finish_timeout: float = 20.0):
        if timeout <= 0 or finish_timeout <= 0 or attempts < 1 or reconnects < 0 or reconnect_delay < 0:
            raise ValueError("invalid DFU timeout or retry limit")
        self.adapter = adapter
        self.timeout = timeout
        self.attempts = attempts
        self.reconnects = reconnects
        self.reconnect_delay = reconnect_delay
        self.finish_timeout = finish_timeout
        self._sync_timeout = (max(timeout, finish_timeout)
                              if isinstance(adapter, (_SerialAdapter, _PosixUart, _WindowsUart, _BleTransport))
                              else None)
        self._sequence = 0
        self._input = bytearray()

    def _next_sequence(self) -> int:
        sequence = self._sequence
        self._sequence = (sequence + 1) & 0xFF
        return sequence

    def _read_frame(self, deadline: float) -> tuple[int, int, bytes]:
        buf = self._input
        while True:
            start = buf.find(_SYNC)
            if start < 0:
                buf[:] = buf[-1:] if buf.endswith(_SYNC[:1]) else b""
            elif start:
                del buf[:start]

            if len(buf) >= 6:
                length = unpack_from("<H", buf, 4)[0]
                if not 1 <= length <= _MAX_REPLY_PAYLOAD:
                    del buf[0]
                    continue
                end = 6 + length
                if len(buf) >= end + 2:
                    if crc_hqx(buf[2:end], 0xFFFF) != unpack_from("<H", buf, end)[0]:
                        del buf[0]
                        continue
                    seq, cmd = buf[2], buf[3]
                    payload = bytes(buf[6:end])
                    del buf[:end + 2]
                    return seq, cmd, payload

            remaining = deadline - monotonic()
            data = self.adapter.read(256, remaining) if remaining > 0 else b""
            if not data:
                raise _ReplyTimeout
            buf.extend(data)

    def _request(self, command: _Command, payload: bytes = b"", *,
                 timeout: float | None = None, attempts: int | None = None,
                 data_sequences: set[int] | None = None) -> bytes:
        sequence = self._next_sequence()
        frame = _dfu_frame(sequence, command, payload)
        timeout = self.timeout if timeout is None else timeout
        attempts = self.attempts if attempts is None else attempts
        expected = _REPLY_SIZES.get(command, 0)
        for _ in range(attempts):
            self.adapter.write(frame, max(self.timeout, timeout))
            deadline = monotonic() + timeout
            try:
                while True:
                    seq, cmd, reply = self._read_frame(deadline)
                    if cmd == (_Command.DATA | 0x80) and data_sequences and seq in data_sequences and reply[0]:
                        status = unpack_from("<b", reply)[0]
                        raise DfuRejected(_Command.DATA, status)
                    if seq != sequence or cmd != (command | 0x80):
                        continue
                    status = unpack_from("<b", reply)[0]
                    if status:
                        raise DfuRejected(command, status)
                    data = reply[1:]
                    if len(data) != expected:
                        raise ValueError(f"invalid DFU {command.name} response size")
                    return data
            except _ReplyTimeout:
                continue
        raise TimeoutError(f"no response to DFU {command.name}")

    def _checkpoint(self, image: bytes) -> int:
        offset, checksum = unpack("<II", self._request(_Command.SYNC_OFFSET, timeout=self._sync_timeout))
        if offset > len(image) or (offset != len(image) and offset % _CHUNK_SIZE):
            raise ValueError(f"invalid DFU resume offset {offset}")
        if crc32(memoryview(image)[:offset]) != checksum:
            raise ValueError(f"DFU image CRC32 differs at offset {offset}")
        return offset

    def _window_state(self, data_sequences: set[int] | None = None, *,
                      timeout: float | None = None) -> tuple[int, int]:
        if timeout is None:
            timeout = self._sync_timeout
        return unpack("<II", self._request(_Command.WIN_SYNC, timeout=timeout, data_sequences=data_sequences))

    @staticmethod
    def _missing(base: int, end: int, count: int, bitmap: int, written: int) -> int:
        mask = (1 << count) - 1
        if base and written == base and bitmap & 1:
            # Index zero advances the offset. This bitmap belongs to the preceding window.
            return mask
        missing = mask & ~bitmap
        first = next((index for index in range(count) if missing & (1 << index)), count)
        if bitmap & ~mask or written != min(base + first * _CHUNK_SIZE, end):
            raise ValueError(f"invalid DFU window bitmap 0x{bitmap:08x} at offset {written}")
        return missing

    def _upload(self, image: bytes, offset: int) -> None:
        bitmap, written = self._window_state()
        if written != offset:
            raise ValueError(f"DFU offset changed from {offset} to {written}")
        ble = isinstance(self.adapter, _BleTransport)
        paced = ble or isinstance(self.adapter, _HidStream)
        write_timeout = self.finish_timeout if ble else self.timeout
        # A reconnect preserves the receiver's piece indices and out-of-order cache.
        for base in range(offset - offset % _WINDOW_SIZE, len(image), _WINDOW_SIZE):
            end = min(base + _WINDOW_SIZE, len(image))
            offsets = range(base, end, _CHUNK_SIZE)
            missing = self._missing(base, end, len(offsets), bitmap, written)
            for _ in range(self.attempts):
                if not missing:
                    break
                sequences = set()
                for index, start in enumerate(offsets):
                    if not missing & (1 << index):
                        continue
                    piece = image[start:min(start + _CHUNK_SIZE, end)]
                    sequence = self._next_sequence()
                    frame = _dfu_frame(sequence, _Command.DATA, pack("<IB", start, index) + piece)
                    self.adapter.write(frame, write_timeout)
                    if paced:
                        # Signature checks and flash writes can delay the next receive.
                        bitmap, written = self._window_state({sequence}, timeout=self.finish_timeout)
                    else:
                        sequences.add(sequence)
                if sequences:
                    bitmap, written = self._window_state(sequences)
                missing = self._missing(base, end, len(offsets), bitmap, written)
            if missing:
                raise TimeoutError(f"DFU window at {base} still missing bitmap 0x{missing:08x}")

    def _download(self, image: bytes) -> None:
        begun = False
        finishing = False
        size = pack("<I", len(image))
        for attempt in range(self.reconnects + 1):
            try:
                if attempt:
                    sleep(self.reconnect_delay)
                    self.adapter.open()
                    self._input.clear()
                self._request(_Command.PING)
                if not begun:
                    self._request(_Command.BEGIN, size)
                    begun = True
                    offset = self._checkpoint(image)
                else:
                    offset = self._checkpoint(image)
                    if offset == 0:
                        if finishing:
                            raise ValueError("DFU receiver lost the session before confirming FINISH")
                        self._request(_Command.BEGIN, size)
                if offset < len(image):
                    self._upload(image, offset)
                    if self._checkpoint(image) != len(image):
                        raise ValueError("DFU receiver has an incomplete image")
                finishing = True
                self._request(_Command.FINISH, timeout=self.finish_timeout)
                return
            except OSError:
                if attempt == self.reconnects:
                    raise
                with suppress(OSError):
                    self.adapter.close()

    def transfer(self, image: bytes, *, reboot: bool = True) -> None:
        _check_image_size(image)
        with self.adapter:
            self._input.clear()
            try:
                self._download(image)
            except KeyboardInterrupt:
                with suppress(OSError, ValueError):
                    self._request(_Command.ABORT, attempts=1)
                raise
            if not reboot:
                return
            try:
                self._request(_Command.REBOOT, attempts=1)
            except OSError as exc:
                raise OSError(f"DFU image committed, reboot acknowledgement unavailable ({exc})") from exc

    def abort(self) -> None:
        with self.adapter:
            self._input.clear()
            self._request(_Command.ABORT)

    def info(self) -> dict[str, int]:
        with self.adapter:
            self._input.clear()
            self._request(_Command.PING)
            data = self._request(_Command.INFO)
        return dict(zip(_INFO_FIELDS, unpack("<9I", data), strict=True))

    def reboot(self) -> None:
        with self.adapter:
            self._input.clear()
            self._request(_Command.REBOOT, attempts=1)


_SOH = 0x01
_STX = 0x02
_EOT = 0x04
_ACK = 0x06
_NAK = 0x15
_CAN = 0x18
_CRC_REQUEST = ord("C")


def _ymodem_packet(kind: int, number: int, payload: bytes) -> bytes:
    return bytes((kind, number, number ^ 0xFF)) + payload + pack(">H", crc_hqx(payload, 0))


class YModemSender:
    """YModem CRC sender for a single CHBoot image."""

    def __init__(self, adapter: TransportAdapter, *, timeout: float = 1.5,
                 start_timeout: float = 10.0, attempts: int = 6, processing_timeout: float = 20.0):
        if timeout <= 0 or start_timeout <= 0 or processing_timeout <= 0 or attempts < 1:
            raise ValueError("invalid YModem timeout or retry limit")
        self.adapter = adapter
        self.timeout = timeout
        self.start_timeout = start_timeout
        self.attempts = attempts
        self.processing_timeout = max(timeout, processing_timeout)

    def _control(self, expected: tuple[int, ...], deadline: float) -> int | None:
        while (remaining := deadline - monotonic()) > 0:
            data = self.adapter.read(1, remaining)
            if not data:
                break
            if data[0] == _CAN:
                raise ValueError("YModem receiver cancelled the transfer")
            if data[0] in expected:
                return data[0]
        return None

    def _exchange(self, packet: bytes, label: str, *,
                  accept_nak: bool = False, request_crc: bool = False,
                  reply_timeout: float | None = None) -> int:
        reply_timeout = self.timeout if reply_timeout is None else reply_timeout
        for _ in range(self.attempts):
            self.adapter.write(packet, self.timeout)
            reply = self._control((_ACK, _NAK), monotonic() + reply_timeout)
            if reply == _NAK and accept_nak:
                return reply
            if reply == _ACK and (not request_crc or self._control((_CRC_REQUEST,), monotonic() + self.timeout)):
                return reply
        raise TimeoutError(f"YModem did not acknowledge {label}")

    def transfer(self, filename: str, image: bytes) -> None:
        _check_image_size(image)
        name = filename.encode("utf-8")
        header = name + b"\0" + str(len(image)).encode("ascii") + b"\0"
        if not name or b"\0" in name or len(header) > 128:
            raise ValueError("invalid YModem filename for a 128-byte header")
        with self.adapter:
            if self._control((_CRC_REQUEST,), monotonic() + self.start_timeout) is None:
                raise TimeoutError("no YModem CRC request from receiver")
            try:
                self._exchange(_ymodem_packet(_SOH, 0, header.ljust(128, b"\0")),
                               "block zero", request_crc=True)
                for number, offset in enumerate(range(0, len(image), 1024), 1):
                    data = image[offset:offset + 1024].ljust(1024, b"\x1a")
                    self._exchange(_ymodem_packet(_STX, number & 0xFF, data), f"block {number}",
                                   reply_timeout=self.processing_timeout if number == 1 else self.timeout)
                eot = bytes((_EOT,))
                first = self._exchange(eot, "EOT", accept_nak=True, request_crc=True,
                                       reply_timeout=self.processing_timeout)
                if first == _NAK:
                    self._exchange(eot, "second EOT", request_crc=True, reply_timeout=self.processing_timeout)
            except (KeyboardInterrupt, TimeoutError):
                with suppress(OSError):
                    self.adapter.write(bytes((_CAN, _CAN)), self.timeout)
                raise
            try:
                self._exchange(_ymodem_packet(_SOH, 0, bytes(128)), "empty block zero")
            except OSError as exc:
                raise OSError(f"YModem image committed, final acknowledgement unavailable ({exc})") from exc


class _SerialAdapter(TransportAdapter):
    def __init__(self, factory, port: str, baud: int):
        self.factory = factory
        self.port = port
        self.baud = baud
        self.serial = None

    def open(self) -> None:
        serial = self.factory(port=None, baudrate=self.baud, timeout=0, write_timeout=0)
        serial.port = self.port
        serial.dtr = False
        serial.rts = False
        serial.open()
        self.serial = serial

    def close(self) -> None:
        serial, self.serial = self.serial, None
        if serial is not None:
            serial.close()

    def _connection(self):
        if self.serial is None:
            raise ConnectionError("UART is closed")
        return self.serial

    def read(self, size: int, timeout: float) -> bytes:
        serial = self._connection()
        serial.timeout = timeout
        return serial.read(max(1, min(size, serial.in_waiting)))

    def write(self, data: bytes, timeout: float) -> None:
        serial = self._connection()
        if serial.write_timeout != timeout:
            serial.write_timeout = timeout
        if serial.write(data) != len(data):
            raise TimeoutError("short UART write")


class _PosixUart(TransportAdapter):
    def __init__(self, port: str, baud: int):
        self.port = port
        self.baud = baud
        self.fd = None

    def open(self) -> None:
        import termios

        speed = getattr(termios, f"B{self.baud}", None)
        if speed is None and sys.platform != "darwin":
            raise ValueError(f"UART baud rate {self.baud} is unavailable through termios")
        fd = os.open(self.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            attrs = termios.tcgetattr(fd)
            attrs[:4] = [0, 0, termios.CLOCAL | termios.CREAD | termios.CS8, 0]
            attrs[4:6] = [speed, speed] if speed is not None else [termios.B9600] * 2
            attrs[6][termios.VMIN] = 1
            attrs[6][termios.VTIME] = 0
            termios.tcsetattr(fd, termios.TCSANOW, attrs)
            if speed is None:
                from fcntl import ioctl

                ioctl(fd, 0x80045402, pack("=I", self.baud))  # IOSSIOSPEED
        except BaseException:
            os.close(fd)
            raise
        self.fd = fd

    def close(self) -> None:
        fd, self.fd = self.fd, None
        if fd is not None:
            os.close(fd)

    def _descriptor(self) -> int:
        if self.fd is None:
            raise ConnectionError("UART is closed")
        return self.fd

    def read(self, size: int, timeout: float) -> bytes:
        from select import select

        fd = self._descriptor()
        deadline = monotonic() + timeout
        while (remaining := deadline - monotonic()) > 0:
            if not select((fd,), (), (), remaining)[0]:
                break
            try:
                data = os.read(fd, size)
            except BlockingIOError:
                continue
            if not data:
                raise ConnectionError("UART disconnected")
            return data
        return b""

    def write(self, data: bytes, timeout: float) -> None:
        from select import select

        fd = self._descriptor()
        pending = memoryview(data)
        deadline = monotonic() + timeout
        while pending:
            remaining = deadline - monotonic()
            if remaining <= 0 or not select((), (fd,), (), remaining)[1]:
                raise TimeoutError("UART write timed out")
            try:
                count = os.write(fd, pending)
            except BlockingIOError:
                continue
            if not count:
                raise ConnectionError("UART disconnected")
            pending = pending[count:]


_INVALID_HANDLE = ctypes.c_void_p(-1).value
_READ_WRITE = 0xC0000000
_SHARE_READ_WRITE = 3
_MAXDWORD = 0xFFFFFFFF
_ERROR_IO_PENDING = 997
_ERROR_OPERATION_ABORTED = 995
_WAIT_TIMEOUT = 258


def _bind(library, name: str, result, *arguments):
    function = getattr(library, name)
    function.restype = result
    function.argtypes = arguments
    return function


class _Overlapped(ctypes.Structure):
    _fields_ = [
        ("internal", ctypes.c_size_t), ("internal_high", ctypes.c_size_t),
        ("offset", win.DWORD), ("offset_high", win.DWORD), ("event", win.HANDLE),
    ]


class _WindowsFile:
    def __init__(self, path: str, *, access: int = _READ_WRITE, share: int = 0):
        self.kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        create = _bind(self.kernel, "CreateFileW", win.HANDLE, win.LPCWSTR, win.DWORD,
                       win.DWORD, win.LPVOID, win.DWORD, win.DWORD, win.HANDLE)
        self._close_handle = _bind(self.kernel, "CloseHandle", win.BOOL, win.HANDLE)
        create_event = _bind(self.kernel, "CreateEventW", win.HANDLE, win.LPVOID, win.BOOL,
                             win.BOOL, win.LPCWSTR)
        operation = ctypes.POINTER(_Overlapped)
        io_args = (win.HANDLE, win.LPVOID, win.DWORD, ctypes.POINTER(win.DWORD), operation)
        self._read = _bind(self.kernel, "ReadFile", win.BOOL, *io_args)
        self._write = _bind(self.kernel, "WriteFile", win.BOOL, *io_args)
        self._wait = _bind(self.kernel, "WaitForSingleObject", win.DWORD, win.HANDLE, win.DWORD)
        self._cancel = _bind(self.kernel, "CancelIoEx", win.BOOL, win.HANDLE, operation)
        self._result = _bind(self.kernel, "GetOverlappedResult", win.BOOL, win.HANDLE, operation,
                             ctypes.POINTER(win.DWORD), win.BOOL)
        self.handle = create(path, access, share, None, 3, 0x40000000, None)
        if self.handle == _INVALID_HANDLE:
            raise ctypes.WinError(ctypes.get_last_error())
        self.event = create_event(None, True, False, None)
        if not self.event:
            error = ctypes.WinError(ctypes.get_last_error())
            self._close_handle(self.handle)
            raise error

    def close(self) -> None:
        self._close_handle(self.handle)
        self._close_handle(self.event)

    def _transfer(self, operation, buffer, timeout: float) -> int | None:
        state = _Overlapped(event=self.event)
        count = win.DWORD()
        state_ptr = ctypes.byref(state)
        count_ptr = ctypes.byref(count)
        try:
            if operation(self.handle, buffer, len(buffer), count_ptr, state_ptr):
                return count.value
            error = ctypes.get_last_error()
            if error != _ERROR_IO_PENDING:
                raise ctypes.WinError(error)
            wait = self._wait(self.event, min(ceil(max(timeout, 0) * 1000), _MAXDWORD - 1))
            if wait == 0:
                if self._result(self.handle, state_ptr, count_ptr, False):
                    return count.value
                raise ctypes.WinError(ctypes.get_last_error())
        except KeyboardInterrupt:
            self._cancel(self.handle, state_ptr)
            self._result(self.handle, state_ptr, count_ptr, True)
            raise

        wait_error = ctypes.get_last_error()
        self._cancel(self.handle, state_ptr)
        completed = self._result(self.handle, state_ptr, count_ptr, True)
        if wait != _WAIT_TIMEOUT:
            raise ctypes.WinError(wait_error)
        if completed:
            return count.value
        error = ctypes.get_last_error()
        if error != _ERROR_OPERATION_ABORTED:
            raise ctypes.WinError(error)
        return None

    def read(self, size: int, timeout: float) -> bytes:
        buffer = ctypes.create_string_buffer(size)
        count = self._transfer(self._read, buffer, timeout)
        return buffer.raw[:count] if count is not None else b""

    def write(self, data: bytes, timeout: float) -> None:
        buffer = ctypes.create_string_buffer(data, len(data))
        count = self._transfer(self._write, buffer, timeout)
        if count is None:
            raise TimeoutError(f"Windows device write timed out after {timeout:.3f} s")
        if count != len(data):
            raise OSError(f"Windows device wrote {count} of {len(data)} bytes")


class _Dcb(ctypes.Structure):
    _fields_ = [
        ("length", win.DWORD), ("baud", win.DWORD), ("flags", win.DWORD),
        ("reserved", win.WORD), ("xon_limit", win.WORD), ("xoff_limit", win.WORD),
        ("bits", win.BYTE), ("parity", win.BYTE), ("stop_bits", win.BYTE),
        ("xon", ctypes.c_char), ("xoff", ctypes.c_char), ("error", ctypes.c_char),
        ("eof", ctypes.c_char), ("event", ctypes.c_char), ("reserved1", win.WORD),
    ]


class _CommTimeouts(ctypes.Structure):
    _fields_ = [
        ("read_interval", win.DWORD), ("read_multiplier", win.DWORD), ("read_constant", win.DWORD),
        ("write_multiplier", win.DWORD), ("write_constant", win.DWORD),
    ]


class _WindowsUart(TransportAdapter):
    def __init__(self, port: str, baud: int):
        self.path = port if port.startswith("\\\\") else "\\\\.\\" + port
        self.baud = baud
        self.file = None

    def open(self) -> None:
        file = _WindowsFile(self.path)
        try:
            get_state = _bind(file.kernel, "GetCommState", win.BOOL, win.HANDLE, ctypes.POINTER(_Dcb))
            set_state = _bind(file.kernel, "SetCommState", win.BOOL, win.HANDLE, ctypes.POINTER(_Dcb))
            set_timeouts = _bind(file.kernel, "SetCommTimeouts", win.BOOL, win.HANDLE,
                                 ctypes.POINTER(_CommTimeouts))
            state = _Dcb(length=ctypes.sizeof(_Dcb))
            if not get_state(file.handle, ctypes.byref(state)):
                raise ctypes.WinError(ctypes.get_last_error())
            state.baud = self.baud
            state.flags = 1
            state.bits, state.parity, state.stop_bits = 8, 0, 0
            state.xon, state.xoff = b"\x11", b"\x13"
            if not set_state(file.handle, ctypes.byref(state)):
                raise ctypes.WinError(ctypes.get_last_error())
            # Read available bytes or wait for the first byte. The overlapped wait bounds the read.
            timeouts = _CommTimeouts(_MAXDWORD, _MAXDWORD, _MAXDWORD - 1, 0, 0)
            if not set_timeouts(file.handle, ctypes.byref(timeouts)):
                raise ctypes.WinError(ctypes.get_last_error())
        except BaseException:
            file.close()
            raise
        self.file = file

    def close(self) -> None:
        file, self.file = self.file, None
        if file is not None:
            file.close()

    def _connection(self) -> _WindowsFile:
        if self.file is None:
            raise ConnectionError("UART is closed")
        return self.file

    def read(self, size: int, timeout: float) -> bytes:
        return self._connection().read(size, timeout)

    def write(self, data: bytes, timeout: float) -> None:
        self._connection().write(data, timeout)


def _uart_adapter(port: str, baud: int) -> TransportAdapter:
    if not 0 < baud <= _MAXDWORD:
        raise ValueError("UART baud rate must be positive and fit in 32 bits")
    try:
        from serial import Serial
    except ImportError:
        if os.name == "nt":
            return _WindowsUart(port, baud)
        if os.name == "posix":
            return _PosixUart(port, baud)
        raise ValueError("UART transport requires pyserial on this platform") from None
    return _SerialAdapter(Serial, port, baud)


_HID_USAGE_PAGE = 0xFF00
_HID_REPORT_SIZE = 64


class _HidStream(TransportAdapter):
    def __init__(self, vid: int, pid: int, device: str | None):
        self.vid = vid
        self.pid = pid
        self.device = device
        self.input_size = _HID_REPORT_SIZE
        self.output_size = _HID_REPORT_SIZE
        self._pending = bytearray()

    def _select(self, matches: list):
        if not matches:
            raise ConnectionError(f"CHBoot HID device {self.vid:04x}:{self.pid:04x} not found")
        if len(matches) > 1:
            raise ValueError("multiple CHBoot HID devices match. Specify a serial number or path with --device")
        return matches[0]

    @abstractmethod
    def _read_report(self, timeout: float) -> bytes:
        """Read the report payload without the report ID."""

    @abstractmethod
    def _write_report(self, report: bytes, timeout: float) -> None:
        """Write a report with its leading report ID."""

    def read(self, size: int, timeout: float) -> bytes:
        if not self._pending:
            self._pending.extend(self._read_report(timeout))
        data = bytes(self._pending[:size])
        del self._pending[:size]
        return data

    def write(self, data: bytes, timeout: float) -> None:
        deadline = monotonic() + timeout
        for offset in range(0, len(data), self.output_size):
            remaining = deadline - monotonic()
            if remaining <= 0:
                raise TimeoutError("HID write timed out")
            piece = data[offset:offset + self.output_size]
            # The byte stream permits padding only after a complete DFU frame.
            self._write_report(b"\0" + piece.ljust(self.output_size, b"\0"), remaining)


class _HidApi(_HidStream):
    def __init__(self, hid, vid: int, pid: int, device: str | None):
        super().__init__(vid, pid, device)
        self.hid = hid
        self.handle = None

    def open(self) -> None:
        matches = []
        for info in self.hid.enumerate(self.vid, self.pid):
            if info.get("usage_page") not in (None, 0, _HID_USAGE_PAGE):
                continue
            path = info["path"]
            if not self.device or self.device in (info.get("serial_number"), os.fsdecode(path)):
                matches.append(path)
        path = self._select(matches)
        handle = self.hid.device()
        try:
            handle.open_path(path)
        except BaseException:
            with suppress(OSError, ValueError):
                handle.close()
            raise
        self.handle = handle
        self._pending.clear()

    def close(self) -> None:
        handle, self.handle = self.handle, None
        self._pending.clear()
        if handle is not None:
            handle.close()

    def _read_report(self, timeout: float) -> bytes:
        if self.handle is None:
            raise ConnectionError("HID device is closed")
        return bytes(self.handle.read(self.input_size, ceil(timeout * 1000)))

    def _write_report(self, report: bytes, timeout: float) -> None:
        if self.handle is None:
            raise ConnectionError("HID device is closed")
        if self.handle.write(report) != len(report):
            raise OSError("short HID report write")


class _Guid(ctypes.Structure):
    _fields_ = [
        ("data1", win.DWORD), ("data2", win.WORD), ("data3", win.WORD), ("data4", win.BYTE * 8),
    ]


class _DeviceInterface(ctypes.Structure):
    _fields_ = [
        ("size", win.DWORD), ("guid", _Guid), ("flags", win.DWORD), ("reserved", ctypes.c_size_t),
    ]


class _HidAttributes(ctypes.Structure):
    _fields_ = [("size", win.DWORD), ("vid", win.USHORT), ("pid", win.USHORT), ("version", win.USHORT)]


class _HidCaps(ctypes.Structure):
    _fields_ = [
        ("usage", win.USHORT), ("usage_page", win.USHORT),
        ("input_length", win.USHORT), ("output_length", win.USHORT),
        ("feature_length", win.USHORT), ("reserved", win.USHORT * 17), ("counts", win.USHORT * 10),
    ]


def _windows_hid_paths(guid: _Guid) -> list[str]:
    setup = ctypes.WinDLL("setupapi", use_last_error=True)
    guid_ptr = ctypes.POINTER(_Guid)
    interface_ptr = ctypes.POINTER(_DeviceInterface)
    get_devices = _bind(setup, "SetupDiGetClassDevsW", win.HANDLE, guid_ptr, win.LPCWSTR,
                        win.HWND, win.DWORD)
    enumerate_devices = _bind(setup, "SetupDiEnumDeviceInterfaces", win.BOOL, win.HANDLE,
                              win.LPVOID, guid_ptr, win.DWORD, interface_ptr)
    get_detail = _bind(setup, "SetupDiGetDeviceInterfaceDetailW", win.BOOL, win.HANDLE, interface_ptr,
                       win.LPVOID, win.DWORD, ctypes.POINTER(win.DWORD), win.LPVOID)
    destroy = _bind(setup, "SetupDiDestroyDeviceInfoList", win.BOOL, win.HANDLE)
    devices = get_devices(ctypes.byref(guid), None, None, 0x12)  # PRESENT | DEVICEINTERFACE
    if devices == _INVALID_HANDLE:
        raise ctypes.WinError(ctypes.get_last_error())

    paths = []
    interface = _DeviceInterface(size=ctypes.sizeof(_DeviceInterface))
    try:
        while enumerate_devices(devices, None, ctypes.byref(guid), len(paths), ctypes.byref(interface)):
            needed = win.DWORD()
            get_detail(devices, ctypes.byref(interface), None, 0, ctypes.byref(needed), None)
            if ctypes.get_last_error() != 122:  # ERROR_INSUFFICIENT_BUFFER
                raise ctypes.WinError(ctypes.get_last_error())
            detail = ctypes.create_string_buffer(needed.value)
            # The path begins after the DWORD on both architectures. cbSize includes tail padding.
            win.DWORD.from_buffer(detail).value = 8 if ctypes.sizeof(ctypes.c_void_p) == 8 else 6
            if not get_detail(devices, ctypes.byref(interface), detail, needed, None, None):
                raise ctypes.WinError(ctypes.get_last_error())
            paths.append(ctypes.wstring_at(ctypes.addressof(detail) + ctypes.sizeof(win.DWORD)))
        if ctypes.get_last_error() != 259:  # ERROR_NO_MORE_ITEMS
            raise ctypes.WinError(ctypes.get_last_error())
    finally:
        destroy(devices)
    return paths


class _WindowsHid(_HidStream):
    def __init__(self, vid: int, pid: int, device: str | None):
        super().__init__(vid, pid, device)
        self.file = None

    def open(self) -> None:
        hid = ctypes.WinDLL("hid", use_last_error=True)
        get_guid = _bind(hid, "HidD_GetHidGuid", None, ctypes.POINTER(_Guid))
        attributes = _bind(hid, "HidD_GetAttributes", win.BYTE, win.HANDLE, ctypes.POINTER(_HidAttributes))
        serial_number = _bind(hid, "HidD_GetSerialNumberString", win.BYTE, win.HANDLE, win.LPVOID, win.ULONG)
        preparsed_data = _bind(hid, "HidD_GetPreparsedData", win.BYTE, win.HANDLE, ctypes.POINTER(win.LPVOID))
        free_preparsed = _bind(hid, "HidD_FreePreparsedData", win.BYTE, win.LPVOID)
        get_caps = _bind(hid, "HidP_GetCaps", win.LONG, win.LPVOID, ctypes.POINTER(_HidCaps))
        guid = _Guid()
        get_guid(ctypes.byref(guid))

        matches = []
        for path in _windows_hid_paths(guid):
            try:
                file = _WindowsFile(path, access=0, share=_SHARE_READ_WRITE)
            except OSError:
                continue
            with closing(file):
                info = _HidAttributes(size=ctypes.sizeof(_HidAttributes))
                if not attributes(file.handle, ctypes.byref(info)) or (info.vid, info.pid) != (self.vid, self.pid):
                    continue
                if self.device and self.device.casefold() != path.casefold():
                    serial = ctypes.create_unicode_buffer(128)
                    if not serial_number(file.handle, serial, ctypes.sizeof(serial)) or serial.value != self.device:
                        continue
                parsed = win.LPVOID()
                if not preparsed_data(file.handle, ctypes.byref(parsed)):
                    continue
                try:
                    caps = _HidCaps()
                    status = get_caps(parsed, ctypes.byref(caps))
                finally:
                    free_preparsed(parsed)
                if (status == 0x00110000 and caps.usage_page == _HID_USAGE_PAGE
                        and caps.input_length > 1 and caps.output_length > 1):
                    matches.append((path, caps.input_length - 1, caps.output_length - 1))

        path, self.input_size, self.output_size = self._select(matches)
        self.file = _WindowsFile(path, share=_SHARE_READ_WRITE)
        self._pending.clear()

    def close(self) -> None:
        file, self.file = self.file, None
        self._pending.clear()
        if file is not None:
            file.close()

    def _read_report(self, timeout: float) -> bytes:
        if self.file is None:
            raise ConnectionError("HID device is closed")
        report = self.file.read(self.input_size + 1, timeout)
        if report and report[0] != 0:
            raise ValueError(f"unexpected HID report ID {report[0]}")
        return report[1:]

    def _write_report(self, report: bytes, timeout: float) -> None:
        if self.file is None:
            raise ConnectionError("HID device is closed")
        self.file.write(report, timeout)


def _hid_adapter(vid: int, pid: int, device: str | None) -> TransportAdapter:
    if not (0 <= vid <= 0xFFFF and 0 <= pid <= 0xFFFF):
        raise ValueError("USB VID and PID must fit in 16 bits")
    try:
        import hid
    except (ImportError, OSError):
        hid = None
    if hasattr(hid, "device"):
        return _HidApi(hid, vid, pid, device)
    if os.name == "nt":
        return _WindowsHid(vid, pid, device)
    raise ValueError("USB HID transport requires hidapi. Install it with python -m pip install hidapi")


_BLE_SERVICE = "0000fe58-0000-1000-8000-00805f9b34fb"
_BLE_RX = "0000fe59-0000-1000-8000-00805f9b34fb"
_BLE_TX = "0000fe5a-0000-1000-8000-00805f9b34fb"
_BLE_PAYLOAD_MAX = 244


class _BleTransport(TransportAdapter):
    def __init__(self, device: str):
        self.device = device
        self._loop = None
        self._client = None
        self._pending = bytearray()

    def _serve(self) -> None:
        with asyncio.Runner(loop_factory=lambda: self._loop) as runner:
            runner.run(self._stop.wait())

    def _run(self, operation, timeout: float):
        future = asyncio.run_coroutine_threadsafe(asyncio.wait_for(operation, timeout), self._loop)
        try:
            return future.result()
        except self._bleak_error as exc:
            raise ConnectionError(f"BLE operation failed ({exc})") from exc
        except KeyboardInterrupt:
            future.cancel()
            raise

    async def _connect(self, scanner, client_factory) -> None:
        endpoint = self.device.casefold()

        def matches(peripheral, advertisement):
            names = (peripheral.name, advertisement.local_name, peripheral.address)
            return any(name and name.casefold() == endpoint for name in names)

        peripheral = await scanner.find_device_by_filter(matches, timeout=5.0)
        if peripheral is None:
            raise ConnectionError(f"BLE device {self.device} not found")
        self._received = asyncio.Queue()
        received = self._received
        self._client = client_factory(
            peripheral, disconnected_callback=lambda _: received.put_nowait(None),
        )
        await self._client.connect()
        service = self._client.services.get_service(_BLE_SERVICE)
        if service is None:
            raise ValueError(f"BLE device {self.device} has no CHBoot service")
        self._rx = service.get_characteristic(_BLE_RX)
        tx = service.get_characteristic(_BLE_TX)
        if self._rx is None or tx is None:
            raise ValueError(f"BLE device {self.device} has incomplete CHBoot characteristics")
        await self._client.start_notify(tx, lambda _, data: received.put_nowait(bytes(data)))

    def open(self) -> None:
        try:
            from bleak import BleakClient, BleakScanner
            from bleak.exc import BleakError
        except ImportError as exc:
            raise ValueError("BLE transport requires bleak. Install it with python -m pip install bleak") from exc
        self._bleak_error = BleakError
        self._pending.clear()
        self._loop = asyncio.new_event_loop()
        self._stop = asyncio.Event()
        self._thread = Thread(target=self._serve, name="chboot-ble", daemon=True)
        self._thread.start()
        try:
            self._run(self._connect(BleakScanner, BleakClient), timeout=15.0)
        except BaseException:
            self.close()
            raise

    async def _disconnect(self) -> None:
        if self._client is not None:
            await self._client.disconnect()

    def close(self) -> None:
        if self._loop is None:
            return
        try:
            with suppress(OSError):
                self._run(self._disconnect(), timeout=5.0)
        finally:
            self._loop.call_soon_threadsafe(self._stop.set)
            self._thread.join()
            self._loop = self._client = None
            self._pending.clear()

    async def _read_stream(self, size: int) -> bytes:
        if not self._pending:
            if self._received.empty() and not self._client.is_connected:
                raise ConnectionError("BLE device disconnected")
            data = await self._received.get()
            if data is None:
                raise ConnectionError("BLE device disconnected")
            self._pending.extend(data)
        data = bytes(self._pending[:size])
        del self._pending[:size]
        return data

    def read(self, size: int, timeout: float) -> bytes:
        if self._loop is None:
            raise ConnectionError("BLE device is closed")
        try:
            return self._run(self._read_stream(size), timeout)
        except TimeoutError:
            return b""

    async def _write_stream(self, data: bytes) -> None:
        if not self._client.is_connected:
            raise ConnectionError("BLE device disconnected")
        size = min(_BLE_PAYLOAD_MAX, self._rx.max_write_without_response_size)
        for offset in range(0, len(data), size):
            await self._client.write_gatt_char(self._rx, data[offset:offset + size], response=True)

    def write(self, data: bytes, timeout: float) -> None:
        if self._loop is None:
            raise ConnectionError("BLE device is closed")
        self._run(self._write_stream(data), timeout)


def _flash_uf2(image: Path, mount: Path) -> None:
    if not mount.is_dir():
        raise ValueError(f"UF2 mount is not a directory ({mount})")
    suffix = image.suffix.lower()
    if suffix not in (".chb", ".uf2"):
        raise ValueError("UF2 transport requires a .chb or .uf2 image")
    destination = mount / image.with_suffix(".uf2").name
    if image.resolve() == destination.resolve():
        raise ValueError("UF2 image is already on the target mount")
    data = image.read_bytes()
    _check_image_size(data)
    if suffix == ".chb":
        data = pack_uf2(data)
    with destination.open("wb") as stream:
        stream.write(data)
        stream.flush()
        os.fsync(stream.fileno())


def flash(image: Path, *, transport: str | TransportAdapter, device: str | None = None,
          port: str | None = None, baud: int = 921600, vid: int = 0x1A86, pid: int = 0x5850,
          mount: Path | None = None, protocol: str = "dfu") -> None:
    """Transfer an image through a named channel or an injected adapter."""
    image = Path(image)
    if protocol not in ("dfu", "chboot_dfu", "ymodem"):
        raise ValueError(f"unknown flash protocol {protocol}")
    if protocol == "ymodem" and isinstance(transport, str) and transport != "uart":
        raise ValueError("YModem requires the UART channel")
    match transport:
        case "uart":
            port = port or device
            if not port:
                raise ValueError("UART requires --port or --device")
            adapter = _uart_adapter(port, baud)
        case "usb":
            adapter = _hid_adapter(vid, pid, device)
        case "ble":
            adapter = _BleTransport(device or "CHBoot-OTA")
        case "uf2":
            mount = mount or device
            if not mount:
                raise ValueError("UF2 requires --mount")
            _flash_uf2(image, Path(mount))
            return
        case str():
            raise ValueError(f"unknown flash channel {transport}")
        case _:
            adapter = transport

    data = image.read_bytes()
    if protocol == "ymodem":
        YModemSender(adapter).transfer(image.name, data)
    else:
        DfuFlasher(adapter).transfer(data)


def add_flash_arguments(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("image", type=Path)
    parser.add_argument("--channel", "--transport", dest="transport", required=True,
                        choices=("uart", "usb", "uf2", "ble"))
    parser.add_argument("--device", help="serial port, HID serial number or path, or BLE name or address")
    parser.add_argument("--port", help="UART device path")
    parser.add_argument("--baud", type=int, default=921600)
    parser.add_argument("--vid", type=lambda value: int(value, 0), default=0x1A86)
    parser.add_argument("--pid", type=lambda value: int(value, 0), default=0x5850)
    parser.add_argument("--mount", type=Path, help="UF2 volume mount")
    parser.add_argument("--protocol", choices=("chboot_dfu", "ymodem", "dfu"), default="chboot_dfu")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Transfer a CHBoot image")
    add_flash_arguments(parser)
    args = parser.parse_args(argv)
    try:
        flash(**vars(args))
    except (OSError, ValueError) as exc:
        print(f"{parser.prog}: {exc}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print(f"{parser.prog}: transfer interrupted", file=sys.stderr)
        return 130
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
