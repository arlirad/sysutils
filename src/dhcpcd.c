/*
 * Astia DHCP client (dhcpcd).
 *
 * First real network daemon: obtains IPv4 leases with BOOTP/DHCP, installs
 * the addresses and default routes through the Astia netlink control socket,
 * and writes /etc/resolv.conf for the resolver that lands next.
 *
 * Interfaces come from /etc/dhcpcd.yaml (or /etc/dhcpd.yaml), keyed by name:
 *
 *     interfaces:
 *       eth0:
 *         auto: yes
 *
 * -i overrides the file, and with no file at all eth0 is tried.  Runs
 * one-shot (-1) for tests and as a resident daemon otherwise: after half the
 * shortest lease it asks every interface again from scratch
 * (DISCOVER/REQUEST), which both renews and recovers from a moved server.
 */

#include <astia/api/netlink.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DHCP_SERVER_PORT 67
#define DHCP_CLIENT_PORT 68

#define DHCP_DISCOVER 1
#define DHCP_OFFER 2
#define DHCP_REQUEST 3
#define DHCP_ACK 5
#define DHCP_NAK 6

#define DHCP_OPT_PAD 0
#define DHCP_OPT_MESSAGE_TYPE 53
#define DHCP_OPT_SUBNET_MASK 1
#define DHCP_OPT_ROUTER 3
#define DHCP_OPT_DNS 6
#define DHCP_OPT_REQUESTED_IP 50
#define DHCP_OPT_LEASE_TIME 51
#define DHCP_OPT_SERVER_ID 54
#define DHCP_OPT_PARAM_LIST 55
#define DHCP_OPT_END 255

#define BOOTP_FIXED_SIZE 236
#define DHCP_MAGIC_COOKIE 0x63825363u

#define DISCOVER_ATTEMPTS 4
#define MAX_INTERFACES 8
#define CONFIG_LINE 256

struct lease {
    uint32_t address;
    uint32_t server;
    uint32_t router;
    uint32_t dns[4];
    unsigned dns_count;
    uint32_t lease_seconds;
    uint8_t  prefix;
};

struct link_info {
    uint32_t index;
    uint8_t  hardware[ASTIA_NL_HARDWARE_MAX];
    uint8_t  hardware_length;
    char     name[ASTIA_NL_IFNAME_MAX];
};

struct interface_config {
    char name[ASTIA_NL_IFNAME_MAX];
    bool auto_start;
};

struct config {
    struct interface_config interfaces[MAX_INTERFACES];
    unsigned                count;
};

static bool verbose;

static void log_line(const char* format, ...) __attribute__((format(printf, 1, 2)));

static void log_line(const char* format, ...) {
    if (!verbose)
        return;

    va_list arguments;

    va_start(arguments, format);
    vfprintf(stderr, format, arguments);
    va_end(arguments);
}

static unsigned line_indent(const char* line) {
    unsigned indent = 0;

    while (line[indent] == ' ' || line[indent] == '\t') {
        ++indent;
    }

    return indent;
}

static char* line_trim(char* text) {
    while (*text == ' ' || *text == '\t') {
        ++text;
    }

    char* end = text + strlen(text);

    while (end > text &&
           (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' || end[-1] == '\r')) {
        --end;
    }

    *end = '\0';

    return text;
}

static void line_strip_comment(char* text) {
    for (char* cursor = text; *cursor != '\0'; ++cursor) {
        if (*cursor == '#' &&
            (cursor == text || cursor[-1] == ' ' || cursor[-1] == '\t')) {
            *cursor = '\0';

            return;
        }
    }
}

static bool parse_boolean(const char* text, bool* out) {
    static const struct {
        const char* word;
        bool        value;
    } words[] = {{"yes", true}, {"true", true},   {"on", true},   {"1", true},
                 {"no", false}, {"false", false}, {"off", false}, {"0", false}};

    for (size_t i = 0; i < sizeof words / sizeof words[0]; ++i) {
        if (strcmp(text, words[i].word) == 0) {
            *out = words[i].value;

            return true;
        }
    }

    return false;
}

static bool valid_interface_name(const char* name) {
    if (*name == '\0' || strlen(name) >= ASTIA_NL_IFNAME_MAX)
        return false;

    for (const char* cursor = name; *cursor != '\0'; ++cursor) {
        if (*cursor == ' ' || *cursor == '\t' || *cursor == ':')
            return false;
    }

    return true;
}

/* Minimal reader for the interfaces section; unknown keys stay ignored so a
 * newer config does not stop an older client. */
static int load_config(const char* path, struct config* out) {
    FILE* file = fopen(path, "r");
    if (file == NULL)
        return -errno;

    memset(out, 0, sizeof *out);

    char     line[CONFIG_LINE];
    bool     in_interfaces    = false;
    bool     seen_interface   = false;
    unsigned interface_indent = 0;

    struct interface_config* current = NULL;

    while (fgets(line, sizeof line, file) != NULL) {
        const unsigned indent = line_indent(line);

        char* text = line_trim(line);

        line_strip_comment(text);

        text = line_trim(text);

        if (*text == '\0')
            continue;

        if (!in_interfaces) {
            if (indent == 0 && strcmp(text, "interfaces:") == 0)
                in_interfaces = true;

            continue;
        }

        if (indent == 0) {
            in_interfaces  = strcmp(text, "interfaces:") == 0;
            seen_interface = false;
            current        = NULL;

            continue;
        }

        const size_t length = strlen(text);

        if (!seen_interface) {
            interface_indent = indent;
            seen_interface   = true;
        }

        if (indent == interface_indent && text[length - 1] == ':') {
            text[length - 1] = '\0';
            current          = NULL;

            if (out->count >= MAX_INTERFACES) {
                fprintf(stderr, "dhcpcd: %s: more than %u interfaces\n", path,
                        (unsigned) MAX_INTERFACES);

                continue;
            }

            if (!valid_interface_name(text)) {
                fprintf(stderr, "dhcpcd: %s: invalid interface '%s'\n", path, text);

                continue;
            }

            current = &out->interfaces[out->count++];

            memset(current, 0, sizeof *current);
            strncpy(current->name, text, sizeof current->name - 1);

            continue;
        }

        if (current != NULL && indent > interface_indent &&
            strncmp(text, "auto:", 5) == 0) {
            bool value = false;

            if (parse_boolean(line_trim(text + 5), &value))
                current->auto_start = value;
            else
                fprintf(stderr, "dhcpcd: %s: %s: invalid auto value\n", path,
                        current->name);
        }
    }

    fclose(file);

    return 0;
}

static const char* find_config(void) {
    static const char* const candidates[] = {"/etc/dhcpcd.yaml", "/etc/dhcpd.yaml"};

    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; ++i) {
        if (access(candidates[i], R_OK) == 0)
            return candidates[i];
    }

    return NULL;
}

static uint16_t read_be16(const uint8_t* value) {
    return (uint16_t) ((uint16_t) value[0] << 8 | value[1]);
}

static uint32_t read_be32(const uint8_t* value) {
    return (uint32_t) value[0] << 24 | (uint32_t) value[1] << 16 |
           (uint32_t) value[2] << 8 | value[3];
}

static void write_be32(uint8_t* value, uint32_t number) {
    value[0] = (uint8_t) (number >> 24);
    value[1] = (uint8_t) (number >> 16);
    value[2] = (uint8_t) (number >> 8);
    value[3] = (uint8_t) number;
}

/* ---- netlink control socket ------------------------------------------- */

static int nl_open(void) {
    const int fd = socket(AF_NETLINK, SOCK_DGRAM, 0);
    if (fd < 0)
        return -errno;

    return fd;
}

static int nl_send(int fd, uint16_t type, const void* body, uint32_t length) {
    uint8_t        buffer[512];
    astia_nlmsghdr header = {0};

    header.length = (uint32_t) sizeof header + length;
    header.type   = type;
    header.seq    = 1;

    if (header.length > sizeof buffer)
        return -EINVAL;

    memcpy(buffer, &header, sizeof header);

    if (length != 0)
        memcpy(buffer + sizeof header, body, length);

    astia_sockaddr_nl destination = {0};

    destination.nl_family = AF_NETLINK;

    const ssize_t sent =
        sendto(fd, buffer, header.length, 0, (const struct sockaddr*) &destination,
               sizeof destination);
    if (sent < 0)
        return -errno;

    return sent == (ssize_t) header.length ? 0 : -EIO;
}

static int nl_receive(int fd, uint8_t* buffer, size_t capacity, astia_nlmsghdr* header) {
    const ssize_t got = recvfrom(fd, buffer, capacity, 0, NULL, NULL);
    if (got < 0)
        return -errno;

    if ((size_t) got < sizeof *header)
        return -EIO;

    memcpy(header, buffer, sizeof *header);

    if (header->length < sizeof *header || header->length > (uint32_t) got)
        return -EIO;

    return (int) got;
}

static int nl_expect_ack(int fd) {
    for (;;) {
        uint8_t        buffer[512];
        astia_nlmsghdr header = {0};

        const int rc = nl_receive(fd, buffer, sizeof buffer, &header);
        if (rc < 0)
            return rc;

        if (header.type == ASTIA_NLMSG_ERROR) {
            astia_nlmsgerr error = {0};

            if (header.length >= sizeof header + sizeof error)
                memcpy(&error, buffer + sizeof header, sizeof error);

            return error.error;
        }
    }
}

static int nl_dump(int fd, uint16_t type,
                   int (*callback)(const astia_nlmsghdr*, const uint8_t*)) {
    const int rc = nl_send(fd, type, NULL, 0);
    if (rc < 0) {
        log_line("dhcpcd: dump send failed (%d)\n", rc);

        return rc;
    }

    for (;;) {
        uint8_t        buffer[1024];
        astia_nlmsghdr header = {0};

        const int received = nl_receive(fd, buffer, sizeof buffer, &header);
        if (received < 0) {
            log_line("dhcpcd: dump receive failed (%d)\n", received);

            return received;
        }

        if (header.type == ASTIA_NLMSG_DONE)
            return 0;

        if (header.type == ASTIA_NLMSG_ERROR)
            return -EIO;

        const int handled = callback(&header, buffer + sizeof header);
        if (handled < 0)
            return handled;
    }
}

struct link_search {
    const char*      wanted;
    struct link_info found;
    bool             matched;
};

static int choose_link(const astia_nlmsghdr* header, const uint8_t* body,
                       struct link_search* search) {
    if (header->length < sizeof *header + sizeof(astia_nl_link))
        return -EIO;

    astia_nl_link link = {0};

    memcpy(&link, body, sizeof link);

    if (link.kind != ASTIA_NL_KIND_ETHERNET || link.address_length == 0)
        return 0;

    if (search->wanted != NULL && strcmp(search->wanted, link.name) != 0)
        return 0;

    search->found.index           = link.index;
    search->found.hardware_length = link.address_length;

    memcpy(search->found.hardware, link.address, link.address_length);
    strncpy(search->found.name, link.name, sizeof search->found.name - 1);

    search->matched = true;

    return 0;
}

/* nl_dump does not carry a context pointer; keep the search in one file-scope
 * slot because dhcpcd is single-threaded. */
static struct link_search link_search_slot;

static int choose_link_thunk(const astia_nlmsghdr* header, const uint8_t* body) {
    return choose_link(header, body, &link_search_slot);
}

static int resolve_link(const char* wanted, struct link_info* out) {
    const int fd = nl_open();
    if (fd < 0) {
        log_line("dhcpcd: netlink open failed (%d)\n", fd);

        return fd;
    }

    memset(&link_search_slot, 0, sizeof link_search_slot);

    link_search_slot.wanted = wanted;

    const int rc = nl_dump(fd, ASTIA_NL_GETLINK, choose_link_thunk);

    close(fd);

    if (rc < 0) {
        log_line("dhcpcd: getlink dump failed (%d)\n", rc);

        return rc;
    }

    if (!link_search_slot.matched)
        return -ENODEV;

    *out = link_search_slot.found;

    return 0;
}

static int set_address(const struct link_info* link, uint32_t address, uint8_t prefix) {
    const int fd = nl_open();
    if (fd < 0)
        return fd;

    astia_nl_address request = {0};

    request.index  = link->index;
    request.family = AF_INET;
    request.prefix = prefix;
    request.length = 4;

    write_be32(request.bytes, address);

    int rc = nl_send(fd, ASTIA_NL_SETADDR, &request, sizeof request);
    if (rc == 0)
        rc = nl_expect_ack(fd);

    close(fd);

    return rc;
}

static int set_default_route(const struct link_info* link, uint32_t gateway) {
    const int fd = nl_open();
    if (fd < 0)
        return fd;

    astia_nl_route request = {0};

    request.index              = link->index;
    request.table              = ASTIA_NL_TABLE_MAIN;
    request.family             = AF_INET;
    request.destination_length = 0;
    request.address_length     = 4;
    request.gateway_length     = 4;

    write_be32(request.gateway, gateway);

    int rc = nl_send(fd, ASTIA_NL_SETROUTE, &request, sizeof request);
    if (rc == 0)
        rc = nl_expect_ack(fd);

    close(fd);

    return rc;
}

static int set_link_up(const struct link_info* link) {
    const int fd = nl_open();
    if (fd < 0)
        return fd;

    astia_nl_link request = {0};

    request.index  = link->index;
    request.change = ASTIA_NL_LINK_CHANGE_ADMIN;
    request.flags  = ASTIA_NL_LINK_ADMIN_UP;

    int rc = nl_send(fd, ASTIA_NL_SETLINK, &request, sizeof request);
    if (rc == 0)
        rc = nl_expect_ack(fd);

    close(fd);

    return rc;
}

static void log_dns(const struct lease* lease) {
    fprintf(stderr, "dhcpcd: dns");

    for (unsigned i = 0; i < lease->dns_count; ++i) {
        struct in_addr address = {.s_addr = htonl(lease->dns[i])};

        fprintf(stderr, " %s", inet_ntoa(address));
    }

    fprintf(stderr, "\n");
}

/*
 * The resolver reads /etc/resolv.yaml, not the legacy /etc/resolv.conf.
 * Keep the writer until dhcpcd learns the YAML file, but do not call it.
 */
#if 0
static void write_resolv_conf(const struct lease* lease) {
    FILE* file = fopen("/etc/resolv.conf", "w");

    // The initrd root is read-only; a disk-backed root accepts the file.
    // Either way the lease (and the DNS list) has already been reported.
    if (file == NULL)
        return;

    for (unsigned i = 0; i < lease->dns_count; ++i) {
        struct in_addr address = {.s_addr = htonl(lease->dns[i])};

        fprintf(file, "nameserver %s\n", inet_ntoa(address));
    }

    fclose(file);
}
#endif

/* ---- DHCP ------------------------------------------------------------- */

static size_t option_begin(uint8_t* packet) {
    write_be32(packet + BOOTP_FIXED_SIZE, DHCP_MAGIC_COOKIE);

    return BOOTP_FIXED_SIZE + 4;
}

static size_t option_add(uint8_t* packet, size_t offset, uint8_t code, const void* data,
                         uint8_t length) {
    packet[offset++] = code;
    packet[offset++] = length;

    if (length != 0)
        memcpy(packet + offset, data, length);

    return offset + length;
}

static size_t option_end(uint8_t* packet, size_t offset) {
    packet[offset++] = DHCP_OPT_END;

    return offset;
}

static size_t build_request(uint8_t* packet, uint8_t type, uint32_t xid,
                            const uint8_t* hardware, uint8_t hardware_length,
                            uint32_t requested, uint32_t server) {
    memset(packet, 0, 576);

    packet[0] = 1; /* BOOTREQUEST */
    packet[1] = 1; /* Ethernet */
    packet[2] = hardware_length;
    packet[3] = 0;

    write_be32(packet + 4, xid);

    packet[10] = 0x80; /* broadcast reply */
    packet[11] = 0x00;

    memcpy(packet + 28, hardware, hardware_length);

    size_t offset = option_begin(packet);

    const uint8_t message = type;

    offset = option_add(packet, offset, DHCP_OPT_MESSAGE_TYPE, &message, 1);

    const uint8_t parameters[] = {DHCP_OPT_SUBNET_MASK, DHCP_OPT_ROUTER, DHCP_OPT_DNS,
                                  DHCP_OPT_LEASE_TIME, DHCP_OPT_SERVER_ID};

    offset =
        option_add(packet, offset, DHCP_OPT_PARAM_LIST, parameters, sizeof parameters);

    if (type == DHCP_REQUEST) {
        uint8_t address[4];
        uint8_t server_id[4];

        write_be32(address, requested);
        write_be32(server_id, server);

        offset = option_add(packet, offset, DHCP_OPT_REQUESTED_IP, address, 4);
        offset = option_add(packet, offset, DHCP_OPT_SERVER_ID, server_id, 4);
    }

    return option_end(packet, offset);
}

static uint8_t prefix_from_mask(uint32_t mask) {
    uint8_t prefix = 0;

    while (prefix < 32 && (mask & (0x80000000u >> prefix)) != 0) {
        ++prefix;
    }

    return prefix;
}

static int parse_reply(const uint8_t* packet, size_t length, uint32_t xid,
                       const uint8_t* hardware, uint8_t hardware_length, uint8_t expected,
                       struct lease* out) {
    if (length < BOOTP_FIXED_SIZE + 4)
        return -EINVAL;

    if (packet[0] != 2 || read_be32(packet + 4) != xid || packet[2] != hardware_length ||
        memcmp(packet + 28, hardware, hardware_length) != 0)
        return -EINVAL;

    if (read_be32(packet + BOOTP_FIXED_SIZE) != DHCP_MAGIC_COOKIE)
        return -EINVAL;

    memset(out, 0, sizeof *out);

    out->address = read_be32(packet + 16);

    bool have_mask = false;

    size_t offset = BOOTP_FIXED_SIZE + 4;

    while (offset < length) {
        const uint8_t code = packet[offset++];
        if (code == DHCP_OPT_END)
            break;

        if (code == DHCP_OPT_PAD)
            continue;

        if (offset >= length)
            return -EINVAL;

        const uint8_t size = packet[offset++];

        if (offset + size > length)
            return -EINVAL;

        const uint8_t* data = packet + offset;

        switch (code) {
        case DHCP_OPT_MESSAGE_TYPE:
            if (size == 1 && data[0] != expected)
                return -EINVAL;

            break;
        case DHCP_OPT_SUBNET_MASK:
            if (size == 4) {
                out->prefix = prefix_from_mask(read_be32(data));
                have_mask   = true;
            }

            break;
        case DHCP_OPT_ROUTER:
            if (size >= 4)
                out->router = read_be32(data);

            break;
        case DHCP_OPT_DNS:
            for (uint8_t index = 0; index + 4 <= size && out->dns_count < 4; index += 4) {
                out->dns[out->dns_count++] = read_be32(data + index);
            }

            break;
        case DHCP_OPT_LEASE_TIME:
            if (size == 4)
                out->lease_seconds = read_be32(data);

            break;
        case DHCP_OPT_SERVER_ID:
            if (size == 4)
                out->server = read_be32(data);

            break;
        default:
            break;
        }

        offset += size;
    }

    // A missing mask is not the same as an offered /0.
    if (!have_mask)
        out->prefix = 24;

    return 0;
}

static int dhcp_exchange(int fd, uint8_t type, uint32_t xid, const struct link_info* link,
                         const struct lease* offer, uint8_t expected, struct lease* out,
                         int timeout_ms) {
    uint8_t request[576];

    const uint32_t requested = type == DHCP_REQUEST && offer != NULL ? offer->address : 0;
    const uint32_t server    = type == DHCP_REQUEST && offer != NULL ? offer->server : 0;

    const size_t length = build_request(request, type, xid, link->hardware,
                                        link->hardware_length, requested, server);

    struct sockaddr_in destination = {0};

    destination.sin_family      = AF_INET;
    destination.sin_port        = htons(DHCP_SERVER_PORT);
    destination.sin_addr.s_addr = htonl(INADDR_BROADCAST);

    if (sendto(fd, request, length, 0, (struct sockaddr*) &destination,
               sizeof destination) < 0)
        return -errno;

    const time_t deadline = time(NULL) + (timeout_ms + 999) / 1000;

    while (time(NULL) <= deadline) {
        struct pollfd waiting = {.fd = fd, .events = POLLIN, .revents = 0};

        const int ready = poll(&waiting, 1, timeout_ms);
        if (ready < 0) {
            if (errno == EINTR)
                continue;

            return -errno;
        }

        if (ready == 0)
            return -ETIMEDOUT;

        uint8_t reply[576];

        const ssize_t got = recvfrom(fd, reply, sizeof reply, 0, NULL, NULL);
        if (got < 0) {
            if (errno == EINTR)
                continue;

            return -errno;
        }

        if (parse_reply(reply, (size_t) got, xid, link->hardware, link->hardware_length,
                        expected, out) == 0)
            return 0;
    }

    return -ETIMEDOUT;
}

static int run_dhcp(const struct link_info* link, int timeout_seconds,
                    uint32_t* lease_seconds) {
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("dhcpcd: socket");

        return -1;
    }

    int enabled = 1;

    (void) setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &enabled, sizeof enabled);

    struct sockaddr_in local = {0};

    local.sin_family      = AF_INET;
    local.sin_port        = htons(DHCP_CLIENT_PORT);
    local.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(fd, (struct sockaddr*) &local, sizeof local) < 0) {
        perror("dhcpcd: bind");
        close(fd);

        return -1;
    }

    uint8_t xid_bytes[4] = {0};

    if (getentropy(xid_bytes, sizeof xid_bytes) != 0) {
        close(fd);

        return -1;
    }

    const uint32_t xid   = read_be32(xid_bytes);
    struct lease   offer = {0};

    int rc = -ETIMEDOUT;

    for (unsigned attempt = 0; attempt < DISCOVER_ATTEMPTS; ++attempt) {
        rc = dhcp_exchange(fd, DHCP_DISCOVER, xid, link, NULL, DHCP_OFFER, &offer,
                           timeout_seconds * 1000 / DISCOVER_ATTEMPTS);
        if (rc == 0)
            break;
    }

    if (rc < 0) {
        log_line("dhcpcd: no offer (%d)\n", rc);
        close(fd);

        return -1;
    }

    struct lease lease = {0};

    rc = dhcp_exchange(fd, DHCP_REQUEST, xid, link, &offer, DHCP_ACK, &lease,
                       timeout_seconds * 1000);

    if (rc < 0) {
        log_line("dhcpcd: request failed (%d)\n", rc);
        close(fd);

        return -1;
    }

    if (lease.address == 0) {
        log_line("dhcpcd: %s: server offered no address\n", link->name);
        close(fd);

        return -1;
    }

    if (set_link_up(link) < 0 || set_address(link, lease.address, lease.prefix) < 0 ||
        (lease.router != 0 && set_default_route(link, lease.router) < 0)) {
        log_line("dhcpcd: configuration failed\n");
        close(fd);

        return -1;
    }

    log_dns(&lease);
    // write_resolv_conf(&lease);  /* resolver reads /etc/resolv.yaml */

    struct in_addr address = {.s_addr = htonl(lease.address)};
    struct in_addr router  = {.s_addr = htonl(lease.router)};

    char address_text[INET_ADDRSTRLEN];
    char router_text[INET_ADDRSTRLEN];

    snprintf(address_text, sizeof address_text, "%s", inet_ntoa(address));
    snprintf(router_text, sizeof router_text, "%s", inet_ntoa(router));

    fprintf(stderr, "dhcpcd: %s leased %s/%u via %s\n", link->name, address_text,
            (unsigned) lease.prefix, router_text);

    if (lease_seconds != NULL)
        *lease_seconds = lease.lease_seconds;

    close(fd);

    return 0;
}

static int serve(struct link_info* links, unsigned count, int timeout_seconds,
                 bool once) {
    if (count == 0)
        return -1;

    for (;;) {
        unsigned leased = 0;

        uint32_t renew = 0;

        for (unsigned i = 0; i < count; ++i) {
            uint32_t seconds = 0;

            if (run_dhcp(&links[i], timeout_seconds, &seconds) < 0) {
                log_line("dhcpcd: %s: no lease\n", links[i].name);

                continue;
            }

            ++leased;

            const uint32_t interval = seconds > 4 ? seconds / 2 : 60;

            if (renew == 0 || interval < renew)
                renew = interval;
        }

        if (once)
            return leased == count ? 0 : 1;

        sleep(renew == 0 ? 60 : renew);
    }
}

static int collect_links(const struct config* config, struct link_info* links,
                         unsigned* count, bool strict) {
    unsigned found = 0;

    for (unsigned i = 0; i < config->count; ++i) {
        if (!config->interfaces[i].auto_start)
            continue;

        struct link_info link = {0};

        const int rc = resolve_link(config->interfaces[i].name, &link);

        if (rc < 0) {
            fprintf(stderr, "dhcpcd: interface %s unavailable (%d)\n",
                    config->interfaces[i].name, rc);

            if (strict)
                return rc;

            continue;
        }

        if (found < MAX_INTERFACES)
            links[found++] = link;
    }

    *count = found;

    return 0;
}

static void usage(void) {
    fprintf(stderr, "usage: dhcpcd [-i IF] [-f FILE] [-1] [-t SECONDS] [-v]\n");
}

int main(int argc, char** argv) {
    const char* interface   = NULL;
    const char* config_path = NULL;

    int  timeout = 20;
    bool once    = false;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) {
            interface = argv[++i];
        }
        else if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
            config_path = argv[++i];
        }
        else if (strcmp(argv[i], "-1") == 0) {
            once = true;
        }
        else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            timeout = atoi(argv[++i]);
            if (timeout <= 0)
                timeout = 20;
        }
        else if (strcmp(argv[i], "-v") == 0) {
            verbose = true;
        }
        else {
            usage();

            return 2;
        }
    }

    struct link_info links[MAX_INTERFACES] = {0};

    unsigned count = 0;

    if (interface != NULL) {
        const int rc = resolve_link(interface, &links[0]);
        if (rc < 0) {
            fprintf(stderr, "dhcpcd: no usable interface %s (%d)\n", interface, rc);

            return 1;
        }

        count = 1;
    }
    else {
        if (config_path == NULL)
            config_path = find_config();

        if (config_path == NULL) {
            const int rc = resolve_link("eth0", &links[0]);
            if (rc < 0) {
                fprintf(stderr, "dhcpcd: no usable interface eth0 (%d)\n", rc);

                return 1;
            }

            count = 1;
        }
        else {
            struct config config = {0};

            const int rc = load_config(config_path, &config);

            if (rc < 0) {
                fprintf(stderr, "dhcpcd: %s: %s\n", config_path, strerror(-rc));

                return 1;
            }

            log_line("dhcpcd: %s: %u interface(s)\n", config_path, config.count);

            if (collect_links(&config, links, &count, once) < 0)
                return 1;

            if (count == 0) {
                fprintf(stderr, "dhcpcd: %s: no interfaces with auto: yes\n",
                        config_path);

                return 1;
            }
        }
    }

    return serve(links, count, timeout, once) == 0 ? 0 : 1;
}
