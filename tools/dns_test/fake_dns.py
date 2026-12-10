#!/usr/bin/env python3
"""A hostile DNS server for `nettest dnsfake` (proc/lib/dns in ring3).

For every A query it answers, in this order:
  1. a reply with the wrong transaction ID, address 6.6.6.6
  2. a reply with the right ID for a different name, address 6.6.6.6
  3. the real reply, address 1.2.3.4 - unless the name starts with
     "spoof", which never gets one.
The resolver must ignore 1 and 2 (and, for "spoof*", time out).

usage: fake_dns.py [port]      (default 5353; prints one line per query)
"""
import socket
import struct
import sys


def question_end(packet):
    at = 12
    while packet[at] != 0:
        at += 1 + packet[at]
    return at + 5  # root label + QTYPE + QCLASS


def reply(query, qend, txid, address, alter_name=False):
    header = struct.pack(">HHHHHH", txid, 0x8180, 1, 1, 0, 0)
    question = bytearray(query[12:qend])
    if alter_name:
        question[1] ^= 1  # first character of the first label
    answer = struct.pack(">HHHIH", 0xC00C, 1, 1, 60, 4) + bytes(address)
    return header + bytes(question) + answer


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 5353
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("0.0.0.0", port))
    while True:
        query, peer = s.recvfrom(512)
        if len(query) < 17:
            continue
        txid = struct.unpack(">H", query[:2])[0]
        qend = question_end(query)
        labels, at = [], 12
        while query[at]:
            labels.append(query[at + 1:at + 1 + query[at]].decode("latin1"))
            at += 1 + query[at]
        name = ".".join(labels)
        s.sendto(reply(query, qend, txid ^ 0x5A5A, [6, 6, 6, 6]), peer)
        s.sendto(reply(query, qend, txid, [6, 6, 6, 6], alter_name=True), peer)
        real = not name.startswith("spoof")
        if real:
            s.sendto(reply(query, qend, txid, [1, 2, 3, 4]), peer)
        print(f"query id=0x{txid:04x} {name} from {peer[0]}:{peer[1]} -> 2 forged{' + real' if real else ''}",
              flush=True)


if __name__ == "__main__":
    main()
