#!/usr/bin/env python3
"""UDP server for `nettest udpbig`: every datagram is answered with one
4000-byte datagram, byte i == (i * 13) & 0xFF. 4000 bytes don't fit an
Ethernet frame, so it reaches the guest as IPv4 fragments (QEMU's NAT
fragments it) and only comes through if the guest reassembles them.

usage: udp_big.py [port]      (default 7790)
"""
import socket
import sys

port = int(sys.argv[1]) if len(sys.argv) > 1 else 7790
reply = bytes((i * 13) & 0xFF for i in range(4000))
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("0.0.0.0", port))
while True:
    _, peer = s.recvfrom(2048)
    s.sendto(reply, peer)
    print(f"answered {peer[0]}:{peer[1]} with {len(reply)} bytes", flush=True)
