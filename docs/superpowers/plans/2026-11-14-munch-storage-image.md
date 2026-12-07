# Munch system image on Android shared storage

## Requested behavior

Read `/data/media/0/HakiOS/system.apfs` on demand from internal storage. Keep all iOS
session writes in RAM, including Wi-Fi configuration, application installation and app
data. Reboot discards session changes. Do not resize partitions, flash images, write raw
storage, read persist, or enable ufs_write/var_store/var_hfs.

The owner approved copying the system image as an ordinary Android file and returning
to Android for inspection. This does not authorize repartitioning or persistent iOS writes.

## Verified on the device

- Android mounts userdata directly as F2FS, without a device-mapper layer in that mount.
- Root access through KernelSU is available after the owner enabled it.
- FS_IOC_GET_ENCRYPTION_POLICY_EX reports ENODATA on the destination directory and image.
- The image was copied successfully, size 2,607,374,336 bytes. SHA-256 matches the host copy.
- FIEMAP reports 24 extents. Reading the first block of each through the userdata block
  device matches the file data. This is a sampled check, not a complete raw-image hash.
- Android's encryption properties are spoofed according to the owner. Use actual policy
  and raw/file checks rather than property strings.

## Existing paths and gaps

`xnuloader/loader.c` already serves block reads through resident UEFI. The current mode
enumerates general partitions and performs a storage survey. A file-image mode must
instead expose only a virtual system-image disk, bound to userdata, without a survey or
native-UFS mode. Kernel `drivers/storage/hakios.ufs.c` can transport read-only blocks.

`userland/src/init.c` supports switching to a read-only root, but its `root_apfs` path
assumes the upstream flash layout and separate cryptex containers. The current system.apfs
is a prepared RAM-root image. Do not reuse that path unchanged or assume cryptex layouts
match. A small bootstrap must switch to the prepared image and retain the small driver
image and writable RAM mounts without loading the big system image first.

## File mapping requirements

F2FS can relocate file blocks while Android runs. A saved FIEMAP result is not a permanent
disk layout. Either resolve the file from the current filesystem metadata, or prepare a
fresh mapping at each Android-to-loader transition and validate every mapped image block
against trusted content checksums before returning data to XNU. A mismatch must abort
the read, never fall back to arbitrary partition data or repair the filesystem.

Reject encrypted, compressed/encoded, delayed-allocation, unwritten, inline, unaligned,
unknown and unsupported extent formats. Validate exact logical coverage, arithmetic,
file length, partition identity/size, block alignment and physical bounds. MERGED means
adjacent mapped blocks were coalesced and can be accepted after those validations.

Keep device-specific maps, checksums, dumps and generated images outside Git. No on-phone
boot tests until malformed-map, boundary, cross-extent and stale-content tests pass.

## Acceptance

1. Read the image through the virtual disk and compare its complete hash with the host.
2. Confirm disk write requests fail and no unrelated partition is exposed.
3. Boot with only the small bootstrap/driver images resident, without a large RAM system image.
4. Confirm root is read-only and all writable mounts remain memory-backed.
5. Change a setting/install a small test app, restart the kernel and verify reset to base state.
6. Recheck the on-storage image hash. Measure available RAM and boot time rather than promise
   that this fixes the independently observed render/input stalls.

Status: experimental loader, bootstrap, kernel and Windows launcher are built. The
loader exposes a single virtual disk and checks each returned 4 KiB block against a
CRC-32 produced from the host image after verifying its SHA-256. This protects against
accidental stale mappings and corruption. It is not a cryptographic proof per block.
The map is generated in Android immediately before fastboot. The PC uploads a 4 MiB
bootstrap and an approximately 25 MiB kernel payload. Hardware boot remains unverified.
