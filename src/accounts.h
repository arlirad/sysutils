#pragma once

#include "common.h"

#include <sys/stat.h>

/*
 * Account-file helpers shared by the user and group tools.  The files are
 * small, so each operation reads the whole file, edits the text and writes it
 * back atomically.  Every entry is a colon-separated line; the first field is
 * the name and numeric ids live in fields picked by the caller.
 */

enum {
    su_account_text_max = 64 * 1024,
    su_account_line_max = 512,
    su_account_name_max = 64,
    su_account_path_max = 256,
};

/// Creates every missing component of `path`.
static inline int su_account_mkdirs(const char* path, mode_t mode) {
    char buffer[su_account_path_max];

    if (snprintf(buffer, sizeof buffer, "%s", path) >= (int) sizeof buffer)
        return -1;

    for (char* cursor = buffer + 1; *cursor != '\0'; ++cursor) {
        if (*cursor != '/')
            continue;

        *cursor = '\0';

        if (mkdir(buffer, mode) != 0 && errno != EEXIST)
            return -1;

        *cursor = '/';
    }

    return mkdir(buffer, mode) == 0 || errno == EEXIST ? 0 : -1;
}

/// Reads the whole file into `text` (malloc'd, NUL terminated).  Returns 0 on
/// success, -1 when the file cannot be read or is too large.
static inline int su_account_read(const char* path, char** text) {
    *text = NULL;

    FILE* file = fopen(path, "rb");
    if (file == NULL)
        return -1;

    char*  buffer = (char*) malloc(su_account_text_max + 1);
    if (buffer == NULL) {
        fclose(file);

        return -1;
    }

    const size_t got = fread(buffer, 1, su_account_text_max, file);
    const int    extra = fgetc(file) != EOF;

    fclose(file);

    if (extra) {
        free(buffer);

        return -1;
    }

    buffer[got] = '\0';
    *text       = buffer;

    return 0;
}

/// Writes `text` through a temporary file and renames it over the original.
static inline int su_account_write(const char* path, const char* text) {
    char temporary[su_account_path_max + 16];

    if (snprintf(temporary, sizeof temporary, "%s.tmp.%d", path, (int) getpid()) >=
        (int) sizeof temporary)
        return -1;

    FILE* file = fopen(temporary, "w");
    if (file == NULL)
        return -1;

    const size_t length = strlen(text);
    int          status = fwrite(text, 1, length, file) == length ? 0 : -1;

    if (fclose(file) != 0)
        status = -1;

    if (status == 0 && rename(temporary, path) != 0)
        status = -1;

    if (status != 0)
        remove(temporary);

    return status;
}

/// The line whose first field is `name`, or NULL.
static inline char* su_account_find(char* text, const char* name) {
    const size_t length = strlen(name);

    for (char* line = text; line != NULL && *line != '\0';) {
        if (strncmp(line, name, length) == 0 && line[length] == ':')
            return line;

        char* newline = strchr(line, '\n');

        line = newline != NULL ? newline + 1 : NULL;
    }

    return NULL;
}

/// One past the last byte of the line (the newline or the terminator).
static inline char* su_account_line_end(char* line) {
    char* newline = strchr(line, '\n');

    return newline != NULL ? newline : line + strlen(line);
}

static inline size_t su_account_line_length(char* line) {
    return (size_t) (su_account_line_end(line) - line);
}

/// Copies field `index` of the line into `out`.  Returns 0, or -1 when the
/// field is absent or too long.
static inline int su_account_field(const char* line, int index, char* out,
                                   size_t capacity) {
    const char* cursor = line;

    for (int field = 0; field < index; ++field) {
        cursor = strchr(cursor, ':');
        if (cursor == NULL)
            return -1;

        ++cursor;
    }

    const char* end = strchr(cursor, ':');
    if (end == NULL)
        end = cursor + strlen(cursor);

    const size_t length = (size_t) (end - cursor);

    if (length + 1 > capacity)
        return -1;

    memcpy(out, cursor, length);

    out[length] = '\0';

    return 0;
}

/// Numeric value of field `index` on the line, or 0 when it is absent.
static inline unsigned su_account_number(const char* line, int index) {
    char text[32];

    if (su_account_field(line, index, text, sizeof text) != 0)
        return 0;

    return (unsigned) strtoul(text, NULL, 10);
}

/// One past the highest numeric value of `field` over every line, or
/// `minimum` when the file is empty or has none.
static inline unsigned su_account_next_id(const char* text, int field,
                                          unsigned minimum) {
    unsigned highest = 0;

    for (const char* line = text; line != NULL && *line != '\0';) {
        const unsigned value = su_account_number(line, field);
        if (value > highest)
            highest = value;

        const char* newline = strchr(line, '\n');

        line = newline != NULL ? newline + 1 : NULL;
    }

    return highest + 1 > minimum ? highest + 1 : minimum;
}

static inline int su_account_name_ok(const char* name) {
    if (name == NULL || name[0] == '\0')
        return 0;

    for (const char* cursor = name; *cursor != '\0'; ++cursor) {
        const char character = *cursor;

        if (!((character >= 'a' && character <= 'z') ||
              (character >= 'A' && character <= 'Z') ||
              (character >= '0' && character <= '9') || character == '_' ||
              character == '-' || character == '.'))
            return 0;
    }

    return 1;
}

/// Replaces the entry named `name` with `line` (no newline), or appends it.
static inline int su_account_put(const char* path, const char* name,
                                 const char* line) {
    char* text = NULL;

    if (su_account_read(path, &text) != 0) {
        if (errno != ENOENT)
            return -1;

        text = (char*) malloc(1);
        if (text == NULL)
            return -1;

        text[0] = '\0';
    }

    char*  output = (char*) malloc(su_account_text_max + su_account_line_max);

    size_t used   = 0;
    int    done   = 0;

    if (output == NULL) {
        free(text);

        return -1;
    }

    for (char* cursor = text; *cursor != '\0';) {
        char*        newline = strchr(cursor, '\n');

        const size_t length  = newline != NULL ? (size_t) (newline - cursor)
                                               : strlen(cursor);

        const size_t name_length = strlen(name);

        if (strncmp(cursor, name, name_length) == 0 && cursor[name_length] == ':') {
            const size_t replacement = strlen(line);

            memcpy(output + used, line, replacement);

            used += replacement;
            output[used++] = '\n';
            done           = 1;
        }
        else {
            memcpy(output + used, cursor, length);

            used += length;
            output[used++] = '\n';
        }

        cursor += length;

        if (*cursor == '\n')
            ++cursor;
    }

    if (!done) {
        const size_t length = strlen(line);

        memcpy(output + used, line, length);

        used += length;
        output[used++] = '\n';
    }

    output[used] = '\0';

    const int status = su_account_write(path, output);

    free(output);
    free(text);

    return status;
}

/// Drops the entry named `name`.  Returns 0 when the file is written, 1 when
/// there was nothing to remove and -1 on an error.
static inline int su_account_remove(const char* path, const char* name) {
    char* text = NULL;

    if (su_account_read(path, &text) != 0)
        return -1;

    char*  output = (char*) malloc(strlen(text) + 1);

    size_t used   = 0;
    int    removed = 0;

    if (output == NULL) {
        free(text);

        return -1;
    }

    const size_t name_length = strlen(name);

    for (char* cursor = text; *cursor != '\0';) {
        char*        newline = strchr(cursor, '\n');

        const size_t length  = newline != NULL ? (size_t) (newline - cursor)
                                               : strlen(cursor);

        if (strncmp(cursor, name, name_length) == 0 && cursor[name_length] == ':') {
            removed = 1;
        }
        else {
            memcpy(output + used, cursor, length);

            used += length;
            output[used++] = '\n';
        }

        cursor += length;

        if (*cursor == '\n')
            ++cursor;
    }

    output[used] = '\0';

    const int status = removed ? su_account_write(path, output) : 1;

    free(output);
    free(text);

    return status;
}

/// Removes `member` from every group's member list (the last field), keeping
/// the group itself.
static inline int su_account_leave_groups(const char* path, const char* member) {
    char* text = NULL;

    if (su_account_read(path, &text) != 0)
        return -1;

    char*  output = (char*) malloc(strlen(text) + 1);

    size_t used   = 0;

    if (output == NULL) {
        free(text);

        return -1;
    }

    for (char* cursor = text; *cursor != '\0';) {
        char*        newline = strchr(cursor, '\n');

        const size_t length  = newline != NULL ? (size_t) (newline - cursor)
                                               : strlen(cursor);

        char line[su_account_line_max];

        if (length >= sizeof line) {
            free(output);
            free(text);

            return -1;
        }

        memcpy(line, cursor, length);

        line[length] = '\0';

        char members[su_account_line_max];

        if (su_account_field(line, 3, members, sizeof members) != 0 || members[0] == '\0') {
            memcpy(output + used, line, length);

            used += length;
            output[used++] = '\n';
        }
        else {
            char rebuilt[su_account_line_max];
            size_t rebuilt_used = 0;
            int    kept         = 0;

            rebuilt_used += (size_t) snprintf(rebuilt, sizeof rebuilt, "");

            for (int field = 0; field < 3; ++field) {
                char value[su_account_line_max];

                if (su_account_field(line, field, value, sizeof value) != 0) {
                    free(output);
                    free(text);

                    return -1;
                }

                rebuilt_used += (size_t) snprintf(rebuilt + rebuilt_used,
                                                  sizeof rebuilt - rebuilt_used,
                                                  "%s:", value);
            }

            char* start = members;

            while (*start != '\0') {
                char* comma = strchr(start, ',');

                size_t part = comma != NULL ? (size_t) (comma - start) : strlen(start);

                if (part != strlen(member) || strncmp(start, member, part) != 0) {
                    rebuilt_used +=
                        (size_t) snprintf(rebuilt + rebuilt_used,
                                          sizeof rebuilt - rebuilt_used, kept ? ",%.*s" : "%.*s",
                                          (int) part, start);
                    kept = 1;
                }

                start += part;

                if (*start == ',')
                    ++start;
            }

            memcpy(output + used, rebuilt, rebuilt_used);

            used += rebuilt_used;
            output[used++] = '\n';
        }

        cursor += length;

        if (*cursor == '\n')
            ++cursor;
    }

    output[used] = '\0';

    const int status = su_account_write(path, output);

    free(output);
    free(text);

    return status;
}

/// Adds `member` to the member list of `group` when it is not there yet.
static inline int su_account_join_group(const char* path, const char* group,
                                        const char* member) {
    char* text = NULL;

    if (su_account_read(path, &text) != 0)
        return -1;

    char* line = su_account_find(text, group);
    if (line == NULL) {
        free(text);

        return -1;
    }

    const size_t length = su_account_line_length(line);
    char         entry[su_account_line_max];

    if (length >= sizeof entry) {
        free(text);

        return -1;
    }

    memcpy(entry, line, length);

    entry[length] = '\0';

    char members[su_account_line_max];

    if (su_account_field(entry, 3, members, sizeof members) != 0) {
        free(text);

        return -1;
    }

    const size_t member_length = strlen(member);

    for (char* cursor = members; *cursor != '\0';) {
        char*        comma = strchr(cursor, ',');

        const size_t part  = comma != NULL ? (size_t) (comma - cursor) : strlen(cursor);

        if (part == member_length && strncmp(cursor, member, part) == 0) {
            free(text);

            return 0;
        }

        cursor += part;

        if (*cursor == ',')
            ++cursor;
    }

    char rebuilt[su_account_line_max];
    size_t used = 0;

    for (int field = 0; field < 3; ++field) {
        char value[su_account_line_max];

        if (su_account_field(entry, field, value, sizeof value) != 0) {
            free(text);

            return -1;
        }

        used += (size_t) snprintf(rebuilt + used, sizeof rebuilt - used, "%s:", value);
    }

    used += (size_t) snprintf(rebuilt + used, sizeof rebuilt - used, "%s%s%s",
                              members, members[0] != '\0' ? "," : "", member);

    free(text);

    return su_account_put(path, group, rebuilt);
}
