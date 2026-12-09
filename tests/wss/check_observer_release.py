"""Check the two Heltec V3 images before signing a .dg observation release.

Build with MVT_DIAGNOSTIC_SUFFIX=dg, MVT_WSS_NETWORK_OBSERVER=1 and
MVT_WSS_STRESS_TEST=0. These byte checks complement ESP image validation
and the signed package checks. They do not authenticate an image.
"""
import argparse
import hashlib
from pathlib import Path
import re


def check(app, factory, version, generation):
    if not re.fullmatch(r"2\.7\.15\.\d{2}\.\d{2}\.dg2?", version) or generation < 1:
        raise ValueError("Expected a .dg release and a positive generation")
    if not (1024 < len(app) <= 0x330000 and app[0] == 0xE9 and app[12:14] == b"\x09\0"):
        raise ValueError("Invalid ESP32-S3 application or partition size")
    if factory[:1] != b"\xe9" or factory[0x10000:] != app:
        raise ValueError("Factory and update binaries differ")
    marker = f"MVTOTA1:heltec-v3:{generation}:{version}\0".encode("ascii")
    for required in (marker, b"MVT_WSS_CONTROL", b"MVT_TLS_POLL", b"MVT_WSS_WIFI_TX",
                     b"relay.movetain.app", b"precisionBits", b"deviceRole"):
        if required not in app:
            raise ValueError(f"Missing marker {required!r}")
    if version.endswith(".dg2"):
        for required in (b"MVT_NET_FAULT", b"MVT_MEM_PHASE", b"MVT_WSS_QUEUES", b"MVT_WSS_STORES", b"MVT_DATA_WRITE", b"MVT_TLS_IO"):
            if required not in app:
                raise ValueError(f"Missing dg2 marker {required!r}")
    for forbidden in (b"MVT_STRESS ", b"MVT_TLS_TEST", b"MVT WSS TEST"):
        if forbidden in app:
            raise ValueError(f"Found stress control marker {forbidden!r}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("version")
    parser.add_argument("generation", type=int)
    args = parser.parse_args()
    image = (args.build / "firmware.bin").read_bytes()
    merged = (args.build / "firmware.factory.bin").read_bytes()
    check(image, merged, args.version, args.generation)
    print(args.version, args.generation, len(image), hashlib.sha256(image).hexdigest())
