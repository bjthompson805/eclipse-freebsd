#!/usr/bin/env python3
"""Exercise bounded write, fsync, and reopen verification on a disposable file."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import tempfile


SECTOR_SIZE = 4096
OFFSET = SECTOR_SIZE
LENGTH = 1024 * 1024
IMAGE_SIZE = OFFSET + LENGTH + SECTOR_SIZE
GUARD = b"\xa5" * SECTOR_SIZE


def record(manifest, event, **details):
    print(json.dumps({"event": event, **details}), file=manifest, flush=True)


def exercise(image, manifest, cycles):
    with image.open("xb") as output:
        output.truncate(IMAGE_SIZE)
        output.write(GUARD)
        output.seek(OFFSET + LENGTH)
        output.write(GUARD)

    record(manifest, "image", size=IMAGE_SIZE, offset=OFFSET, length=LENGTH)
    seed = os.urandom(32)
    for cycle in range(1, cycles + 1):
        pattern = hashlib.shake_256(seed + str(cycle).encode("ascii")).digest(LENGTH)
        expected = hashlib.sha256(pattern).hexdigest()
        record(manifest, "plan", cycle=cycle, sha256=expected)
        stage = "write"
        try:
            with image.open("r+b", buffering=0) as output:
                if os.fstat(output.fileno()).st_size != IMAGE_SIZE:
                    raise OSError("unexpected image size")
                output.seek(OFFSET)
                if output.write(pattern) != LENGTH:
                    raise OSError("short image write")
                record(manifest, "write", cycle=cycle, status="passed")
                stage = "file_fsync"
                os.fsync(output.fileno())
                record(manifest, "file_fsync", cycle=cycle, status="passed")
                stage = "reopen_verify"

            with image.open("rb") as source:
                before = source.read(OFFSET)
                payload = source.read(LENGTH)
                after = source.read(SECTOR_SIZE + 1)
            actual = hashlib.sha256(payload).hexdigest()
            if actual != expected:
                raise OSError(f"checksum mismatch, read SHA-256 {actual}")
            if before != GUARD or after != GUARD:
                raise OSError("data outside the write range changed")
            record(manifest, "reopen_verify", cycle=cycle, status="passed", sha256=actual)
        except OSError as error:
            record(manifest, stage, cycle=cycle, status="failed", error=str(error))
            raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path, help="new path for the JSON Lines manifest")
    parser.add_argument("--cycles", type=int, default=3)
    args = parser.parse_args()
    if args.cycles < 1:
        parser.error("--cycles must be positive")

    try:
        with args.manifest.open("x") as manifest:
            with tempfile.TemporaryDirectory(prefix="ssd-flush-image-") as directory:
                exercise(Path(directory) / "scratch.img", manifest, args.cycles)
    except OSError as error:
        parser.exit(1, f"{error}\n")
    print(f"{args.cycles} file write, fsync, and checksum cycles passed. Manifest at {args.manifest}")


if __name__ == "__main__":
    main()
