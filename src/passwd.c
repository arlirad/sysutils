#include "accounts.h"

#include <pwd.h>
#include <termios.h>

static int usage(void) {
    fprintf(stderr, "usage: passwd [USER]\n");

    return SU_EXIT_USAGE;
}

/// Prompt for one line without echoing it to the terminal.
static int read_password(const char* prompt, char* out, size_t capacity) {
    fprintf(stderr, "%s", prompt);

    struct termios original;
    struct termios hidden;

    const int changed = tcgetattr(0, &original) == 0;

    if (changed) {
        hidden = original;
        hidden.c_lflag &= ~((tcflag_t) ECHO);

        (void) tcsetattr(0, TCSANOW, &hidden);
    }

    char* got = fgets(out, (int) capacity, stdin);

    if (changed) {
        (void) tcsetattr(0, TCSANOW, &original);

        fprintf(stderr, "\n");
    }

    if (got == NULL)
        return -1;

    const size_t length = strlen(out);

    if (length != 0 && out[length - 1] == '\n')
        out[length - 1] = '\0';

    return 0;
}

int main(int argc, char** argv) {
    const char* target = NULL;

    for (int index = 1; index < argc; ++index) {
        if (argv[index][0] == '-')
            return usage();

        if (target != NULL)
            return usage();

        target = argv[index];
    }

    const uid_t uid = getuid();

    if (target == NULL) {
        const struct passwd* self = getpwuid(uid);
        if (self == NULL)
            return su_fail("passwd", "cannot resolve the current account", ENOENT);

        target = self->pw_name;
    }
    else if (uid != 0) {
        fprintf(stderr, "passwd: only root may change another account\n");

        return SU_EXIT_FAILURE;
    }

    char old_password[128] = {0};
    char first[128]        = {0};
    char second[128]       = {0};

    if (uid != 0 &&
        read_password("Current password: ", old_password, sizeof old_password) != 0)
        return su_fail("passwd", "cannot read the current password", EIO);

    if (read_password("New password: ", first, sizeof first) != 0 ||
        read_password("Repeat password: ", second, sizeof second) != 0)
        return su_fail("passwd", "cannot read the new password", EIO);

    if (first[0] == '\0') {
        fprintf(stderr, "passwd: the new password is empty\n");

        return SU_EXIT_FAILURE;
    }

    if (strcmp(first, second) != 0) {
        fprintf(stderr, "passwd: the passwords do not match\n");

        return SU_EXIT_FAILURE;
    }

    DBusConnection* connection = su_account_connect("passwd");
    if (connection == NULL)
        return SU_EXIT_FAILURE;

    DBusMessage* request = su_account_request("SetPassword");
    if (request == NULL)
        return SU_EXIT_FAILURE;

    DBusMessageIter iter;

    dbus_message_iter_init_append(request, &iter);
    su_account_append_string(&iter, target);
    su_account_append_bytes(&iter, old_password);
    su_account_append_bytes(&iter, first);

    DBusMessage* reply = su_account_reply("passwd", connection, request);

    memset(old_password, 0, sizeof old_password);
    memset(first, 0, sizeof first);
    memset(second, 0, sizeof second);

    if (reply == NULL)
        return SU_EXIT_FAILURE;

    dbus_message_unref(reply);

    printf("passwd: updated %s\n", target);

    return 0;
}
