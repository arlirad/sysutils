#pragma once

#include "common.h"
#include <dbus/dbus.h>

/*
 * Account tools talk to authd over the system bus: the daemon owns the
 * account database and regenerates /etc/passwd and /etc/group, so the tools
 * never edit the files themselves.
 */

enum {
    su_account_groups_max = 16,
    su_account_name_max   = 64,
};

static inline DBusConnection* su_account_connect(const char* tool) {
    DBusError error;

    dbus_error_init(&error);

    DBusConnection* connection = dbus_bus_get(DBUS_BUS_SYSTEM, &error);
    if (connection == NULL) {
        fprintf(stderr, "%s: cannot reach the system bus: %s\n", tool,
                error.message != NULL ? error.message : "unknown error");
        dbus_error_free(&error);

        return NULL;
    }

    dbus_connection_set_exit_on_disconnect(connection, 0);

    return connection;
}

static inline DBusMessage* su_account_request(const char* method) {
    return dbus_message_new_method_call("org.astia.Auth", "/org/astia/Auth",
                                        "org.astia.Auth", method);
}

/// Sends `request` and returns the reply, or NULL after printing the error.
static inline DBusMessage* su_account_reply(const char* tool, DBusConnection* connection,
                                            DBusMessage* request) {
    DBusError error;

    dbus_error_init(&error);

    DBusMessage* reply =
        dbus_connection_send_with_reply_and_block(connection, request, 25000, &error);

    dbus_message_unref(request);

    if (reply == NULL) {
        fprintf(stderr, "%s: %s\n", tool,
                error.message != NULL ? error.message : "the call failed");
        dbus_error_free(&error);
    }

    return reply;
}

static inline void su_account_append_string(DBusMessageIter* iter, const char* value) {
    dbus_message_iter_append_basic(iter, DBUS_TYPE_STRING, &value);
}

static inline void su_account_append_uint32(DBusMessageIter* iter, unsigned value) {
    const dbus_uint32_t raw = value;

    dbus_message_iter_append_basic(iter, DBUS_TYPE_UINT32, &raw);
}

static inline void su_account_append_boolean(DBusMessageIter* iter, int value) {
    const dbus_bool_t raw = value != 0;

    dbus_message_iter_append_basic(iter, DBUS_TYPE_BOOLEAN, &raw);
}

static inline void su_account_append_bytes(DBusMessageIter* iter, const char* text) {
    DBusMessageIter array;

    dbus_message_iter_open_container(iter, DBUS_TYPE_ARRAY, "y", &array);

    for (const char* cursor = text; *cursor != '\0'; ++cursor) {
        const unsigned char byte = (unsigned char) *cursor;

        dbus_message_iter_append_basic(&array, DBUS_TYPE_BYTE, &byte);
    }

    dbus_message_iter_close_container(iter, &array);
}

static inline void su_account_append_groups(DBusMessageIter*   iter,
                                            const char* const* groups, unsigned count) {
    DBusMessageIter array;

    dbus_message_iter_open_container(iter, DBUS_TYPE_ARRAY, "s", &array);

    for (unsigned index = 0; index < count; ++index) {
        dbus_message_iter_append_basic(&array, DBUS_TYPE_STRING, &groups[index]);
    }

    dbus_message_iter_close_container(iter, &array);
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

/// Splits "wheel,disk" in place into `values`, returning the count or -1 when
/// there are too many entries.
static inline int su_account_split_groups(char* text, const char** values, unsigned max) {
    unsigned count = 0;

    char* start = text;

    while (*start != '\0') {
        if (count == max)
            return -1;

        char* comma = strchr(start, ',');
        if (comma != NULL)
            *comma = '\0';

        if (*start != '\0')
            values[count++] = start;

        start += strlen(start);

        if (*start == ',')
            ++start;
    }

    return (int) count;
}
