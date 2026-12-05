/* shadnet-ping.c: speak shadNet's login handshake from plain C, to check a server and to pin the
 * protocol down before the runtime implements it. Development tool.
 *
 *   shadnet-ping <host> <port> <npid> <password> [title_id] [title_name]
 *                [--token CODE] [--create [--hold SECONDS]] [--join ROOM_ID] [--search]
 *
 * Connects (the server sends ServerInfo first), logs in (the account is made by `shadnet-sample
 * register` on a real shadNet; gvnet-server accepts any name), prints the account id and avatar the
 * reply carries, then optionally starts a matching context, creates a 2-slot room or searches for
 * rooms (to prove room-code lobby isolation), and sends Terminate. `--token` is the sign-in token,
 * which gvnet-server reads as its room-code lobby.
 *
 * Wire format (documentation/protocol.md): a 15-byte header - type u8, command u16 LE, size u32 LE,
 * packet id u64 LE - then the payload. Repeated strings use protobuf3 encoding, each request or reply
 * message preceded by its length as u32 LE. Only the fields this tool needs are encoded, and unknown
 * reply fields are skipped, so new server fields do not break it.
 * Build: cc -O2 -o shadnet-ping tools/shadnet-ping.c */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { PacketRequest = 0, PacketReply = 1, PacketNotification = 2, PacketServerInfo = 3 };
enum {
    CommandLogin = 0,
    CommandTerminate = 1,
    CommandContextStart = 100,
    CommandCreateRoom = 101,
    CommandJoinRoom = 102,
    CommandSearchRoom = 104,
};

static const char* error_name(int code) {
    switch (code) {
    case 0: return "NoError";
    case 1: return "Malformed";
    case 2: return "Invalid";
    case 3: return "InvalidInput";
    case 4: return "TooSoon";
    case 5: return "LoginError";
    case 6: return "LoginAlreadyLoggedIn";
    case 8: return "LoginInvalidPassword";
    case 10: return "CreationError";
    case 11: return "CreationExistingUsername";
    case 13: return "CreationExistingEmail";
    case 23: return "Unauthorized";
    case 24: return "DbFail";
    case 26: return "NotFound";
    case 27: return "Blocked";
    case 33: return "Unsupported";
    default: return "error";
    }
}

static int write_all(int fd, const void* data, size_t size) {
    const char* p = data;
    while (size) {
        const ssize_t n = write(fd, p, size);
        if (n <= 0) return -1;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void* data, size_t size) {
    char* p = data;
    while (size) {
        const ssize_t n = read(fd, p, size);
        if (n <= 0) return -1;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

/* One whole packet: 15-byte header, then the payload. */
typedef struct {
    int type, command, error;
    uint64_t packet_id;
    uint8_t payload[1 << 20];
    size_t size;
} Packet;

static int read_packet(int fd, Packet* out) {
    uint8_t header[15];
    if (read_all(fd, header, sizeof header)) return -1;
    out->type = header[0];
    out->command = header[1] | header[2] << 8;
    const uint32_t size = (uint32_t)header[3] | (uint32_t)header[4] << 8 | (uint32_t)header[5] << 16 |
                          (uint32_t)header[6] << 24;
    out->packet_id = 0;
    for (int i = 7; i < 15; ++i) out->packet_id |= (uint64_t)header[i] << ((i - 7) * 8);
    if (size < 15 || size > sizeof out->payload + 15) {
        fprintf(stderr, "bad packet size %u\n", size);
        return -1;
    }
    out->size = size - 15;
    return out->size ? read_all(fd, out->payload, out->size) : 0;
}

static void put_varint(uint8_t* buf, size_t* at, uint64_t value) {
    while (value >= 0x80) {
        buf[(*at)++] = (uint8_t)(value | 0x80);
        value >>= 7;
    }
    buf[(*at)++] = (uint8_t)value;
}

static void put_string(uint8_t* buf, size_t* at, int field, const char* text) {
    const size_t length = strlen(text);
    if (!length) return; /* proto3 omits empty fields */
    put_varint(buf, at, (uint64_t)field << 3 | 2);
    put_varint(buf, at, length);
    memcpy(buf + *at, text, length);
    *at += length;
}

static void put_varint_field(uint8_t* buf, size_t* at, int field, uint64_t value) {
    if (!value) return; /* proto3 omits zero fields */
    put_varint(buf, at, (uint64_t)field << 3 | 0);
    put_varint(buf, at, value);
}

/* Add a proto blob (u32 length, then the message) to a request payload. */
static size_t append_blob(uint8_t* payload, const uint8_t* message, size_t size) {
    payload[0] = (uint8_t)(size);
    payload[1] = (uint8_t)(size >> 8);
    payload[2] = (uint8_t)(size >> 16);
    payload[3] = (uint8_t)(size >> 24);
    memcpy(payload + 4, message, size);
    return size + 4;
}

static int send_request(int fd, int command, uint64_t packet_id, const uint8_t* payload, size_t size) {
    uint8_t header[15];
    const uint32_t total = (uint32_t)(15 + size);
    header[0] = PacketRequest;
    header[1] = (uint8_t)command;
    header[2] = (uint8_t)(command >> 8);
    header[3] = (uint8_t)total;
    header[4] = (uint8_t)(total >> 8);
    header[5] = (uint8_t)(total >> 16);
    header[6] = (uint8_t)(total >> 24);
    for (int i = 0; i < 8; ++i) header[7 + i] = (uint8_t)(packet_id >> (i * 8));
    if (write_all(fd, header, sizeof header)) return -1;
    return size ? write_all(fd, payload, size) : 0;
}

/* Waits for the reply to `packet_id`, skipping notifications. */
static int wait_reply(int fd, uint64_t packet_id, Packet* out) {
    for (int i = 0; i < 64; ++i) {
        if (read_packet(fd, out)) return -1;
        if (out->type == PacketNotification) {
            printf("notification %d (%zu bytes)\n", out->command, out->size);
            continue;
        }
        if (out->type != PacketReply || out->packet_id != packet_id) {
            fprintf(stderr, "unexpected packet type %d id %llu\n", out->type,
                    (unsigned long long)out->packet_id);
            return -1;
        }
        /* The reply's first payload byte is the error code, present even when empty. */
        out->error = out->size ? out->payload[0] : 0;
        if (out->size) {
            memmove(out->payload, out->payload + 1, --out->size);
        }
        return 0;
    }
    return -1;
}

/* Sends a request whose payload is one proto blob (the request messages here are one field or two:
 * a small buffer is enough). */
static int send_blob_request(int fd, int command, uint64_t packet_id, const uint8_t* message,
                             size_t size) {
    uint8_t payload[1200];
    if (size + 4 > sizeof payload) return -1;
    const size_t n = append_blob(payload, message, size);
    return send_request(fd, command, packet_id, payload, n);
}

static int get_varint(const uint8_t* p, size_t size, size_t* at, uint64_t* out) {
    uint64_t value = 0;
    int shift = 0;
    uint8_t byte;
    do {
        if (*at >= size || shift > 63) return -1;
        byte = p[(*at)++];
        value |= (uint64_t)(byte & 0x7f) << shift;
        shift += 7;
    } while (byte & 0x80);
    *out = value;
    return 0;
}

/* One protobuf field. `value` for wire type 0, `data`/`length` for wire type 2. */
typedef struct {
    int field, wire;
    uint64_t value;
    const uint8_t* data;
    size_t length;
} Field;

static int next_field(const uint8_t* p, size_t size, size_t* at, Field* out) {
    uint64_t key;
    if (*at >= size || get_varint(p, size, at, &key)) return -1;
    out->field = (int)(key >> 3);
    out->wire = (int)(key & 7);
    out->value = 0;
    out->data = NULL;
    out->length = 0;
    if (out->wire == 0) return get_varint(p, size, at, &out->value);
    if (out->wire == 2) {
        uint64_t len;
        if (get_varint(p, size, at, &len) || len > size - *at) return -1;
        out->data = p + *at;
        out->length = (size_t)len;
        *at += (size_t)len;
        return 0;
    }
    if (out->wire == 5) { *at += 4; return *at <= size ? 0 : -1; }
    if (out->wire == 1) { *at += 8; return *at <= size ? 0 : -1; }
    return -1;
}

/* The reply body is a blob: u32 length, then the message. */
static void unwrap_blob(const uint8_t** p, size_t* size) {
    if (*size >= 4) {
        const size_t blob = (size_t)(*p)[0] | (size_t)(*p)[1] << 8 | (size_t)(*p)[2] << 16 |
                            (size_t)(*p)[3] << 24;
        if (blob <= *size - 4) {
            *p += 4;
            *size = blob;
        }
    }
}

static void print_create_reply(const uint8_t* p, size_t size) {
    unwrap_blob(&p, &size);
    size_t at = 0;
    Field f;
    while (at < size && !next_field(p, size, &at, &f)) {
        if (f.field == 1 && f.wire == 0) printf("create: room_id=%llu\n", (unsigned long long)f.value);
    }
}

static void print_search_reply(const uint8_t* p, size_t size) {
    unwrap_blob(&p, &size);
    size_t at = 0;
    int rooms = 0;
    int total = -1;
    Field f;
    printf("search:");
    while (at < size && !next_field(p, size, &at, &f)) {
        if (f.field == 1 && f.wire == 2) {
            ++rooms;
            size_t sub = 0;
            Field g;
            while (sub < f.length && !next_field(f.data, f.length, &sub, &g)) {
                if (g.field == 7 && g.wire == 0)
                    printf(" room=%llu", (unsigned long long)g.value);
            }
        } else if (f.field == 3 && f.wire == 0) {
            total = (int)f.value;
        }
    }
    if (total < 0) total = rooms;
    printf(" %d room(s), range_total=%d\n", rooms, total);
}

/* Prints the two LoginReply fields worth reporting: avatar_url (1, string) and user_id (2, varint).
 * Everything else is skipped by wire type, so a newer server's extra fields do not break it. */
static void print_login_reply(const uint8_t* p, size_t size) {
    /* The payload is a proto blob: a u32 length, then the message (protocol.md). */
    if (size >= 4) {
        const size_t blob = (size_t)p[0] | (size_t)p[1] << 8 | (size_t)p[2] << 16 | (size_t)p[3] << 24;
        if (blob <= size - 4) {
            p += 4;
            size = blob;
        }
    }
    size_t at = 0;
    char avatar[512] = "";
    uint64_t user_id = 0;
    while (at < size) {
        uint64_t key = 0;
        int shift = 0;
        uint8_t byte;
        do {
            if (at >= size) return;
            byte = p[at++];
            key |= (uint64_t)(byte & 0x7f) << shift;
            shift += 7;
        } while (byte & 0x80);
        const int field = (int)(key >> 3), wire = (int)(key & 7);
        if (wire == 0) {
            uint64_t value = 0;
            shift = 0;
            do {
                if (at >= size) return;
                byte = p[at++];
                value |= (uint64_t)(byte & 0x7f) << shift;
                shift += 7;
            } while (byte & 0x80);
            if (field == 2) user_id = value;
        } else if (wire == 2) {
            uint64_t length = 0;
            shift = 0;
            do {
                if (at >= size) return;
                byte = p[at++];
                length |= (uint64_t)(byte & 0x7f) << shift;
                shift += 7;
            } while (byte & 0x80);
            if (field == 1 && length < sizeof avatar && length <= size - at) {
                memcpy(avatar, p + at, (size_t)length);
                avatar[length] = 0;
            }
            if (length > size - at) return;
            at += (size_t)length;
        } else if (wire == 5) {
            at += 4;
        } else if (wire == 1) {
            at += 8;
        } else {
            return;
        }
        if (at > size) return;
    }
    printf("login reply: user_id=%llu avatar=\"%s\"\n", (unsigned long long)user_id, avatar);
}

int main(int argc, char** argv) {
    const char* token = "";
    const char* positional[8];
    int npos = 0, create = 0, search = 0, hold = 0;
    unsigned long long join_id = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--token") && i + 1 < argc) {
            token = argv[++i];
        } else if (!strcmp(argv[i], "--join") && i + 1 < argc) {
            join_id = strtoull(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--create")) {
            create = 1;
        } else if (!strcmp(argv[i], "--search")) {
            search = 1;
        } else if (!strcmp(argv[i], "--hold") && i + 1 < argc) {
            hold = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            npos = 0;
            break;
        } else if (npos < (int)(sizeof positional / sizeof positional[0])) {
            positional[npos++] = argv[i];
        }
    }
    if (npos < 4) {
        fprintf(stderr,
                "usage: %s <host> <port> <npid> <password> [title_id] [title_name]\n"
                "          [--token CODE] [--create [--hold SECONDS]] [--join ROOM_ID] [--search]\n",
                argv[0]);
        return 2;
    }
    const char* host = positional[0];
    const char* port = positional[1];
    const char* npid = positional[2];
    const char* password = positional[3];

    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM};
    struct addrinfo* addresses = NULL;
    if (getaddrinfo(host, port, &hints, &addresses)) {
        fprintf(stderr, "cannot resolve %s:%s\n", host, port);
        return 1;
    }
    int fd = -1;
    for (struct addrinfo* a = addresses; a && fd < 0; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd >= 0 && connect(fd, a->ai_addr, a->ai_addrlen)) {
            close(fd);
            fd = -1;
        }
    }
    freeaddrinfo(addresses);
    if (fd < 0) {
        fprintf(stderr, "cannot connect to %s:%s: %s\n", host, port, strerror(errno));
        return 1;
    }
    Packet packet;
    if (read_packet(fd, &packet) || packet.type != PacketServerInfo) {
        fprintf(stderr, "no ServerInfo handshake\n");
        return 1;
    }
    const uint32_t version = packet.size >= 4
                                 ? (uint32_t)packet.payload[0] | (uint32_t)packet.payload[1] << 8 |
                                       (uint32_t)packet.payload[2] << 16 | (uint32_t)packet.payload[3] << 24
                                 : 0;
    printf("connected to %s:%s, protocol v%u\n", host, port, version);
    if (version != 1) {
        fprintf(stderr, "unsupported protocol version\n");
        return 1;
    }

    uint8_t message[1024];
    size_t length = 0;
    put_string(message, &length, 1, npid);
    put_string(message, &length, 2, password);
    put_string(message, &length, 3, token);
    put_string(message, &length, 4, npos > 4 ? positional[4] : "CUSA18683");
    put_string(message, &length, 5,
               npos > 5 ? positional[5] : "MOBILE SUIT GUNDAM EXTREME VS. MAXIBOOST ON");
    uint8_t payload[1200];
    const size_t payload_size = append_blob(payload, message, length);
    if (send_request(fd, CommandLogin, 1, payload, payload_size) || wait_reply(fd, 1, &packet)) {
        fprintf(stderr, "login request failed\n");
        return 1;
    }
    printf("login: %s (%d)\n", error_name(packet.error), packet.error);
    if (packet.error == 0) {
        print_login_reply(packet.payload, packet.size);
        uint64_t pid = 2;
        if (create || search || join_id) {
            uint8_t msg[64];
            size_t len = 0;
            put_varint_field(msg, &len, 1, 1); /* ContextStartRequest.ctx_id */
            if (send_blob_request(fd, CommandContextStart, pid, msg, len) ||
                wait_reply(fd, pid, &packet)) {
                fprintf(stderr, "ContextStart failed\n");
                close(fd);
                return 1;
            }
            ++pid;
            printf("context: %s (%d)\n", error_name(packet.error), packet.error);
        }
        if (join_id) {
            uint8_t msg[64];
            size_t len = 0;
            put_varint_field(msg, &len, 1, join_id); /* JoinRoomRequest.room_id */
            if (send_blob_request(fd, CommandJoinRoom, pid, msg, len) ||
                wait_reply(fd, pid, &packet)) {
                fprintf(stderr, "JoinRoom failed\n");
                close(fd);
                return 1;
            }
            printf("join %llu: %s (%d)\n", join_id, error_name(packet.error), packet.error);
            ++pid;
        }
        if (search) {
            uint8_t msg[64];
            size_t len = 0;
            put_varint_field(msg, &len, 1, 1);  /* world_id */
            put_varint_field(msg, &len, 3, 1);  /* range_filter_start */
            put_varint_field(msg, &len, 4, 20); /* range_filter_max */
            if (send_blob_request(fd, CommandSearchRoom, pid, msg, len) ||
                wait_reply(fd, pid, &packet)) {
                fprintf(stderr, "SearchRoom failed\n");
                close(fd);
                return 1;
            }
            printf("search: %s (%d)\n", error_name(packet.error), packet.error);
            if (packet.error == 0) print_search_reply(packet.payload, packet.size);
            ++pid;
        }
        if (create) {
            uint8_t msg[64];
            size_t len = 0;
            put_varint_field(msg, &len, 2, 2); /* CreateRoomRequest.max_slots */
            put_varint_field(msg, &len, 4, 1); /* world_id */
            if (send_blob_request(fd, CommandCreateRoom, pid, msg, len) ||
                wait_reply(fd, pid, &packet)) {
                fprintf(stderr, "CreateRoom failed\n");
                close(fd);
                return 1;
            }
            printf("create: %s (%d)\n", error_name(packet.error), packet.error);
            if (packet.error == 0) print_create_reply(packet.payload, packet.size);
            ++pid;
            if (hold > 0) {
                printf("holding the room for %d seconds...\n", hold);
                sleep((unsigned)hold);
            }
        }
        send_request(fd, CommandTerminate, pid, NULL, 0);
        wait_reply(fd, pid, &packet);
        printf("terminated: %s\n", error_name(packet.error));
    }
    close(fd);
    return packet.error ? 1 : 0;
}
