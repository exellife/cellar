#!/usr/bin/env python3
"""LuaJIT hook re-entry regression (FEEDBACK: segfault on a large rpc args array).
A WS client subscribes to notes; an rpc then walks a large args array and calls
cellar.rt_emit per inserted row. Before the fix this SIGSEGV'd the whole process
once the loop got hot (a compiled trace re-entering the same lua_State through the
on_realtime filter). Checks: every batch size succeeds, the server stays up, the
subscriber still gets the CHANGEs, and cellar.len() counts a proxied array.
Booted by run_with_server with CEL_HOOKS_FILE=tests/hooks_rt_bulk.lua.
"""
import http.client, json, os, socket, sys, time
from urllib.parse import urlparse

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from realtime_filter import connect, ws_send, ws_recv_app, OP_LOGIN, OP_SUBSCRIBE, OP_CHANGE

ADMIN = ("admin@cellar.dev", "s3cret-admin")


def main():
    u = urlparse(sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:8080/")
    host, port = u.hostname or "127.0.0.1", u.port or 8080
    ok = fail = 0

    def chk(name, cond, detail=""):
        nonlocal ok, fail
        print(f"  {'ok' if cond else 'FAIL':<5} {name:<44} {detail}")
        ok += bool(cond); fail += (not cond)

    def req(method, path, body=None, token=None):
        c = http.client.HTTPConnection(host, port, timeout=60)
        h = {"Content-Type": "application/json"}
        if token: h["Authorization"] = "Bearer " + token
        c.request(method, path, body=json.dumps(body) if body is not None else None, headers=h)
        r = c.getresponse(); data = r.read(); c.close()
        try: return r.status, json.loads(data)
        except Exception: return r.status, None

    s, b = req("POST", "/auth/login", {"email": ADMIN[0], "password": ADMIN[1]})
    token = (b or {}).get("token")
    chk("login", bool(token))

    ws = connect(host, port)
    ws_send(ws, OP_LOGIN, 1, {"email": ADMIN[0], "password": ADMIN[1]})
    _op, body = ws_recv_app(ws)
    ws_send(ws, OP_SUBSCRIBE, 2, {"token": body.get("token"), "table": "notes"})
    _op, body = ws_recv_app(ws)
    chk("subscribe notes", body.get("status") == "ok", str(body))

    total = 0
    for rnd, (n, k) in enumerate([(5, 2), (50, 2), (279, 2), (500, 3), (1000, 3), (1000, 3)]):
        items = [{"title": f"bulk-{rnd}-{i}", "codes": [f"C{i}-{j}" for j in range(k)]} for i in range(n)]
        try:
            s, b = req("POST", "/rpc/bulk", {"items": items}, token=token)
        except (ConnectionError, OSError) as e:
            s, b = None, str(e)
        res = (b or {}).get("result", {}) if isinstance(b, dict) else {}
        chk(f"bulk {n}x{k} -> 200, all imported", s == 200 and res.get("imported") == n,
            f"status={s} result={res if res else b}")
        chk(f"cellar.len(items) == {n}", res.get("len") == n, str(res.get("len")))
        total += n

    s, _ = req("GET", "/health")
    chk("server still up", s == 200, f"status={s}")

    got, deadline = 0, time.time() + 20
    while got < total and time.time() < deadline:
        try:
            aop, _b = ws_recv_app(ws, timeout=max(0.1, deadline - time.time()))
        except (socket.timeout, ConnectionError):
            break
        if aop == OP_CHANGE: got += 1
    chk("subscriber received every CHANGE", got == total, f"{got}/{total}")
    ws.close()

    print(f"\n{'PASS' if fail == 0 else 'FAIL'}  ({ok} ok, {fail} failed)")
    return 1 if fail else 0


if __name__ == "__main__":
    sys.exit(main())
