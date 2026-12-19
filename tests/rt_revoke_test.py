#!/usr/bin/env python3
"""Realtime subscriptions die with their session (review 2026-12 #8). A subscriber
whose session is revoked (WS logout from another socket; then, separately, a
password change that revokes all the user's sessions) must stop receiving CHANGE
frames, while a still-valid subscriber keeps receiving them. Booted by
run_with_server (default bundle; notes is realtime-enabled).
"""
import http.client, json, os, sys, time
from urllib.parse import urlparse
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from realtime_filter import connect, ws_send, ws_recv_app, wait_change, OP_LOGIN, OP_SUBSCRIBE, OP_DB_CREATE

OP_LOGOUT = 0x11
HOST = PORT = None


def req(method, path, body=None, token=None):
    c = http.client.HTTPConnection(HOST, PORT, timeout=10)
    h = {"Content-Type": "application/json"}
    if token: h["Authorization"] = "Bearer " + token
    c.request(method, path, body=json.dumps(body) if body is not None else None, headers=h)
    r = c.getresponse(); data = r.read(); c.close()
    try: return r.status, json.loads(data)
    except Exception: return r.status, None


def ws_subscriber(email, pw):
    s = connect(HOST, PORT)
    ws_send(s, OP_LOGIN, 1, {"email": email, "password": pw})
    tok = ws_recv_app(s)[1].get("token")
    ws_send(s, OP_SUBSCRIBE, 2, {"token": tok, "table": "notes"})
    ok = ws_recv_app(s)[1].get("status") == "ok"
    return s, tok, ok


def main():
    ok_n = fail = 0
    def chk(name, cond, detail=""):
        nonlocal ok_n, fail
        print(f"  {'ok' if cond else 'FAIL':<5} {name:<50} {detail}")
        ok_n += bool(cond); fail += (not cond)

    admin = (req("POST", "/auth/login", {"email": "admin@cellar.dev", "password": "s3cret-admin"})[1] or {}).get("token")
    def write(title, owner=None):
        body = {"title": title}
        if owner: body["owner_id"] = owner
        req("POST", "/api/notes", body, token=admin)

    # --- logout (two sessions of the same superuser: only the logged-out one stops) ---
    victim, vtok, ok1 = ws_subscriber("admin@cellar.dev", "s3cret-admin")
    other, _, ok2 = ws_subscriber("admin@cellar.dev", "s3cret-admin")
    chk("both subscribed", ok1 and ok2)
    write("before-logout")
    chk("victim gets CHANGE before logout", wait_change(victim, "before-logout") is not None)
    wait_change(other, "before-logout")
    lo = connect(HOST, PORT)
    ws_send(lo, OP_LOGOUT, 3, {"token": vtok}); ws_recv_app(lo); lo.close()
    write("after-logout")
    chk("logged-out subscriber gets NO CHANGE", wait_change(victim, "after-logout", 1.5) is None)
    chk("valid subscriber still gets CHANGE", wait_change(other, "after-logout") is not None)

    # --- password change revokes every session of the user ---
    v2, v2tok, ok3 = ws_subscriber("editor@cellar.dev", "editor-pw")
    chk("editor subscribed", ok3)
    lb = req("POST", "/auth/login", {"email": "editor@cellar.dev", "password": "editor-pw"})[1] or {}
    etok, eid = lb.get("token"), (lb.get("user") or {}).get("id")
    write("before-pwchange", owner=eid)
    chk("editor gets its own note's CHANGE first", wait_change(v2, "before-pwchange") is not None)
    s, _ = req("POST", "/auth/password/change", {"current_password": "editor-pw",
                                                  "new_password": "editor-pw-2"}, token=etok)
    chk("password change -> 200", s == 200, f"status={s}")
    write("after-pwchange", owner=eid)
    chk("subscriber gets NO CHANGE after password change", wait_change(v2, "after-pwchange", 1.5) is None)
    chk("valid subscriber still gets CHANGE (2)", wait_change(other, "after-pwchange") is not None)

    print(f"\n{'PASS' if fail == 0 else 'FAIL'}  ({ok_n} ok, {fail} failed)")
    return 1 if fail else 0


if __name__ == "__main__":
    u = urlparse(sys.argv[1]); HOST, PORT = u.hostname, u.port
    sys.exit(main())
