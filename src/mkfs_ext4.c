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
 * mkfs_ext4 - write a small ext4 filesystem onto a block device or image.
 *
 * Supported geometry: 4 KiB blocks, 32 KiB blocks per group, 256-byte
 * inodes, 32-byte group descriptors.  The filesystem uses extents and
 * filetype directory entries, without a journal, metadata checksums,
 * flex_bg or 64-bit block numbers.  Every block group carries a superblock
 * and group-descriptor backup, so sparse_super stays off.
 *
 * Layout of one group (all values are block indices):
 *   first                       superblock (the payload starts at +1024)
 *   first + 1 .. + gdt_blocks-1  group descriptors
 *   block bitmap, inode bitmap, inode table, then data.
 */

enum {
    block_bytes         = 4096,
    blocks_per_group    = 32768,
    inodes_per_group    = 512,
    inode_bytes         = 256,
    descriptor_bytes    = 32,
    inode_table_blocks  = inodes_per_group * inode_bytes / block_bytes,
    root_inode          = 2,
    lost_found_inode    = 11,
    first_regular_inode = 11,
    superblock_offset   = 1024,
    superblock_bytes    = 1024,
    directory_block     = 4096
};

static const uint32_t feature_incompat_filetype    = 0x2;
static const uint32_t feature_incompat_extents     = 0x40;
static const uint32_t feature_ro_compat_large_file = 0x2;

static const uint8_t directory_file_type = 2;

struct geometry {
    uint32_t groups;
    uint32_t gdt_blocks;
    uint32_t total_blocks;
};

static void put16(uint8_t* bytes, uint32_t offset, uint16_t value) {
    bytes[offset]     = (uint8_t) (value & 0xff);
    bytes[offset + 1] = (uint8_t) ((value >> 8) & 0xff);
}

static void put32(uint8_t* bytes, uint32_t offset, uint32_t value) {
    bytes[offset]     = (uint8_t) (value & 0xff);
    bytes[offset + 1] = (uint8_t) ((value >> 8) & 0xff);
    bytes[offset + 2] = (uint8_t) ((value >> 16) & 0xff);
    bytes[offset + 3] = (uint8_t) ((value >> 24) & 0xff);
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

static int write_block(int fd, uint32_t block, const void* data) {
    if (write_at(fd, (uint64_t) block * block_bytes, data, block_bytes) != 0) {
        fprintf(stderr, "mkfs_ext4: write failed at block %u\n", block);

        return -1;
    }

    return 0;
}

static uint32_t group_first(const struct geometry* geometry, uint32_t group) {
    (void) geometry;

    return group * blocks_per_group;
}

static uint32_t group_block_bitmap(const struct geometry* geometry, uint32_t group) {
    return group_first(geometry, group) + 1 + geometry->gdt_blocks;
}

static uint32_t group_inode_bitmap(const struct geometry* geometry, uint32_t group) {
    return group_block_bitmap(geometry, group) + 1;
}

static uint32_t group_inode_table(const struct geometry* geometry, uint32_t group) {
    return group_inode_bitmap(geometry, group) + 1;
}

static uint32_t group_data_start(const struct geometry* geometry, uint32_t group) {
    return group_inode_table(geometry, group) + inode_table_blocks;
}

static void bit_set(uint8_t* bitmap, uint32_t bit) {
    bitmap[bit / 8] |= (uint8_t) (1u << (bit % 8));
}

static uint32_t popcount8(uint8_t value) {
    uint32_t count = 0;

    while (value != 0) {
        count += value & 1u;
        value >>= 1;
    }

    return count;
}

static uint32_t bitmap_free(const uint8_t* bitmap, uint32_t bits) {
    uint32_t used = 0;

    for (uint32_t index = 0; index < (bits + 7) / 8; ++index) {
        used += popcount8(bitmap[index]);
    }

    return bits - used;
}

static void build_extent(uint8_t* inode, uint32_t logical, uint32_t block) {
    uint8_t* area = inode + 0x28;

    put16(area, 0, 0xF30A);
    put16(area, 2, 1);
    put16(area, 4, 4);
    put16(area, 6, 0);
    put32(area, 8, 0);

    put32(area, 12, logical);
    put16(area, 16, 1);
    put16(area, 18, 0);
    put32(area, 20, block);
}

static void build_inode(uint8_t* inode, uint16_t mode, uint32_t links, uint32_t size,
                        uint32_t block) {
    memset(inode, 0, inode_bytes);

    put16(inode, 0x00, mode);
    put32(inode, 0x04, size);
    put16(inode, 0x1A, (uint16_t) links);
    put32(inode, 0x1C, size / 512);
    put32(inode, 0x20, 0x00080000);
    put16(inode, 0x80, 32);

    build_extent(inode, 0, block);
}

static void directory_entry(uint8_t* block, uint32_t offset, uint32_t inode,
                            uint16_t record, uint8_t type, const char* name,
                            uint8_t name_length) {
    put32(block, offset, inode);
    put16(block, offset + 4, record);

    block[offset + 6] = name_length;
    block[offset + 7] = type;

    memcpy(block + offset + 8, name, name_length);
}

static uint32_t superblock_free_blocks(const struct geometry* geometry,
                                       uint32_t               used_blocks) {
    return geometry->total_blocks - used_blocks;
}

static int build(const char* device, const char* label, int fd, uint64_t bytes) {
    struct geometry geometry;

    memset(&geometry, 0, sizeof geometry);

    if (bytes / block_bytes < 256) {
        fprintf(stderr, "mkfs_ext4: %s: too small\n", device);

        return -1;
    }

    uint64_t total = bytes / block_bytes;
    if (total > 0xFFFFFFFFull)
        total = 0xFFFFFFFFull;

    geometry.total_blocks = (uint32_t) total;
    geometry.groups = (geometry.total_blocks + blocks_per_group - 1) / blocks_per_group;
    geometry.gdt_blocks =
        (geometry.groups * descriptor_bytes + block_bytes - 1) / block_bytes;

    uint8_t* group_descriptors = calloc(1, (size_t) geometry.gdt_blocks * block_bytes);
    uint8_t* bitmap            = calloc(1, block_bytes);
    uint8_t* inode_bitmap      = calloc(1, block_bytes);
    uint8_t  zero[block_bytes];

    memset(zero, 0, sizeof zero);

    if (group_descriptors == NULL || bitmap == NULL || inode_bitmap == NULL) {
        fprintf(stderr, "mkfs_ext4: out of memory\n");
        free(group_descriptors);
        free(bitmap);
        free(inode_bitmap);

        return -1;
    }

    /* Group 0 carries the root and lost+found data blocks. */
    const uint32_t root_block       = group_data_start(&geometry, 0);
    const uint32_t lost_found_block = root_block + 1;

    uint32_t used_blocks = 0;

    for (uint32_t group = 0; group < geometry.groups; ++group) {
        const uint32_t first = group_first(&geometry, group);
        const uint32_t data  = group_data_start(&geometry, group);

        memset(bitmap, 0, block_bytes);

        for (uint32_t index = 0; index < blocks_per_group; ++index) {
            const uint32_t block = first + index;

            if (block >= geometry.total_blocks || block < data)
                bit_set(bitmap, index);
        }

        if (group == 0) {
            bit_set(bitmap, root_block - first);
            bit_set(bitmap, lost_found_block - first);
        }

        uint32_t group_used = 0;

        for (uint32_t index = 0; index < blocks_per_group; ++index) {
            if ((bitmap[index / 8] & (1u << (index % 8))) != 0)
                ++group_used;
        }

        if (group + 1 == geometry.groups) {
            const uint32_t tail = geometry.total_blocks - first;

            group_used -= blocks_per_group - tail;
        }

        used_blocks += group_used;

        memset(inode_bitmap, 0, block_bytes);

        /* Bits past the group's inode count are padding and must read set. */
        for (uint32_t bit = inodes_per_group; bit < block_bytes * 8; ++bit) {
            bit_set(inode_bitmap, bit);
        }

        uint32_t used_inodes = 0;

        if (group == 0) {
            for (uint32_t inode = 0; inode < lost_found_inode; ++inode) {
                bit_set(inode_bitmap, inode);
            }

            used_inodes = lost_found_inode;
        }

        const uint32_t free_blocks = bitmap_free(bitmap, blocks_per_group);
        const uint32_t free_inodes = inodes_per_group - used_inodes;

        uint8_t* descriptor = group_descriptors + group * descriptor_bytes;

        put32(descriptor, 0x00, group_block_bitmap(&geometry, group));
        put32(descriptor, 0x04, group_inode_bitmap(&geometry, group));
        put32(descriptor, 0x08, group_inode_table(&geometry, group));
        put16(descriptor, 0x0C, (uint16_t) free_blocks);
        put16(descriptor, 0x0E, (uint16_t) free_inodes);
        put16(descriptor, 0x10, group == 0 ? 2 : 0);

        if (write_at(fd, (uint64_t) group_block_bitmap(&geometry, group) * block_bytes,
                     bitmap, block_bytes) != 0) {
            fprintf(stderr, "mkfs_ext4: block bitmap write failed: group=%u errno=%d\n",
                    group, errno);
            goto fail;
        }

        if (write_at(fd, (uint64_t) group_inode_bitmap(&geometry, group) * block_bytes,
                     inode_bitmap, block_bytes) != 0) {
            fprintf(stderr, "mkfs_ext4: inode bitmap write failed: group=%u errno=%d\n",
                    group, errno);
            goto fail;
        }

        for (uint32_t index = 0; index < inode_table_blocks; ++index) {
            if (write_block(fd, group_inode_table(&geometry, group) + index, zero) != 0)
                goto fail;
        }
    }

    /* Superblock and its backups.  The primary lives at byte 1024. */
    uint8_t super[superblock_bytes];

    memset(super, 0, sizeof super);

    put32(super, 0x00, geometry.groups * inodes_per_group);
    put32(super, 0x04, geometry.total_blocks);
    put32(super, 0x08, 0);
    put32(super, 0x0C, superblock_free_blocks(&geometry, used_blocks));
    put32(super, 0x10, geometry.groups * inodes_per_group - lost_found_inode);
    put32(super, 0x14, 0);
    put32(super, 0x18, 2);
    put32(super, 0x1C, 2);
    put32(super, 0x20, blocks_per_group);
    put32(super, 0x24, blocks_per_group);
    put32(super, 0x28, inodes_per_group);
    put16(super, 0x34, 0);
    put16(super, 0x36, 0xFFFF);
    put16(super, 0x38, 0xEF53);
    put16(super, 0x3A, 1);
    put16(super, 0x3C, 1);
    put32(super, 0x4C, 1);
    put32(super, 0x54, first_regular_inode);
    put16(super, 0x58, inode_bytes);
    put32(super, 0x5C, 0);
    put32(super, 0x60, feature_incompat_filetype | feature_incompat_extents);
    put32(super, 0x64, feature_ro_compat_large_file);

    static const uint8_t uuid[16] = {'A', 'S', 'T', 'I', 'A', '-', 'E', 'X',
                                     'T', '4', '-', '0', '0', '0', '0', '1'};

    memcpy(super + 0x68, uuid, sizeof uuid);

    if (label != NULL)
        memcpy(super + 0x78, label, strlen(label) < 16 ? strlen(label) : 16);

    put16(super, 0xFE, descriptor_bytes);

    for (uint32_t group = 0; group < geometry.groups; ++group) {
        const uint64_t offset =
            (uint64_t) group_first(&geometry, group) * block_bytes + superblock_offset;

        if (write_at(fd, offset, super, sizeof super) != 0) {
            fprintf(stderr, "mkfs_ext4: superblock write failed at %llu\n",
                    (unsigned long long) offset);
            goto fail;
        }

        if (write_at(fd, (uint64_t) (group_first(&geometry, group) + 1) * block_bytes,
                     group_descriptors,
                     (uint64_t) geometry.gdt_blocks * block_bytes) != 0)
            goto fail;
    }

    /* Inode 2 (root) and 11 (lost+found) share group 0's first table block,
     * written as one sector-aligned transfer. */
    uint8_t inode_block[block_bytes];
    uint8_t directory[directory_block];

    memset(inode_block, 0, sizeof inode_block);

    build_inode(inode_block + (root_inode - 1) * inode_bytes, 0040755, 3, directory_block,
                root_block);
    build_inode(inode_block + (lost_found_inode - 1) * inode_bytes, 0040700, 2,
                directory_block, lost_found_block);

    if (write_block(fd, group_inode_table(&geometry, 0), inode_block) != 0)
        goto fail;

    memset(directory, 0, sizeof directory);

    directory_entry(directory, 0, root_inode, 12, directory_file_type, ".", 1);
    directory_entry(directory, 12, root_inode, 12, directory_file_type, "..", 2);
    directory_entry(directory, 24, lost_found_inode, (uint16_t) (directory_block - 24),
                    directory_file_type, "lost+found", 10);

    if (write_block(fd, root_block, directory) != 0)
        goto fail;

    memset(directory, 0, sizeof directory);

    directory_entry(directory, 0, lost_found_inode, 12, directory_file_type, ".", 1);
    directory_entry(directory, 12, root_inode, (uint16_t) (directory_block - 12),
                    directory_file_type, "..", 2);

    if (write_block(fd, lost_found_block, directory) != 0)
        goto fail;

    free(group_descriptors);
    free(bitmap);
    free(inode_bitmap);

    return 0;

fail:
    fprintf(stderr, "mkfs_ext4: %s: write failed\n", device);

    free(group_descriptors);
    free(bitmap);
    free(inode_bitmap);

    return -1;
}

int main(int argc, char** argv) {
    const char* device = NULL;
    const char* label  = NULL;

    for (int index = 1; index < argc; ++index) {
        if (!strcmp(argv[index], "--help"))
            return cu_help("mkfs_ext4", "[-L LABEL] DEVICE",
                           "Write a minimal ext4 filesystem on DEVICE.\n"
                           "4 KiB blocks, no journal, no metadata checksums.");

        if (!strcmp(argv[index], "--version"))
            return cu_version("mkfs_ext4", "Astia sysutils", "0.1");

        if (!strcmp(argv[index], "-L")) {
            if (index + 1 == argc)
                return cu_usage("mkfs_ext4", "[-L LABEL] DEVICE");

            label = argv[++index];

            if (strlen(label) > 16) {
                fprintf(stderr, "mkfs_ext4: label must be at most 16 bytes\n");

                return SU_EXIT_USAGE;
            }

            continue;
        }

        if (device != NULL)
            return cu_usage("mkfs_ext4", "[-L LABEL] DEVICE");

        device = argv[index];
    }

    if (device == NULL)
        return cu_usage("mkfs_ext4", "[-L LABEL] DEVICE");

    const int fd = open(device, O_RDWR);
    if (fd < 0)
        return su_fail("mkfs_ext4", device, -errno);

    struct stat info;
    const off_t length = fstat(fd, &info) == 0 && info.st_size > 0
                             ? (off_t) info.st_size
                             : lseek(fd, 0, SEEK_END);
    if (length <= 0) {
        fprintf(stderr, "mkfs_ext4: cannot determine the size of %s\n", device);
        close(fd);

        return SU_EXIT_FAILURE;
    }

    const int result = build(device, label, fd, (uint64_t) length);

    if (result == 0 && fsync(fd) != 0 && errno != EINVAL && errno != ENOTSUP) {
        fprintf(stderr, "mkfs_ext4: %s: sync failed\n", device);
        close(fd);

        return SU_EXIT_FAILURE;
    }

    close(fd);

    if (result != 0)
        return SU_EXIT_FAILURE;

    printf("mkfs_ext4: %s: %llu bytes\n", device,
           (unsigned long long) (length / block_bytes * block_bytes));

    return 0;
}
