#include "accounts.h"

#include <grp.h>
#include <pwd.h>

static const char passwd_path[] = "/etc/passwd";
static const char group_path[]  = "/etc/group";

static int usage(void) {
    fprintf(stderr,
            "usage: usermod [-u UID] [-g GROUP] [-d HOME] [-s SHELL] "
            "[-G GROUPS] [-c COMMENT] [-l NEWNAME] NAME\n");

    return SU_EXIT_USAGE;
}

static int resolve_group(const char* group, unsigned* gid) {
    char* text = NULL;

    if (su_account_read(group_path, &text) != 0)
        return -1;

    char* line = su_account_find(text, group);

    int   found = 0;

    if (line != NULL) {
        *gid  = su_account_number(line, 2);
        found = 1;
    }

    free(text);

    return found ? 0 : -1;
}

static int replace_members(const char* name, const char* groups) {
    if (groups == NULL)
        return 0;

    if (su_account_leave_groups(group_path, name) != 0)
        return -1;

    char list[256];

    if (snprintf(list, sizeof list, "%s", groups) >= (int) sizeof list)
        return -1;

    char* start = list;

    while (*start != '\0') {
        char* comma = strchr(start, ',');
        if (comma != NULL)
            *comma = '\0';

        if (*start != '\0' && su_account_join_group(group_path, start, name) != 0) {
            fprintf(stderr, "usermod: %s: no such group\n", start);

            return -1;
        }

        start += strlen(start);

        if (*start == ',')
            ++start;
    }

    return 0;
}

int main(int argc, char** argv) {
    const char* name     = NULL;
    const char* new_name = NULL;
    const char* group    = NULL;
    const char* home     = NULL;
    const char* shell    = NULL;
    const char* extra    = NULL;
    const char* comment  = NULL;

    unsigned    uid      = 0;
    int         have_uid = 0;

    for (int index = 1; index < argc; ++index) {
        const char* argument = argv[index];

        if ((strcmp(argument, "-u") == 0 || strcmp(argument, "-g") == 0 ||
             strcmp(argument, "-d") == 0 || strcmp(argument, "-s") == 0 ||
             strcmp(argument, "-G") == 0 || strcmp(argument, "-c") == 0 ||
             strcmp(argument, "-l") == 0) &&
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
            case 'l':
                new_name = value;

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

    if (!su_account_name_ok(name) || (new_name != NULL && !su_account_name_ok(new_name)))
        return usage();

    char* passwd = NULL;

    if (su_account_read(passwd_path, &passwd) != 0)
        return su_fail("usermod", "cannot read the account file", errno);

    char* line = su_account_find(passwd, name);
    if (line == NULL) {
        free(passwd);

        fprintf(stderr, "usermod: %s: no such account\n", name);

        return SU_EXIT_FAILURE;
    }

    char fields[7][su_account_line_max];

    for (int field = 0; field < 7; ++field) {
        if (su_account_field(line, field, fields[field], sizeof fields[field]) != 0) {
            free(passwd);

            return su_fail("usermod", "malformed account entry", EINVAL);
        }
    }

    unsigned gid = (unsigned) strtoul(fields[3], NULL, 10);

    if (have_uid)
        snprintf(fields[2], sizeof fields[2], "%u", uid);

    if (group != NULL) {
        if (resolve_group(group, &gid) != 0) {
            free(passwd);

            fprintf(stderr, "usermod: %s: no such group\n", group);

            return SU_EXIT_FAILURE;
        }

        snprintf(fields[3], sizeof fields[3], "%u", gid);
    }

    if (home != NULL)
        snprintf(fields[5], sizeof fields[5], "%s", home);

    if (shell != NULL)
        snprintf(fields[6], sizeof fields[6], "%s", shell);

    if (comment != NULL)
        snprintf(fields[4], sizeof fields[4], "%s", comment);

    char entry[su_account_line_max];

    snprintf(entry, sizeof entry, "%s:%s:%s:%s:%s:%s:%s",
             new_name != NULL ? new_name : fields[0], fields[1], fields[2], fields[3],
             fields[4], fields[5], fields[6]);

    const int status =
        su_account_put(passwd_path, new_name != NULL ? new_name : fields[0], entry);

    free(passwd);

    if (status != 0)
        return su_fail("usermod", "cannot write the account file", EIO);

    if (new_name != NULL && su_account_remove(passwd_path, name) != 0)
        return su_fail("usermod", "cannot drop the old name", EIO);

    if (replace_members(name, extra) != 0)
        return SU_EXIT_FAILURE;

    printf("usermod: updated %s\n", name);

    return 0;
}
