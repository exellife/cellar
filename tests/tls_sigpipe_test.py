#!/usr/bin/env python3
"""TLS SIGPIPE regression (review 2026-12 #13). With cellar serving HTTPS itself,
clients that pipeline requests and then reset the connection without reading make
the server write to a dead socket. Before the fix that raised SIGPIPE and killed
the process (exit 141). Checks the server still answers afterwards.
Booted by tls_sigpipe_test.sh (self-signed cert, CEL_TLS_CERT/KEY).
"""
import socket, ssl, struct, sys, threading
from urllib.parse import urlparse


def tls_conn(host, port):
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    raw = socket.create_connection((host, port), timeout=5)
    return ctx.wrap_socket(raw, server_hostname=host)


def abuse(host, port, rounds):
    req = (f"GET /openapi.json HTTP/1.1\r\nHost: {host}\r\n\r\n" * 20).encode()
    for _ in range(rounds):
        try:
            s = tls_conn(host, port)
            s.sendall(req)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            s.close()                      # RST while the server is still writing
        except OSError:
            pass


def main():
    u = urlparse(sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:8443/")
    host, port = u.hostname or "127.0.0.1", u.port or 8443
    ts = [threading.Thread(target=abuse, args=(host, port, 40)) for _ in range(16)]
    for t in ts: t.start()
    for t in ts: t.join()

    try:
        s = tls_conn(host, port)
        s.sendall(f"GET /health HTTP/1.1\r\nHost: {host}\r\nConnection: close\r\n\r\n".encode())
        data = s.recv(4096); s.close()
        alive = data.startswith(b"HTTP/1.1 200")
    except OSError as e:
        alive, data = False, str(e).encode()
    print(f"  {'ok' if alive else 'FAIL':<5} server alive after 640 reset TLS clients  {data[:40]!r}")
    print(f"\n{'PASS' if alive else 'FAIL'}")
    return 0 if alive else 1


if __name__ == "__main__":
    sys.exit(main())
