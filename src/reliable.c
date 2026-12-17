#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <stddef.h>
#include <assert.h>
#include <poll.h>
#include <errno.h>
#include <time.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <netinet/in.h>

#include "rlib.h"


#define ACK_LEN     8		/* Size of an Ack-only packet */
#define HDR_LEN     12		/* Size of a Data packet header */
#define MAX_PAYLOAD 500		/* Largest payload a Data packet can carry */
#define MAX_SILENT  20		/* Give up after this many retransmissions
				 * with nothing heard from the other side */

/* One slot of the sender's window: a Data packet that has been sent
 * but not yet acknowledged. */
struct send_slot {
  packet_t pkt;			/* Packet in host order except cksum */
  uint16_t len;			/* Total length (header + payload) */
  struct timespec sent;		/* Time of the last (re)transmission */
  int valid;
};

/* One slot of the receiver's window: a Data packet that has been
 * received but not yet handed to conn_output. */
struct recv_slot {
  packet_t pkt;
  uint16_t len;
  int valid;
};

struct reliable_state {
  rel_t *next;			/* Linked list for traversing all connections */
  rel_t **prev;

  conn_t *c;			/* This is the connection object */

  int window;			/* SWS == RWS == cc->window */
  int timeout;			/* Retransmission timeout in ms */

  /* Sender side */
  uint32_t snd_una;		/* Oldest seqno not yet acknowledged */
  uint32_t snd_nxt;		/* Seqno to give the next new packet */
  uint32_t small_seq;		/* Seqno of the last short packet sent (Nagle) */
  struct send_slot *sbuf;	/* window slots, indexed by seqno % window */
  char pend[MAX_PAYLOAD];	/* Input read but not yet put in a packet */
  int pend_len;
  int read_eof;			/* conn_input returned -1 */
  int eof_sent;			/* Our EOF packet has been queued */
  int silent;			/* Retransmissions since we last heard
				 * anything from the other side */

  /* Receiver side */
  uint32_t rcv_nxt;		/* Next in-order seqno expected (= ackno) */
  struct recv_slot *rbuf;	/* window slots, indexed by seqno % window */
  int recv_eof;			/* Peer's EOF has been passed to conn_output */

  /* Connection teardown */
  int closing;			/* Done; lingering before rel_destroy */
  struct timespec close_time;
};
rel_t *rel_list;


static long
ms_since (const struct timespec *t)
{
  struct timespec now;
  clock_gettime (CLOCK_MONOTONIC, &now);
  return (now.tv_sec - t->tv_sec) * 1000
    + (now.tv_nsec - t->tv_nsec) / 1000000;
}

/* Checks that a received packet is well formed and not corrupted.
 * n is the number of bytes the network actually delivered. */
static int
pkt_ok (packet_t *pkt, size_t n)
{
  uint16_t len, sum;
  int ok;

  if (n < ACK_LEN)
    return 0;
  len = ntohs (pkt->len);
  /* Truncated packets, impossible lengths and Ack/Data in-betweens */
  if (len > n || len > sizeof (packet_t) || (len != ACK_LEN && len < HDR_LEN))
    return 0;

  sum = pkt->cksum;
  pkt->cksum = 0;
  ok = cksum (pkt, len) == sum;
  pkt->cksum = sum;
  return ok;
}

static void
send_ack (rel_t *r)
{
  struct ack_packet ack;

  ack.len = htons (ACK_LEN);
  ack.ackno = htonl (r->rcv_nxt);
  ack.cksum = 0;
  ack.cksum = cksum (&ack, ACK_LEN);
  conn_sendpkt (r->c, (packet_t *) &ack, ACK_LEN);
}

/* (Re)transmits the packet in a send slot, piggybacking our current
 * ackno on it. */
static void
send_slot (rel_t *r, struct send_slot *s)
{
  packet_t pkt;

  memcpy (&pkt, &s->pkt, s->len);
  pkt.len = htons (s->len);
  pkt.ackno = htonl (r->rcv_nxt);
  pkt.seqno = htonl (s->pkt.seqno);
  pkt.cksum = 0;
  pkt.cksum = cksum (&pkt, s->len);
  conn_sendpkt (r->c, &pkt, s->len);
  clock_gettime (CLOCK_MONOTONIC, &s->sent);
}

/* Puts n bytes of payload into a new packet and sends it.  The caller
 * must check that the window has room. */
static void
send_new (rel_t *r, const char *data, int n)
{
  uint32_t seq = r->snd_nxt++;
  struct send_slot *s = &r->sbuf[seq % r->window];

  assert (!s->valid);
  s->pkt.seqno = seq;
  if (n > 0)
    memcpy (s->pkt.data, data, n);
  s->len = HDR_LEN + n;
  s->valid = 1;
  if (n > 0 && n < MAX_PAYLOAD)
    r->small_seq = seq;
  send_slot (r, s);
}

static int
window_open (rel_t *r)
{
  return r->snd_nxt - r->snd_una < (uint32_t) r->window;
}

/* Nagle: is a short Data packet still waiting for its ack? */
static int
small_outstanding (rel_t *r)
{
  return r->small_seq != 0 && r->small_seq >= r->snd_una;
}

/* Starts the linger period once both directions are finished. */
static void
check_done (rel_t *r)
{
  if (!r->closing && r->read_eof && r->eof_sent && r->pend_len == 0
      && r->recv_eof && r->snd_una == r->snd_nxt) {
    r->closing = 1;
    clock_gettime (CLOCK_MONOTONIC, &r->close_time);
  }
}

/* Processes a cumulative ackno from the other side. */
static void
handle_ack (rel_t *r, uint32_t ackno)
{
  if (ackno <= r->snd_una || ackno > r->snd_nxt)
    return;
  for (; r->snd_una < ackno; r->snd_una++)
    r->sbuf[r->snd_una % r->window].valid = 0;
}

/* Hands buffered in-order packets to conn_output while there is room.
 * Returns 1 if rcv_nxt advanced. */
static int
deliver (rel_t *r)
{
  int progress = 0;
  struct recv_slot *s;

  while ((s = &r->rbuf[r->rcv_nxt % r->window])->valid) {
    int n = s->len - HDR_LEN;
    if (n == 0) {
      if (!r->recv_eof) {
	conn_output (r->c, NULL, 0);
	r->recv_eof = 1;
      }
    }
    else {
      /* Flow control: leave it unacknowledged until output drains */
      if (conn_bufspace (r->c) < (size_t) n)
	break;
      conn_output (r->c, s->pkt.data, n);
    }
    s->valid = 0;
    r->rcv_nxt++;
    progress = 1;
  }
  return progress;
}


/* Creates a new reliable protocol session, returns NULL on failure.
 * Exactly one of c and ss should be NULL.  (ss is NULL when called
 * from rlib.c, while c is NULL when this function is called from
 * rel_demux.) */
rel_t *
rel_create (conn_t *c, const struct sockaddr_storage *ss,
	    const struct config_common *cc)
{
  rel_t *r;

  r = xmalloc (sizeof (*r));
  memset (r, 0, sizeof (*r));

  if (!c) {
    c = conn_create (r, ss);
    if (!c) {
      free (r);
      return NULL;
    }
  }

  r->c = c;
  r->next = rel_list;
  r->prev = &rel_list;
  if (rel_list)
    rel_list->prev = &r->next;
  rel_list = r;

  r->window = cc->window;
  r->timeout = cc->timeout;
  r->snd_una = r->snd_nxt = 1;
  r->rcv_nxt = 1;
  r->sbuf = xmalloc (r->window * sizeof (*r->sbuf));
  memset (r->sbuf, 0, r->window * sizeof (*r->sbuf));
  r->rbuf = xmalloc (r->window * sizeof (*r->rbuf));
  memset (r->rbuf, 0, r->window * sizeof (*r->rbuf));

  return r;
}

void
rel_destroy (rel_t *r)
{
  if (r->next)
    r->next->prev = r->prev;
  *r->prev = r->next;
  conn_destroy (r->c);

  free (r->sbuf);
  free (r->rbuf);
  free (r);
}


/* Server mode (-s), where one process demultiplexes many clients, is
 * not implemented.  The library still needs the symbol to link. */
void
rel_demux (const struct config_common *cc,
	   const struct sockaddr_storage *ss,
	   packet_t *pkt, size_t len)
{
  (void) cc;
  (void) ss;
  (void) pkt;
  (void) len;
}

void
rel_recvpkt (rel_t *r, packet_t *pkt, size_t n)
{
  uint16_t len;
  uint32_t seq;
  struct recv_slot *s;

  if (!pkt_ok (pkt, n))
    return;			/* Corrupted or malformed: drop silently */
  len = ntohs (pkt->len);

  /* The other side is alive */
  r->silent = 0;
  if (r->closing)
    clock_gettime (CLOCK_MONOTONIC, &r->close_time);

  /* Both Ack and Data packets carry a cumulative ackno */
  handle_ack (r, ntohl (pkt->ackno));

  if (len >= HDR_LEN) {
    seq = ntohl (pkt->seqno);
    if (seq >= r->rcv_nxt && seq - r->rcv_nxt < (uint32_t) r->window) {
      s = &r->rbuf[seq % r->window];
      if (!s->valid) {
	memcpy (&s->pkt, pkt, len);
	s->len = len;
	s->valid = 1;
      }
    }
    deliver (r);
    /* Ack every Data packet, even duplicates, in case our ack was lost */
    send_ack (r);
  }

  /* The ack may have opened the window or released a Nagle hold */
  rel_read (r);
  check_done (r);
}


void
rel_read (rel_t *s)
{
  int n;

  for (;;) {
    /* Send buffered input when it fills a packet, or when no short
     * packet is outstanding */
    if (s->pend_len == MAX_PAYLOAD
	|| (s->pend_len > 0 && !small_outstanding (s))) {
      if (!window_open (s))
	break;
      send_new (s, s->pend, s->pend_len);
      s->pend_len = 0;
      continue;
    }

    if (s->read_eof) {
      if (s->pend_len == 0 && !s->eof_sent && window_open (s)) {
	send_new (s, NULL, 0);	/* EOF: Data packet with no payload */
	s->eof_sent = 1;
      }
      break;
    }

    n = conn_input (s->c, s->pend + s->pend_len, MAX_PAYLOAD - s->pend_len);
    if (n == 0)
      break;			/* Library calls us again when input arrives */
    if (n < 0)
      s->read_eof = 1;
    else
      s->pend_len += n;
  }
  check_done (s);
}

void
rel_output (rel_t *r)
{
  /* Output drained: deliver what now fits and ack it */
  if (deliver (r))
    send_ack (r);
  check_done (r);
}

void
rel_timer ()
{
  /* Retransmit any packets that need to be retransmitted */
  rel_t *r, *next;
  uint32_t seq;

  for (r = rel_list; r; r = next) {
    next = r->next;

    if (r->closing) {
      /* Linger 2*MSL (taken as 2*timeout) after the last packet
       * from the other side, so we can re-ack a lost final ack */
      if (ms_since (&r->close_time) >= 2 * r->timeout)
	rel_destroy (r);
      continue;
    }

    for (seq = r->snd_una; seq < r->snd_nxt; seq++) {
      struct send_slot *s = &r->sbuf[seq % r->window];
      if (s->valid && ms_since (&s->sent) >= r->timeout) {
	if (seq == r->snd_una && ++r->silent > MAX_SILENT)
	  break;
	send_slot (r, s);
      }
    }
    if (r->silent > MAX_SILENT) {
      fprintf (stderr, "%s: no response after %d retransmissions,"
	       " closing connection\n", progname, MAX_SILENT);
      rel_destroy (r);
    }
  }
}
