#!/usr/bin/env python3
"""Exercise peer read shutdown partway through a Wayland request batch."""
import os
import select
import socket
import struct
from pathlib import Path


def request(target, opcode, args):
    return struct.pack("=II", target, ((8 + len(args)) << 16) | opcode) + args


def word(value):
    return struct.pack("=I", value)


def read_exact(stream, size):
    data = stream.read(size)
    if len(data) != size:
        raise RuntimeError("compositor dropped the connection during discovery")
    return data


def compositor_name(peer):
    # wl_display.get_registry(2), wl_display.sync(3)
    peer.sendall(request(1, 1, word(2)) + request(1, 0, word(3)))
    name = None
    with peer.makefile("rb") as stream:
        while True:
            target, header = struct.unpack("=II", read_exact(stream, 8))
            payload = read_exact(stream, (header >> 16) - 8)
            if target == 3:
                if name is not None:
                    return name
                raise RuntimeError("missing wl_compositor")
            if target == 2 and payload[8:].startswith(b"wl_compositor\0"):
                name = payload[:4]


with socket.socket(socket.AF_UNIX) as peer:
    peer.settimeout(3)
    peer.connect(str(Path(os.environ["XDG_RUNTIME_DIR"]) / os.environ["WAYLAND_DISPLAY"]))
    name = compositor_name(peer)
    # Bind wl_compositor(4), create wl_surface(5), then queue a reply before
    # commits. Writes now fail, but the server still has requests to decode.
    bind = name + word(14) + b"wl_compositor\0\0\0" + word(1) + word(4)
    batch = request(2, 0, bind) + request(4, 0, word(5))
    batch += request(1, 0, word(6)) + request(5, 6, b"") * 16
    peer.shutdown(socket.SHUT_RD)
    peer.sendall(batch)
    poll = select.poll()
    poll.register(peer, select.POLLHUP)
    if not poll.poll(3000):
        raise RuntimeError("compositor did not retire the disconnected client")
