#!/bin/bash
# Ported from xiongnemo/hakios-alioth 6fd3064.
# Install the optional Apple FAT and NTFS kext sources from local pinned clones.
# MSDOSFS_SRC and NTFS_SRC can name clones outside xnu-src. The installed files
# retain Apple's notices and any upstream dual-license terms.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
command=${1:-}
tree=${2:-}

if [[ ( "$command" != put && "$command" != export ) || ! -d "$tree/bsd" || ! -d "$tree/config" ]]; then
    echo "usage: xnu/usbfs/usbfs.sh put|export KERNEL-TREE" >&2
    exit 1
fi

tree=$(cd "$tree" && pwd)
scratch=$(mktemp -d "$tree/.usbfs.XXXXXX")
trap 'rm -rf "$scratch"' EXIT
options=()

apple_fs() {
    local fs=$1 tag=$2 base=$3 subdir=$4 override=$5
    shift 5
    local src=${override:-$here/../../xnu-src/$tag}
    local unpack="$scratch/$fs/apple" work="$scratch/$fs/tree" dest="$tree/bsd/$fs"

    if [[ "$command" == export && ! -d "$dest" ]]; then
        return
    fi
    if [[ ! -d "$src/$subdir" ]]; then
        if [[ -n "$override" || -d "$dest" || -e "$src" ]]; then
            echo "usbfs: no $tag sources at $src" >&2
            exit 1
        fi
        echo "usbfs: optional $tag sources unavailable at $src"
        return
    fi
    if [[ $(git -C "$src" rev-parse HEAD) != "$base" ]]; then
        echo "usbfs: $src must be at $tag ($base)" >&2
        exit 1
    fi

    mkdir -p "$unpack" "$work/bsd/$fs"
    git -C "$src" archive "$base" "$subdir" | tar -xf - -C "$unpack"
    if [[ "$#" == 0 ]]; then
        for file in "$unpack/$subdir/"*.c "$unpack/$subdir/"*.h; do
            cp "$file" "$work/bsd/$fs/"
        done
    else
        for file; do
            cp "$unpack/$subdir/$file" "$work/bsd/$fs/"
        done
    fi

    if [[ "$command" == put ]]; then
        if [[ -s "$here/$fs.patch" ]]; then
            patch -s -d "$work" -p1 --batch --forward < "$here/$fs.patch"
        fi
        if [[ -e "$dest" ]]; then
            diff -qr "$dest" "$work/bsd/$fs" || {
                echo "usbfs: $dest differs from the prepared release" >&2
                exit 1
            }
        else
            mv "$work/bsd/$fs" "$dest"
        fi
        options+=("$fs")
        echo "usbfs: $tag enabled"
    else
        local patch_file="$scratch/$fs.patch" status
        for file in "$work/bsd/$fs/"*; do
            local name=${file##*/}
            status=0
            diff -u --label "a/bsd/$fs/$name" --label "b/bsd/$fs/$name" \
                "$file" "$dest/$name" >> "$patch_file" || status=$?
            if ((status > 1)); then
                exit "$status"
            fi
        done
        mv "$patch_file" "$here/$fs.patch"
    fi
}

apple_fs msdosfs msdosfs-788.100.31 8aac438d87dc696cf424f0c0f46e874e7d85b9f0 \
    msdosfs.kextproj/msdosfs.kmodproj "${MSDOSFS_SRC:-}" \
    bootsect.h bpb.h denode.h direntry.h fat.h msdosfs_kdebug.h msdosfsmount.h \
    msdosfs_conv.c msdosfs_denode.c msdosfs_fat.c msdosfs_lookup.c msdosfs_vfsops.c msdosfs_vnops.c
apple_fs ntfs ntfs-168 44c9135d4b5095196f5cd1fa5db2bdd11fefa35c kext "${NTFS_SRC:-}"

if [[ "$command" == put ]]; then
    {
        printf '#  HAKIOS_USBFS = ['
        if (("${#options[@]}")); then
            printf ' %s' "${options[@]}"
        fi
        printf ' ]\n'
    } > "$scratch/MASTER.usbfs"
    if ! cmp -s "$scratch/MASTER.usbfs" "$tree/config/MASTER.usbfs"; then
        mv "$scratch/MASTER.usbfs" "$tree/config/MASTER.usbfs"
    fi
fi
