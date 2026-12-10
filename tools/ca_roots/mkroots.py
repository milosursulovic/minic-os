#!/usr/bin/env python3
"""Builds assets/certs/roots.der, the TLS trust anchors that ship on the
ext2 disk (/ext2/certs/roots.der, read by proc/lib/tls/).

Source: Mozilla's root store - the roots Mozilla trusts for websites -
as curl publishes it extracted from NSS's certdata.txt
(https://curl.se/ca/cacert.pem). Data, not code: the certificates are
concatenated in DER, nothing else. Rerun to refresh the list.

    python3 tools/ca_roots/mkroots.py
"""

import base64
import hashlib
import os
import re
import urllib.request

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
URL = "https://curl.se/ca/cacert.pem"
OUT = os.path.join(ROOT, "assets", "certs", "roots.der")


def main():
    with urllib.request.urlopen(URL) as r:
        pem = r.read().decode("utf-8")  # root names in comments are UTF-8
    date = re.search(r"Certificate data from Mozilla as of: (.*)", pem)
    blocks = re.findall(r"-----BEGIN CERTIFICATE-----(.*?)-----END CERTIFICATE-----", pem, re.S)
    der = b"".join(base64.b64decode("".join(b.split())) for b in blocks)
    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    with open(OUT, "wb") as f:
        f.write(der)
    print("assets/certs/roots.der: %d roots, %d bytes, Mozilla data as of %s, sha256 %s"
          % (len(blocks), len(der), date.group(1).strip() if date else "?", hashlib.sha256(der).hexdigest()))


if __name__ == "__main__":
    main()
