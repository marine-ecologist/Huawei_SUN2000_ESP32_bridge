#include "relay.h"

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/select.h>
#include <sys/socket.h>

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

void relay_streams(int client, int inverter)
{
    const int endpoints[] = {client, inverter};
    const int max_fd = client > inverter ? client : inverter;
    bool reading[] = {true, true};
    uint8_t buffer[1024];

    while (reading[0] || reading[1]) {
        fd_set ready;
        FD_ZERO(&ready);
        for (int i = 0; i < 2; i++) {
            if (reading[i]) {
                FD_SET(endpoints[i], &ready);
            }
        }

        // Home Assistant polls regularly. Release stale sessions after a USB
        // disconnect or when the inverter silently drops off its Wi-Fi.
        struct timeval idle = {.tv_sec = 120};
        int count = select(max_fd + 1, &ready, NULL, NULL, &idle);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return;
        }

        for (int i = 0; i < 2; i++) {
            if (!FD_ISSET(endpoints[i], &ready)) {
                continue;
            }
            ssize_t size = recv(endpoints[i], buffer, sizeof(buffer), 0);
            if (size < 0 && errno == EINTR) {
                continue;
            }
            if (size < 0) {
                return;
            }
            if (size == 0) {
                reading[i] = false;
                shutdown(endpoints[1 - i], SHUT_WR);
            } else if (!send_all(endpoints[1 - i], buffer, (size_t)size)) {
                return;
            }
        }
    }
}
