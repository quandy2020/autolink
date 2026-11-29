#ifndef AUTOLINK_TOOLS_BRIDGE_WEBSOCKET_TRANSPORT_H_
#define AUTOLINK_TOOLS_BRIDGE_WEBSOCKET_TRANSPORT_H_

#include <stddef.h>

#define AUTOLINK_BRIDGE_TOPIC_HEADER_SIZE 13u

#ifdef __cplusplus
extern "C" {
#endif

struct mg_connection;

// End an upgraded connection from its ready callback before reading frames.
void autolink_bridge_reject_ready(struct mg_connection* conn);

// Send one server frame with a deadline shared by its header and payload.
// Return its payload size, or -1 on a short write or error.
int autolink_bridge_write_frame(struct mg_connection* conn, int opcode,
                                const char* payload, size_t payload_len,
                                unsigned timeout_ms);

// Send one binary frame from a fixed topic header and a shared payload.
// Return the full frame payload size, or -1 on a short write or error.
int autolink_bridge_write_topic_frame(struct mg_connection* conn,
                                      const char* topic_header,
                                      const char* payload, size_t payload_len,
                                      unsigned timeout_ms);

#ifdef __cplusplus
}
#endif

#endif  // AUTOLINK_TOOLS_BRIDGE_WEBSOCKET_TRANSPORT_H_
