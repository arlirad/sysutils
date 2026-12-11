#include "common.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * ukify - assemble a UEFI Unified Kernel Image for Astia.
 *
 * The image is the Astia EFI stub with payload sections appended:
 * .astia (the kernel ELF), .initrd and .cmdline.  /etc/uki.yaml names the
 * inputs and the kernel arguments; the stub is shipped by this package at
 * ukify_stub_path.
 *
 * The PE container is edited in place rather than through objcopy so the tool
 * works on an installed system.  Sections other than the payload ones keep
 * their virtual addresses and bytes: the stub's code is linked at a fixed
 * image base and must not move.  Payload sections from an earlier image are
 * dropped and written again after every other section.
 */

enum {
    uki_path_max      = 256,
    uki_arg_max       = 64,
    uki_arg_value_max = 128,
    uki_line_max      = 511,
    /* The kernel copies at most 256 bytes of command line, NUL included. */
    uki_cmdline_max = 255,
    uki_section_max = 96
};

static const char ukify_stub_path[]   = "/usr/lib/astia/uki-stub.efi";
static const char ukify_config_path[] = "/etc/uki.yaml";
static const char ukify_output_path[] = "/boot/efi/EFI/astia/astia.efi";

/* ------------------------------------------------------------------------- */
/* Minimal YAML subset, matching the daemond unit files: flat `key: value`    */
/* entries, `#` comments, quoted scalars and indented `- item` block lists.   */
/* ------------------------------------------------------------------------- */

struct uki_config {
    char kernel[uki_path_max];
    char initrd[uki_path_max];
    char output[uki_path_max];
    char args[uki_arg_max][uki_arg_value_max];
    int  arg_count;
    int  kernel_set;
    int  initrd_set;
    int  output_set;
};

enum yaml_mode { YAML_MODE_PROSE, YAML_MODE_ARGS };

enum yaml_line_status {
    YAML_LINE_OK,
    YAML_LINE_EOF,
    YAML_LINE_ERROR,
    YAML_LINE_TOO_LONG,
    YAML_LINE_NUL
};

struct yaml_parser {
    struct uki_config* config;
    const char*        name;
    int                line_number;
    int                mode;
};

static char* trim(char* text) {
    while (*text == ' ' || *text == '\t') {
        ++text;
    }

    char* end = text + strlen(text);

    while (end > text && (end[-1] == ' ' || end[-1] == '\t')) {
        --end;
    }

    *end = '\0';

    return text;
}

static int is_blank(char character) {
    return character == ' ' || character == '\t';
}

/* The value of a line follows its key separator, or the dash of a block list
 * item.  A quote only opens a quoted scalar when it is the first non-blank
 * character of that value; an apostrophe in a plain scalar is literal. */
static char* value_start(char* line) {
    char* cursor = line;

    while (is_blank(*cursor)) {
        ++cursor;
    }

    if (*cursor == '-' && (!cursor[1] || is_blank(cursor[1])))
        return cursor + 1;

    char* colon = strchr(cursor, ':');

    return colon ? colon + 1 : NULL;
}

/* Points just past the closing quote of the scalar opened at `open`, or NULL
 * when the scalar does not close on this line.  `\` escapes the next byte in
 * a double-quoted scalar and `''` is a literal apostrophe in a single-quoted
 * one. */
static char* quoted_end(char* open) {
    const char quote = *open;

    for (char* cursor = open + 1; *cursor; ++cursor) {
        if (quote == '"' && *cursor == '\\' && cursor[1]) {
            ++cursor;

            continue;
        }

        if (*cursor != quote)
            continue;

        if (quote == '\'' && cursor[1] == '\'') {
            ++cursor;

            continue;
        }

        return cursor + 1;
    }

    return NULL;
}

/* A '#' starts a comment at the beginning of a line or after a blank, except
 * inside a quoted scalar, where it is literal. */
static void strip_comment(char* line) {
    char* first = line;

    while (is_blank(*first)) {
        ++first;
    }

    if (*first == '#') {
        *first = '\0';

        return;
    }

    char* cursor = line;
    char* value  = value_start(line);

    if (value) {
        cursor = value;

        while (is_blank(*cursor)) {
            ++cursor;
        }

        if (*cursor == '"' || *cursor == '\'') {
            char* end = quoted_end(cursor);
            if (end)
                cursor = end;
        }
    }

    for (; *cursor; ++cursor) {
        if (*cursor == '#' && (cursor == line || is_blank(cursor[-1]))) {
            *cursor = '\0';

            return;
        }
    }
}

/* Strips matching outer quotes and resolves their YAML escapes in place:
 * `''` in single quotes, and `\\`, `\"`, `\n`, `\t` and `\r` in double
 * quotes.  Text without a closing quote is a plain scalar and is untouched. */
static char* unquote(char* text) {
    const char quote = *text;

    if (quote != '"' && quote != '\'')
        return text;

    char* end = quoted_end(text);

    if (!end || *end != '\0')
        return text;

    char* out = text + 1;

    for (char* in = text + 1; in < end - 1; ++in) {
        if (quote == '"' && *in == '\\' && in + 1 < end - 1) {
            switch (*++in) {
            case 'n':
                *out++ = '\n';

                break;
            case 't':
                *out++ = '\t';

                break;
            case 'r':
                *out++ = '\r';

                break;
            case '"':
                *out++ = '"';

                break;
            case '\\':
                *out++ = '\\';

                break;
            default:
                *out++ = '\\';
                *out++ = *in;

                break;
            }

            continue;
        }

        if (quote == '\'' && *in == '\'' && in + 1 < end - 1 && in[1] == '\'') {
            *out++ = '\'';

            ++in;

            continue;
        }

        *out++ = *in;
    }

    *out = '\0';

    return text + 1;
}

static int scalar(char* text, char* out, size_t capacity) {
    text = unquote(trim(text));

    if (!*text || strlen(text) >= capacity)
        return -1;

    strcpy(out, text);

    return 0;
}

static int yaml_fail(struct yaml_parser* parser, const char* message) {
    fprintf(stderr, "ukify: %s:%d: %s\n", parser->name, parser->line_number, message);

    return -1;
}

static int yaml_fail_errno(struct yaml_parser* parser, const char* message, int error) {
    fprintf(stderr, "ukify: %s:%d: %s: errno=%d\n", parser->name, parser->line_number,
            message, error);

    return -1;
}

/* Reads one line without its terminator.  A final line that ends at EOF is a
 * complete line; a read error, an overlong line and an embedded NUL are
 * distinguishable failures so the caller never parses a truncated file. */
static enum yaml_line_status read_line(FILE* file, char* line, size_t capacity,
                                       size_t* length) {
    size_t used = 0;

    for (;;) {
        int character = fgetc(file);
        if (character == EOF) {
            if (ferror(file))
                return YAML_LINE_ERROR;

            if (used == 0)
                return YAML_LINE_EOF;

            break;
        }

        if (character == '\0')
            return YAML_LINE_NUL;

        if (character == '\n')
            break;

        if (used == capacity - 1)
            return YAML_LINE_TOO_LONG;

        line[used++] = (char) character;
    }

    line[used] = '\0';
    *length    = used;

    return YAML_LINE_OK;
}

static int parse_args_item(struct yaml_parser* parser, char* item) {
    if (*item != '-')
        return yaml_fail(parser, "expected a list item");

    item = trim(item + 1);

    if (parser->config->arg_count == uki_arg_max)
        return yaml_fail(parser, "too many args");

    if (scalar(item, parser->config->args[parser->config->arg_count], uki_arg_value_max) <
        0)
        return yaml_fail(parser, "malformed args item");

    ++parser->config->arg_count;

    return 0;
}

static int parse_top_level(struct yaml_parser* parser, char* text) {
    char* colon = strchr(text, ':');
    if (!colon)
        return yaml_fail(parser, "expected 'key: value'");

    *colon = '\0';

    char* key   = trim(text);
    char* value = trim(colon + 1);

    if (!strcmp(key, "kernel")) {
        if (scalar(value, parser->config->kernel, uki_path_max) < 0)
            return yaml_fail(parser, "malformed 'kernel'");

        parser->config->kernel_set = 1;
        parser->mode               = YAML_MODE_PROSE;

        return 0;
    }

    if (!strcmp(key, "initrd")) {
        if (scalar(value, parser->config->initrd, uki_path_max) < 0)
            return yaml_fail(parser, "malformed 'initrd'");

        parser->config->initrd_set = 1;
        parser->mode               = YAML_MODE_PROSE;

        return 0;
    }

    if (!strcmp(key, "output")) {
        if (scalar(value, parser->config->output, uki_path_max) < 0)
            return yaml_fail(parser, "malformed 'output'");

        parser->config->output_set = 1;
        parser->mode               = YAML_MODE_PROSE;

        return 0;
    }

    if (!strcmp(key, "args")) {
        if (*value)
            return yaml_fail(parser, "'args' must be a block list");

        parser->mode = YAML_MODE_ARGS;

        return 0;
    }

    return yaml_fail(parser, "unknown key");
}

static int config_load(const char* path, struct uki_config* config) {
    memset(config, 0, sizeof *config);

    FILE* file = fopen(path, "r");
    if (!file) {
        fprintf(stderr, "ukify: %s: %s\n", path, strerror(errno));

        return -1;
    }

    struct yaml_parser parser = {
        .config = config, .name = path, .line_number = 0, .mode = YAML_MODE_PROSE};

    char line[uki_line_max + 1];

    for (;;) {
        size_t length = 0;

        enum yaml_line_status status = read_line(file, line, sizeof line, &length);

        if (status == YAML_LINE_EOF)
            break;

        ++parser.line_number;

        if (status == YAML_LINE_ERROR) {
            const int error = errno;

            fclose(file);

            return yaml_fail_errno(&parser, "read failed", error);
        }

        if (status == YAML_LINE_TOO_LONG) {
            fclose(file);

            return yaml_fail(&parser, "line too long");
        }

        if (status == YAML_LINE_NUL) {
            fclose(file);

            return yaml_fail(&parser, "NUL byte in config file");
        }

        if (length && line[length - 1] == '\r')
            line[--length] = '\0';

        strip_comment(line);

        int indent = 0;

        char* cursor = line;

        while (*cursor == ' ' || *cursor == '\t') {
            if (*cursor == '\t') {
                fclose(file);

                return yaml_fail(&parser, "tabs are not supported");
            }

            ++cursor;
            ++indent;
        }

        char* text = trim(cursor);

        if (!*text)
            continue;

        int result = 0;

        if (indent == 0)
            result = parse_top_level(&parser, text);
        else if (parser.mode == YAML_MODE_ARGS)
            result = parse_args_item(&parser, text);
        else
            result = yaml_fail(&parser, "unexpected indented value");

        if (result < 0) {
            fclose(file);

            return -1;
        }
    }

    if (fclose(file) != 0) {
        const int error = errno;

        fprintf(stderr, "ukify: %s: close failed: errno=%d\n", path, error);

        return -1;
    }

    if (!config->kernel_set) {
        fprintf(stderr, "ukify: %s: missing 'kernel'\n", path);

        return -1;
    }

    if (config->kernel[0] != '/') {
        fprintf(stderr, "ukify: %s: 'kernel' must be absolute\n", path);

        return -1;
    }

    if (config->initrd_set && config->initrd[0] != '/') {
        fprintf(stderr, "ukify: %s: 'initrd' must be absolute\n", path);

        return -1;
    }

    if (!config->output_set)
        strcpy(config->output, ukify_output_path);

    if (config->output[0] != '/') {
        fprintf(stderr, "ukify: %s: 'output' must be absolute\n", path);

        return -1;
    }

    return 0;
}

/* ------------------------------------------------------------------------- */
/* PE32+ rewriting.                                                          */
/* ------------------------------------------------------------------------- */

enum {
    pe_dos_header_size        = 0x40,
    pe_dos_pe_offset          = 0x3c,
    pe_signature              = 0x00004550,
    pe_header_size            = 24,
    pe_optional_min_size      = 112,
    pe_section_header_size    = 40,
    pe_section_name_size      = 8,
    pe_optional_initialized   = 8,
    pe_optional_section_align = 32,
    pe_optional_file_align    = 36,
    pe_optional_image_size    = 56,
    pe_optional_headers_size  = 60,
    pe_optional_checksum      = 64,
    pe_optional_rva_count     = 108,
    pe_optional_directories   = 112,
    pe_directory_certificate  = 4,
    pe32_plus_magic           = 0x20b,
    pe_scn_initialized_data   = 0x00000040,
    pe_scn_mem_read           = 0x40000000
};

struct pe_section_record {
    char           name[9];
    uint32_t       virtual_size;
    uint32_t       virtual_address;
    uint32_t       raw_size;
    uint32_t       raw_offset;
    uint32_t       characteristics;
    const uint8_t* raw;
};

struct pe_layout {
    uint32_t                 pe_offset;
    uint32_t                 optional_offset;
    uint32_t                 section_alignment;
    uint32_t                 file_alignment;
    uint32_t                 size_of_image;
    uint32_t                 size_of_headers;
    uint32_t                 section_table_offset;
    unsigned int             section_count;
    struct pe_section_record sections[uki_section_max];
};

static uint16_t load16(const uint8_t* bytes) {
    return (uint16_t) (bytes[0] | ((uint16_t) bytes[1] << 8));
}

static uint32_t load32(const uint8_t* bytes) {
    return (uint32_t) bytes[0] | ((uint32_t) bytes[1] << 8) |
           ((uint32_t) bytes[2] << 16) | ((uint32_t) bytes[3] << 24);
}

static void store16(uint8_t* bytes, uint16_t value) {
    bytes[0] = (uint8_t) (value & 0xff);
    bytes[1] = (uint8_t) ((value >> 8) & 0xff);
}

static void store32(uint8_t* bytes, uint32_t value) {
    bytes[0] = (uint8_t) (value & 0xff);
    bytes[1] = (uint8_t) ((value >> 8) & 0xff);
    bytes[2] = (uint8_t) ((value >> 16) & 0xff);
    bytes[3] = (uint8_t) ((value >> 24) & 0xff);
}

static uint64_t align_up(uint64_t value, uint64_t alignment) {
    const uint64_t remainder = value % alignment;

    return remainder ? value + alignment - remainder : value;
}

static int is_power_of_two(uint32_t value) {
    return value != 0 && (value & (value - 1)) == 0;
}

static int is_payload_name(const char* name) {
    return !strcmp(name, ".astia") || !strcmp(name, ".initrd") ||
           !strcmp(name, ".cmdline");
}

static uint32_t section_extent(uint32_t virtual_size, uint32_t raw_size) {
    return virtual_size > raw_size ? virtual_size : raw_size;
}

static int pe_parse(const uint8_t* image, size_t size, struct pe_layout* layout) {
    if (size < pe_dos_header_size || load16(image) != 0x5a4d)
        return -1;

    const uint32_t pe_offset = load32(image + pe_dos_pe_offset);

    if ((uint64_t) pe_offset + pe_header_size > size)
        return -1;

    const uint8_t* pe = image + pe_offset;

    if (load32(pe) != pe_signature)
        return -1;

    const unsigned int section_count = load16(pe + 6);

    const uint16_t optional_size   = load16(pe + 20);
    const uint32_t optional_offset = pe_offset + pe_header_size;

    if (section_count == 0 || section_count > uki_section_max)
        return -1;

    if (optional_size < pe_optional_min_size ||
        (uint64_t) optional_offset + optional_size > size)
        return -1;

    const uint8_t* optional = image + optional_offset;

    if (load16(optional) != pe32_plus_magic)
        return -1;

    const uint32_t section_alignment = load32(optional + pe_optional_section_align);
    const uint32_t file_alignment    = load32(optional + pe_optional_file_align);
    const uint32_t size_of_image     = load32(optional + pe_optional_image_size);
    const uint32_t size_of_headers   = load32(optional + pe_optional_headers_size);

    if (!is_power_of_two(section_alignment) || !is_power_of_two(file_alignment))
        return -1;

    if (size_of_image == 0 || size_of_headers == 0 || size_of_headers > size_of_image)
        return -1;

    const uint32_t section_table_offset = optional_offset + optional_size;
    const uint64_t table_bytes = (uint64_t) section_count * pe_section_header_size;

    if ((uint64_t) section_table_offset + table_bytes > size_of_headers ||
        (uint64_t) section_table_offset + table_bytes > size)
        return -1;

    const uint32_t rva_count = load32(optional + pe_optional_rva_count);

    if (rva_count > (optional_size - pe_optional_min_size) / 8)
        return -1;

    /* A certificate table lives outside the sections; rebuilding the file
     * would invalidate the signature, so refuse a signed image. */
    if (rva_count > pe_directory_certificate) {
        const uint8_t* certificate =
            optional + pe_optional_directories + pe_directory_certificate * 8;

        if (load32(certificate) != 0 || load32(certificate + 4) != 0)
            return -1;
    }

    layout->pe_offset            = pe_offset;
    layout->optional_offset      = optional_offset;
    layout->section_alignment    = section_alignment;
    layout->file_alignment       = file_alignment;
    layout->size_of_image        = size_of_image;
    layout->size_of_headers      = size_of_headers;
    layout->section_table_offset = section_table_offset;
    layout->section_count        = section_count;

    for (unsigned int index = 0; index < section_count; ++index) {
        const uint8_t* header =
            image + section_table_offset + (uint64_t) index * pe_section_header_size;

        struct pe_section_record* section = &layout->sections[index];

        memcpy(section->name, header, pe_section_name_size);

        section->name[pe_section_name_size] = '\0';

        section->virtual_size    = load32(header + 8);
        section->virtual_address = load32(header + 12);
        section->raw_size        = load32(header + 16);
        section->raw_offset      = load32(header + 20);
        section->characteristics = load32(header + 36);

        if ((uint64_t) section->virtual_address +
                section_extent(section->virtual_size, section->raw_size) >
            size_of_image)
            return -1;

        if (section->raw_size != 0) {
            if ((uint64_t) section->raw_offset + section->raw_size > size)
                return -1;

            section->raw = image + section->raw_offset;
        }
        else {
            section->raw = NULL;
        }
    }

    return 0;
}

struct uki_payload {
    const char*    name;
    const uint8_t* data;
    size_t         size;
};

struct output_section {
    char           name[9];
    uint32_t       virtual_size;
    uint32_t       virtual_address;
    uint32_t       raw_size;
    uint32_t       raw_offset;
    uint32_t       characteristics;
    const uint8_t* data;
    size_t         data_size;
};

static uint32_t pe_checksum(const uint8_t* data, size_t size) {
    uint64_t sum = 0;

    size_t index = 0;

    for (; index + 1 < size; index += 2) {
        sum += (uint16_t) (data[index] | ((uint16_t) data[index + 1] << 8));
    }

    if (index < size)
        sum += data[index];

    while (sum >> 16) {
        sum = (sum & 0xffff) + (sum >> 16);
    }

    return (uint32_t) (sum + size);
}

static int read_file(const char* path, uint8_t** data, size_t* size) {
    *data = NULL;
    *size = 0;

    FILE* file = fopen(path, "rb");
    if (!file) {
        fprintf(stderr, "ukify: %s: %s\n", path, strerror(errno));

        return -1;
    }

    if (fseek(file, 0, SEEK_END) != 0) {
        fprintf(stderr, "ukify: %s: seek failed\n", path);

        fclose(file);

        return -1;
    }

    const long length = ftell(file);

    if (length < 0 || fseek(file, 0, SEEK_SET) != 0) {
        fprintf(stderr, "ukify: %s: tell failed\n", path);

        fclose(file);

        return -1;
    }

    uint8_t* buffer = malloc((size_t) length + 1);
    if (!buffer) {
        fprintf(stderr, "ukify: %s: out of memory\n", path);

        fclose(file);

        return -1;
    }

    if (length != 0 && fread(buffer, 1, (size_t) length, file) != (size_t) length) {
        fprintf(stderr, "ukify: %s: short read\n", path);

        free(buffer);
        fclose(file);

        return -1;
    }

    if (fclose(file) != 0) {
        const int error = errno;

        fprintf(stderr, "ukify: %s: close failed: errno=%d\n", path, error);

        free(buffer);

        return -1;
    }

    *data = buffer;
    *size = (size_t) length;

    return 0;
}

static int write_file(const char* path, const uint8_t* data, size_t size) {
    char temporary[uki_path_max + 8];

    if (snprintf(temporary, sizeof temporary, "%s.tmp", path) >= (int) sizeof temporary) {
        fprintf(stderr, "ukify: %s: path too long\n", path);

        return -1;
    }

    FILE* file = fopen(temporary, "wb");
    if (!file) {
        fprintf(stderr, "ukify: %s: %s\n", temporary, strerror(errno));

        return -1;
    }

    if ((size != 0 && fwrite(data, 1, size, file) != size) || fclose(file) != 0) {
        const int error = errno;

        fprintf(stderr, "ukify: %s: write failed: errno=%d\n", temporary, error);

        remove(temporary);

        return -1;
    }

    if (rename(temporary, path) != 0) {
        const int error = errno;

        fprintf(stderr, "ukify: %s: rename failed: errno=%d\n", path, error);

        remove(temporary);

        return -1;
    }

    return 0;
}

static int build_uki(const char* stub_path, const char* output_path,
                     const struct uki_payload* payloads, unsigned int payload_count) {
    uint8_t* stub = NULL;

    size_t stub_size = 0;

    if (read_file(stub_path, &stub, &stub_size) < 0)
        return -1;

    struct pe_layout layout;

    if (pe_parse(stub, stub_size, &layout) < 0) {
        fprintf(stderr, "ukify: %s: not a usable PE32+ stub\n", stub_path);

        free(stub);

        return -1;
    }

    struct output_section sections[uki_section_max + 3];

    unsigned int section_count = 0;

    uint32_t dropped_size = 0;

    for (unsigned int index = 0; index < layout.section_count; ++index) {
        const struct pe_section_record* source = &layout.sections[index];

        if (is_payload_name(source->name)) {
            dropped_size += source->raw_size;

            continue;
        }

        struct output_section* section = &sections[section_count++];

        memset(section, 0, sizeof *section);

        memcpy(section->name, source->name, sizeof source->name);

        section->virtual_size    = source->virtual_size;
        section->virtual_address = source->virtual_address;
        section->raw_size        = source->raw_size;
        section->characteristics = source->characteristics;
        section->data            = source->raw;
        section->data_size       = source->raw_size;
    }

    const unsigned int kept_count = section_count;

    const uint64_t header_end =
        (uint64_t) layout.section_table_offset +
        (uint64_t) (kept_count + payload_count) * pe_section_header_size;

    uint64_t headers = align_up(header_end, layout.file_alignment);

    if (headers < layout.size_of_headers)
        headers = layout.size_of_headers;

    headers = align_up(headers, layout.file_alignment);

    uint64_t raw_cursor     = headers;
    uint64_t virtual_cursor = layout.size_of_image;

    for (unsigned int index = 0; index < kept_count; ++index) {
        struct output_section* section = &sections[index];

        if (section->raw_size != 0) {
            section->raw_offset = (uint32_t) align_up(raw_cursor, layout.file_alignment);
            raw_cursor          = (uint64_t) section->raw_offset + section->raw_size;
        }

        const uint64_t end = (uint64_t) section->virtual_address +
                             section_extent(section->virtual_size, section->raw_size);
        if (end > virtual_cursor)
            virtual_cursor = end;
    }

    for (unsigned int index = 0; index < payload_count; ++index) {
        const struct uki_payload* payload = &payloads[index];

        if (payload->size > UINT32_MAX) {
            fprintf(stderr, "ukify: %s: payload too large\n", payload->name);
            free(stub);

            return -1;
        }

        struct output_section* section = &sections[section_count++];

        memset(section, 0, sizeof *section);

        memcpy(section->name, payload->name, strlen(payload->name));

        section->virtual_size = (uint32_t) payload->size;
        section->virtual_address =
            (uint32_t) align_up(virtual_cursor, layout.section_alignment);
        section->characteristics = pe_scn_initialized_data | pe_scn_mem_read;
        section->raw_size   = (uint32_t) align_up(payload->size, layout.file_alignment);
        section->raw_offset = (uint32_t) align_up(raw_cursor, layout.file_alignment);
        section->data       = payload->data;
        section->data_size  = payload->size;

        virtual_cursor = (uint64_t) section->virtual_address + payload->size;
        raw_cursor     = (uint64_t) section->raw_offset + section->raw_size;
    }

    const uint64_t image_size = align_up(virtual_cursor, layout.section_alignment);

    if (image_size > UINT32_MAX || raw_cursor > SIZE_MAX) {
        fprintf(stderr, "ukify: image too large\n");
        free(stub);

        return -1;
    }

    uint8_t* image = calloc(1, (size_t) raw_cursor);
    if (!image) {
        fprintf(stderr, "ukify: out of memory\n");
        free(stub);

        return -1;
    }

    memcpy(image, stub, layout.section_table_offset);

    uint8_t* pe = image + layout.pe_offset;

    store16(pe + 6, (uint16_t) section_count);
    store32(image + layout.optional_offset + pe_optional_image_size,
            (uint32_t) image_size);
    store32(image + layout.optional_offset + pe_optional_headers_size,
            (uint32_t) headers);
    store32(image + layout.optional_offset + pe_optional_checksum, 0);

    uint32_t initialized =
        load32(image + layout.optional_offset + pe_optional_initialized);

    if (dropped_size > initialized)
        initialized = 0;
    else
        initialized -= dropped_size;

    for (unsigned int index = 0; index < section_count; ++index) {
        const struct output_section* section = &sections[index];

        uint8_t* header = image + layout.section_table_offset +
                          (uint64_t) index * pe_section_header_size;

        memcpy(header, section->name, pe_section_name_size);
        store32(header + 8, section->virtual_size);
        store32(header + 12, section->virtual_address);
        store32(header + 16, section->raw_size);
        store32(header + 20, section->raw_offset);
        store32(header + 32, section->characteristics);

        if (section->raw_size != 0)
            memcpy(image + section->raw_offset, section->data, section->data_size);

        if (index >= kept_count) {
            if (initialized > UINT32_MAX - section->raw_size)
                initialized = UINT32_MAX;
            else
                initialized += section->raw_size;
        }
    }

    store32(image + layout.optional_offset + pe_optional_initialized, initialized);

    store32(image + layout.optional_offset + pe_optional_checksum,
            pe_checksum(image, (size_t) raw_cursor));

    const int result = write_file(output_path, image, (size_t) raw_cursor);

    free(image);
    free(stub);

    return result;
}

/* ------------------------------------------------------------------------- */
/* Command line.                                                             */
/* ------------------------------------------------------------------------- */

static int join_args(const struct uki_config* config, char* out, size_t capacity) {
    size_t used = 0;

    for (int index = 0; index < config->arg_count; ++index) {
        const char* argument = config->args[index];

        const size_t length = strlen(argument);

        if (index != 0) {
            if (used + 1 >= capacity)
                return -1;

            out[used++] = ' ';
        }

        if (used + length >= capacity)
            return -1;

        memcpy(out + used, argument, length);

        used += length;
    }

    out[used] = '\0';

    return 0;
}

int main(int argc, char** argv) {
    const char* config_path = ukify_config_path;
    const char* output_path = NULL;

    for (int index = 1; index < argc; ++index) {
        if (!strcmp(argv[index], "--help"))
            return cu_help(
                "ukify", "[-c CONFIG] [-o OUTPUT]",
                "Build a Unified Kernel Image for Astia from the inputs in\n"
                "CONFIG (default /etc/uki.yaml) and write it to OUTPUT.\n\n"
                "The config names the kernel, the optional initrd, the kernel\n"
                "arguments (a block list) and the output path. The EFI stub is\n"
                "shipped at "
                "/usr/lib/astia/uki-stub.efi"
                ".");

        if (!strcmp(argv[index], "--version"))
            return cu_version("ukify", "Astia sysutils", "0.1");

        if (!strcmp(argv[index], "-c") || !strcmp(argv[index], "--config")) {
            if (++index == argc)
                return cu_usage("ukify", "[-c CONFIG] [-o OUTPUT]");

            config_path = argv[index];

            continue;
        }

        if (!strcmp(argv[index], "-o") || !strcmp(argv[index], "--output")) {
            if (++index == argc)
                return cu_usage("ukify", "[-c CONFIG] [-o OUTPUT]");

            output_path = argv[index];

            continue;
        }

        return cu_usage("ukify", "[-c CONFIG] [-o OUTPUT]");
    }

    struct uki_config config;

    if (config_load(config_path, &config) < 0)
        return SU_EXIT_FAILURE;

    if (output_path == NULL)
        output_path = config.output;

    /* The installed stub lives at a fixed path; tests and packaging can point
     * the tool at another one. */
    const char* stub_path = getenv("UKIFY_STUB");

    if (stub_path == NULL || *stub_path == '\0')
        stub_path = ukify_stub_path;

    uint8_t* kernel = NULL;

    size_t kernel_size = 0;

    if (read_file(config.kernel, &kernel, &kernel_size) < 0)
        return SU_EXIT_FAILURE;

    if (kernel_size == 0) {
        fprintf(stderr, "ukify: %s: empty kernel image\n", config.kernel);

        free(kernel);

        return SU_EXIT_FAILURE;
    }

    uint8_t* initrd = NULL;

    size_t initrd_size = 0;

    if (config.initrd_set) {
        if (read_file(config.initrd, &initrd, &initrd_size) < 0) {
            free(kernel);

            return SU_EXIT_FAILURE;
        }

        if (initrd_size == 0) {
            fprintf(stderr, "ukify: %s: empty initrd\n", config.initrd);

            free(initrd);
            free(kernel);

            return SU_EXIT_FAILURE;
        }
    }

    char cmdline[uki_cmdline_max + 1];

    if (join_args(&config, cmdline, sizeof cmdline) < 0) {
        fprintf(stderr, "ukify: kernel arguments exceed %d bytes\n", uki_cmdline_max);

        free(initrd);
        free(kernel);

        return SU_EXIT_FAILURE;
    }

    struct uki_payload payloads[3];

    unsigned int payload_count = 0;

    payloads[payload_count++] =
        (struct uki_payload){.name = ".astia", .data = kernel, .size = kernel_size};

    if (initrd_size != 0)
        payloads[payload_count++] =
            (struct uki_payload){.name = ".initrd", .data = initrd, .size = initrd_size};

    if (config.arg_count != 0)
        payloads[payload_count++] = (struct uki_payload){.name = ".cmdline",
                                                         .data = (const uint8_t*) cmdline,
                                                         .size = strlen(cmdline) + 1};

    const int result = build_uki(stub_path, output_path, payloads, payload_count);
    if (result == 0)
        printf("ukify: wrote %s (kernel %zu bytes, initrd %zu bytes, args %zu bytes)\n",
               output_path, kernel_size, initrd_size, strlen(cmdline));

    free(initrd);
    free(kernel);

    return result == 0 ? 0 : SU_EXIT_FAILURE;
}
