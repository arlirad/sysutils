#include "common.h"
#include <sys/stat.h>
#include <sys/wait.h>

#include <dirent.h>
#include <fcntl.h>
#include <glob.h>
#include <spawn.h>

/*
 * mkinitrd - assemble an Astia initial ramdisk.
 *
 * /etc/mkinitrd.yaml names the output archive and the files that go into it.
 * Parent directories are added automatically and a directory entry is walked
 * recursively.  The archive is the newc cpio format the kernel expects, and
 * the output suffix selects the compressor (zst, gz or xz) run from the
 * system.
 */

enum {
    initrd_path_max  = 256,
    initrd_file_max  = 128,
    initrd_entry_max = 2048,
    initrd_line_max  = 511
};

struct initrd_config {
    char output[initrd_path_max];
    char files[initrd_file_max][initrd_path_max];
    int  file_count;
    int  output_set;
};

struct initrd_entry {
    char source[initrd_path_max];
    char name[initrd_path_max];
};

static struct initrd_entry entries[initrd_entry_max];
static int                 entry_count;

/* ------------------------------------------------------------------------- */
/* Minimal YAML subset, matching the daemond unit files: flat `key: value`   */
/* entries, `#` comments, quoted scalars and indented `- item` block lists.   */
/* ------------------------------------------------------------------------- */

static int is_blank(char character) {
    return character == ' ' || character == '\t';
}

static char* trim(char* text) {
    while (is_blank(*text)) {
        ++text;
    }

    char* end = text + strlen(text);

    while (end > text && is_blank(end[-1])) {
        --end;
    }

    *end = '\0';

    return text;
}

/* A '#' starts a comment at the beginning of a line or after a blank, except
 * inside a quoted scalar, where it is literal. */
static void strip_comment(char* line) {
    char quote = '\0';

    for (char* cursor = line; *cursor; ++cursor) {
        if (quote != '\0') {
            if (*cursor == quote)
                quote = '\0';

            continue;
        }

        if (*cursor == '"' || *cursor == '\'') {
            quote = *cursor;

            continue;
        }

        if (*cursor == '#' && (cursor == line || is_blank(cursor[-1]))) {
            *cursor = '\0';

            return;
        }
    }
}

/* Strips matching outer quotes in place; an unquoted or unterminated scalar
 * is returned untouched. */
static char* unquote(char* text) {
    const size_t length = strlen(text);
    if (length < 2)
        return text;

    const char quote = text[0];

    if ((quote != '"' && quote != '\'') || text[length - 1] != quote)
        return text;

    text[length - 1] = '\0';

    return text + 1;
}

static int copy_text(char* destination, size_t capacity, const char* source) {
    const size_t length = strlen(source);

    if (length + 1 > capacity)
        return -1;

    memcpy(destination, source, length + 1);

    return 0;
}

static int read_config(const char* path, struct initrd_config* config) {
    FILE* file = fopen(path, "r");
    if (file == NULL) {
        fprintf(stderr, "mkinitrd: cannot read %s: %s\n", path, strerror(errno));

        return -1;
    }

    char line[initrd_line_max + 1];
    int  line_number = 0;
    int  in_files    = 0;
    int  status      = 0;

    while (status == 0 && fgets(line, sizeof line, file) != NULL) {
        ++line_number;

        char* newline = strchr(line, '\n');
        if (newline != NULL)
            *newline = '\0';

        strip_comment(line);

        char* text = trim(line);

        if (*text == '\0')
            continue;

        if (*text == '-' && (text[1] == '\0' || is_blank(text[1]))) {
            if (!in_files) {
                fprintf(stderr, "mkinitrd: %s:%d: list item outside files\n", path,
                        line_number);

                status = -1;

                break;
            }

            char* value = unquote(trim(text + 1));

            if (*value == '\0' || config->file_count == initrd_file_max ||
                copy_text(config->files[config->file_count], initrd_path_max, value) !=
                    0) {
                fprintf(stderr, "mkinitrd: %s:%d: bad file entry\n", path, line_number);

                status = -1;

                break;
            }

            ++config->file_count;

            continue;
        }

        char* colon = strchr(text, ':');
        if (colon == NULL) {
            fprintf(stderr, "mkinitrd: %s:%d: expected key: value\n", path, line_number);

            status = -1;

            break;
        }

        *colon = '\0';

        char* key   = trim(text);
        char* value = unquote(trim(colon + 1));

        in_files = 0;

        if (strcmp(key, "output") == 0) {
            if (*value == '\0' ||
                copy_text(config->output, initrd_path_max, value) != 0) {
                fprintf(stderr, "mkinitrd: %s:%d: bad output\n", path, line_number);

                status = -1;

                break;
            }

            config->output_set = 1;
        }
        else if (strcmp(key, "files") == 0) {
            if (*value != '\0') {
                fprintf(stderr, "mkinitrd: %s:%d: files must be a block list\n", path,
                        line_number);

                status = -1;

                break;
            }

            in_files = 1;
        }
        else {
            fprintf(stderr, "mkinitrd: %s:%d: unknown key %s\n", path, line_number, key);

            status = -1;

            break;
        }
    }

    fclose(file);

    return status;
}

/* ------------------------------------------------------------------------- */
/* Entry list: archive names are the source paths without the leading slash. */
/* ------------------------------------------------------------------------- */

static int entry_find(const char* name) {
    for (int index = 0; index < entry_count; ++index) {
        if (strcmp(entries[index].name, name) == 0)
            return index;
    }

    return -1;
}

static int entry_add(const char* source, const char* name) {
    if (entry_find(name) >= 0)
        return 0;

    if (entry_count == initrd_entry_max ||
        copy_text(entries[entry_count].source, initrd_path_max, source) != 0 ||
        copy_text(entries[entry_count].name, initrd_path_max, name) != 0) {
        fprintf(stderr, "mkinitrd: too many entries or a path that is too long\n");

        return -1;
    }

    ++entry_count;

    return 0;
}

/* Archives every parent directory of `name` before the entry itself, so the
 * unpacker always finds a directory in place. */
static int entry_add_with_parents(const char* source, const char* name) {
    char parent[initrd_path_max];

    for (const char* slash = strchr(name, '/'); slash != NULL;
         slash             = strchr(slash + 1, '/')) {
        const size_t length = (size_t) (slash - name);

        if (length >= sizeof parent) {
            fprintf(stderr, "mkinitrd: path is too long: %s\n", name);

            return -1;
        }

        memcpy(parent, name, length);

        parent[length] = '\0';

        char parent_source[initrd_path_max];

        if (snprintf(parent_source, sizeof parent_source, "/%s", parent) >=
            (int) (sizeof parent_source)) {
            fprintf(stderr, "mkinitrd: path is too long: %s\n", name);

            return -1;
        }

        if (entry_add(parent_source, parent) != 0)
            return -1;
    }

    return entry_add(source, name);
}

static int add_path(const char* source);

/* A files entry may be a glob; every match is packed like a literal path. */
static int add_pattern(const char* pattern) {
    glob_t matches;

    memset(&matches, 0, sizeof matches);

    const int status = glob(pattern, 0, NULL, &matches);

    if (status != 0 || matches.gl_pathc == 0) {
        fprintf(stderr, "mkinitrd: no match for %s\n", pattern);
        globfree(&matches);

        return -1;
    }

    int result = 0;

    for (size_t index = 0; result == 0 && index < matches.gl_pathc; ++index) {
        result = add_path(matches.gl_pathv[index]);
    }

    globfree(&matches);

    return result;
}

static int add_entry_source(const char* source) {
    return strpbrk(source, "*?[") != NULL ? add_pattern(source) : add_path(source);
}

static int add_path(const char* source) {
    struct stat info;

    if (lstat(source, &info) != 0) {
        fprintf(stderr, "mkinitrd: cannot stat %s: %s\n", source, strerror(errno));

        return -1;
    }

    const char* name = source;

    while (*name == '/') {
        ++name;
    }

    if (*name == '\0') {
        fprintf(stderr, "mkinitrd: refusing to pack the root directory\n");

        return -1;
    }

    if (entry_add_with_parents(source, name) != 0)
        return -1;

    if (!S_ISDIR(info.st_mode))
        return 0;

    DIR* directory = opendir(source);
    if (directory == NULL) {
        fprintf(stderr, "mkinitrd: cannot read %s: %s\n", source, strerror(errno));

        return -1;
    }

    int            status = 0;

    struct dirent* entry  = NULL;

    while (status == 0 && (entry = readdir(directory)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;

        char child[initrd_path_max];

        if (snprintf(child, sizeof child, "%s/%s", source, entry->d_name) >=
            (int) (sizeof child)) {
            fprintf(stderr, "mkinitrd: path is too long under %s\n", source);

            status = -1;

            break;
        }

        status = add_path(child);
    }

    closedir(directory);

    return status;
}

/* ------------------------------------------------------------------------- */
/* newc cpio writer.                                                         */
/* ------------------------------------------------------------------------- */

static int write_padding(FILE* file, unsigned length) {
    static const char zeros[4] = {0, 0, 0, 0};
    const unsigned    padding  = (4u - (length % 4u)) % 4u;

    return fwrite(zeros, 1, padding, file) == padding ? 0 : -1;
}

static unsigned major_of(unsigned long device) {
    return (unsigned) ((device >> 8) & 0xfffu);
}

static unsigned minor_of(unsigned long device) {
    return (unsigned) ((device & 0xffu) | ((device >> 12) & ~0xffu));
}

static int write_header(FILE* file, const char* name, const struct stat* info,
                        unsigned size) {
    const unsigned name_size = (unsigned) (strlen(name)) + 1u;

    if (fprintf(file, "070701%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x",
                (unsigned) (info->st_ino), (unsigned) (info->st_mode),
                (unsigned) (info->st_uid), (unsigned) (info->st_gid),
                (unsigned) (info->st_nlink), (unsigned) (info->st_mtime), size, 0u, 0u,
                major_of(info->st_rdev), minor_of(info->st_rdev), name_size, 0u) < 0)
        return -1;

    if (fwrite(name, 1, name_size, file) != name_size)
        return -1;

    return write_padding(file, 110u + name_size);
}

static int write_file_data(FILE* file, const char* source, unsigned size) {
    FILE* input = fopen(source, "rb");
    if (input == NULL) {
        fprintf(stderr, "mkinitrd: cannot read %s: %s\n", source, strerror(errno));

        return -1;
    }

    char     buffer[4096];
    unsigned copied = 0;
    int      status = 0;

    while (copied < size) {
        unsigned wanted = size - copied;

        if (wanted > sizeof buffer)
            wanted = (unsigned) (sizeof buffer);

        const size_t got = fread(buffer, 1, wanted, input);

        if (got == 0 || fwrite(buffer, 1, got, file) != got) {
            status = -1;

            break;
        }

        copied += (unsigned) got;
    }

    fclose(input);

    return status;
}

static int write_entry(FILE* file, const struct initrd_entry* entry) {
    struct stat info;

    if (lstat(entry->source, &info) != 0) {
        fprintf(stderr, "mkinitrd: cannot stat %s: %s\n", entry->source, strerror(errno));

        return -1;
    }

    char     link[initrd_path_max];
    unsigned size = 0;

    if (S_ISREG(info.st_mode)) {
        size = (unsigned) (info.st_size);
    }
    else if (S_ISLNK(info.st_mode)) {
        const ssize_t length = readlink(entry->source, link, sizeof link);
        if (length < 0) {
            fprintf(stderr, "mkinitrd: cannot read link %s: %s\n", entry->source,
                    strerror(errno));

            return -1;
        }

        size = (unsigned) (length);
    }

    if (write_header(file, entry->name, &info, size) != 0)
        return -1;

    if (S_ISREG(info.st_mode)) {
        if (write_file_data(file, entry->source, size) != 0)
            return -1;
    }
    else if (S_ISLNK(info.st_mode)) {
        if (fwrite(link, 1, size, file) != size)
            return -1;
    }

    return write_padding(file, size);
}

/* cpio archives are written in 512-byte blocks; the kernel stops at the
 * trailer, but padding keeps the archive readable by standard tools. */
static int write_block_padding(FILE* file, unsigned length) {
    static const char zeros[512] = {0};
    const unsigned    padding    = (512u - (length % 512u)) % 512u;

    return fwrite(zeros, 1, padding, file) == padding ? 0 : -1;
}

static int write_trailer(FILE* file) {
    static const char name[]    = "TRAILER!!!";
    const unsigned    name_size = (unsigned) (sizeof name);

    if (fprintf(file, "070701%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x", 0u,
                0u, 0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, name_size, 0u) < 0)
        return -1;

    if (fwrite(name, 1, name_size, file) != name_size)
        return -1;

    return write_padding(file, 110u + name_size);
}

/* ------------------------------------------------------------------------- */
/* Output: the suffix picks the compressor, run from the system.             */
/* ------------------------------------------------------------------------- */

static int has_suffix(const char* text, const char* suffix) {
    const size_t text_length   = strlen(text);
    const size_t suffix_length = strlen(suffix);

    return text_length >= suffix_length &&
           strcmp(text + text_length - suffix_length, suffix) == 0;
}

static int copy_output(const char* source, const char* destination) {
    FILE* input = fopen(source, "rb");
    if (input == NULL)
        return -1;

    FILE* output = fopen(destination, "wb");
    if (output == NULL) {
        fclose(input);

        return -1;
    }

    char   buffer[4096];
    size_t got    = 0;
    int    status = 0;

    while ((got = fread(buffer, 1, sizeof buffer, input)) != 0) {
        if (fwrite(buffer, 1, got, output) != got) {
            status = -1;

            break;
        }
    }

    if (fclose(output) != 0)
        status = -1;

    fclose(input);

    return status;
}

static int run_compressor(char* const arguments[], const char* output) {
    posix_spawn_file_actions_t actions;

    if (posix_spawn_file_actions_init(&actions) != 0)
        return -1;

    int status = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, output,
                                                  O_WRONLY | O_CREAT | O_TRUNC, 0644);

    pid_t child = 0;

    if (status == 0 && (status = posix_spawnp(&child, arguments[0], &actions, NULL,
                                              arguments, environ)) == 0) {
        int child_status = 0;

        if (waitpid(child, &child_status, 0) != child || child_status != 0)
            status = -1;
    }
    else {
        status = -1;
    }

    posix_spawn_file_actions_destroy(&actions);

    if (status != 0)
        fprintf(stderr, "mkinitrd: compressor %s failed\n", arguments[0]);

    return status;
}

static int publish(const char* temporary, const char* output) {
    if (has_suffix(output, ".zst")) {
        char* arguments[] = {(char*) "zstd", (char*) "-q",      (char*) "-19",
                             (char*) "-c",   (char*) temporary, NULL};

        return run_compressor(arguments, output);
    }

    if (has_suffix(output, ".gz")) {
        char* arguments[] = {(char*) "gzip", (char*) "-9", (char*) "-c",
                             (char*) temporary, NULL};

        return run_compressor(arguments, output);
    }

    if (has_suffix(output, ".xz")) {
        char* arguments[] = {(char*) "xz", (char*) "-9", (char*) "-c", (char*) temporary,
                             NULL};

        return run_compressor(arguments, output);
    }

    return copy_output(temporary, output);
}

int main(int argc, char** argv) {
    const char* config_path = "/etc/mkinitrd.yaml";
    const char* output_path = NULL;

    for (int index = 1; index < argc; ++index) {
        if (!strcmp(argv[index], "--help"))
            return cu_help(
                "mkinitrd", "[-c CONFIG] [-o OUTPUT]",
                "Assemble an Astia initial ramdisk from the files named in\n"
                "CONFIG (default /etc/mkinitrd.yaml) and write it to OUTPUT.\n\n"
                "The config names the output archive and the files to pack; a\n"
                "directory is walked recursively and parent directories are\n"
                "added automatically. The output suffix picks the compressor:\n"
                ".zst, .gz or .xz; anything else is written as plain cpio.");

        if (!strcmp(argv[index], "--version"))
            return cu_version("mkinitrd", "Astia sysutils", "0.1");

        if (!strcmp(argv[index], "-c") || !strcmp(argv[index], "--config")) {
            if (++index == argc)
                return cu_usage("mkinitrd", "[-c CONFIG] [-o OUTPUT]");

            config_path = argv[index];

            continue;
        }

        if (!strcmp(argv[index], "-o") || !strcmp(argv[index], "--output")) {
            if (++index == argc)
                return cu_usage("mkinitrd", "[-c CONFIG] [-o OUTPUT]");

            output_path = argv[index];

            continue;
        }

        return cu_usage("mkinitrd", "[-c CONFIG] [-o OUTPUT]");
    }

    struct initrd_config config;

    memset(&config, 0, sizeof config);

    if (read_config(config_path, &config) != 0)
        return SU_EXIT_FAILURE;

    if (!config.output_set && output_path == NULL) {
        fprintf(stderr, "mkinitrd: no output in %s\n", config_path);

        return SU_EXIT_FAILURE;
    }

    if (config.file_count == 0) {
        fprintf(stderr, "mkinitrd: no files in %s\n", config_path);

        return SU_EXIT_FAILURE;
    }

    const char* output = output_path != NULL ? output_path : config.output;

    for (int index = 0; index < config.file_count; ++index) {
        if (add_entry_source(config.files[index]) != 0)
            return SU_EXIT_FAILURE;
    }

    char temporary[initrd_path_max + 32];

    if (snprintf(temporary, sizeof temporary, "%s.tmp.%d", output, (int) getpid()) >=
        (int) (sizeof temporary)) {
        fprintf(stderr, "mkinitrd: output path is too long: %s\n", output);

        return SU_EXIT_FAILURE;
    }

    FILE* archive = fopen(temporary, "wb");
    if (archive == NULL) {
        fprintf(stderr, "mkinitrd: cannot write %s: %s\n", temporary, strerror(errno));

        return SU_EXIT_FAILURE;
    }

    int status = 0;

    for (int index = 0; status == 0 && index < entry_count; ++index) {
        status = write_entry(archive, &entries[index]);
    }

    if (status == 0)
        status = write_trailer(archive);

    if (status == 0) {
        const long position = ftell(archive);

        if (position < 0 || write_block_padding(archive, (unsigned) position) != 0)
            status = -1;
    }

    if (fclose(archive) != 0) {
        fprintf(stderr, "mkinitrd: cannot write %s: %s\n", temporary, strerror(errno));

        status = -1;
    }

    if (status == 0)
        status = publish(temporary, output);

    remove(temporary);

    if (status != 0)
        return SU_EXIT_FAILURE;

    printf("mkinitrd: %d entr%s -> %s\n", entry_count, entry_count == 1 ? "y" : "ies",
           output);

    return 0;
}
