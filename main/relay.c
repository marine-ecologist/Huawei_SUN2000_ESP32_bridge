#include "relay.h"

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>

// Home Assistant gives up on a request after 15 s. Wait slightly longer, then
// drop the session so that its next attempt gets a fresh inverter connection.
#ifndef REPLY_TIMEOUT_MS
#define REPLY_TIMEOUT_MS 20000
#endif

// No traffic in either direction.
#ifndef IDLE_TIMEOUT_MS
#define IDLE_TIMEOUT_MS 120000
#endif

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

unsigned relay_uptime_s(void)
{
    return (unsigned)(now_ms() / 1000);
}

const char *relay_end_name(relay_end_t end)
{
    switch (end) {
    case RELAY_CLIENT_CLOSED:
        return "client_closed";
    case RELAY_INVERTER_CLOSED:
        return "inverter_closed";
    case RELAY_NO_REPLY:
        return "inverter_no_reply";
    case RELAY_IDLE:
        return "idle";
    default:
        return "socket_error";
    }
}

static bool send_all(int socket_fd, const uint8_t *bytes, size_t length)
{
    while (length > 0) {
        ssize_t sent = send(socket_fd, bytes, length, 0);
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        if (sent <= 0) {
            return false;
        }
        bytes += sent;
        length -= (size_t)sent;
    }
    return true;
}

relay_end_t relay_streams(int client, int inverter, atomic_uint *last_reply_s)
{
    const int max_fd = client > inverter ? client : inverter;
    uint8_t buffer[1024];
    int64_t last_traffic = now_ms();
    int64_t waiting_since = 0;
    bool waiting = false;

    for (;;) {
        // While a request is outstanding, only an inverter reply moves the
        // deadline. Repeated polls must not keep a dead session alive.
        int64_t deadline = waiting ? waiting_since + REPLY_TIMEOUT_MS
                                   : last_traffic + IDLE_TIMEOUT_MS;
        int64_t left = deadline - now_ms();
        if (left <= 0) {
            return waiting ? RELAY_NO_REPLY : RELAY_IDLE;
        }
        struct timeval timeout = {
            .tv_sec = left / 1000,
            .tv_usec = (left % 1000) * 1000,
        };

        fd_set ready;
        FD_ZERO(&ready);
        FD_SET(client, &ready);
        FD_SET(inverter, &ready);
        int count = select(max_fd + 1, &ready, NULL, NULL, &timeout);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return RELAY_ERROR;
        }
        if (count == 0) {
            continue; // The deadline check above decides.
        }

        // Handle the inverter first so a reply that is already here counts.
        if (FD_ISSET(inverter, &ready)) {
            ssize_t size = recv(inverter, buffer, sizeof(buffer), 0);
            if (size == 0) {
                return RELAY_INVERTER_CLOSED;
            }
            if (size < 0 && errno != EINTR) {
                return RELAY_ERROR;
            }
            if (size > 0) {
                waiting = false;
                last_traffic = now_ms();
                atomic_store(last_reply_s, relay_uptime_s());
                if (!send_all(client, buffer, (size_t)size)) {
                    return RELAY_ERROR;
                }
            }
        }

        if (FD_ISSET(client, &ready)) {
            ssize_t size = recv(client, buffer, sizeof(buffer), 0);
            if (size == 0) {
                // Modbus TCP has no use for a half-open session. End it now
                // to free the inverter's only slot for the next client.
                return RELAY_CLIENT_CLOSED;
            }
            if (size < 0 && errno != EINTR) {
                return RELAY_ERROR;
            }
            if (size > 0) {
                last_traffic = now_ms();
                if (!waiting) {
                    waiting = true;
                    waiting_since = last_traffic;
                }
                if (!send_all(inverter, buffer, (size_t)size)) {
                    return RELAY_ERROR;
                }
            }
        }
    }
}
