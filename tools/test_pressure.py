"""Deterministic short reads and disconnects in loopback load and reload tests."""
import io
import unittest
from unittest.mock import MagicMock, patch

import pressure_test as pressure
import reload_matrix_test as matrix


UPGRADE = b'HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n'
WELCOME = b'\x81\x12[xs3-ws] connected'
ECHO = b'\x81\x08pressure'


class ShortReads(io.BytesIO):
    def readinto(self, buf):
        return super().readinto(memoryview(buf)[:1])


class PressureTests(unittest.TestCase):
    def run_one(self, worker, data):
        stream = MagicMock()
        stream.__enter__.return_value = stream
        stream.makefile.return_value = io.BufferedReader(ShortReads(data))
        # Never let an EOF regression spin the test runner.
        stream.recv.side_effect = [b'', AssertionError('read after EOF')]
        with patch.dict(pressure.PORTS, {'ws-echo': 1, 'tcp-echo': 2}), \
             patch.object(pressure.socket, 'create_connection', return_value=stream), \
             patch.object(pressure, 'time') as clock:
            clock.monotonic.side_effect = [0, 1]
            return worker(1, 0)

    def test_split_banner_and_tcp_echo(self):
        self.assertEqual(self.run_one(pressure.tcp_worker, b'[xs3-tcp] host=echo ok\npressure'), (1, 0))

    def test_split_welcome_and_ws_echo(self):
        self.assertEqual(self.run_one(pressure.ws_worker, UPGRADE + WELCOME + ECHO), (1, 0))

    def test_upgrade_must_finish(self):
        for data in [b'', UPGRADE[:-2], b'HTTP/1.1 400 Bad Request\r\n\r\n', UPGRADE + WELCOME[:-1]]:
            with self.subTest(data=data), self.assertRaises(ConnectionError):
                self.run_one(pressure.ws_worker, data)

    def test_only_complete_text_echo_counts(self):
        for reply in [ECHO[:-1], b'\x82\x08pressure', b'\x81\x09xpressure']:
            with self.subTest(reply=reply):
                self.assertEqual(self.run_one(pressure.ws_worker, UPGRADE + WELCOME + reply), (0, 1))

    def test_wrong_datagram_is_only_an_error(self):
        with patch.dict(pressure.PORTS, {'telemetry': 3}), \
             patch.object(pressure.socket, 'socket') as factory, patch.object(pressure, 'time') as clock:
            factory.return_value.__enter__.return_value.recvfrom.return_value = (b'other', None)
            clock.monotonic.side_effect = [0, 1]
            self.assertEqual(pressure.udp_worker(1, 0), (0, 1))


class ReloadReads(unittest.TestCase):
    def test_upgrade_eof_closes_socket(self):
        stream = MagicMock()
        stream.recv.side_effect = [b'', AssertionError('read after EOF')]
        with patch.object(matrix, 'stream_open', return_value=stream), self.assertRaises(EOFError):
            matrix.ws_open(1)
        stream.close.assert_called_once()

    def test_split_replies(self):
        stream = MagicMock()
        stream.recv.side_effect = [bytes([b]) for b in UPGRADE + WELCOME + ECHO + b'tcp']
        with patch.object(matrix, 'stream_open', return_value=stream):
            matrix.ws_echo(matrix.ws_open(1), b'pressure')
        matrix.tcp_echo(stream, b'tcp')

    def test_wrong_frame_cannot_pass_on_substring(self):
        for reply in (b'\x82\x08pressure', b'\x81\x09xpressure'):
            stream = MagicMock()
            stream.recv.side_effect = io.BytesIO(reply).read
            with self.subTest(reply=reply), self.assertRaises(AssertionError):
                matrix.ws_echo(stream, b'pressure')
