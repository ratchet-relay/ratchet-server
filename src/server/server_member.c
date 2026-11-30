#include "ratchet/server/server.h"
#include "server_state_internal.h"

rr_status_t rr_server_member_add(rr_server_t *srv, int32_t id, const char *host, uint16_t port,
                                 bool read_only)
{
	return rr_consensus_member_add(srv->consensus, id, host, port, read_only);
}

rr_status_t rr_server_member_promote(rr_server_t *srv, int32_t id)
{
	return rr_consensus_member_promote(srv->consensus, id);
}

rr_status_t rr_server_member_remove(rr_server_t *srv, int32_t id)
{
	return rr_consensus_member_remove(srv->consensus, id);
}

int rr_server_member_caught_up(const rr_server_t *srv, int32_t id)
{
	return rr_consensus_member_caught_up(srv->consensus, id);
}

size_t rr_server_members(const rr_server_t *srv, rr_consensus_member_t *out, size_t max)
{
	return rr_consensus_members(srv->consensus, out, max);
}
