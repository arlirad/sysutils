#include "common.h"

#include <time.h>

int main(int argc, char** argv) {
    if (argc == 2 && strcmp(argv[1], "--help") == 0)
        return cu_help("date", "[-u] [+FORMAT] | -d EPOCH | -s EPOCH",
                       "Print or set the system date and time (UTC).");

    if (argc == 2 && strcmp(argv[1], "--version") == 0)
        return cu_version("date", "Astia sysutils", "0.1");

    time_t stamp = time(NULL);

    if (stamp == (time_t) -1)
        return su_fail("date", "read", -errno);

    if (argc >= 3 && strcmp(argv[1], "-s") == 0) {
        char* end = NULL;

        errno = 0;

        const long long epoch = strtoll(argv[2], &end, 10);

        if (end == argv[2] || *end != '\0' || errno != 0 || epoch < 0) {
            fprintf(stderr, "date: invalid epoch '%s'\n", argv[2]);

            return SU_EXIT_FAILURE;
        }

        struct timespec value = {.tv_sec = (time_t) epoch, .tv_nsec = 0};

        if (clock_settime(CLOCK_REALTIME, &value) < 0)
            return su_fail("date", "set", -errno);

        return 0;
    }

    if (argc >= 3 && strcmp(argv[1], "-d") == 0) {
        char* end = NULL;

        errno = 0;

        const long long epoch = strtoll(argv[2], &end, 10);

        if (end == argv[2] || *end != '\0' || errno != 0 || epoch < 0) {
            fprintf(stderr, "date: invalid epoch '%s'\n", argv[2]);

            return SU_EXIT_FAILURE;
        }

        stamp = (time_t) epoch;
    }
    else if (argc > 1 && argv[1][0] != '+' && strcmp(argv[1], "-u") != 0) {
        return cu_usage("date", "[-u] [+FORMAT] | -d EPOCH | -s EPOCH");
    }

    const char* format = "%a %b %e %H:%M:%S %Y";

    if (argc > 1 && argv[argc - 1][0] == '+')
        format = argv[argc - 1] + 1;

    if (strcmp(format, "%s") == 0) {
        printf("%lld\n", (long long) stamp);

        return 0;
    }

    struct tm broken = {0};

    if (gmtime_r(&stamp, &broken) == NULL)
        return su_fail("date", "convert", -errno);

    char text[128];

    if (strftime(text, sizeof text, format, &broken) == 0) {
        fprintf(stderr, "date: unsupported format '%s'\n", format);

        return SU_EXIT_FAILURE;
    }

    printf("%s\n", text);

    return 0;
}
