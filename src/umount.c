#include "common.h"

int main(int argc, char** argv) {
    if (argc == 2 && strcmp(argv[1], "--help") == 0)
        return cu_help("umount", "TARGET",
                       "Unmount the filesystem mounted on TARGET. The mount point must\n"
                       "not be the root and must have no open files. Requires effective\n"
                       "UID 0.");

    if (argc == 2 && strcmp(argv[1], "--version") == 0)
        return cu_version("umount", "Astia sysutils", "0.1");

    if (argc != 2)
        return cu_usage("umount", "TARGET");

    const long rc = astia_unmount(argv[1]);
    if (rc < 0)
        return su_fail("umount", argv[1], rc);

    printf("unmounted %s\n", argv[1]);

    return 0;
}
