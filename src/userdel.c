#include "accounts.h"

static int usage(void) {
    fprintf(stderr, "usage: userdel [-r] NAME\n");

    return SU_EXIT_USAGE;
}

int main(int argc, char** argv) {
    const char* name      = NULL;
    int         drop_home = 0;

    for (int index = 1; index < argc; ++index) {
        if (strcmp(argv[index], "-r") == 0)
            drop_home = 1;
        else if (argv[index][0] == '-')
            return usage();
        else if (name == NULL)
            name = argv[index];
        else
            return usage();
    }

    if (!su_account_name_ok(name))
        return usage();

    DBusConnection* connection = su_account_connect("userdel");
    if (connection == NULL)
        return SU_EXIT_FAILURE;

    DBusMessage* request = su_account_request("DeleteUser");
    if (request == NULL)
        return SU_EXIT_FAILURE;

    DBusMessageIter iter;

    dbus_message_iter_init_append(request, &iter);
    su_account_append_string(&iter, name);
    su_account_append_boolean(&iter, drop_home);

    DBusMessage* reply = su_account_reply("userdel", connection, request);
    if (reply == NULL)
        return SU_EXIT_FAILURE;

    dbus_message_unref(reply);

    printf("userdel: removed %s\n", name);

    return 0;
}
