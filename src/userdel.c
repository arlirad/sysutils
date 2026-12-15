#include "accounts.h"

#include <dirent.h>
#include <sys/stat.h>

static const char passwd_path[] = "/etc/passwd";
static const char group_path[]  = "/etc/group";

static int usage(void) {
    fprintf(stderr, "usage: userdel [-r] NAME\n");

    return SU_EXIT_USAGE;
}

static int remove_tree(const char* path) {
    struct stat info;

    if (lstat(path, &info) != 0)
        return errno == ENOENT ? 0 : -1;

    if (!S_ISDIR(info.st_mode))
        return remove(path);

    DIR* directory = opendir(path);
    if (directory == NULL)
        return -1;

    int            status = 0;

    struct dirent* entry  = NULL;

    while (status == 0 && (entry = readdir(directory)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;

        char child[su_account_path_max];

        if (snprintf(child, sizeof child, "%s/%s", path, entry->d_name) >=
            (int) sizeof child) {
            status = -1;

            break;
        }

        status = remove_tree(child);
    }

    closedir(directory);

    return status == 0 ? rmdir(path) : status;
}

int main(int argc, char** argv) {
    const char* name = NULL;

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

    char* passwd = NULL;

    if (su_account_read(passwd_path, &passwd) != 0)
        return su_fail("userdel", "cannot read the account file", errno);

    char* line = su_account_find(passwd, name);
    if (line == NULL) {
        free(passwd);

        fprintf(stderr, "userdel: %s: no such account\n", name);

        return SU_EXIT_FAILURE;
    }

    char home[su_account_path_max] = {0};

    (void) su_account_field(line, 5, home, sizeof home);

    free(passwd);

    if (su_account_remove(passwd_path, name) != 0)
        return su_fail("userdel", "cannot write the account file", EIO);

    if (su_account_leave_groups(group_path, name) != 0)
        return su_fail("userdel", "cannot update the group file", EIO);

    if (drop_home && home[0] != '\0' && remove_tree(home) != 0)
        return su_fail("userdel", "cannot remove the home directory", errno);

    printf("userdel: removed %s\n", name);

    return 0;
}
