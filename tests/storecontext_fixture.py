#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""The service for tests/storecontext.c addons: the app and three made-up
add-ons. 0 is not owned, 1 is, 2 is too but has two SKUs. No account, no network.

  storecontext_fixture.py DIRECTORY    listens on DIRECTORY/xodus.sock"""
import os, socket, struct, sys, threading
from pathlib import Path


def u(n): return struct.pack('<I', n)
def text(s): return u(len(s)) + s.encode()


def product(index, skus):
    b = u(2) + b''.join(map(text, [f'9CATALOG000{index}', f'product {index}', 'description', 'en-US', f'offer-{index}']))
    b += u(skus)
    for i in range(skus):
        b += b''.join(map(text, [f'001{i}', 'SKU title', 'SKU description', 'en-US'])) + u(0) + u(0)
        b += u(1) + text('availability') + struct.pack('<ff', 3, 2) + text('USD') + struct.pack('<Q', 0)
    return b + u(0)  # no images


def exact(s, n):
    b = b''
    while len(b) < n:
        chunk = s.recv(n - len(b))
        if not chunk: raise EOFError
        b += chunk
    return b


def serve(conn):
    with conn:
        try:
            magic, size = struct.unpack('<II', exact(conn, 8))
            if magic == 0x58445345 and size == 1:  # Store entitlement, version 1
                product_id = exact(conn, struct.unpack('<I', exact(conn, 4))[0])
                conn.sendall(u(1) + u(product_id != b'9CATALOG0000'))
            elif magic == 0x58445343:  # catalog
                exact(conn, size)
                reply = u(1) + u(0) + u(3) + product(0, 1) + product(1, 1) + product(2, 2)
                conn.sendall(b'CSDX' + u(len(reply)) + reply)
        except (EOFError, BrokenPipeError):
            pass


root = Path(sys.argv[1])
root.mkdir(mode=0o700, parents=True, exist_ok=True)
listener = socket.socket(socket.AF_UNIX)
listener.bind(str(root / 'xodus.sock'))
os.chmod(root / 'xodus.sock', 0o600)
listener.listen()
while True:
    threading.Thread(target=serve, args=(listener.accept()[0],), daemon=True).start()
