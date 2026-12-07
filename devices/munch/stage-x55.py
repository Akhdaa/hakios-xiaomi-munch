#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/userland/build.sh), MIT.
# EFS image names follow JopangJovan/hackios-xnu-kernel-umi (MIT device build script).
"""Validate and stage the packaged X55 firmware selection."""
import argparse
from pathlib import Path
import re
import shutil
import tempfile


FIRMWARE_NAME = re.compile(rb"[a-z0-9][a-z0-9_]{0,34}\.(?:mbn|elf)")
EFS_IDS = {16, 17, 20}
MAX_IMAGE = 256 << 20


def selections(manifest):
    with manifest.open("rb") as stream:
        data = stream.read(4097)
    if not 0 < len(data) <= 4096:
        raise ValueError("invalid X55 manifest size")

    bhi = None
    images = {}
    for number, raw in enumerate(data.split(b"\n"), 1):
        text = raw.split(b"#", 1)[0].strip(b" \t\r")
        if not text:
            continue
        fields = re.fullmatch(rb"([^ \t\r]+)[ \t]+([^ \t\r]+)", text)
        if fields is None:
            raise ValueError(f"invalid X55 manifest line {number}")
        key, name = fields.groups()
        if key == b"bhi":
            if bhi is not None or not FIRMWARE_NAME.fullmatch(name):
                raise ValueError(f"invalid BHI selection on X55 manifest line {number}")
            bhi = name.decode("ascii")
            continue
        if not re.fullmatch(rb"[0-9]{1,10}", key):
            raise ValueError(f"invalid Sahara ID on X55 manifest line {number}")
        image_id = int(key)
        valid_name = name == b"zero" if image_id in EFS_IDS else FIRMWARE_NAME.fullmatch(name)
        if not valid_name or not 0 < image_id <= 0xFFFFFFFF or image_id in images or len(images) == 32:
            raise ValueError(f"invalid Sahara selection on X55 manifest line {number}")
        images[image_id] = name.decode("ascii")
    if bhi is None or not images:
        raise ValueError("X55 manifest needs a BHI image and at least one Sahara ID")
    return data, bhi, images


def stage(manifest, source, destination):
    data, bhi, images = selections(manifest)
    names = {bhi, *(name for image_id, name in images.items() if image_id not in EFS_IDS)}
    for name in sorted(names):
        path = source / name
        minimum, maximum = (4, 2 << 20) if name == bhi else (1, MAX_IMAGE)
        if path.is_symlink() or not path.is_file() or not minimum <= path.stat().st_size <= maximum:
            raise ValueError(f"missing or invalid X55 firmware image {name}")

    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".sdx55m-", dir=destination.parent) as temporary:
        prepared = Path(temporary)
        for name in sorted(names):
            target = prepared / name
            shutil.copyfile(source / name, target)
            target.chmod(0o444)
        manifest_target = prepared / "sahara.txt"
        manifest_target.write_bytes(data)
        manifest_target.chmod(0o444)

        if destination.is_symlink():
            raise ValueError("X55 destination must be a directory")
        destination.mkdir(exist_ok=True)
        for name in sorted(names):
            (prepared / name).replace(destination / name)
        manifest_target.replace(destination / manifest_target.name)


def stage_efs(source, destination):
    """Stage the owner's snapshots into a freshly prepared RAM system image."""
    if not source.exists() and not source.is_symlink():
        return False
    if not source.is_dir() or source.is_symlink():
        raise ValueError("invalid X55 EFS source directory")

    images = {}
    for number in (1, 2, 3):
        path = source / f"efs{number}.bin"
        if path.is_symlink():
            raise ValueError(f"invalid X55 EFS image {number}")
        if not path.exists():
            continue
        if not path.is_file() or not 512 <= path.stat().st_size <= (8 << 20):
            raise ValueError(f"invalid X55 EFS image {number}")
        images[number] = path
    if not images:
        return False
    if not {1, 2}.issubset(images):
        raise ValueError("X55 EFS images 1 and 2 must come from the same dump")
    if destination.is_symlink():
        raise ValueError("X55 destination must be a directory")

    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".sdx55-efs-", dir=destination.parent) as temporary:
        prepared = []
        for number, path in images.items():
            image = Path(temporary) / f"mdm1m9kefs{number}.bin"
            shutil.copyfile(path, image)
            image.chmod(0o600)
            prepared.append(image)
        destination.mkdir(exist_ok=True)
        for image in prepared:
            image.replace(destination / image.name)
    return True


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("source", type=Path)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--efs-source", type=Path)
    args = parser.parse_args()
    try:
        stage(args.manifest, args.source, args.destination)
        if args.efs_source is not None:
            stage_efs(args.efs_source, args.destination)
    except (OSError, ValueError) as error:
        parser.exit(1, f"stage-x55.py: {error}\n")
