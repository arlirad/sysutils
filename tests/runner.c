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

    if (loaded == NULL || strcmp(loaded->name, LIFECYCLE_MODULE_NAME) != 0 ||
        loaded->image_size == 0 || loaded->active_refs != 0 ||
        loaded->state != ASTIA_MODULE_STATE_LOADED ||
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

    char netctl_output[512] = {0};

    char* netctl_show_argv[]    = {(char*) "netctl", (char*) "show", NULL};
    char* netctl_link_argv[]    = {(char*) "netctl", (char*) "link", NULL};
    char* netctl_addr_argv[]    = {(char*) "netctl", (char*) "addr", NULL};
    char* netctl_missing_argv[] = {(char*) "netctl",  (char*) "link", (char*) "set",
                                   (char*) "missing", (char*) "up",   NULL};

    if (run_capture("/bin/netctl", netctl_show_argv, netctl_output,
                    sizeof netctl_output) != 0) {
        printf("runner: netctl show failed\n");

        return 29;
    }

    if (run("/bin/netctl", netctl_link_argv) != 0 ||
        run("/bin/netctl", netctl_addr_argv) != 0) {
        printf("runner: netctl dump failed\n");

        return 30;
    }

    if (run("/bin/netctl", netctl_missing_argv) != 1) {
        printf("runner: netctl missing interface was not rejected\n");

        return 31;
    }

    printf("runner: netctl control socket ready\n");

    /* mount/umount: a tmpfs appears on a directory, holds a file, and goes
       away with the file when it is unmounted. */
    char* mount_tmpfs[]    = {(char*) "mount", (char*) "tmpfs", (char*) "/tmp/scratch",
                              NULL};
    char* mount_unknown[]  = {(char*) "mount", (char*) "no-such-fs",
                              (char*) "/tmp/scratch", NULL};
    char* umount_scratch[] = {(char*) "umount", (char*) "/tmp/scratch", NULL};
    char* umount_root[]    = {(char*) "umount", (char*) "/", NULL};

    if (mkdir("/tmp/scratch", 0755) != 0 && errno != EEXIST) {
        printf("runner: cannot create the mount point\n");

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

    printf("SYSUTILS_OK\n");

    return 0;
}
