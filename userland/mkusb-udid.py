#!/usr/bin/env python3
"""Stage a reusable local USB UDID generated with the host CSPRNG."""

import argparse
import os
from pathlib import Path
import re
import secrets
from tempfile import NamedTemporaryFile


def stage(local, image):
    local.parent.mkdir(parents=True, exist_ok=True)
    if not local.exists():
        with NamedTemporaryFile(dir=local.parent) as pending:
            pending.write(secrets.token_hex(20).encode("ascii") + b"\n")
            pending.flush()
            try:
                os.link(pending.name, local)
            except FileExistsError:
                pass
    value = local.read_bytes()
    if re.fullmatch(rb"[0-9a-f]{40}\n", value) is None:
        raise ValueError("expected 40 lowercase hexadecimal characters and a newline in the local UDID file")
    image.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(image, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "wb") as output:
        output.write(value)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("local", type=Path)
    parser.add_argument("image", type=Path)
    args = parser.parse_args()
    try:
        stage(args.local, args.image)
    except (OSError, ValueError) as error:
        parser.exit(1, f"USB identity: {error}\n")


if __name__ == "__main__":
    main()
