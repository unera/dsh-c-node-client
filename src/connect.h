/**
 * Pairing and enrollment: turn a connection link (or a bare server address)
 * into a token saved into `credentials.yaml`, and the address into the
 * `server` key of the config.
 */
#ifndef CDSHNC_CONNECT_H
#define CDSHNC_CONNECT_H

#include <stddef.h>

/**
 * `target` is a pairing link (`https://host/dsh-nodes/pair?v=CODE`) or a server
 * address (enrollment: the request is shown in the admin panel, the client
 * waits for approval). `name` overrides the node name from the config.
 * Returns 0 on success, 1 on failure with a message in `err`.
 */
int connect_cmd(const char *target, const char *name, char *err, size_t errsz);

#endif
