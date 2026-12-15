#include "accounts.h"

#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>

static const char passwd_path[] = "/etc/passwd";
static const char group_path[]  = "/etc/group";

static int usage(void) {
    fprintf(stderr,
            "usage: useradd [-u UID] [-g GROUP] [-d HOME] [-s SHELL] "
            "[-G GROUPS] [-c COMMENT] [-m] NAME\n");

    return SU_EXIT_USAGE;
}

static int group_id(const char* group, unsigned* gid, int* exists) {
    char* text = NULL;

    *exists = 0;

    if (su_account_read(group_path, &text) != 0)
        return -1;

    char* line = su_account_find(text, group);
    if (line != NULL) {
        *gid    = su_account_number(line, 2);
        *exists = 1;
    }

    free(text);

    return 0;
}

int main(int argc, char** argv) {
    const char* name    = NULL;
    const char* group   = NULL;
    const char* home    = NULL;
    const char* shell   = "/bin/zsh";
    const char* comment = "";
    const char* extra   = NULL;

    unsigned    uid     = 0;
    int         have_uid = 0;
    int         make_home = 0;

    for (int index = 1; index < argc; ++index) {
        const char* argument = argv[index];

        if (strcmp(argument, "-m") == 0) {
            make_home = 1;
        }
        else if ((strcmp(argument, "-u") == 0 || strcmp(argument, "-g") == 0 ||
                  strcmp(argument, "-d") == 0 || strcmp(argument, "-s") == 0 ||
                  strcmp(argument, "-G") == 0 || strcmp(argument, "-c") == 0) &&
                 index + 1 < argc) {
            const char* value = argv[++index];

            switch (argument[1]) {
            case 'u':
                uid      = (unsigned) strtoul(value, NULL, 10);
                have_uid = 1;

                break;
            case 'g':
                group = value;

                break;
            case 'd':
                home = value;

                break;
            case 's':
                shell = value;

                break;
            case 'G':
                extra = value;

                break;
            case 'c':
                comment = value;

                break;
            }
        }
        else if (argument[0] == '-') {
            return usage();
        }
        else if (name == NULL) {
            name = argument;
        }
        else {
            return usage();
        }
    }

    if (!su_account_name_ok(name))
        return usage();

    char* passwd = NULL;
    char* groups = NULL;

    if (su_account_read(passwd_path, &passwd) != 0 ||
        su_account_read(group_path, &groups) != 0) {
        free(passwd);

        return su_fail("useradd", "cannot read the account files", ENOENT);
    }

    if (su_account_find(passwd, name) != NULL) {
        free(passwd);
        free(groups);

        fprintf(stderr, "useradd: %s: the account exists\n", name);

        return SU_EXIT_FAILURE;
    }

    if (!have_uid)
        uid = su_account_next_id(passwd, 2, 1000);

    unsigned gid = 0;

    if (group != NULL) {
        char* end   = NULL;

        const unsigned long value = strtoul(group, &end, 10);

        if (end != group && *end == '\0') {
            gid = (unsigned) value;
        }
        else {
            int exists = 0;

            if (group_id(group, &gid, &exists) != 0 || !exists) {
                free(passwd);
                free(groups);

                fprintf(stderr, "useradd: %s: no such group\n", group);

                return SU_EXIT_FAILURE;
            }
        }
    }
    else {
        gid = su_account_next_id(groups, 2, 1000);

        char entry[su_account_line_max];

        snprintf(entry, sizeof entry, "%s:x:%u:", name, gid);

        if (su_account_put(group_path, name, entry) != 0) {
            free(passwd);
            free(groups);

            return su_fail("useradd", "cannot create the primary group", EIO);
        }
    }

    char home_default[su_account_path_max];

    if (home == NULL) {
        snprintf(home_default, sizeof home_default, "/home/%s", name);

        home = home_default;
    }

    char entry[su_account_line_max];

    snprintf(entry, sizeof entry, "%s:x:%u:%u:%s:%s:%s", name, uid, gid, comment, home,
             shell);

    const int status = su_account_put(passwd_path, name, entry);

    free(passwd);
    free(groups);

    if (status != 0)
        return su_fail("useradd", "cannot write the account", EIO);

    if (extra != NULL) {
        char list[256];

        if (snprintf(list, sizeof list, "%s", extra) >= (int) sizeof list)
            return su_fail("useradd", "group list is too long", EINVAL);

        char* start = list;

        while (*start != '\0') {
            char* comma = strchr(start, ',');
            if (comma != NULL)
                *comma = '\0';

            if (*start != '\0' && su_account_join_group(group_path, start, name) != 0) {
                fprintf(stderr, "useradd: %s: cannot add %s to the group\n", start,
                        name);

                return SU_EXIT_FAILURE;
            }

            start += strlen(start);

            if (*start == ',')
                ++start;
        }
    }

    if (make_home) {
        if (su_account_mkdirs(home, 0755) != 0)
            return su_fail("useradd", "cannot create the home directory", errno);

        if (chown(home, uid, gid) != 0)
            return su_fail("useradd", "cannot own the home directory", errno);
    }

    printf("useradd: added %s (%u:%u)\n", name, uid, gid);

    return 0;
}
