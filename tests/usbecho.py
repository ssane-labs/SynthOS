#!/usr/bin/env python3
"""The far end of the test's USB serial adapter (QEMU's usb-serial, an FTDI chip): a TCP server on 127.0.0.1
that sends back every byte it gets, as a loopback plug on the adapter's lines would. The line "UNPLUG" closes the
connection for good, and QEMU unplugs the adapter when its far end goes. With a second argument, that file is
made once the server listens."""
import socket
import sys


def main():
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", int(sys.argv[1])))
    srv.listen(1)
    if len(sys.argv) > 2:
        open(sys.argv[2], "w").close()
    while True:
        conn, _ = srv.accept()
        seen = b""
        with conn:
            while True:
                data = conn.recv(4096)
                if not data:
                    break
                seen = (seen + data)[-64:]
                if b"UNPLUG" in seen:
                    return
                conn.sendall(data)


if __name__ == "__main__":
    main()
