#!/usr/bin/env python3
"""WS LOGIN is rate limited (review 2026-12 #2). Booted with CEL_AUTH_RATELIMIT=3/60.
Direct mode (default): the 4th login from this IP on one socket is refused, and a
fresh socket from the same IP is refused too (the bucket is per IP, not per socket).
CEL_TRUST_PROXY=1 (WS_RL_MODE=proxy): the per-IP key is skipped (the peer is the
proxy), but the per-account key still refuses the 4th guess against one email,
while a different email is still allowed.
"""
import os, sys
from urllib.parse import urlparse
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from realtime_filter import connect, ws_send, ws_recv_app, OP_LOGIN


def connect_host(host, port, host_hdr):
    import base64, socket
    s = socket.create_connection((host, port), timeout=10)
    key = base64.b64encode(os.urandom(16)).decode()
    s.sendall((f"GET / HTTP/1.1\r\nHost: {host_hdr}\r\nUpgrade: websocket\r\n"
               f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n"
               f"Sec-WebSocket-Version: 13\r\n\r\n").encode())
    buf = b""
    while b"\r\n\r\n" not in buf:
        buf += s.recv(4096)
    return s


def main():
    u = urlparse(sys.argv[1]); host, port = u.hostname, u.port
    mode = os.environ.get("WS_RL_MODE", "direct")
    ok = fail = 0
    def chk(name, cond, detail=""):
        nonlocal ok, fail
        print(f"  {'ok' if cond else 'FAIL':<5} {name:<48} {detail}")
        ok += bool(cond); fail += (not cond)

    def login(s, email, pw, mid):
        ws_send(s, OP_LOGIN, mid, {"email": email, "password": pw})
        return ws_recv_app(s)[1]

    s = connect(host, port)
    res = [login(s, "editor@cellar.dev", "wrong-pw", i) for i in range(1, 5)]
    limited = [r.get("message") == "too many requests" for r in res]
    chk(f"[{mode}] first 3 guesses reach auth", not any(limited[:3]), str(res[:3]))
    chk(f"[{mode}] 4th guess refused", limited[3], str(res[3]))
    if mode == "direct":
        s2 = connect(host, port)
        r = login(s2, "viewer@cellar.dev", "viewer-pw", 9)
        chk("[direct] new socket, same IP, other email: refused", r.get("message") == "too many requests", str(r))
    else:
        r = login(s, "viewer@cellar.dev", "viewer-pw", 9)
        chk("[proxy] other email still allowed", bool(r.get("token")), str(r))
        # a different Host spelling reaches the same app: it must share the bucket
        s3 = connect_host(host, port, "Other.EXAMPLE:9")
        r = login(s3, "EDITOR@cellar.dev", "wrong-pw", 10)
        chk("[proxy] Host/case variant shares the account bucket", r.get("message") == "too many requests", str(r))
    print(f"\n{'PASS' if fail == 0 else 'FAIL'}  ({ok} ok, {fail} failed)")
    return 1 if fail else 0


if __name__ == "__main__":
    sys.exit(main())
