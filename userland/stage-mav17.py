#!/usr/bin/env python3
# Based on xiongnemo/hakios-alioth 0641051 and e9eafc6.
"""Prepare BBUpdater's loose Mav17 images in the staged system tree."""
from pathlib import Path
import shutil
import sys
import zipfile


def stage_mav17(directory):
    for archive in sorted(directory.glob('*.bbfw')):
        with zipfile.ZipFile(archive) as firmware:
            for entry in firmware.infolist():
                name = Path(entry.filename)
                if name.name != entry.filename or name.suffix not in ('.mbn', '.plist'):
                    continue
                target = directory / name
                if not target.exists():
                    with firmware.open(entry) as source, target.open('xb') as output:
                        shutil.copyfileobj(source, output)
    if not all((directory / name).is_file() for name in ('Info.plist', 'sbl1.mbn')):
        raise SystemExit('build.sh: Mav17 needs Info.plist and a loose sbl1.mbn')
    for file in directory.iterdir():
        if file.is_file() and not file.is_symlink():
            file.chmod(file.stat().st_mode | 0o644)


if __name__ == '__main__':
    stage_mav17(Path(sys.argv[1]))
