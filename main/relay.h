#pragma once

#include <stdatomic.h>
#include <stdint.h>

typedef enum {
    RELAY_CLIENT_CLOSED,
    RELAY_INVERTER_CLOSED,
    RELAY_NO_REPLY,
    RELAY_IDLE,
    RELAY_ERROR,
} relay_end_t;

// Relays one TCP connection until either side closes, the inverter stops
// answering, or the link goes idle. The caller owns and closes both sockets.
// last_reply_s receives relay_uptime_s() each time the inverter sends data.
relay_end_t relay_streams(int client, int inverter, atomic_uint *last_reply_s);

const char *relay_end_name(relay_end_t end);

unsigned relay_uptime_s(void);
