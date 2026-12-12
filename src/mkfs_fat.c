#include "common.h"
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * mkfs_fat - write a FAT32 filesystem onto a block device or image.
 *
 * The layout follows the FAT specification: a reserved area with the boot
 * sector, an FSInfo sector and a backup copy, two FATs, and a data area whose
 * first cluster is the root directory.  Cluster size is picked so the cluster
 * count stays in the FAT32 range for the device size.
 */

enum {
    sector_bytes      = 512,
    reserved_sectors  = 32,
    fat_copies        = 2,
    label_bytes       = 11,
    max_cluster_count = 0x0FFFFFF5,
    min_cluster_count = 65525,
    boot_sector_index = 0,
    fsinfo_index      = 1,
    backup_boot_index = 6,
    backup_info_index = 7
};

static const char default_label[label_bytes] = {'A', 'S', 'T', 'I', 'A', ' ',
                                                ' ', ' ', ' ', ' ', ' '};

static void put16(uint8_t* bytes, uint16_t value) {
    bytes[0] = (uint8_t) (value & 0xff);
    bytes[1] = (uint8_t) ((value >> 8) & 0xff);
}

static void put32(uint8_t* bytes, uint32_t value) {
    bytes[0] = (uint8_t) (value & 0xff);
    bytes[1] = (uint8_t) ((value >> 8) & 0xff);
    bytes[2] = (uint8_t) ((value >> 16) & 0xff);
    bytes[3] = (uint8_t) ((value >> 24) & 0xff);
}

static _Alignas(4096) uint8_t bounce[4096];

static int write_at(int fd, uint64_t offset, const void* data, size_t length) {
    const uint8_t* cursor = data;

    while (length != 0) {
        const size_t chunk = length < sizeof bounce ? length : sizeof bounce;

        memcpy(bounce, cursor, chunk);

        if (pwrite(fd, bounce, chunk, offset) != (long) chunk)
            return -1;

        cursor += chunk;
        offset += chunk;
        length -= chunk;
    }

    return 0;
}

static int zero_at(int fd, uint64_t offset, uint64_t length) {
    static const uint8_t zeros[4096];

    while (length != 0) {
        const size_t chunk = length < sizeof zeros ? (size_t) length : sizeof zeros;

        if (write_at(fd, offset, zeros, chunk) != 0)
            return -1;

        offset += chunk;
        length -= chunk;
    }

    return 0;
}

struct geometry {
    uint32_t total_sectors;
    uint32_t sectors_per_cluster;
    uint32_t fat_sectors;
    uint32_t clusters;
};

static int choose_geometry(uint64_t device_bytes, struct geometry* out) {
    if (device_bytes / sector_bytes < 2048)
        return -1;

    uint64_t total = device_bytes / sector_bytes;
    if (total > 0xFFFFFFFFull)
        total = 0xFFFFFFFFull;

    uint32_t spc = 8;

    while (spc > 1 && total / spc < min_cluster_count) {
        spc /= 2;
    }

    while (spc < 128 && total / spc > max_cluster_count) {
        spc *= 2;
    }

    uint32_t fat_sectors = 1;
    uint32_t clusters    = 0;

    for (unsigned pass = 0; pass < 8; ++pass) {
        if (total <= reserved_sectors + (uint64_t) fat_copies * fat_sectors)
            return -1;

        const uint64_t data_sectors =
            total - reserved_sectors - (uint64_t) fat_copies * fat_sectors;
        const uint64_t next_clusters = data_sectors / spc;

        if (next_clusters > max_cluster_count) {
            spc *= 2;
            if (spc > 128)
                return -1;

            continue;
        }

        const uint32_t next_fat =
            (uint32_t) ((next_clusters + 2) * 4 + sector_bytes - 1) / sector_bytes;
        if (next_fat == fat_sectors) {
            clusters = (uint32_t) next_clusters;

            break;
        }

        fat_sectors = next_fat;
    }

    if (clusters == 0)
        return -1;

    out->total_sectors       = (uint32_t) total;
    out->sectors_per_cluster = spc;
    out->fat_sectors         = fat_sectors;
    out->clusters            = clusters;

    return 0;
}

static void build_boot_sector(uint8_t* sector, const struct geometry* geometry,
                              const char label[label_bytes], uint32_t volume_id) {
    memset(sector, 0, sector_bytes);

    sector[0] = 0xEB;
    sector[1] = 0x58;
    sector[2] = 0x90;

    memcpy(sector + 3, "ASTIA   ", 8);

    put16(sector + 11, sector_bytes);

    sector[13] = (uint8_t) geometry->sectors_per_cluster;

    put16(sector + 14, reserved_sectors);

    sector[16] = fat_copies;

    put16(sector + 17, 0);
    put16(sector + 19, 0);

    sector[21] = 0xF8;

    put16(sector + 22, 0);
    put16(sector + 24, 63);
    put16(sector + 26, 255);
    put32(sector + 28, 0);
    put32(sector + 32, geometry->total_sectors);
    put32(sector + 36, geometry->fat_sectors);
    put16(sector + 40, 0);
    put16(sector + 42, 0);
    put32(sector + 44, 2);
    put16(sector + 48, fsinfo_index);
    put16(sector + 50, backup_boot_index);

    sector[64] = 0x80;
    sector[66] = 0x29;

    put32(sector + 67, volume_id);
    memcpy(sector + 71, label, label_bytes);
    memcpy(sector + 82, "FAT32   ", 8);

    sector[510] = 0x55;
    sector[511] = 0xAA;
}

static void build_fsinfo(uint8_t* sector, uint32_t clusters) {
    memset(sector, 0, sector_bytes);

    put32(sector + 0, 0x41615252);
    put32(sector + 484, 0x61417272);
    put32(sector + 488, clusters - 1);
    put32(sector + 492, 3);
    put32(sector + 508, 0xAA550000);
}

static int write_fat(int fd, const struct geometry* geometry) {
    uint8_t sector[sector_bytes] = {0};

    put32(sector + 0, 0x0FFFFFF8);
    put32(sector + 4, 0x0FFFFFFF);
    put32(sector + 8, 0x0FFFFFFF);

    const uint64_t fat_bytes = (uint64_t) geometry->fat_sectors * sector_bytes;

    for (unsigned copy = 0; copy < fat_copies; ++copy) {
        const uint64_t offset =
            ((uint64_t) reserved_sectors + (uint64_t) copy * geometry->fat_sectors) *
            sector_bytes;

        if (zero_at(fd, offset, fat_bytes) != 0 ||
            write_at(fd, offset, sector, sector_bytes) != 0)
            return -1;
    }

    return 0;
}

static int write_root(int fd, const struct geometry* geometry,
                      const char label[label_bytes]) {
    const uint64_t data_start =
        ((uint64_t) reserved_sectors + (uint64_t) fat_copies * geometry->fat_sectors) *
        sector_bytes;
    const uint64_t cluster_bytes =
        (uint64_t) geometry->sectors_per_cluster * sector_bytes;

    if (zero_at(fd, data_start, cluster_bytes) != 0)
        return -1;

    uint8_t sector[sector_bytes] = {0};

    memcpy(sector, label, label_bytes);

    sector[11] = 0x08;

    return write_at(fd, data_start, sector, sizeof sector);
}

int main(int argc, char** argv) {
    const char* label  = NULL;
    const char* device = NULL;

    for (int index = 1; index < argc; ++index) {
        if (!strcmp(argv[index], "--help"))
            return cu_help("mkfs_fat", "[-n LABEL] [-F 32] DEVICE",
                           "Write a FAT32 filesystem on DEVICE.\n"
                           "The device size is taken from its file length.");

        if (!strcmp(argv[index], "--version"))
            return cu_version("mkfs_fat", "Astia sysutils", "0.1");

        if (!strcmp(argv[index], "-n") || !strcmp(argv[index], "-F")) {
            if (index + 1 == argc)
                return cu_usage("mkfs_fat", "[-n LABEL] [-F 32] DEVICE");

            if (!strcmp(argv[index], "-n")) {
                label = argv[index + 1];
            }
            else if (strcmp(argv[index + 1], "32") != 0) {
                fprintf(stderr, "mkfs_fat: only FAT32 (-F 32) is supported\n");

                return SU_EXIT_USAGE;
            }

            ++index;

            continue;
        }

        if (device != NULL)
            return cu_usage("mkfs_fat", "[-n LABEL] [-F 32] DEVICE");

        device = argv[index];
    }

    if (device == NULL)
        return cu_usage("mkfs_fat", "[-n LABEL] [-F 32] DEVICE");

    char label_storage[label_bytes];

    memcpy(label_storage, default_label, label_bytes);

    if (label != NULL) {
        const size_t length = strlen(label);

        if (length == 0 || length > label_bytes) {
            fprintf(stderr, "mkfs_fat: label must be 1..%d bytes\n", label_bytes);

            return SU_EXIT_USAGE;
        }

        memset(label_storage, ' ', label_bytes);
        memcpy(label_storage, label, length);
    }

    const int fd = open(device, O_RDWR);
    if (fd < 0)
        return su_fail("mkfs_fat", device, -errno);

    struct stat info;
    const off_t length = fstat(fd, &info) == 0 && info.st_size > 0
                             ? (off_t) info.st_size
                             : lseek(fd, 0, SEEK_END);
    if (length <= 0) {
        fprintf(stderr, "mkfs_fat: cannot determine the size of %s\n", device);
        close(fd);

        return SU_EXIT_FAILURE;
    }

    struct geometry geometry;

    if (choose_geometry((uint64_t) length, &geometry) != 0) {
        fprintf(stderr, "mkfs_fat: %s is too small or too large for FAT32\n", device);
        close(fd);

        return SU_EXIT_FAILURE;
    }

    uint8_t boot[sector_bytes];
    uint8_t fsinfo[sector_bytes];

    build_boot_sector(boot, &geometry, label_storage, 0x41535449);
    build_fsinfo(fsinfo, geometry.clusters);

    int result = 0;

    const char* failed = NULL;

    if (write_at(fd, (uint64_t) boot_sector_index * sector_bytes, boot, sizeof boot) != 0)
        failed = "boot sector";
    else if (write_at(fd, (uint64_t) fsinfo_index * sector_bytes, fsinfo,
                      sizeof fsinfo) != 0)
        failed = "fsinfo";
    else if (write_at(fd, (uint64_t) backup_boot_index * sector_bytes, boot,
                      sizeof boot) != 0)
        failed = "backup boot";
    else if (write_at(fd, (uint64_t) backup_info_index * sector_bytes, fsinfo,
                      sizeof fsinfo) != 0)
        failed = "backup fsinfo";
    else if (write_fat(fd, &geometry) != 0)
        failed = "FAT";
    else if (write_root(fd, &geometry, label_storage) != 0)
        failed = "root";

    if (failed != NULL) {
        fprintf(stderr, "mkfs_fat: %s write failed: errno=%d\n", failed, errno);

        result = -1;
    }

    if (result == 0 && fsync(fd) != 0 && errno != EINVAL && errno != ENOTSUP) {
        fprintf(stderr, "mkfs_fat: sync failed: errno=%d\n", errno);

        result = -1;
    }

    if (close(fd) != 0)
        result = -1;

    if (result != 0)
        return su_fail("mkfs_fat", device, -errno);

    printf("mkfs_fat: %s: %u sectors, %u-byte clusters, %u clusters, FAT %u sectors\n",
           device, (unsigned) geometry.total_sectors,
           (unsigned) geometry.sectors_per_cluster * sector_bytes,
           (unsigned) geometry.clusters, (unsigned) geometry.fat_sectors);

    return 0;
}
