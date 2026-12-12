/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "net_peers_internal.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/frame.h"
#include "ratchet/net/net_stats.h"
#include "ratchet/platform/clock.h"

/* Frames or messages one pass handles before it polls again, so a busy link cannot starve itself.
 */
#define PASS_BUDGET 64u
#define BLOCKED_POLL_MS 5u

typedef struct io {
	rr_net_link_t *l;
	rr_net_conn_t *c;
	rr_net_peers_t *p;

	uint8_t hdr[RR_NET_FRAME_HEADER_BYTES];
	size_t hdr_have;
	bool have_hdr;
	rr_net_frame_header_t fh;
	rr_net_in_t *in; /* the message being read */
	size_t body_have;
	rr_net_in_t *ready; /* a whole message that waits for room in the received queue */

	rr_net_out_t *cur; /* the message being written */
	size_t cur_off;    /* bytes of the current frame already written */
	size_t frag_pos;   /* body bytes of cur before the current fragment */
	size_t chunk;      /* body bytes in the current frame */
	size_t pre_len;    /* bytes of pre to write before the chunk */
	uint8_t pre[RR_NET_FRAME_HEADER_BYTES + RR_NET_FRAG_PREFIX_MAX];

	uint8_t *assembled; /* the message that fragments are building */
	uint32_t asm_group;
	size_t asm_total;
	size_t asm_have;

	uint64_t last_rx_us;
	bool want_r;
	bool want_w;
	bool more;  /* a budget ran out: poll without waiting */
	bool heard; /* the link received data */
} io_t;

static rr_net_out_t *pop_out(rr_net_link_t *l)
{
	rr_net_out_t *o = NULL;

	if (rr_mutex_lock(&l->mu) != RR_OK) {
		return NULL;
	}

	o = l->out_head;

	if (o != NULL) {
		l->out_head = o->next;

		if (l->out_head == NULL) {
			l->out_tail = NULL;
		}

		l->out_bytes -= o->len;
	}

	rr_status_t st = rr_mutex_unlock(&l->mu);

	RR_UNUSED(st);
	return o;
}

/* Set up the frame that starts at io->frag_pos of the current message. */
static void begin_frame(io_t *io)
{
	const rr_net_out_t *o = io->cur;

	io->cur_off = 0;

	if (!o->frag) {
		io->pre_len = 0;
		io->chunk = o->len;
		return;
	}

	size_t left = o->len - io->frag_pos;
	uint8_t prefix[RR_NET_FRAG_PREFIX_MAX];
	size_t prefix_len = 1;

	io->chunk = left < io->p->frame_bytes ? left : io->p->frame_bytes;
	prefix[0] =
	    (uint8_t) (io->frag_pos == 0 ? RR_NET_FRAG_FIRST
		                             : (io->chunk == left ? RR_NET_FRAG_LAST : RR_NET_FRAG_MORE));

	if (io->frag_pos == 0) {
		rr_put_le32(prefix + 1, (uint32_t) o->len);
		prefix_len = RR_NET_FRAG_PREFIX_MAX;
	}

	rr_net_frame_header_encode2(io->pre, o->group_id, RR_NET_FRAME_FRAGMENT, prefix,
	                            (uint32_t) prefix_len, o->data + io->frag_pos,
	                            (uint32_t) io->chunk);
	memcpy(io->pre + RR_NET_FRAME_HEADER_BYTES, prefix, prefix_len);
	io->pre_len = RR_NET_FRAME_HEADER_BYTES + prefix_len;
}

/* The frame is written: go to the next fragment or drop the message. */
static void end_frame(io_t *io)
{
	RR_NET_COUNT_FRAME(io->pre_len + io->chunk, io->cur->frag);

	if (io->cur->frag && io->frag_pos + io->chunk < io->cur->len) {
		io->frag_pos += io->chunk;
		begin_frame(io);
		return;
	}

	rr_free(io->cur);
	io->cur = NULL;
}

/* False when the link failed. */
static bool pump_write(io_t *io)
{
	for (unsigned budget = 0; budget < PASS_BUDGET; budget++) {
		if (io->cur == NULL) {
			io->cur = pop_out(io->l);
			io->frag_pos = 0;

			if (io->cur == NULL) {
				return true;
			}

			begin_frame(io);
		}

		size_t off = io->cur_off;
		const uint8_t *src =
		    off < io->pre_len ? io->pre + off : io->cur->data + io->frag_pos + (off - io->pre_len);
		size_t want = off < io->pre_len ? io->pre_len - off : io->pre_len + io->chunk - off;
		size_t n = 0;
		rr_net_io_t r = rr_net_conn_write(io->c, src, want, &n);

		if (r == RR_NET_IO_CLOSED) {
			return false;
		}

		if (r != RR_NET_IO_DONE) {
			io->want_w = io->want_w || r == RR_NET_IO_WANT_WRITE;
			io->want_r = io->want_r || r == RR_NET_IO_WANT_READ;
			return true;
		}

		io->cur_off += n;

		if (io->cur_off == io->pre_len + io->chunk) {
			end_frame(io);
		}
	}

	io->more = true;
	return true;
}

static bool start_body(io_t *io)
{
	io->in = RR_NEW(RR_MEM_NET, rr_net_in_t);

	if (io->in == NULL) {
		return false;
	}

	io->in->body_len = io->fh.body_len;
	io->in->group_id = io->fh.group_id;
	io->in->body = rr_alloc(RR_MEM_NET, io->fh.body_len == 0 ? 1 : io->fh.body_len);
	io->in->from = io->l->id;
	io->body_have = 0;
	io->have_hdr = true;

	if (io->in->body == NULL) {
		RR_LOG_WARN("cannot buffer a message from node %d: out of memory", (int) io->l->id);
		return false;
	}

	return true;
}

static void frame_done(io_t *io)
{
	io->have_hdr = false;
	io->hdr_have = 0;
}

/* Add the chunk of one fragment. A message that is complete becomes io->ready. */
static bool take_fragment(io_t *io)
{
	const uint8_t *body = io->in->body;
	size_t len = io->in->body_len;
	size_t off = 1;
	uint8_t marker = len > 0 ? body[0] : 0;

	if (marker == RR_NET_FRAG_FIRST && io->assembled == NULL && len > RR_NET_FRAG_PREFIX_MAX) {
		uint32_t total = rr_get_le32(body + 1);

		off = RR_NET_FRAG_PREFIX_MAX;

		if (total == 0 || total > RR_NET_FRAME_MAX_BODY) {
			return false;
		}

		io->assembled = rr_alloc(RR_MEM_NET, total);
		io->asm_group = io->fh.group_id;
		io->asm_total = total;
		io->asm_have = 0;

		if (io->assembled == NULL) {
			RR_LOG_WARN("cannot buffer a message from node %d: out of memory", (int) io->l->id);
			return false;
		}
	} else if ((marker != RR_NET_FRAG_MORE && marker != RR_NET_FRAG_LAST) ||
	           io->assembled == NULL || len <= off || io->fh.group_id != io->asm_group) {
		return false;
	}

	if (len - off > io->asm_total - io->asm_have) {
		return false;
	}

	memcpy(io->assembled + io->asm_have, body + off, len - off);
	io->asm_have += len - off;
	atomic_fetch_add(&io->l->frag_seen, 1);
	rr_net_in_free(io->in);
	io->in = NULL;
	frame_done(io);

	if (marker != RR_NET_FRAG_LAST) {
		return true;
	}

	rr_net_in_t *item = io->asm_have == io->asm_total ? RR_NEW(RR_MEM_NET, rr_net_in_t) : NULL;

	if (item == NULL) {
		return false;
	}

	item->type = RR_NET_FRAME_CONSENSUS;
	item->group_id = io->asm_group;
	item->body = io->assembled;
	item->body_len = io->asm_total;
	item->from = io->l->id;
	io->assembled = NULL;

	if (rr_net_msg_decode(item->body, item->body_len, &item->decoded) != RR_OK) {
		rr_net_in_free(item);
		return false;
	}

	io->ready = item;
	return true;
}

/* The body is complete: check it and decode it. False on a protocol violation. */
static bool finish_frame(io_t *io)
{
	rr_net_in_t *in = io->in;

	if (rr_net_frame_check(io->hdr, in->body, in->body_len) == RR_OK &&
	    io->fh.type == RR_NET_FRAME_FRAGMENT) {
		if (take_fragment(io)) {
			return true;
		}

		RR_LOG_WARN("closing the link to node %d: bad fragment", (int) io->l->id);
		return false;
	}

	bool aux = rr_net_frame_is_aux(io->fh.type);

	if (io->assembled != NULL || rr_net_frame_check(io->hdr, in->body, in->body_len) != RR_OK ||
	    (!aux && (io->fh.type != RR_NET_FRAME_CONSENSUS ||
	              rr_net_msg_decode(in->body, in->body_len, &in->decoded) != RR_OK))) {
		RR_LOG_WARN("closing the link to node %d: bad frame", (int) io->l->id);
		return false;
	}

	in->type = io->fh.type;
	io->ready = in;
	io->in = NULL;
	io->have_hdr = false;
	io->hdr_have = 0;
	return true;
}

/* One step of the read side. Returns 0 to stop the pass, 1 to go on, -1 when the link failed. */
static int read_step(io_t *io)
{
	size_t n = 0;
	uint8_t *dst = io->have_hdr ? io->in->body + io->body_have : io->hdr + io->hdr_have;
	size_t want =
	    io->have_hdr ? io->in->body_len - io->body_have : RR_NET_FRAME_HEADER_BYTES - io->hdr_have;
	rr_net_io_t r = want == 0 ? RR_NET_IO_DONE : rr_net_conn_read(io->c, dst, want, &n);

	if (r == RR_NET_IO_CLOSED) {
		return -1;
	}

	if (r != RR_NET_IO_DONE) {
		io->want_r = io->want_r || r == RR_NET_IO_WANT_READ;
		io->want_w = io->want_w || r == RR_NET_IO_WANT_WRITE;
		return 0;
	}

	if (n > 0) {
		io->heard = true;

		if (rr_clock_monotonic_us(&io->last_rx_us) != RR_OK) {
			return -1;
		}
	}

	if (io->have_hdr) {
		io->body_have += n;
		return io->body_have == io->in->body_len ? (finish_frame(io) ? 1 : -1) : 1;
	}

	io->hdr_have += n;

	if (io->hdr_have < RR_NET_FRAME_HEADER_BYTES) {
		return 1;
	}

	if (rr_net_frame_header_decode(io->hdr, &io->fh) != RR_OK) {
		RR_LOG_WARN("closing the link to node %d: bad frame header", (int) io->l->id);
		return -1;
	}

	return start_body(io) ? 1 : -1;
}

static bool pump_read(io_t *io)
{
	for (unsigned budget = 0; budget < PASS_BUDGET; budget++) {
		if (io->ready != NULL) {
			if (!rr_net_inbound_push(io->p, io->ready)) {
				return true;
			}

			io->ready = NULL;
		}

		int s = read_step(io);

		if (s < 0) {
			return false;
		}

		if (s == 0) {
			return true;
		}
	}

	io->more = true;
	return true;
}

static void set_up(rr_net_link_t *l, bool up)
{
	if (rr_mutex_lock(&l->mu) != RR_OK) {
		return;
	}

	l->up = up;

	if (!up) {
		rr_net_out_free_all(l);
	}

	rr_status_t st = rr_mutex_unlock(&l->mu);

	RR_UNUSED(st);
}

static bool idle_too_long(const io_t *io)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) != RR_OK) {
		return true;
	}

	return now - io->last_rx_us > (uint64_t) RR_NET_IDLE_MS * 1000u;
}

bool rr_net_link_serve(rr_net_link_t *l, rr_net_conn_t *conn)
{
	io_t io;

	memset(&io, 0, sizeof(io));
	io.l = l;
	io.c = conn;
	io.p = l->owner;

	if (rr_clock_monotonic_us(&io.last_rx_us) != RR_OK) {
		rr_net_conn_free(conn);
		return false;
	}

	atomic_store(&l->kill, false);
	atomic_store(&l->peer_fresh, conn->peer_fresh);
	atomic_store(&l->fresh_unreported, conn->peer_fresh);
	rr_wakeup_drain(&l->wake);
	set_up(l, true);
	RR_LOG_INFO("link to node %d is up", (int) l->id);

	for (;;) {
		rr_wait_result_t res;
		uint32_t timeout;

		if (atomic_load(&io.p->stopping) || atomic_load(&l->kill) || atomic_load(&l->removed)) {
			break;
		}

		io.want_r = io.want_w = io.more = false;

		if (!pump_write(&io) || !pump_read(&io)) {
			break;
		}

		if (idle_too_long(&io)) {
			RR_LOG_WARN("closing the link to node %d: nothing received for %u ms", (int) l->id,
			            (unsigned) RR_NET_IDLE_MS);
			break;
		}

		timeout = io.more ? 0 : (io.ready != NULL ? BLOCKED_POLL_MS : RR_NET_POLL_MS);

		if (rr_socket_wait(&conn->sock, &l->wake, io.want_r && io.ready == NULL, io.want_w, timeout,
		                   &res) != RR_OK) {
			break;
		}

		if (res.woken) {
			rr_wakeup_drain(&l->wake);
		}

		if (res.hangup && !res.readable) {
			break;
		}
	}

	set_up(l, false);
	RR_LOG_INFO("link to node %d is down", (int) l->id);
	rr_free(io.cur);
	rr_free(io.assembled);
	rr_net_in_free(io.in);
	rr_net_in_free(io.ready);
	rr_net_conn_free(conn);
	return io.heard;
}
