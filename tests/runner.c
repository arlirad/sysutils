#include <astia/api/errno.h>
#include <astia/api/syscalls.h>

#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LIFECYCLE_MODULE_PATH "/lib/sysutils-lifecycle.km"
#define LIFECYCLE_MODULE_NAME "sysutils-lifecycle.km"
#define UNPRIVILEGED_UID 1u
#define UNPRIVILEGED_GID 1u
#define DENIAL_MARKER "error=EPERM"

static char* const environment[] = {(char*) "PATH=/bin", NULL};

/* ukify reads its stub from a fixed system path; the smoke points it at the
 * initrd's writable tmpfs instead. */
static char* const ukify_environment[] = {
    (char*) "PATH=/bin", (char*) "UKIFY_STUB=/tmp/ukify/uki-stub.efi", NULL};

static int wait_child(int pid) {
    int status = 0;

    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
        return -1;

    return WEXITSTATUS(status);
}

static int run(const char* path, char* const argv[]) {
    const int pid = spawnve(path, argv, environment);
    if (pid < 0) {
        printf("runner: spawn %s failed\n", path);

        return -1;
    }

    return wait_child(pid);
}

static int run_ukify(char* const argv[]) {
    const int pid = spawnve("/bin/ukify", argv, ukify_environment);
    if (pid < 0) {
        printf("runner: spawn ukify failed\n");

        return -1;
    }

    return wait_child(pid);
}

static void collect_output(int fd, char* output, size_t capacity) {
    size_t used = 0;

    while (used + 1 < capacity) {
        const long got = read(fd, output + used, capacity - 1 - used);
        if (got <= 0)
            break;

        used += (size_t) got;
    }

    output[used] = '\0';

    char scratch[32];

    while (read(fd, scratch, sizeof scratch) > 0) {
    }
}

static int run_capture_as(const char* path, char* const argv[], unsigned uid,
                          char* output, size_t capacity) {
    int fds[2];

    if (capacity == 0 || pipe(fds) != 0)
        return -1;

    const int pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);

        return -1;
    }

    if (pid == 0) {
        close(fds[0]);

        if (dup2(fds[1], STDOUT_FILENO) < 0 || dup2(fds[1], STDERR_FILENO) < 0)
            _exit(126);

        close(fds[1]);

        if (uid != 0 && (setgid(UNPRIVILEGED_GID) != 0 || setuid(uid) != 0))
            _exit(126);

        execve(path, argv, environment);
        _exit(127);
    }

    close(fds[1]);

    collect_output(fds[0], output, capacity);

    close(fds[0]);

    return wait_child(pid);
}

static int run_capture(const char* path, char* const argv[], char* output,
                       size_t capacity) {
    return run_capture_as(path, argv, 0, output, capacity);
}

static int expect_denied(const char* path, char* const argv[], const char* tool) {
    char output[256] = {0};

    if (run_capture_as(path, argv, UNPRIVILEGED_UID, output, sizeof output) != 1) {
        printf("runner: non-root %s did not fail\n", tool);

        return 0;
    }

    if (strstr(output, DENIAL_MARKER) == NULL) {
        printf("runner: non-root %s missing %s: %s\n", tool, DENIAL_MARKER, output);

        return 0;
    }

    printf("runner: non-root %s denied: %s\n", tool, DENIAL_MARKER);

    return 1;
}

static int module_lists_equal(const astia_module_record*    left,
                              const astia_module_list_info* left_info,
                              const astia_module_record*    right,
                              const astia_module_list_info* right_info) {
    if (left_info->count != right_info->count || left_info->total != right_info->total)
        return 0;

    for (uint32_t i = 0; i < left_info->count; ++i) {
        if (left[i].id.slot != right[i].id.slot ||
            left[i].id.generation != right[i].id.generation ||
            strcmp(left[i].name, right[i].name) != 0)
            return 0;
    }

    return 1;
}

static int parse_token(const char* text, astia_module_id* out) {
    char* end = NULL;

    const unsigned long slot = strtoul(text, &end, 10);

    if (end == text || *end != ':' || slot >= ASTIA_MODULE_SLOT_NONE)
        return 0;

    const char* generation_text = end + 1;

    const unsigned long long generation = strtoull(generation_text, &end, 10);

    if (end == generation_text || (*end != '\0' && *end != '\n' && *end != '\r'))
        return 0;

    out->slot       = (uint32_t) slot;
    out->reserved   = 0;
    out->generation = generation;

    return 1;
}

static const astia_module_record* find_record(const astia_module_record* records,
                                              uint32_t count, const astia_module_id* id) {
    for (uint32_t i = 0; i < count; ++i) {
        if (records[i].id.slot == id->slot && records[i].id.generation == id->generation)
            return &records[i];
    }

    return NULL;
}

/* ------------------------------------------------------------------------ */
/* ukify: assemble a UKI from a synthetic stub and check the PE it writes.   */
/* ------------------------------------------------------------------------ */

static int write_bytes(const char* path, const void* data, size_t size) {
    const int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0)
        return -1;

    const char* cursor = data;

    while (size != 0) {
        const long written = write(fd, cursor, size);
        if (written <= 0) {
            close(fd);

            return -1;
        }

        cursor += written;
        size -= (size_t) written;
    }

    return close(fd);
}

static long read_bytes(const char* path, void* data, size_t capacity) {
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;

    size_t used = 0;

    while (used < capacity) {
        const long got = read(fd, (char*) data + used, capacity - used);
        if (got < 0) {
            close(fd);

            return -1;
        }

        if (got == 0)
            break;

        used += (size_t) got;
    }

    close(fd);

    return (long) used;
}

static void put16(unsigned char* bytes, unsigned value) {
    bytes[0] = (unsigned char) (value & 0xff);
    bytes[1] = (unsigned char) ((value >> 8) & 0xff);
}

static void put32(unsigned char* bytes, unsigned long value) {
    bytes[0] = (unsigned char) (value & 0xff);
    bytes[1] = (unsigned char) ((value >> 8) & 0xff);
    bytes[2] = (unsigned char) ((value >> 16) & 0xff);
    bytes[3] = (unsigned char) ((value >> 24) & 0xff);
}

static unsigned get16(const unsigned char* bytes) {
    return bytes[0] | ((unsigned) bytes[1] << 8);
}

static unsigned long get32(const unsigned char* bytes) {
    return (unsigned long) bytes[0] | ((unsigned long) bytes[1] << 8) |
           ((unsigned long) bytes[2] << 16) | ((unsigned long) bytes[3] << 24);
}

/* A minimal PE32+ image with one .text section, enough for ukify to append
 * payloads the way it does to the real EFI stub. */
static size_t make_stub(unsigned char* image, size_t capacity) {
    memset(image, 0, capacity);

    const size_t pe_offset       = 0x80;
    const size_t optional_offset = pe_offset + 24;
    const size_t table_offset    = optional_offset + 0xf0;

    put16(image, 0x5a4d);
    put32(image + 0x3c, pe_offset);
    put32(image + pe_offset, 0x00004550);
    put16(image + pe_offset + 6, 1);
    put16(image + pe_offset + 20, 0xf0);

    unsigned char* optional = image + optional_offset;

    put16(optional, 0x20b);
    put32(optional + 16, 0x1000);
    put32(optional + 32, 0x1000);
    put32(optional + 36, 0x200);
    put32(optional + 56, 0x2000);
    put32(optional + 60, 0x200);
    put16(optional + 68, 10);
    put32(optional + 108, 16);

    unsigned char* section = image + table_offset;

    memcpy(section, ".text", 6);
    put32(section + 8, 0x20);
    put32(section + 12, 0x1000);
    put32(section + 16, 0x200);
    put32(section + 20, 0x200);
    put32(section + 36, 0x60000020);

    memcpy(image + 0x200, "STUB-TEXT", 9);

    return 0x400;
}

struct uki_section {
    char          name[9];
    unsigned long address;
    unsigned long raw_size;
    unsigned long raw_offset;
    int           count;
};

static int check_uki(const char* path, const unsigned char* kernel, size_t kernel_size,
                     const unsigned char* initrd, size_t initrd_size,
                     const char* cmdline) {
    static unsigned char image[0x10000];

    const long size = read_bytes(path, image, sizeof image);
    if (size < 0)
        return -1;

    if (size < 0x40 || get16(image) != 0x5a4d)
        return -1;

    const size_t pe_offset = get32(image + 0x3c);

    if (pe_offset + 24 > (size_t) size || get32(image + pe_offset) != 0x00004550)
        return -1;

    const unsigned section_count = get16(image + pe_offset + 6);
    const size_t   table         = pe_offset + 24 + get16(image + pe_offset + 20);

    struct uki_section sections[16] = {0};

    unsigned found = 0;

    if (section_count == 0 || section_count > 16 ||
        table + section_count * 40 > (size_t) size)
        return -1;

    for (unsigned index = 0; index < section_count; ++index) {
        const unsigned char* header = image + table + index * 40;

        struct uki_section* section = &sections[found++];

        memcpy(section->name, header, 8);

        section->address    = get32(header + 12);
        section->raw_size   = get32(header + 16);
        section->raw_offset = get32(header + 20);

        if (section->raw_offset + section->raw_size > (unsigned long) size)
            return -1;
    }

    struct uki_section* text            = NULL;
    struct uki_section* astia           = NULL;
    struct uki_section* initrd_section  = NULL;
    struct uki_section* cmdline_section = NULL;

    for (unsigned index = 0; index < found; ++index) {
        struct uki_section* section = &sections[index];

        if (!strcmp(section->name, ".text"))
            text = section;
        else if (!strcmp(section->name, ".astia"))
            astia = section;
        else if (!strcmp(section->name, ".initrd"))
            initrd_section = section;
        else if (!strcmp(section->name, ".cmdline"))
            cmdline_section = section;
    }

    if (text == NULL || text->address != 0x1000 ||
        memcmp(image + text->raw_offset, "STUB-TEXT", 9) != 0)
        return -1;

    if (found != 4 || astia == NULL || initrd_section == NULL || cmdline_section == NULL)
        return -1;

    if (astia->raw_size < kernel_size ||
        memcmp(image + astia->raw_offset, kernel, kernel_size) != 0)
        return -1;

    if (initrd_section->raw_size < initrd_size ||
        memcmp(image + initrd_section->raw_offset, initrd, initrd_size) != 0)
        return -1;

    const size_t cmdline_size = strlen(cmdline) + 1;

    if (cmdline_section->raw_size < cmdline_size ||
        memcmp(image + cmdline_section->raw_offset, cmdline, cmdline_size) != 0)
        return -1;

    return 0;
}

static int make_directory(const char* path) {
    struct stat info;

    if (stat(path, &info) == 0) {
        if (S_ISDIR(info.st_mode))
            return 1;

        printf("runner: ukify: %s is not a directory\n", path);

        return 0;
    }

    if (mkdir(path, 0755) == 0)
        return 1;

    printf("runner: ukify: mkdir %s failed: errno=%d\n", path, errno);

    return 0;
}

static int ukify_require(int condition, const char* message) {
    if (condition)
        return 1;

    printf("runner: ukify: %s\n", message);

    return 0;
}

static int ukify_ready(void) {
    static unsigned char stub[0x400];
    static unsigned char image[0x10000];

    static const char kernel[]  = "SYNTHETIC-KERNEL-IMAGE";
    static const char initrd[]  = "SYNTHETIC-INITRD-IMAGE";
    static const char cmdline[] = "console=ttyS0 quiet";

    const char* config = "# ukify smoke\n"
                         "kernel: /tmp/ukify/kernel.elf\n"
                         "initrd: /tmp/ukify/initrd.cpio\n"
                         "args:\n"
                         "  - console=ttyS0\n"
                         "  - quiet\n"
                         "output: /tmp/ukify/astia.efi\n";

    const char* bad_config = "kernel: /tmp/ukify/kernel.elf\n"
                             "unknown-key: 1\n";

    if (!ukify_require(make_directory("/tmp/ukify"), "cannot create the test directory"))
        return 0;

    const size_t stub_size = make_stub(stub, sizeof stub);

    if (!ukify_require(
            write_bytes("/tmp/ukify/uki-stub.efi", stub, stub_size) == 0 &&
                write_bytes("/tmp/ukify/kernel.elf", kernel, sizeof kernel) == 0 &&
                write_bytes("/tmp/ukify/initrd.cpio", initrd, sizeof initrd) == 0 &&
                write_bytes("/tmp/ukify/uki.yaml", config, strlen(config)) == 0 &&
                write_bytes("/tmp/ukify/bad.yaml", bad_config, strlen(bad_config)) == 0,
            "cannot write the test inputs"))
        return 0;

    char* build[] = {(char*) "ukify", (char*) "-c", (char*) "/tmp/ukify/uki.yaml", NULL};

    if (!ukify_require(run_ukify(build) == 0, "first build failed"))
        return 0;

    if (!ukify_require(check_uki("/tmp/ukify/astia.efi", (const unsigned char*) kernel,
                                 sizeof kernel, (const unsigned char*) initrd,
                                 sizeof initrd, cmdline) == 0,
                       "first build produced an unexpected image"))
        return 0;

    /* Rebuilding from a previous UKI must replace the payload sections, not
     * duplicate them, and must keep the stub's own sections where they are. */
    const long uk_size = read_bytes("/tmp/ukify/astia.efi", image, sizeof image);

    if (!ukify_require(uk_size > 0 && write_bytes("/tmp/ukify/uki-stub.efi", image,
                                                  (size_t) uk_size) == 0,
                       "cannot stage the previous UKI"))
        return 0;

    if (!ukify_require(run_ukify(build) == 0, "rebuild failed"))
        return 0;

    if (!ukify_require(check_uki("/tmp/ukify/astia.efi", (const unsigned char*) kernel,
                                 sizeof kernel, (const unsigned char*) initrd,
                                 sizeof initrd, cmdline) == 0,
                       "rebuild did not replace the payload sections"))
        return 0;

    char* bad[] = {(char*) "ukify", (char*) "-c", (char*) "/tmp/ukify/bad.yaml", NULL};

    if (!ukify_require(run("/bin/ukify", bad) != 0, "accepted an unknown config key"))
        return 0;

    printf("runner: ukify assembled and rebuilt the UKI\n");

    return 1;
}

/* ------------------------------------------------------------------------ */
/* mkfs_fat: format a file and check the FAT32 structures it wrote.          */
/* ------------------------------------------------------------------------ */

static int mkfs_ready(void) {
    const char* path = "/tmp/mkfs.img";

    const int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);

    if (fd < 0 || ftruncate(fd, 64u << 20) != 0) {
        if (fd >= 0)
            close(fd);

        return 0;
    }

    close(fd);

    char* format[] = {(char*) "mkfs_fat", (char*) "-n", (char*) "TEST", (char*) path,
                      NULL};

    if (run("/bin/mkfs_fat", format) != 0) {
        printf("runner: mkfs_fat failed\n");

        return 0;
    }

    const int     image       = open(path, O_RDONLY);
    unsigned char boot[512]   = {0};
    unsigned char fsinfo[512] = {0};

    if (image < 0 || pread(image, boot, sizeof boot, 0) != (long) sizeof boot ||
        pread(image, fsinfo, sizeof fsinfo, 512) != (long) sizeof fsinfo ||
        boot[510] != 0x55 || boot[511] != 0xaa || memcmp(boot + 82, "FAT32   ", 8) != 0 ||
        memcmp(boot + 71, "TEST       ", 11) != 0 || get16(boot + 11) != 512 ||
        boot[13] == 0 || boot[16] != 2 || get16(boot + 14) == 0 ||
        get32(boot + 44) != 2) {
        printf("runner: mkfs_fat boot sector invalid\n");

        if (image >= 0)
            close(image);

        return 0;
    }

    const unsigned long reserved    = get16(boot + 14);
    const unsigned long fat_sectors = get32(boot + 36);

    unsigned char fat[12]   = {0};
    unsigned char label[32] = {0};

    const int fat_ok =
        pread(image, fat, sizeof fat, (long) (reserved * 512)) == (long) sizeof fat &&
        get32(fat) == 0x0FFFFFF8 && get32(fat + 4) == 0x0FFFFFFF &&
        get32(fat + 8) == 0x0FFFFFFF;

    const int label_ok =
        pread(image, label, sizeof label, (long) ((reserved + 2 * fat_sectors) * 512)) ==
            (long) sizeof label &&
        label[11] == 0x08 && memcmp(label, "TEST       ", 11) == 0;

    const int fsinfo_ok = get32(fsinfo) == 0x41615252 &&
                          get32(fsinfo + 484) == 0x61417272 &&
                          get32(fsinfo + 508) == 0xAA550000;

    close(image);

    if (!fat_ok || !label_ok || !fsinfo_ok) {
        printf("runner: mkfs_fat structures invalid\n");

        return 0;
    }

    printf("runner: mkfs_fat formatted the image\n");

    return 1;
}

int main(void) {
    astia_module_record    records[ASTIA_MODULE_LIST_MAX]  = {};
    astia_module_record    snapshot[ASTIA_MODULE_LIST_MAX] = {};
    astia_module_list_info info                            = {};
    astia_module_list_info snapshot_info                   = {};
    astia_module_stat      stat                            = {};
    astia_module_id        opened                          = {};

    char token[64];

    char* ls[]                  = {(char*) "modls", NULL};
    char* stat_argv[]           = {(char*) "modstat", token, NULL};
    char* open_argv[]           = {(char*) "modopen", (char*) "/missing-module.o", NULL};
    char* close_argv[]          = {(char*) "modclose", token, NULL};
    char* lifecycle_open_argv[] = {(char*) "modopen", (char*) LIFECYCLE_MODULE_PATH,
                                   NULL};

    if (run("/bin/modls", ls) != 0) {
        printf("runner: modls failed\n");

        return 10;
    }

    if (astia_modls(records, ASTIA_MODULE_LIST_MAX, &info) < 0 || info.count == 0) {
        printf("runner: no published module to stat\n");

        return 11;
    }

    const uint32_t baseline = info.total;

    snprintf(token, sizeof token, "%u:%llu", (unsigned) records[0].id.slot,
             (unsigned long long) records[0].id.generation);

    printf("runner: first module token %s\n", token);

    if (run("/bin/modstat", stat_argv) != 0) {
        printf("runner: modstat token failed\n");

        return 12;
    }

    if (run("/bin/modopen", open_argv) == 0) {
        printf("runner: modopen unexpectedly succeeded\n");

        return 13;
    }

    if (run("/bin/modclose", close_argv) == 0) {
        printf("runner: modclose of a resident module unexpectedly succeeded\n");

        return 14;
    }

    if (run_capture("/bin/modopen", lifecycle_open_argv, token, sizeof token) != 0) {
        printf("runner: lifecycle modopen failed\n");

        return 15;
    }

    token[strcspn(token, "\r\n")] = '\0';

    if (!parse_token(token, &opened)) {
        printf("runner: lifecycle token malformed\n");

        return 16;
    }

    printf("runner: lifecycle module token %s\n", token);

    if (astia_modls(records, ASTIA_MODULE_LIST_MAX, &info) < 0 ||
        info.total != baseline + 1) {
        printf("runner: lifecycle module not published\n");

        return 17;
    }

    const astia_module_record* loaded = find_record(records, info.count, &opened);

    // modopen starts the module: once its entrypoint completes it stays in the
    // running state (idle), which is exactly what makes it unloadable again.
    if (loaded == NULL || strcmp(loaded->name, LIFECYCLE_MODULE_NAME) != 0 ||
        loaded->image_size == 0 || loaded->active_refs != 0 ||
        loaded->state != ASTIA_MODULE_STATE_RUNNING ||
        (loaded->flags & ASTIA_MODULE_FLAG_UNLOADABLE) == 0) {
        printf("runner: lifecycle module snapshot invalid\n");

        return 17;
    }

    if (run("/bin/modstat", stat_argv) != 0) {
        printf("runner: lifecycle modstat failed\n");

        return 18;
    }

    if (astia_modls(snapshot, ASTIA_MODULE_LIST_MAX, &snapshot_info) < 0) {
        printf("runner: module list snapshot failed\n");

        return 19;
    }

    if (!expect_denied("/bin/modls", ls, "modls"))
        return 20;

    if (!expect_denied("/bin/modstat", stat_argv, "modstat"))
        return 21;

    if (!expect_denied("/bin/modopen", lifecycle_open_argv, "modopen"))
        return 22;

    if (!expect_denied("/bin/modclose", close_argv, "modclose"))
        return 23;

    if (astia_modls(records, ASTIA_MODULE_LIST_MAX, &info) < 0 ||
        !module_lists_equal(snapshot, &snapshot_info, records, &info)) {
        printf("runner: non-root module attempts changed the module list\n");

        return 24;
    }

    printf("runner: non-root module list unchanged\n");

    if (run("/bin/modclose", close_argv) != 0) {
        printf("runner: lifecycle modclose failed\n");

        return 25;
    }

    if (astia_modstat(&opened, &stat) != -ENOENT) {
        printf("runner: closed module still visible\n");

        return 26;
    }

    if (astia_modls(records, ASTIA_MODULE_LIST_MAX, &info) < 0 ||
        info.total != baseline) {
        printf("runner: module count did not return to baseline\n");

        return 27;
    }

    if (run("/bin/modstat", stat_argv) == 0) {
        printf("runner: modstat of a closed module unexpectedly succeeded\n");

        return 28;
    }

    printf("runner: lifecycle module closed\n");

    /* mount/umount: a tmpfs appears on a directory, holds a file, and goes
       away with the file when it is unmounted. */
    char* mount_tmpfs[]    = {(char*) "mount", (char*) "tmpfs", (char*) "/tmp/scratch",
                              NULL};
    char* mount_unknown[]  = {(char*) "mount", (char*) "no-such-fs",
                              (char*) "/tmp/scratch", NULL};
    char* umount_scratch[] = {(char*) "umount", (char*) "/tmp/scratch", NULL};
    char* umount_root[]    = {(char*) "umount", (char*) "/", NULL};

    /* The kernel leaves /tmp mounting to the image (mountd does it before
     * daemond).  This smoke has no mountd, so bring up the scratch filesystem
     * the same way an image would. */
    char* mount_tmp[] = {(char*) "mount", (char*) "tmpfs", (char*) "/tmp", NULL};

    if (run("/bin/mount", mount_tmp) != 0) {
        printf("runner: mount tmpfs on /tmp failed\n");

        return 31;
    }

    if (mkdir("/tmp/scratch", 0755) != 0 && errno != EEXIST) {
        const int error = errno;

        printf("runner: cannot create the mount point: errno=%d\n", error);

        return 32;
    }

    if (run("/bin/mount", mount_tmpfs) != 0) {
        printf("runner: mount tmpfs failed\n");

        return 33;
    }

    const int probe = open("/tmp/scratch/probe", O_CREAT | O_WRONLY, 0644);

    if (probe < 0 || write(probe, "x", 1) != 1) {
        printf("runner: mounted tmpfs did not hold a file\n");

        (void) run("/bin/umount", umount_scratch);

        return 34;
    }

    close(probe);

    if (run("/bin/umount", umount_scratch) != 0) {
        printf("runner: umount tmpfs failed\n");

        return 35;
    }

    if (open("/tmp/scratch/probe", O_RDONLY) >= 0) {
        printf("runner: unmounted tmpfs still visible\n");

        return 36;
    }

    if (run("/bin/mount", mount_unknown) == 0) {
        printf("runner: unknown filesystem was accepted\n");

        return 37;
    }

    if (run("/bin/umount", umount_scratch) == 0) {
        printf("runner: umount of a non-mount point succeeded\n");

        return 38;
    }

    if (run("/bin/umount", umount_root) == 0) {
        printf("runner: umount of / succeeded\n");

        return 39;
    }

    if (!expect_denied("/bin/mount", mount_tmpfs, "mount"))
        return 40;

    printf("runner: mount and umount ready\n");

    if (!mkfs_ready())
        return 43;

    if (!ukify_ready())
        return 41;

    /* Leave the namespace as we found it: the kernel's later userspace images
     * mount /tmp themselves. */
    char* umount_tmp[] = {(char*) "umount", (char*) "/tmp", NULL};

    if (run("/bin/umount", umount_tmp) != 0) {
        printf("runner: umount /tmp failed\n");

        return 42;
    }

    printf("SYSUTILS_OK\n");

    return 0;
}
