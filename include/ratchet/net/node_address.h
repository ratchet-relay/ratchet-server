#ifndef RR_NET_NODE_ADDRESS_H
#define RR_NET_NODE_ADDRESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"

/*
 * The address of a node is the host and port in the URI SAN of its certificate:
 * spiffe://<domain>/node/<host>:<port>. The domain is not checked. A host is 1 to
 * RR_NODE_ADDRESS_HOST_MAX bytes of letters, digits, '.', '-' and '_', or an IPv6 address in brackets.
 * The brackets are not kept in host. A port is 1 to 65535 with no leading zero. The addresses
 * 0.0.0.0 and :: are refused. SPIFFE allows no longer URI than RR_SPIFFE_ID_MAX bytes.
 */

/* The longest host: the same limit as a CONFIG entry (RR_CONFIG_HOST_MAX), checked in the source. */
#define RR_NODE_ADDRESS_HOST_MAX 63u

/* True when uri is a node name. host has RR_NODE_ADDRESS_HOST_MAX + 1 bytes. */
bool rr_net_node_uri_parse(const char *uri, size_t len, char *host, uint16_t *port);

/*
 * True when uri is under the node name space: spiffe://<domain>/node/ followed by anything. A
 * client principal never has such a name, whether or not the rest is a valid address.
 */
bool rr_net_node_space(const char *uri, size_t len);

/*
 * Read the address of this node from the PEM certificate file. RR_ERR_IO when the file cannot be
 * read, RR_ERR_NOT_FOUND when it has no node name, RR_ERR_INVALID when it has more than one.
 */
rr_status_t rr_net_cert_node_address(const char *cert_path, char *host, uint16_t *port);

#endif
