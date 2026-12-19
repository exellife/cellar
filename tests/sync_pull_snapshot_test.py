#!/usr/bin/env python3
"""/sync/pull reads one snapshot (review 2026-12 #6). A writer creates an `items`
row then an `item_lines` row (higher rev) in a loop while a puller pulls
incrementally from its cursor. With a separate snapshot per table, a pull could
read `items` before the item commit and `item_lines` after the line commit, so
the cursor jumped past the item and it was never pulled. Both tables are
written alternately, so whichever the pull reads first can lose a row. Check:
every created row is eventually seen by the incremental puller. (The race window
is two SELECTs within one request, so HTTP-driven writes rarely hit it: this is a
concurrency guard for the single-transaction pull, not a deterministic repro.) Booted by run_with_server.
"""
import http.client, json, sys, threading, time
from urllib.parse import urlparse

ADMIN = ("admin@cellar.dev", "s3cret-admin")
HOST = PORT = None


def req(method, path, body=None, token=None):
    c = http.client.HTTPConnection(HOST, PORT, timeout=30)
    h = {"Content-Type": "application/json"}
    if token: h["Authorization"] = "Bearer " + token
    c.request(method, path, body=json.dumps(body) if body is not None else None, headers=h)
    r = c.getresponse(); data = r.read(); c.close()
    try: return r.status, json.loads(data)
    except Exception: return r.status, None


def main():
    s, b = req("POST", "/auth/login", {"email": ADMIN[0], "password": ADMIN[1]})
    tok = (b or {}).get("token")
    created, stop, errors = [], threading.Event(), []

    def writer():
        i = 0
        while not stop.is_set():
            s, b = req("POST", "/api/items", {"name": f"snap-{i}"}, token=tok)
            iid = ((b or {}).get("row") or b or {}).get("id")
            if s not in (200, 201) or not iid:
                errors.append(f"item create {s} {b}"); return
            created.append(iid)
            s, b = req("POST", "/api/item_lines", {"item_id": iid, "label": "x"}, token=tok)
            lid = ((b or {}).get("row") or b or {}).get("id")
            if s not in (200, 201) or not lid: errors.append(f"line create {s} {b}"); return
            created.append(lid)
            i += 1

    seen, cursor = set(), 0
    def pull_once():
        nonlocal cursor
        s, b = req("POST", "/sync/pull", {"since": cursor, "limit": 1000}, token=tok)
        if s != 200: errors.append(f"pull {s} {b}"); return
        for tbl in ("items", "item_lines"):
            for r in (b.get("changes") or {}).get(tbl, []): seen.add(r["id"])
        cursor = b.get("cursor", cursor)

    w = threading.Thread(target=writer); w.start()
    t_end = time.time() + 3
    while time.time() < t_end and not errors: pull_once()
    stop.set(); w.join()
    for _ in range(3): pull_once()                  # drain

    missing = [i for i in created if i not in seen]
    ok = not errors and created and not missing
    print(f"  {'ok' if ok else 'FAIL':<5} incremental pulls saw every row   "
          f"created={len(created)} missing={len(missing)} errors={errors[:2]}")
    print(f"\n{'PASS' if ok else 'FAIL'}")
    return 0 if ok else 1


if __name__ == "__main__":
    u = urlparse(sys.argv[1]); HOST, PORT = u.hostname, u.port
    sys.exit(main())
