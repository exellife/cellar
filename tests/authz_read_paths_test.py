#!/usr/bin/env python3
"""authorize() gates every read path (review 2026-12 #7). Booted with
CEL_HOOKS_FILE=tests/hooks_authz_read.lua (viewers denied list on categories,
items, notes). The viewer is refused on a direct list, an embed, a sync pull and a
realtime subscribe; admin is not.
"""
import http.client, json, os, sys
from urllib.parse import urlparse
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from realtime_filter import connect, ws_send, ws_recv_app, OP_LOGIN, OP_SUBSCRIBE

HOST = PORT = None


def req(method, path, body=None, token=None):
    c = http.client.HTTPConnection(HOST, PORT, timeout=10)
    h = {"Content-Type": "application/json"}
    if token: h["Authorization"] = "Bearer " + token
    c.request(method, path, body=json.dumps(body) if body is not None else None, headers=h)
    r = c.getresponse(); data = r.read(); c.close()
    try: return r.status, json.loads(data)
    except Exception: return r.status, None


def login(e, p):
    return (req("POST", "/auth/login", {"email": e, "password": p})[1] or {}).get("token")


def subscribe(email, pw, table):
    s = connect(HOST, PORT)
    ws_send(s, OP_LOGIN, 1, {"email": email, "password": pw})
    tok = ws_recv_app(s)[1].get("token")
    ws_send(s, OP_SUBSCRIBE, 2, {"token": tok, "table": table})
    body = ws_recv_app(s)[1]; s.close()
    return body


def main():
    ok = fail = 0
    def chk(name, cond, detail=""):
        nonlocal ok, fail
        print(f"  {'ok' if cond else 'FAIL':<5} {name:<46} {detail}")
        ok += bool(cond); fail += (not cond)

    admin, viewer = login("admin@cellar.dev", "s3cret-admin"), login("viewer@cellar.dev", "viewer-pw")
    req("POST", "/sync/push", {"mutations": [{"op": "put", "table": "items", "id": "authz-1",
                                              "values": {"name": "x"}}]}, token=admin)

    s, _ = req("GET", "/api/categories", token=viewer)
    chk("viewer list categories -> 403 (baseline)", s == 403, f"status={s}")
    s, _ = req("GET", "/api/products?embed=categories", token=viewer)
    chk("viewer embed categories -> 403", s == 403, f"status={s}")
    s, _ = req("GET", "/api/products?embed=categories", token=admin)
    chk("admin embed categories -> 200", s == 200, f"status={s}")

    s, b = req("POST", "/sync/pull", {"since": 0}, token=viewer)
    chk("viewer sync pull omits items", s == 200 and "items" not in ((b or {}).get("changes") or {}),
        f"status={s} tables={list(((b or {}).get('changes') or {}).keys())}")
    s, b = req("POST", "/sync/pull", {"since": 0}, token=admin)
    chk("admin sync pull includes items", s == 200 and "items" in ((b or {}).get("changes") or {}), f"status={s}")

    r = subscribe("viewer@cellar.dev", "viewer-pw", "notes")
    chk("viewer subscribe notes -> denied", r.get("status") != "ok", str(r))
    r = subscribe("admin@cellar.dev", "s3cret-admin", "notes")
    chk("admin subscribe notes -> ok", r.get("status") == "ok", str(r))

    print(f"\n{'PASS' if fail == 0 else 'FAIL'}  ({ok} ok, {fail} failed)")
    return 1 if fail else 0


if __name__ == "__main__":
    u = urlparse(sys.argv[1]); HOST, PORT = u.hostname, u.port
    sys.exit(main())
