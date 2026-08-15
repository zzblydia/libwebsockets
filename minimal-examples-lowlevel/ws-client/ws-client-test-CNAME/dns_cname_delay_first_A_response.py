#!/usr/bin/env python3
"""
Variant of dns_cname_repro.py that REORDERS the A / AAAA responses, to test

    https://github.com/warmcat/libwebsockets/issues/3644

lws always sends the A query first and the AAAA query second (async-dns.c,
which = q->sent[0] > q->sent[1]).  This script reorders the *answers* so the
AAAA answer comes back first, which is what triggers the CNAME recursion while
the A answer is still outstanding.

For the original name, the A answer (and the SVCB one, if the client is built
with TLS) is held until that name's AAAA query arrives; the AAAA is then
answered first and the held A a few microseconds later.  Both datagrams are
queued together, so lws drains them in one POLLIN pass: it reads AAAA
(recursion, q->asked = q->responded = 0, new TID) and then reads the now-stale
A while q->asked is still 0 -- the window issue 3644 describes.

Queries for the CNAME target are answered in arrival order, i.e. A before AAAA.
Those answers carry no CNAME, so they cannot recurse and their order does not
matter.

    python3 dns_cname_delay_first_A_response.py --port 5300

The answer shape itself is unchanged from dns_cname_repro.py:

Minimal DNS server reproducing the lws async-dns CNAME case.

An A query for NAME is answered with the CNAME *and* the target's A record in
the same response, plus the AUTHORITY / ADDITIONAL sections a GSLB normally
attaches:

    ;; ANSWER SECTION:
    speech.his.google.com.                600 IN CNAME speech.his.google.com.web4.gslb.com.
    speech.his.google.com.web4.gslb.com.   11 IN A     192.168.170.141
    ;; AUTHORITY SECTION:
    speech.his.google.com.web4.gslb.com.  600 IN NS    dgggslb15-lb.google.com.
    speech.his.google.com.web4.gslb.com.  600 IN NS    lhrgslb25-lb.google.com.
    ;; ADDITIONAL SECTION:
    dgggslb15-lb.google.com.              600 IN A     192.0.152.231
    lhrgslb25-lb.google.com.              600 IN A     192.201.179.9

It answers ANY name the same way, so it does not matter which name the client
under test resolves.  A name already ending in SUFFIX is treated as the CNAME
target and gets the A record directly.

    python3 dns_cname_delay_first_A_response.py --selftest --port 5300
    python3 dns_cname_delay_first_A_response.py --port 5300   # unprivileged
    sudo python3 dns_cname_delay_first_A_response.py         # port 53
"""

import argparse
import socket
import struct
import sys
import threading
import time

SUFFIX = "web4.gslb.com"
ADDR   = "192.168.170.141"
TTL_A  = 11
TTL_NS = 600
NS = [("dgggslb15-lb.google.com", "192.0.152.231"),
      ("lhrgslb25-lb.google.com", "192.201.179.9")]

T_A, T_NS, T_CNAME, T_AAAA = 1, 2, 5, 28
TN = {1: "A", 2: "NS", 5: "CNAME", 28: "AAAA"}


def enc(name):
    out = b""
    for label in name.rstrip(".").split("."):
        out += bytes([len(label)]) + label.encode()
    return out + b"\x00"


def dec(pkt, off):
    labels = []
    while True:
        n = pkt[off]
        if n == 0:
            off += 1
            break
        if n & 0xc0 == 0xc0:                            # compression pointer
            ptr = struct.unpack_from("!H", pkt, off)[0] & 0x3fff
            labels.append(dec(pkt, ptr)[0])
            off += 2
            break
        off += 1
        labels.append(pkt[off:off + n].decode())
        off += n
    return ".".join(labels), off


def rr(name, rrtype, ttl, rdata):
    return enc(name) + struct.pack("!HHIH", rrtype, 1, ttl, len(rdata)) + rdata


def build(pkt, tag=""):
    tid = struct.unpack_from("!H", pkt, 0)[0]
    qname, off = dec(pkt, 12)
    qtype = struct.unpack_from("!H", pkt, off)[0]
    question = pkt[12:off + 4]
    qn = qname.lower().rstrip(".")

    if qn == SUFFIX or qn.endswith("." + SUFFIX):
        target, ans = qn, []                    # already the CNAME target
    else:
        target = qn + "." + SUFFIX
        ans = [rr(qn, T_CNAME, TTL_NS, enc(target))]

    if qtype == T_A:
        ans.append(rr(target, T_A, TTL_A, socket.inet_aton(ADDR)))

    auth = [rr(target, T_NS, TTL_NS, enc(h)) for h, _ in NS]
    addl = [rr(h, T_A, TTL_NS, socket.inet_aton(ip)) for h, ip in NS]

    print("%-8s Q  %-40s %-5s ->  AN=%d NS=%d AR=%d"
          % (tag, qname, TN.get(qtype, qtype), len(ans), len(auth), len(addl)),
          flush=True)

    hdr = struct.pack("!HHHHHH", tid, 0x8180, 1,          # QR RD RA NOERROR
                      len(ans), len(auth), len(addl))
    return hdr + question + b"".join(ans + auth + addl)


def qtype_of(pkt):
    _, off = dec(pkt, 12)
    return struct.unpack_from("!H", pkt, off)[0]


def serve(bind, port, ready=None, hold=True):
    """hold=False answers everything immediately; --selftest uses it to dump the
    answer shape, which the reordering is irrelevant to."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((bind, port))
    print("listening on %s:%d" % (bind, port), flush=True)
    if ready:
        ready.set()

    def reply(pkt, peer, tag):
        try:
            s.sendto(build(pkt, tag), peer)
        except Exception as e:
            print("bad query: %r" % (e,), flush=True)

    # Answers for the original name are held until its AAAA query arrives, then
    # AAAA is answered first and the held A a few microseconds later.  Both
    # datagrams sit in the client's UDP receive buffer together, so lws drains
    # them in one POLLIN pass: it reads AAAA (recursion, asked cleared) and then
    # the now-stale A -- the asked==0 && responded!=0 window from the issue.
    held = {}                                           # qname -> [(pkt, peer)]

    while True:
        pkt, peer = s.recvfrom(4096)
        qt = qtype_of(pkt)
        qn = dec(pkt, 12)[0].lower().rstrip(".")

        # Only the original name is reordered.  Queries for the CNAME target are
        # answered in arrival order: those answers carry no CNAME, so they cannot
        # recurse and their order does not matter.
        if not hold or qn == SUFFIX or qn.endswith("." + SUFFIX):
            reply(pkt, peer, "target" if hold else "now")
            continue

        if qt != T_AAAA:                                # A, and SVCB if TLS is on
            held.setdefault(qn, []).append((pkt, peer))
            print("%-8s (%s query held, waiting for the AAAA query)"
                  % ("HOLD", TN.get(qt, qt)), flush=True)
            continue

        reply(pkt, peer, "rsp1")                        # answer #1: AAAA
        batch = held.pop(qn, [])
        for hp, hpeer in [b for b in batch if qtype_of(b[0]) == T_A]:
            reply(hp, hpeer, "rsp2")                    # answer #2: A, right behind
        for hp, hpeer in [b for b in batch if qtype_of(b[0]) != T_A]:
            reply(hp, hpeer, "rsp3")                    # anything else afterwards


def dump(bind, port, name, qtype):
    """Send one query and print the response the way dig would."""
    q = struct.pack("!HHHHHH", 0x1234, 0x0100, 1, 0, 0, 0) + \
        enc(name) + struct.pack("!HH", qtype, 1)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(3)
    s.sendto(q, (bind, port))
    r, _ = s.recvfrom(4096)

    _, flags, qd, an, ns, ar = struct.unpack_from("!HHHHHH", r, 0)
    print("\n;; ->>HEADER<<- flags 0x%04x, QUERY %d, ANSWER %d, AUTHORITY %d,"
          " ADDITIONAL %d, %d bytes" % (flags, qd, an, ns, ar, len(r)))
    _, off = dec(r, 12)
    off += 4
    for title, cnt in (("ANSWER", an), ("AUTHORITY", ns), ("ADDITIONAL", ar)):
        if not cnt:
            continue
        print(";; %s SECTION:" % title)
        for _ in range(cnt):
            nm, off = dec(r, off)
            t, c, ttl, rdl = struct.unpack_from("!HHIH", r, off)
            off += 10
            if t == T_A:
                v = socket.inet_ntoa(r[off:off + rdl])
            elif t in (T_CNAME, T_NS):
                v = dec(r, off)[0] + "."
            else:
                v = r[off:off + rdl].hex()
            off += rdl
            print("%-38s %-5d IN %-6s %s" % (nm + ".", ttl, TN.get(t, t), v))
    assert off == len(r), "trailing bytes: parsed %d of %d" % (off, len(r))
    print(";; packet fully parsed, no trailing bytes")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bind", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=53)
    ap.add_argument("--selftest", action="store_true",
                    help="start, query self, dump the responses, exit")
    a = ap.parse_args()

    if not a.selftest:
        serve(a.bind, a.port)
        return

    ready = threading.Event()
    threading.Thread(target=serve, args=(a.bind, a.port, ready, False),
                     daemon=True).start()
    ready.wait(3)
    time.sleep(0.2)
    name = "speech.his.google.com"
    dump(a.bind, a.port, name, T_A)
    dump(a.bind, a.port, name, T_AAAA)
    dump(a.bind, a.port, name + "." + SUFFIX, T_A)
    sys.exit(0)


if __name__ == "__main__":
    main()
