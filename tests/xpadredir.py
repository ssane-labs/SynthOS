#!/usr/bin/env python3
"""An Xbox 360 controller (045e:028e) for QEMU's usb-redir device: a TCP server on 127.0.0.1 that speaks the
usbredir protocol as the USB host side, so the guest sees a wired pad on its USB bus. QEMU has no game controller
of its own.

The pad holds A, RB and up on the d-pad, the left trigger at 200 and its sticks at fixed places. When the guest sets
its motors (an OUT report 00 08 00 low high), it lets go of them all and holds B, and reports the motors' strengths
as its triggers and the number its ring was set to (01 03 n) as the left stick's X, so a test can see both arrive.
With a second argument, that file is made once the server listens."""
import socket
import struct
import sys

DEVICE = bytes([0x12, 0x01, 0x00, 0x02, 0xff, 0xff, 0xff, 0x08, 0x5e, 0x04, 0x8e, 0x02, 0x14, 0x01,
                0x01, 0x02, 0x03, 0x01])
INTERFACE = bytes([0x09, 0x04, 0x00, 0x00, 0x02, 0xff, 0x5d, 0x01, 0x00])
UNKNOWN = bytes([0x11, 0x21, 0x00, 0x01, 0x01, 0x25, 0x81, 0x14, 0x00, 0x00, 0x00, 0x00, 0x13, 0x01, 0x08,
                 0x00, 0x00])  # the pad's own class descriptor, which a driver must step over
EP_IN = bytes([0x07, 0x05, 0x81, 0x03, 0x20, 0x00, 0x04])
EP_OUT = bytes([0x07, 0x05, 0x01, 0x03, 0x20, 0x00, 0x08])
BODY = INTERFACE + UNKNOWN + EP_IN + EP_OUT
CONFIG = bytes([0x09, 0x02, 9 + len(BODY), 0x00, 0x01, 0x01, 0x00, 0xa0, 0xfa]) + BODY
STRINGS = {1: "Microsoft", 2: "Controller", 3: "0B5D9A1"}

HELLO, DEVICE_CONNECT, RESET, INTERFACE_INFO, EP_INFO = 0, 1, 3, 4, 5
SET_CONFIGURATION, GET_CONFIGURATION, CONFIGURATION_STATUS = 6, 7, 8
SET_ALT_SETTING, GET_ALT_SETTING, ALT_SETTING_STATUS = 9, 10, 11
START_INTERRUPT, STOP_INTERRUPT, INTERRUPT_STATUS = 15, 16, 17
CANCEL = 21
CONTROL, INTERRUPT = 100, 103
CAPS = (1 << 1) | (1 << 4) | (1 << 5) | (1 << 6)  # device version, max packet sizes, 64-bit ids, 32-bit bulk
# lengths (QEMU wants the last three on an xHCI bus); ids are 64-bit once both ends have said so in their hellos


def report(buttons, lt, rt, lx, ly, rx, ry):
    return struct.pack("<BBHBBhhhh6x", 0x00, 0x14, buttons, lt, rt, lx, ly, rx, ry)


HELD = report(0x1000 | 0x0200 | 0x0001, 200, 0, 12345, -23456, -32768, 32767)


class Pad:
    def __init__(self, conn):
        self.conn = conn
        self.buf = b""
        self.receiving = False
        self.wide = False
        self.led = 0
        self.config = 0

    def send(self, kind, header, data=b"", ident=0):
        body = header + data
        head = struct.pack("<IIQ" if self.wide else "<III", kind, len(body), ident)
        self.conn.sendall(head + body)

    def descriptor(self, value, index, length):
        kind, number = value >> 8, value & 0xff
        if kind == 1:
            data = DEVICE
        elif kind == 2:
            data = CONFIG
        elif kind == 3 and number == 0:
            data = bytes([4, 3, 0x09, 0x04])
        elif kind == 3 and number in STRINGS:
            text = STRINGS[number].encode("utf-16-le")
            data = bytes([2 + len(text), 3]) + text
        else:
            return None
        return data[:length]

    def control(self, ident, body):
        endpoint, request, rtype, _, value, index, length = struct.unpack_from("<BBBBHHH", body)
        data, status = b"", 0
        if rtype & 0x80:
            if rtype == 0x80 and request == 6:
                got = self.descriptor(value, index, length)
                if got is None:
                    status = 4  # stall
                else:
                    data = got
            elif rtype == 0x80 and request == 0:
                data = b"\x00\x00"[:length]
            else:
                status = 4
        header = struct.pack("<BBBBHHH", endpoint, request, rtype, status, value, index, len(data))
        self.send(CONTROL, header, data, ident)

    def interrupt_out(self, ident, body):
        endpoint, _, length = struct.unpack_from("<BBH", body)
        data = body[4:4 + length]
        self.send(INTERRUPT, struct.pack("<BBH", endpoint, 0, length), b"", ident)
        if len(data) >= 3 and data[0] == 0x01 and data[1] == 0x03:
            self.led = data[2]
        elif len(data) >= 5 and data[0] == 0x00 and data[1] == 0x08 and (data[3] or data[4]):
            self.push(report(0x2000, data[3], data[4], self.led, 0, 0, 0))

    def push(self, data):
        if self.receiving:
            self.send(INTERRUPT, struct.pack("<BBH", 0x81, 0, len(data)), data)

    def connect(self):
        interfaces = struct.pack("<I", 1) + bytes([0] + [0] * 31) + bytes([0xff] + [0] * 31) + \
            bytes([0x5d] + [0] * 31) + bytes([0x01] + [0] * 31)
        self.send(INTERFACE_INFO, interfaces)
        types, intervals, owners, sizes = [255] * 32, [0] * 32, [0] * 32, [0] * 32
        types[0] = types[16] = 0
        sizes[0] = sizes[16] = 8
        types[17], intervals[17], sizes[17] = 3, 4, 32  # 0x81
        types[1], intervals[1], sizes[1] = 3, 8, 32  # 0x01
        self.send(EP_INFO, bytes(types) + bytes(intervals) + bytes(owners) + struct.pack("<32H", *sizes))
        self.send(DEVICE_CONNECT, struct.pack("<BBBBHHH", 1, 0xff, 0xff, 0xff, 0x045e, 0x028e, 0x0114))

    def handle(self, kind, ident, body):
        if kind == HELLO:
            caps = struct.unpack_from("<I", body, 64)[0] if len(body) >= 68 else 0
            self.wide = bool(caps & (1 << 5))
            self.connect()
        elif kind == CONTROL:
            self.control(ident, body)
        elif kind == INTERRUPT:
            self.interrupt_out(ident, body)
        elif kind == SET_CONFIGURATION:
            self.config = body[0]
            self.send(CONFIGURATION_STATUS, bytes([0, self.config]), b"", ident)
        elif kind == GET_CONFIGURATION:
            self.send(CONFIGURATION_STATUS, bytes([0, self.config]), b"", ident)
        elif kind == SET_ALT_SETTING:
            self.send(ALT_SETTING_STATUS, bytes([0, body[0], body[1]]), b"", ident)
        elif kind == GET_ALT_SETTING:
            self.send(ALT_SETTING_STATUS, bytes([0, body[0], 0]), b"", ident)
        elif kind == START_INTERRUPT:
            self.send(INTERRUPT_STATUS, bytes([0, body[0]]), b"", ident)
            if body[0] == 0x81 and not self.receiving:
                self.receiving = True
                self.push(HELD)
        elif kind == STOP_INTERRUPT:
            self.receiving = False
            self.send(INTERRUPT_STATUS, bytes([0, body[0]]), b"", ident)

    def run(self):
        self.send(HELLO, b"xpadredir 1".ljust(64, b"\0"), struct.pack("<I", CAPS))
        while True:
            data = self.conn.recv(65536)
            if not data:
                return
            self.buf += data
            while True:
                size = 16 if self.wide else 12
                if len(self.buf) < size:
                    break
                kind, length, ident = struct.unpack_from("<IIQ" if self.wide else "<III", self.buf)
                if len(self.buf) < size + length:
                    break
                body = self.buf[size:size + length]
                self.buf = self.buf[size + length:]
                self.handle(kind, ident, body)


def main():
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", int(sys.argv[1])))
    srv.listen(1)
    if len(sys.argv) > 2:
        open(sys.argv[2], "w").close()
    while True:
        conn, _ = srv.accept()
        with conn:
            try:
                Pad(conn).run()
            except OSError:
                pass


if __name__ == "__main__":
    main()
