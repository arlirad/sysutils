/*
 * DHCP client smoke init.
 *
 * Boots as PID 1 with the eth/ip/udp modules and QEMU user networking, runs
 * the one-shot dhcpcd, then reports the resulting address, route and resolver
 * configuration on the serial console.
 */

#include <sys/wait.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int run(const char* path, char* const argv[]) {
    const int pid = fork();
    if (pid < 0)
        return -1;

    if (pid == 0) {
        execve(path, argv, (char* const[]){"PATH=/bin", NULL});
        _exit(127);
    }

    int status = 0;

    if (waitpid(pid, &status, 0) != pid)
        return -1;

    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void show_resolv_conf(void) {
    FILE* file = fopen("/etc/resolv.conf", "r");
    if (file == NULL) {
        printf("dhcp-smoke: no /etc/resolv.conf\n");

        return;
    }

    char line[128];

    while (fgets(line, sizeof line, file) != NULL) {
        printf("resolv.conf: %s", line);
    }

    fclose(file);
}

int main(void) {
    char* dhcpcd[] = {(char*) "dhcpcd", (char*) "-1", (char*) "-t",
                      (char*) "20",     (char*) "-v", NULL};

    if (run("/bin/dhcpcd", dhcpcd) != 0) {
        printf("dhcp-smoke: dhcpcd failed\n");

        return 10;
    }

    char* show[]  = {(char*) "netctl", (char*) "show", NULL};
    char* route[] = {(char*) "netctl", (char*) "route", NULL};

    if (run("/bin/netctl", show) != 0) {
        printf("dhcp-smoke: netctl show failed\n");

        return 11;
    }

    if (run("/bin/netctl", route) != 0) {
        printf("dhcp-smoke: netctl route failed\n");

        return 12;
    }

    show_resolv_conf();

    printf("DHCP_SMOKE_OK\n");

    return 0;
}
