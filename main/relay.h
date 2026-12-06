#pragma once

// Relays one TCP connection. The caller owns and closes both sockets.
void relay_streams(int client, int inverter);
