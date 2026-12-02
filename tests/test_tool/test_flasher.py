import asyncio
from collections import Counter
import os
from pathlib import Path
from struct import pack, unpack_from
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from zlib import crc32

from tools.chboot_tool import flasher
from tools.chboot_tool.cli import main as tool_main
from tools.chboot_tool.uf2_conv import pack_uf2


PING, BEGIN, DATA, WIN_SYNC, SYNC_OFFSET, FINISH, REBOOT, ABORT = range(1, 9)
SOH, STX, EOT, ACK, NAK, CAN, REQUEST_CRC = (1, 2, 4, 6, 21, 24, 67)
IMAGE = bytes(range(251)) * 41


def crc16(data, initial):
    value = initial
    for byte in data:
        value ^= byte << 8
        for _ in range(8):
            value = ((value << 1) ^ (0x1021 if value & 0x8000 else 0)) & 0xFFFF
    return value


def request_fields(frame):
    assert frame.startswith(b"\x55\xaa")
    sequence, opcode, length = unpack_from("<BBH", frame, 2)
    assert length == len(frame) - 8
    assert crc16(frame[2:-2], 0xFFFF) == unpack_from("<H", frame, len(frame) - 2)[0]
    return sequence, opcode, frame[6:-2]


def response(sequence, opcode, status=0, payload=b""):
    body = pack("<BBHb", sequence, 0x80 | opcode, 1 + len(payload), status) + payload
    return b"\x55\xaa" + body + pack("<H", crc16(body, 0xFFFF))


class DfuReceiver:
    def __init__(self):
        self.reset()
        self.begins = 0
        self.finishes = 0
        self.reboots = 0
        self.aborts = 0
        self.windows = []
        self.checkpoints = []

    def reset(self):
        self.expected = 0
        self.finished = False
        self.written = bytearray()
        self.clear_window()

    def clear_window(self):
        self.received = {}
        self.cached = {}
        self.synced = False

    def connect(self):
        return b""

    def store(self, payload):
        if not self.expected or self.finished:
            return -13
        if not 6 <= len(payload) <= 1029:
            return -8
        offset, index = unpack_from("<IB", payload)
        piece = payload[5:]
        end = offset + len(piece)
        written = len(self.written)
        if index >= 32 or end > self.expected:
            return -8
        if self.synced and not self.cached and offset >= written and (index == 0 or index in self.received):
            self.clear_window()
        if index in self.received:
            if self.received[index] != (offset, len(piece)):
                return -13
            if index in self.cached and self.cached[index] != (offset, piece):
                return -13
            return 0
        if offset < written < end or any(
            offset < start + len(data) and start < end for start, data in self.cached.values()
        ):
            return -13
        if end <= written:
            self.received[index] = offset, len(piece)
            return 0
        if offset > written:
            if len(piece) + sum(len(data) for _, data in self.cached.values()) > 4096:
                return -15
            self.cached[index] = offset, piece
        else:
            self.written.extend(piece)
            while True:
                next_piece = next((key for key, (start, _) in self.cached.items() if start == len(self.written)),
                                  None)
                if next_piece is None:
                    break
                self.written.extend(self.cached.pop(next_piece)[1])
        self.received[index] = offset, len(piece)
        return 0

    def command(self, opcode, data):
        if opcode == DATA:
            return self.store(data), b""
        if opcode == BEGIN:
            if len(data) != 4 or not (size := unpack_from("<I", data)[0]):
                return -8, b""
            if size != self.expected or self.finished:
                self.reset()
                self.expected = size
                self.begins += 1
            return 0, b""
        if data:
            return -8, b""
        if opcode == PING:
            return 0, b""
        if opcode == WIN_SYNC:
            if not self.expected:
                return -13, b""
            self.synced = True
            bitmap = sum(1 << index for index in self.received)
            self.windows.append((bitmap, len(self.written)))
            return 0, pack("<II", *self.windows[-1])
        if opcode == SYNC_OFFSET:
            self.checkpoints.append((len(self.written), crc32(self.written)))
            return 0, pack("<II", *self.checkpoints[-1])
        if opcode == FINISH:
            if not self.expected:
                return -13, b""
            if len(self.written) != self.expected:
                return -8, b""
            if not self.finished:
                self.finished = True
                self.finishes += 1
            return 0, b""
        if opcode == REBOOT:
            if not self.finished:
                return -13, b""
            self.reboots += 1
            return 0, b""
        if opcode == ABORT:
            self.reset()
            self.aborts += 1
            return 0, b""
        return -16, b""

    def receive(self, frame):
        sequence, opcode, data = request_fields(frame)
        status, payload = self.command(opcode, data)
        return b"" if opcode == DATA and status == 0 else response(sequence, opcode, status, payload)


class YModemReceiver:
    def __init__(self):
        self.state = "header"
        self.name = b""
        self.size = 0
        self.written = bytearray()
        self.commit_count = 0
        self.block = 1

    def connect(self):
        return bytes((REQUEST_CRC,))

    def receive(self, frame):
        ack = bytes((ACK,))
        nak = bytes((NAK,))
        ack_crc = bytes((ACK, REQUEST_CRC))
        if frame == bytes((CAN, CAN)):
            self.state = "header"
            return ack
        if frame == bytes((EOT,)):
            if self.state == "data" and len(self.written) == self.size:
                self.state = "eot"
                return nak
            if self.state == "eot":
                self.commit_count += 1
                self.state = "end"
            return ack_crc if self.state == "end" else nak

        kind, number, complement = frame[:3]
        payload = frame[3:-2]
        assert (kind, len(payload)) in ((SOH, 128), (STX, 1024))
        if complement != (number ^ 0xFF) or crc16(payload, 0) != int.from_bytes(frame[-2:], "big"):
            return nak
        if self.state == "header":
            assert kind == SOH and number == 0
            self.name, size, padding = payload.split(b"\0", 2)
            assert self.name and size.isdigit() and not any(padding)
            self.size = int(size)
            self.state = "data"
            return ack_crc
        if self.state == "end":
            assert kind == SOH and number == 0 and not any(payload)
            self.state = "complete"
            return ack
        if number == (self.block - 1) % 256:
            return ack if self.written else ack_crc
        if self.state not in ("data", "eot") or number != self.block or len(self.written) == self.size:
            return nak
        assert kind == STX
        size = min(len(payload), self.size - len(self.written))
        assert payload[size:] == b"\x1a" * (len(payload) - size)
        self.written.extend(payload[:size])
        self.block = (self.block + 1) % 256
        return ack


class LossyLink(flasher.TransportAdapter):
    def __init__(self, receiver, *, before=None, after=None, read_size=3):
        self.receiver = receiver
        self.before = before
        self.after = after
        self.read_size = read_size
        self.opens = 0
        self.connected = False
        self.writes = []
        self.input = bytearray()

    def open(self):
        self.opens += 1
        self.connected = True
        self.input[:] = self.receiver.connect()

    def close(self):
        self.connected = False
        self.input.clear()

    def read(self, size, timeout):
        assert self.connected
        size = min(size, self.read_size)
        data = bytes(self.input[:size])
        del self.input[:size]
        return data

    def write(self, data, timeout):
        if not self.connected:
            raise ConnectionError("link disconnected")
        self.writes.append(data)
        if self.before is not None:
            data = self.before(data)
        if data is None:
            return
        reply = self.receiver.receive(data)
        if self.after is not None:
            reply = self.after(data, reply)
        self.input.extend(reply)


def upload(link, image=IMAGE, *, reconnects=2):
    flasher.DfuFlasher(link, timeout=0.05, reconnect_delay=0, reconnects=reconnects).transfer(image)


def data_attempts(link):
    return Counter(unpack_from("<IB", frame, 6) for frame in link.writes if frame[3] == DATA)


class DfuTests(unittest.TestCase):
    def test_layout_query_and_deferred_reboot(self):
        layout = {"product_id": 0x58500001, "boot_offset": 0, "boot_size": 0x8000,
                  "slot0_offset": 0x8000, "slot0_size": 0x32000, "slot1_offset": 0x3A000,
                  "slot1_size": 0x32000, "scratch_offset": 0x6C000, "scratch_size": 0x2000}

        def after(frame, reply):
            sequence, opcode, _ = request_fields(frame)
            if opcode == 0x09:
                return response(sequence, opcode, payload=pack("<9I", *layout.values()))
            return reply

        receiver = DfuReceiver()
        sender = flasher.DfuFlasher(LossyLink(receiver, after=after))
        self.assertEqual(sender.info(), layout)
        sender.transfer(IMAGE, reboot=False)
        self.assertEqual((receiver.finishes, receiver.reboots), (1, 0))
        sender.reboot()
        self.assertEqual(receiver.reboots, 1)

    def test_hid_waits_for_each_piece_with_verification_timeout(self):
        receiver = DfuReceiver()
        link = LossyLink(receiver)
        adapter = flasher._WindowsHid(0x1A86, 0x5850, None)
        with patch.multiple(adapter, open=link.open, close=link.close, read=link.read), \
                patch.object(adapter, "write", wraps=link.write) as write:
            flasher.DfuFlasher(adapter, timeout=0.05, finish_timeout=20).transfer(IMAGE)

        writes = [(frame[3], timeout) for frame, timeout in (call.args for call in write.call_args_list)]
        data = writes[4:-3]
        self.assertEqual(data, [(DATA, 0.05), (WIN_SYNC, 20)] * ((len(IMAGE) + 1023) // 1024))
        self.assertEqual(receiver.written, IMAGE)

    def test_ble_waits_for_each_piece_with_verification_timeout(self):
        receiver = DfuReceiver()
        link = LossyLink(receiver)
        adapter = flasher._BleTransport("CHBoot-OTA")
        with patch.multiple(adapter, open=link.open, close=link.close, read=link.read), \
                patch.object(adapter, "write", wraps=link.write) as write:
            flasher.DfuFlasher(adapter, timeout=0.05, finish_timeout=20).transfer(IMAGE)

        writes = [(frame[3], timeout) for frame, timeout in (call.args for call in write.call_args_list)]
        expected = [(DATA, 20), (WIN_SYNC, 20)] * ((len(IMAGE) + 1023) // 1024)
        self.assertEqual(writes[2:4], [(SYNC_OFFSET, 20), (WIN_SYNC, 20)])
        self.assertEqual(writes[4:-3], expected)
        self.assertEqual(writes[-3], (SYNC_OFFSET, 20))
        self.assertEqual(receiver.written, IMAGE)

    def test_uart_waits_for_verification_after_a_full_window(self):
        receiver = DfuReceiver()
        link = LossyLink(receiver)
        adapter = flasher._WindowsUart("COM3", 921600)
        with patch.multiple(adapter, open=link.open, close=link.close, read=link.read), \
                patch.object(adapter, "write", wraps=link.write) as write:
            flasher.DfuFlasher(adapter, timeout=0.05, finish_timeout=20).transfer(IMAGE)

        writes = [(frame[3], timeout) for frame, timeout in (call.args for call in write.call_args_list)]
        self.assertEqual(writes[2:4], [(SYNC_OFFSET, 20), (WIN_SYNC, 20)])
        self.assertEqual(writes[4:-3], ([(DATA, 0.05)] * 4 + [(WIN_SYNC, 20)]) * 2 +
                         [(DATA, 0.05)] * 3 + [(WIN_SYNC, 20)])
        self.assertEqual(receiver.written, IMAGE)

    def test_selective_retransmission_with_window_rollover(self):
        receiver = DfuReceiver()
        dropped = {1024, 4096, 6144}

        def before(frame):
            if frame[3] == DATA and (offset := unpack_from("<I", frame, 6)[0]) in dropped:
                dropped.remove(offset)
                return None
            return frame

        link = LossyLink(receiver, before=before)
        upload(link)
        self.assertEqual(receiver.written, IMAGE)
        self.assertEqual((receiver.begins, receiver.finishes, receiver.reboots), (1, 1, 1))
        self.assertEqual(receiver.windows, [(0, 0), (0b1101, 1024), (0b1111, 4096),
                                           (0b1010, 4096), (0b1111, 8192), (0b111, len(IMAGE))])
        self.assertEqual(data_attempts(link), {
            (0, 0): 1, (1024, 1): 2, (2048, 2): 1, (3072, 3): 1,
            (4096, 0): 2, (5120, 1): 1, (6144, 2): 2, (7168, 3): 1,
            (8192, 0): 1, (9216, 1): 1, (10240, 2): 1,
        })
        self.assertFalse(link.connected)

    def test_empty_burst_does_not_use_the_preceding_window_bitmap(self):
        receiver = DfuReceiver()
        dropped = set(range(4096, 8192, 1024))

        def before(frame):
            if frame[3] == DATA and (offset := unpack_from("<I", frame, 6)[0]) in dropped:
                dropped.remove(offset)
                return None
            return frame

        link = LossyLink(receiver, before=before)
        upload(link)
        self.assertEqual(receiver.written, IMAGE)
        self.assertEqual(receiver.windows.count((0b1111, 4096)), 2)
        self.assertEqual(data_attempts(link)[(4096, 0)], 2)

    def test_reconnect_uses_checkpoint_and_keeps_cached_pieces(self):
        for base, lost_index in ((0, 1), (4096, 0)):
            with self.subTest(base=base):
                receiver = DfuReceiver()
                lost = base + lost_index * 1024
                disconnect = base + 3072
                faults = {lost, disconnect}

                def before(frame):
                    if frame[3] == DATA and (offset := unpack_from("<I", frame, 6)[0]) in faults:
                        faults.remove(offset)
                        if offset == disconnect:
                            raise ConnectionError("link disconnected during burst")
                        return None
                    return frame

                link = LossyLink(receiver, before=before)
                upload(link)
                attempts = data_attempts(link)
                self.assertEqual(link.opens, 2)
                self.assertEqual(receiver.begins, 1)
                self.assertEqual(receiver.checkpoints, [(0, 0), (lost, crc32(IMAGE[:lost])),
                                                        (len(IMAGE), crc32(IMAGE))])
                self.assertEqual(attempts[(base + 2048, 2)], 1)
                self.assertEqual(attempts[(lost, lost_index)], 2)
                self.assertEqual(attempts[(disconnect, 3)], 2)
                self.assertEqual(receiver.written, IMAGE)

    def test_reconnect_starts_again_after_receiver_reset(self):
        receiver = DfuReceiver()
        reset = False

        def before(frame):
            nonlocal reset
            if frame[3] == DATA and unpack_from("<I", frame, 6)[0] == 1024 and not reset:
                receiver.reset()
                reset = True
                raise ConnectionError("receiver reset during transfer")
            return frame

        link = LossyLink(receiver, before=before)
        upload(link)
        self.assertEqual(receiver.begins, 2)
        self.assertEqual(data_attempts(link)[(0, 0)], 2)
        self.assertEqual(receiver.written, IMAGE)

    def test_lost_finish_reply_does_not_restart_committed_image(self):
        receiver = DfuReceiver()
        disconnected = False

        def after(frame, reply):
            nonlocal disconnected
            if frame[3] == FINISH and not disconnected:
                disconnected = True
                raise ConnectionError("link disconnected after finish")
            return reply

        link = LossyLink(receiver, after=after)
        upload(link)
        self.assertEqual(link.opens, 2)
        self.assertEqual((receiver.begins, receiver.finishes, receiver.reboots), (1, 1, 1))
        self.assertEqual(sum(frame[3] == FINISH for frame in link.writes), 2)

    def test_corrupt_and_stale_responses_are_skipped(self):
        receiver = DfuReceiver()
        missed_sync = False

        def after(frame, reply):
            nonlocal missed_sync
            if frame[3] == PING:
                stale = response(0xFE, PING, -8)
                corrupt = reply[:-1] + bytes((reply[-1] ^ 1,))
                return b"Cnoise\x55" + stale + corrupt + reply
            if frame[3] == WIN_SYNC and not missed_sync:
                missed_sync = True
                return b""
            return reply

        link = LossyLink(receiver, after=after, read_size=1)
        upload(link)
        sync_frames = [frame for frame in link.writes if frame[3] == WIN_SYNC]
        self.assertEqual(sync_frames[0], sync_frames[1])
        self.assertTrue(all(count == 1 for count in data_attempts(link).values()))
        self.assertEqual(receiver.written, IMAGE)

    def test_mismatched_prefix_stops_before_data(self):
        receiver = DfuReceiver()
        receiver.expected = len(IMAGE)
        receiver.written.extend(b"\x11" * 1024)
        link = LossyLink(receiver)
        with self.assertRaisesRegex(ValueError, "CRC32 differs at offset 1024"):
            upload(link)
        self.assertEqual([frame[3] for frame in link.writes], [PING, BEGIN, SYNC_OFFSET])
        self.assertEqual(receiver.finishes, 0)

    def test_interrupt_sends_abort(self):
        receiver = DfuReceiver()

        def before(frame):
            if frame[3] == DATA and unpack_from("<I", frame, 6)[0] == 1024:
                raise KeyboardInterrupt
            return frame

        link = LossyLink(receiver, before=before)
        with self.assertRaises(KeyboardInterrupt):
            upload(link)
        self.assertEqual(receiver.expected, 0)
        self.assertEqual(receiver.aborts, 1)
        self.assertEqual(link.writes[-1][3], ABORT)

    def test_firmware_data_error_is_reported(self):
        receiver = DfuReceiver()

        def before(frame):
            sequence, opcode, payload = request_fields(frame)
            if opcode == DATA:
                body = pack("<BBH", sequence, opcode, len(payload)) + payload[:4] + b"\xff" + payload[5:]
                return b"\x55\xaa" + body + pack("<H", crc16(body, 0xFFFF))
            return frame

        link = LossyLink(receiver, before=before)
        with self.assertRaisesRegex(flasher.DfuRejected, "DFU DATA rejected with status -8") as error:
            upload(link)
        self.assertEqual((error.exception.command.name, error.exception.status), ("DATA", -8))
        self.assertEqual((link.opens, receiver.finishes), (1, 0))


class YModemTests(unittest.TestCase):
    def test_waits_for_header_verification_and_commit_before_retrying(self):
        receiver = YModemReceiver()
        link = LossyLink(receiver)
        read = link.read
        delayed = []

        def read_after_processing(size, timeout):
            if link.writes and link.input[:1] == bytes((ACK,)):
                packet = link.writes[-1][:2]
                if packet in (bytes((STX, 1)), bytes((EOT,))):
                    if timeout < 13.5:
                        return b""
                    delayed.append(packet)
            return read(size, timeout)

        with patch.object(link, "read", side_effect=read_after_processing):
            flasher.YModemSender(link, attempts=1).transfer("firmware.chb", IMAGE[:2051])
        self.assertEqual(delayed, [bytes((STX, 1)), bytes((EOT,))])
        self.assertEqual((receiver.state, receiver.commit_count), ("complete", 1))

    def test_roundtrip_with_lost_ack_and_bad_crc(self):
        receiver = YModemReceiver()
        image = IMAGE[:2051]
        lost_acks = {0, 1}
        corrupted = False

        def before(frame):
            nonlocal corrupted
            if frame[:2] == bytes((STX, 2)) and not corrupted:
                corrupted = True
                return frame[:-1] + bytes((frame[-1] ^ 1,))
            return frame

        def after(frame, reply):
            if len(frame) > 1 and frame[1] in lost_acks:
                lost_acks.remove(frame[1])
                return reply[1:]
            return reply

        link = LossyLink(receiver, before=before, after=after)
        flasher.YModemSender(link).transfer("firmware.chb", image)
        self.assertEqual((receiver.name, receiver.size), (b"firmware.chb", len(image)))
        self.assertEqual(receiver.written, image)
        self.assertEqual((receiver.state, receiver.commit_count), ("complete", 1))
        self.assertEqual([frame[:2] for frame in link.writes],
                         [b"\x01\x00", b"\x01\x00", b"\x02\x01", b"\x02\x01", b"\x02\x02",
                          b"\x02\x02", b"\x02\x03", b"\x04", b"\x04", b"\x01\x00"])

    def test_block_number_wraps_at_256(self):
        receiver = YModemReceiver()
        image = IMAGE * 26
        link = LossyLink(receiver)
        flasher.YModemSender(link, attempts=1).transfer("update.chb", image)
        self.assertEqual(receiver.written, image)
        self.assertEqual([frame[1] for frame in link.writes[255:258]], [255, 0, 1])
        self.assertEqual(receiver.state, "complete")

    def test_invalid_header_is_rejected_before_connecting(self):
        link = LossyLink(YModemReceiver())
        with self.assertRaisesRegex(ValueError, "invalid YModem filename"):
            flasher.YModemSender(link).transfer("x" * 127, b"data")
        self.assertEqual(link.opens, 0)


class Uf2Tests(unittest.TestCase):
    def test_block_headers_and_unpadded_image_length(self):
        image = IMAGE[:600]
        uf2 = pack_uf2(image, family_id=0x5850)
        self.assertEqual(len(uf2), 3 * 512)
        payloads = []
        for index, offset in enumerate(range(0, len(uf2), 512)):
            block = uf2[offset:offset + 512]
            size = min(256, len(image) - index * 256)
            self.assertEqual(unpack_from("<8I", block),
                             (0x0A324655, 0x9E5D5157, 0x2000, index * 256, size, index, 3, 0x5850))
            self.assertEqual(unpack_from("<I", block, 508)[0], 0x0AB16F30)
            self.assertEqual(block[32 + size:508], bytes(476 - size))
            payloads.append(block[32:32 + size])
        self.assertEqual(b"".join(payloads), image)
        self.assertEqual(unpack_from("<I", pack_uf2(image), 8)[0], 0)
        with self.assertRaises(ValueError):
            pack_uf2(b"")

    def test_module_command_mount_and_existing_uf2(self):
        directory = Path(self.enterContext(TemporaryDirectory()))
        mount = directory / "CHBOOT"
        mount.mkdir()
        image = directory / "firmware.chb"
        image.write_bytes(IMAGE)
        self.assertEqual(flasher.main([str(image), "--channel", "uf2", "--mount", str(mount)]), 0)
        self.assertEqual((mount / "firmware.uf2").read_bytes(), pack_uf2(IMAGE))
        self.assertEqual(tool_main(["flash", str(image), "--transport", "uf2", "--mount", str(mount)]), 0)
        self.assertEqual((mount / "firmware.uf2").read_bytes(), pack_uf2(IMAGE))
        packed = directory / "existing.uf2"
        packed.write_bytes(pack_uf2(IMAGE, family_id=0x5850))
        flasher.flash(packed, transport="uf2", mount=mount)
        self.assertEqual((mount / packed.name).read_bytes(), packed.read_bytes())


class BackendTests(unittest.TestCase):
    def test_flash_command_uses_ymodem_and_uart_options(self):
        image = Path(self.enterContext(TemporaryDirectory())) / "update.chb"
        image.write_bytes(IMAGE)
        receiver = YModemReceiver()
        with patch.object(flasher, "_uart_adapter", return_value=LossyLink(receiver)) as uart:
            self.assertEqual(tool_main(["flash", str(image), "--channel", "uart", "--port", "COM42",
                                        "--baud", "115200", "--protocol", "ymodem"]), 0)
        uart.assert_called_once_with("COM42", 115200)
        self.assertEqual(receiver.written, IMAGE)

    def test_existing_flash_command_uses_uart_device(self):
        directory = Path(self.enterContext(TemporaryDirectory()))
        image = directory / "update.chb"
        image.write_bytes(IMAGE)
        receiver = DfuReceiver()
        with patch.object(flasher, "_uart_adapter", return_value=LossyLink(receiver)) as uart:
            self.assertEqual(tool_main(["flash", str(image), "--transport", "uart", "--device", "COM42"]), 0)
        uart.assert_called_once_with("COM42", 921600)
        self.assertEqual(receiver.written, IMAGE)

    def test_uart_selects_native_backend_without_pyserial(self):
        with patch.dict(sys.modules, {"serial": None}):
            adapter = flasher._uart_adapter("uart-port", 921600)
        expected = flasher._WindowsUart if os.name == "nt" else flasher._PosixUart
        self.assertIsInstance(adapter, expected)

    def test_hidapi_reports_keep_the_stream_aligned(self):
        reports = []

        class Device:
            def open_path(self, path):
                self.path = path

            def close(self):
                self.path = None

            def read(self, size, timeout):
                return bytes(range(size))

            def write(self, report):
                reports.append(report)
                return len(report)

        device = Device()
        collection = {"serial_number": "unit1", "usage_page": 0xFF00, "path": b"unit1-path"}
        other = {"serial_number": "unit1", "usage_page": 1, "path": b"unrelated-path"}

        def enumerate_devices(vid, pid):
            self.assertEqual((vid, pid), (0x1A86, 0x5850))
            return [other, collection]

        hid = SimpleNamespace(device=lambda: device, enumerate=enumerate_devices)
        with patch.dict(sys.modules, {"hid": hid}):
            adapter = flasher._hid_adapter(0x1A86, 0x5850, "unit1")
        with adapter:
            self.assertEqual(device.path, b"unit1-path")
            data = bytes(range(130))
            adapter.write(data, 1)
            self.assertEqual(reports, [b"\0" + data[:64], b"\0" + data[64:128], b"\0" + data[128:] + bytes(62)])
            self.assertEqual(adapter.read(5, 1) + adapter.read(64, 1), bytes(range(64)))
        self.assertIsNone(device.path)

    def test_ble_gatt_writes_with_response_and_reads_notifications(self):
        writes = []
        connected = []
        rx = SimpleNamespace(max_write_without_response_size=4)
        tx = object()
        service_id = "0000fe58-0000-1000-8000-00805f9b34fb"
        characteristics = {
            "0000fe59-0000-1000-8000-00805f9b34fb": rx,
            "0000fe5a-0000-1000-8000-00805f9b34fb": tx,
        }
        peripheral = SimpleNamespace(name=None, address="01:02:03:04:05:06")

        class Scanner:
            @staticmethod
            async def find_device_by_filter(callback, timeout):
                if callback(peripheral, SimpleNamespace(local_name="CHBoot-OTA")):
                    return peripheral

        class Client:
            def __init__(self, device, *, disconnected_callback):
                self.device = device
                self.disconnected_callback = disconnected_callback
                self.is_connected = False
                self.services = self

            def get_service(self, uuid):
                if uuid == service_id:
                    return SimpleNamespace(get_characteristic=characteristics.get)

            async def connect(self):
                self.is_connected = True
                connected.append(self.device)

            async def disconnect(self):
                self.is_connected = False
                self.disconnected_callback(self)
                connected.pop()

            async def start_notify(self, characteristic, callback):
                if characteristic is tx:
                    callback(tx, bytearray(b"response"))

            async def write_gatt_char(self, characteristic, data, *, response):
                writes.append((characteristic, data, response))

        bleak = SimpleNamespace(BleakClient=Client, BleakScanner=Scanner)
        errors = SimpleNamespace(BleakError=type("BleakError", (Exception,), {}))
        with patch.dict(sys.modules, {"bleak": bleak, "bleak.exc": errors}):
            with flasher._BleTransport("CHBoot-OTA") as adapter:
                self.assertEqual(connected, [peripheral])
                adapter.write(b"abcdefghij", 1.0)
                self.assertEqual(writes, [(rx, b"abcd", True), (rx, b"efgh", True), (rx, b"ij", True)])
                self.assertEqual(adapter.read(3, 1) + adapter.read(8, 1), b"response")
                self.assertEqual(adapter.read(8, 0.02), b"")
        self.assertFalse(connected)

    def test_ble_gatt_stops_on_a_rejected_write(self):
        writes = []

        async def write_gatt_char(characteristic, data, *, response):
            writes.append((characteristic, data, response))
            if len(writes) == 2:
                raise OSError("ATT write rejected")

        adapter = flasher._BleTransport("CHBoot-OTA")
        adapter._rx = SimpleNamespace(max_write_without_response_size=512)
        adapter._client = SimpleNamespace(is_connected=True, write_gatt_char=write_gatt_char)
        data = bytes(range(250)) * 3
        with self.assertRaisesRegex(OSError, "ATT write rejected"):
            asyncio.run(adapter._write_stream(data))
        self.assertEqual(writes, [(adapter._rx, data[:244], True), (adapter._rx, data[244:488], True)])

    def test_missing_bleak_reports_install_command(self):
        with patch.dict(sys.modules, {"bleak": None}):
            with self.assertRaisesRegex(ValueError, r"python -m pip install bleak"):
                flasher._BleTransport("CHBoot-OTA").open()
