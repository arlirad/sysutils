#include "accounts.h"

#include <grp.h>
#include <sys/stat.h>

static int usage(void) {
    fprintf(stderr,
            "usage: useradd [-u UID] [-g GROUP] [-d HOME] [-s SHELL] "
            "[-G GROUPS] [-c COMMENT] [-m] NAME\n");

    return SU_EXIT_USAGE;
}

static int make_directories(const char* path) {
    char buffer[256];

    if (snprintf(buffer, sizeof buffer, "%s", path) >= (int) sizeof buffer)
        return -1;

    for (char* cursor = buffer + 1; *cursor != '\0'; ++cursor) {
        if (*cursor != '/')
            continue;

        *cursor = '\0';

        if (mkdir(buffer, 0755) != 0 && errno != EEXIST)
            return -1;

        *cursor = '/';
    }

    return mkdir(buffer, 0755) == 0 || errno == EEXIST ? 0 : -1;
}

int main(int argc, char** argv) {
    const char* name      = NULL;
    const char* group     = NULL;
    const char* home      = NULL;
    const char* shell     = NULL;
    const char* comment   = NULL;
    const char* extra     = NULL;
    unsigned    uid       = 0;
    unsigned    gid       = 0;
    int         have_uid  = 0;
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

    if (group != NULL) {
        char* end = NULL;

        const unsigned long value = strtoul(group, &end, 10);

        if (end != group && *end == '\0') {
            gid = (unsigned) value;
        }
        else {
            const struct group* entry = getgrnam(group);

            if (entry == NULL) {
                fprintf(stderr, "useradd: %s: no such group\n", group);

                return SU_EXIT_FAILURE;
            }

            gid = (unsigned) entry->gr_gid;
        }
    }

    char group_storage[256] = {0};
    const char* groups[su_account_groups_max] = {0};
    int         group_count = 0;

    if (extra != NULL) {
        snprintf(group_storage, sizeof group_storage, "%s", extra);

        group_count = su_account_split_groups(group_storage, groups, su_account_groups_max);

        if (group_count < 0) {
            fprintf(stderr, "useradd: too many groups\n");

            return SU_EXIT_FAILURE;
        }
    }

    DBusConnection* connection = su_account_connect("useradd");
    if (connection == NULL)
        return SU_EXIT_FAILURE;

    DBusMessage* request = su_account_request("CreateUser");
    if (request == NULL)
        return SU_EXIT_FAILURE;

    DBusMessageIter iter;

    dbus_message_iter_init_append(request, &iter);
    su_account_append_string(&iter, name);
    su_account_append_uint32(&iter, have_uid ? uid : 0);
    su_account_append_uint32(&iter, gid);
    su_account_append_string(&iter, home != NULL ? home : "");
    su_account_append_string(&iter, shell != NULL ? shell : "");
    su_account_append_string(&iter, comment != NULL ? comment : "");
    su_account_append_groups(&iter, groups, (unsigned) group_count);

    DBusMessage* reply = su_account_reply("useradd", connection, request);
    if (reply == NULL)
        return SU_EXIT_FAILURE;

    dbus_uint32_t assigned_uid = 0;
    dbus_uint32_t assigned_gid = 0;

    if (!dbus_message_get_args(reply, NULL, DBUS_TYPE_UINT32, &assigned_uid,
                              DBUS_TYPE_UINT32, &assigned_gid, DBUS_TYPE_INVALID)) {
        dbus_message_unref(reply);

        return SU_EXIT_FAILURE;
    }

    dbus_message_unref(reply);

    char home_path[256];

    if (home != NULL && home[0] != '\0')
        snprintf(home_path, sizeof home_path, "%s", home);
    else
        snprintf(home_path, sizeof home_path, "/home/%s", name);

    if (make_home) {
        if (make_directories(home_path) != 0)
            return su_fail("useradd", "cannot create the home directory", errno);

        if (chown(home_path, assigned_uid, assigned_gid) != 0)
            return su_fail("useradd", "cannot own the home directory", errno);
    }

    printf("useradd: added %s (%u:%u)\n", name, assigned_uid, assigned_gid);

    return 0;
}
