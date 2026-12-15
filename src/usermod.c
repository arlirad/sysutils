#include "accounts.h"

#include <grp.h>

static int usage(void) {
    fprintf(stderr,
            "usage: usermod [-u UID] [-g GROUP] [-d HOME] [-s SHELL] "
            "[-G GROUPS] [-c COMMENT] [-l NEWNAME] NAME\n");

    return SU_EXIT_USAGE;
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
    unsigned    gid      = 0;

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
                uid = (unsigned) strtoul(value, NULL, 10);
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

    if (group != NULL) {
        char* end = NULL;

        const unsigned long value = strtoul(group, &end, 10);

        if (end != group && *end == '\0') {
            gid = (unsigned) value;
        }
        else {
            const struct group* entry = getgrnam(group);

            if (entry == NULL) {
                fprintf(stderr, "usermod: %s: no such group\n", group);

                return SU_EXIT_FAILURE;
            }

            gid = (unsigned) entry->gr_gid;
        }
    }

    char        group_storage[256] = {0};
    const char* groups[su_account_groups_max] = {0};
    int         group_count = 0;

    if (extra != NULL) {
        snprintf(group_storage, sizeof group_storage, "%s", extra);

        group_count = su_account_split_groups(group_storage, groups, su_account_groups_max);

        if (group_count < 0) {
            fprintf(stderr, "usermod: too many groups\n");

            return SU_EXIT_FAILURE;
        }
    }

    DBusConnection* connection = su_account_connect("usermod");
    if (connection == NULL)
        return SU_EXIT_FAILURE;

    DBusMessage* request = su_account_request("ModifyUser");
    if (request == NULL)
        return SU_EXIT_FAILURE;

    DBusMessageIter iter;

    dbus_message_iter_init_append(request, &iter);
    su_account_append_string(&iter, name);
    su_account_append_uint32(&iter, uid);
    su_account_append_uint32(&iter, gid);
    su_account_append_string(&iter, home != NULL ? home : "");
    su_account_append_string(&iter, shell != NULL ? shell : "");
    su_account_append_string(&iter, comment != NULL ? comment : "");
    su_account_append_string(&iter, new_name != NULL ? new_name : "");
    su_account_append_groups(&iter, groups, (unsigned) group_count);
    su_account_append_boolean(&iter, extra != NULL);

    DBusMessage* reply = su_account_reply("usermod", connection, request);
    if (reply == NULL)
        return SU_EXIT_FAILURE;

    dbus_message_unref(reply);

    printf("usermod: updated %s\n", name);

    return 0;
}
