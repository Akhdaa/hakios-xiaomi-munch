#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/fscrypt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

static int read_exact(int fd, void *buffer, size_t size, uint64_t offset)
{
    size_t done = 0;
    while (done < size) {
        ssize_t n = pread(fd, (char *)buffer + done, size - done, offset + done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

int main(int argc, char **argv)
{
    int full = argc == 2 && strcmp(argv[1], "--full") == 0;
    int emit = argc == 2 && strcmp(argv[1], "--map") == 0;
    if (argc != 1 && !full && !emit) { puts("Usage: storage-map-probe [--full|--map]"); return 1; }
    int file = open("/data/media/0/HakiOS/system.apfs", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    int raw = open("/dev/block/by-name/userdata", O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (file < 0 || raw < 0 || fstat(file, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        perror("open image/userdata"); return 1;
    }
    struct fscrypt_get_policy_ex_arg policy = { .policy_size = sizeof(policy.policy) };
    if (ioctl(file, FS_IOC_GET_ENCRYPTION_POLICY_EX, &policy) == 0 || errno != ENODATA) {
        puts("Image encryption not proven absent"); return 1;
    }
    uint64_t disk_size = 0, end = 0, count = 0;
    if (ioctl(raw, BLKGETSIZE64, &disk_size)) { perror("block size"); return 1; }
    if (emit) {
        if (disk_size % 4096 || st.st_size % 4096) return 1;
        printf("filemap1 %llu %llu\n", (unsigned long long)(disk_size / 4096), (unsigned long long)(st.st_size / 4096));
    }
    struct fiemap *map = calloc(1, sizeof(*map) + 64 * sizeof(struct fiemap_extent));
    if (!map) return 1;
    while (end < (uint64_t)st.st_size) {
        memset(map, 0, sizeof(*map) + 64 * sizeof(struct fiemap_extent));
        map->fm_start = end; map->fm_length = (uint64_t)st.st_size - end; map->fm_extent_count = 64;
        if (ioctl(file, FS_IOC_FIEMAP, map) || !map->fm_mapped_extents) {
            perror("FIEMAP"); return 1;
        }
        for (unsigned i = 0; i < map->fm_mapped_extents; i++) {
            struct fiemap_extent *e = &map->fm_extents[i];
            if (e->fe_logical != end || !e->fe_length ||
                (e->fe_flags & ~(FIEMAP_EXTENT_LAST | FIEMAP_EXTENT_MERGED)) || e->fe_physical > disk_size ||
                e->fe_length > disk_size - e->fe_physical || e->fe_length > UINT64_MAX - end) {
                printf("Unsupported or unstable extent flags=%x\n", e->fe_flags); return 1;
            }
            static unsigned char a[262144], b[262144];
            uint64_t length = (uint64_t)st.st_size - end;
            if (length > e->fe_length) length = e->fe_length;
            if (emit) {
                if ((e->fe_physical | length) % 4096 || count >= 4096) return 1;
                printf("extent %llu %llu\n", (unsigned long long)(e->fe_physical / 4096), (unsigned long long)(length / 4096));
            }
            if (!full && length > 4096) length = 4096;
            for (uint64_t offset = 0; offset < length;) {
                size_t n = length - offset < sizeof(a) ? (size_t)(length - offset) : sizeof(a);
                if (read_exact(file, a, n, end + offset) || read_exact(raw, b, n, e->fe_physical + offset) || memcmp(a, b, n)) {
                    puts("Raw/file mismatch; reject mapping"); return 1;
                }
                offset += n;
            }
            end += e->fe_length; count++;
        }
    }
    struct stat after;
    if (fstat(file, &after) || st.st_size != after.st_size ||
        st.st_mtim.tv_sec != after.st_mtim.tv_sec || st.st_mtim.tv_nsec != after.st_mtim.tv_nsec ||
        st.st_ctim.tv_sec != after.st_ctim.tv_sec || st.st_ctim.tv_nsec != after.st_ctim.tv_nsec) {
        puts("Image changed during verification"); return 1;
    }
    if (emit) {
        puts("filemap-end");
    } else {
        printf("image_bytes=%lld extents=%llu raw_%s_match=yes\n", (long long)st.st_size, (unsigned long long)count, full ? "full" : "samples");
        puts("Current file/block comparison only; not a reusable boot map or a storage boot test.");
    }
    free(map); close(raw); close(file); return 0;
}
