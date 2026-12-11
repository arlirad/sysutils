#include "common.h"

int main(int argc, char** argv) {
    if (argc == 2 && strcmp(argv[1], "--help") == 0)
        return cu_help("mount", "TYPE TARGET [SOURCE]",
                       "Mount the filesystem TYPE on TARGET. SOURCE is the device or\n"
                       "image the filesystem reads, for types that need one; tmpfs\n"
                       "ignores it. Requires effective UID 0.");

    if (argc == 2 && strcmp(argv[1], "--version") == 0)
        return cu_version("mount", "Astia sysutils", "0.1");

    if (argc != 3 && argc != 4)
        return cu_usage("mount", "TYPE TARGET [SOURCE]");

    const long rc = astia_mount(argv[1], argv[2], argc == 4 ? argv[3] : NULL);
    if (rc < 0)
        return su_fail("mount", argv[2], rc);

    printf("mounted %s on %s\n", argv[1], argv[2]);

    return 0;
}
