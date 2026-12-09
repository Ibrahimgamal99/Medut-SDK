/**
 * @file sdp_event_test.c  MEDUT_EV_SDP_NEGOTIATION carries the SDP, and an
 *                         offer that cannot be answered says why
 *
 * Against a SIP peer of our own (UDP, on this host's first non-loopback IPv4:
 * the stack will not take a loopback address as a call's media address) that
 * answers REGISTER 200, answers our INVITE 200 with SDP, and sends INVITEs of
 * its own:
 *
 *   1. an outgoing call's negotiation event has the offer we sent as
 *      local_sdp and the peer's answer as remote_sdp;
 *   2. an incoming call's has the peer's offer as remote_sdp and the answer
 *      we sent as local_sdp;
 *   3. an offer that leaves nothing to answer is refused (488) with a reason
 *      that names the cause: no audio stream, encrypted media offered to an
 *      unencrypted account, no common codec, a disabled audio stream, or
 *      plain RTP offered to an account that requires SRTP.  The first four
 *      used to read "...the peer requires encrypted media" on an
 *      unencrypted account.
 *
 * Build (from repo root, after scripts/build-linux.sh):
 *   gcc -g -O1 -std=gnu11 \
 *       -Iinclude test/sdp_event_test.c \
 *       dist/linux/x86_64/medut.so \
 *       -Wl,-rpath,'$ORIGIN/../dist/linux/x86_64' \
 *       -o test/sdp_event_test && ./test/sdp_event_test
 *
 * Exit 0 on success (and, printing SKIP, on a host with no IPv4 but loopback).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <threads.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include "../include/medut.h"

#define MAX_NEG     4
#define MAX_REASONS 8

struct neg {
	medut_call_handle_t call;
	char local[4096];
	char remote[4096];
};

static mtx_t       g_lock;
static struct neg  g_neg[MAX_NEG];               /* negotiation events */
static int         g_nneg;
static char        g_reasons[MAX_REASONS][256];  /* every FAILED/ENDED
                                                    reason, in order */
static int         g_nreasons;
static medut_call_handle_t g_incoming;
static atomic_int  g_nincoming;
static atomic_int  g_registered;
static atomic_int  g_ended;
static atomic_int  g_stop;
static int         g_sock = -1;
static int         g_rtp = -1;
static char        g_host[INET_ADDRSTRLEN];
static unsigned    g_port, g_rtp_port;
static struct sockaddr_in g_sdk;                 /* where the SDK sends from */
static mtx_t       g_clock;                      /* guards g_contact */
static char        g_contact[256];               /* the Contact URI of the
                                                    SDK's latest REGISTER */

static void event_handler(const medut_event_t *ev, void *ud)
{
	(void)ud;
	switch (ev->type) {
	case MEDUT_EV_LOG:
		if (getenv("V"))
			printf("[log] %s", ev->u.log.message);
		break;
	case MEDUT_EV_REG_STATE:
		if (ev->u.reg.state == MEDUT_REG_REGISTERED)
			atomic_fetch_add(&g_registered, 1);
		break;
	case MEDUT_EV_INCOMING_CALL:
		mtx_lock(&g_lock);
		g_incoming = ev->u.incoming.call;
		mtx_unlock(&g_lock);
		atomic_fetch_add(&g_nincoming, 1);
		break;
	case MEDUT_EV_SDP_NEGOTIATION:
		mtx_lock(&g_lock);
		if (g_nneg < MAX_NEG) {
			struct neg *n = &g_neg[g_nneg++];
			n->call = ev->u.sdp.call;
			snprintf(n->local, sizeof(n->local), "%s",
			         ev->u.sdp.local_sdp ? ev->u.sdp.local_sdp : "");
			snprintf(n->remote, sizeof(n->remote), "%s",
			         ev->u.sdp.remote_sdp ? ev->u.sdp.remote_sdp : "");
		}
		mtx_unlock(&g_lock);
		break;
	case MEDUT_EV_CALL_STATE:
		if (ev->u.call_state.state != MEDUT_CALL_FAILED &&
		    ev->u.call_state.state != MEDUT_CALL_ENDED)
			break;
		mtx_lock(&g_lock);
		if (g_nreasons < MAX_REASONS)
			snprintf(g_reasons[g_nreasons++], sizeof(g_reasons[0]),
			         "%s", ev->u.call_state.reason ?
			         ev->u.call_state.reason : "(null)");
		mtx_unlock(&g_lock);
		atomic_fetch_add(&g_ended, 1);
		break;
	default:
		break;
	}
}

/* Copy header `name` (with its line ending) from msg onto the end of out. */
static void copy_header(const char *msg, const char *name, char *out,
                        size_t sz)
{
	char key[64];
	snprintf(key, sizeof(key), "\r\n%s:", name);
	const char *p = strstr(msg, key);
	if (!p) return;
	p += 2;
	const char *e = strstr(p, "\r\n");
	if (!e) return;
	size_t n = (size_t)(e - p) + 2;
	size_t have = strlen(out);
	if (have + n + 1 > sz) return;
	memcpy(out + have, p, n);
	out[have + n] = '\0';
}

static void send_to_sdk(const char *msg)
{
	sendto(g_sock, msg, strlen(msg), 0, (const struct sockaddr *)&g_sdk,
	       sizeof(g_sdk));
}

/* A response to the SDK's request `req`; an SDP body when sdp is set. */
static void respond(const char *req, const char *status, const char *sdp)
{
	char resp[8192], to[1024] = "";
	snprintf(resp, sizeof(resp), "SIP/2.0 %s\r\n", status);
	copy_header(req, "Via", resp, sizeof(resp));
	copy_header(req, "From", resp, sizeof(resp));
	copy_header(req, "To", to, sizeof(to));
	size_t l = strlen(to);
	if (l >= 2 && !strstr(to, ";tag=")) {
		to[l - 2] = '\0';
		strncat(to, ";tag=peer1\r\n", sizeof(to) - strlen(to) - 1);
	}
	strncat(resp, to, sizeof(resp) - strlen(resp) - 1);
	copy_header(req, "Call-ID", resp, sizeof(resp));
	copy_header(req, "CSeq", resp, sizeof(resp));
	size_t n = strlen(resp);
	snprintf(resp + n, sizeof(resp) - n,
	         "Contact: <sip:peer@%s:%u>\r\n"
	         "%s"
	         "Content-Length: %zu\r\n\r\n%s",
	         g_host, g_port,
	         sdp ? "Content-Type: application/sdp\r\n" : "",
	         sdp ? strlen(sdp) : (size_t)0, sdp ? sdp : "");
	send_to_sdk(resp);
}

/* An SDP body with session name `name` and media lines `media`. */
static void make_sdp(char *out, size_t sz, const char *name, const char *media)
{
	snprintf(out, sz,
	         "v=0\r\n"
	         "o=peer 1 1 IN IP4 %s\r\n"
	         "s=%s\r\n"
	         "c=IN IP4 %s\r\n"
	         "t=0 0\r\n"
	         "%s",
	         g_host, name, g_host, media);
}

static char g_plain_audio[256];   /* m=audio RTP/AVP PCMU, set in main */

/* The peer's side: REGISTER 200; the SDK's INVITE 200 with SDP; BYE 200;
 * ACK to the SDK's final responses to our INVITEs. */
static int peer(void *arg)
{
	(void)arg;
	char buf[8192];
	char last_invite[512] = "";

	while (!atomic_load(&g_stop)) {
		struct sockaddr_in from;
		socklen_t flen = sizeof(from);
		ssize_t n = recvfrom(g_sock, buf, sizeof(buf) - 1, 0,
		                     (struct sockaddr *)&from, &flen);
		if (n <= 0)
			continue;
		buf[n] = '\0';

		if (!strncmp(buf, "REGISTER ", 9)) {
			char c[512] = "";
			copy_header(buf, "Contact", c, sizeof(c));
			const char *a = strchr(c, '<');
			const char *b = a ? strchr(a, '>') : NULL;
			/* Not an un-REGISTER: that is an account going away. */
			if (a && b && !strstr(c, "expires=0") &&
			    !strstr(buf, "\r\nExpires: 0\r\n") &&
			    (size_t)(b - a - 1) < sizeof(g_contact)) {
				mtx_lock(&g_clock);
				memcpy(g_contact, a + 1, (size_t)(b - a - 1));
				g_contact[b - a - 1] = '\0';
				g_sdk = from;
				mtx_unlock(&g_clock);
			}
			respond(buf, "200 OK", NULL);
			continue;
		}
		if (!strncmp(buf, "INVITE ", 7)) {
			char txn[512] = "";
			copy_header(buf, "Call-ID", txn, sizeof(txn));
			copy_header(buf, "CSeq", txn, sizeof(txn));
			if (!strcmp(txn, last_invite))
				continue;   /* a UDP retransmission */
			snprintf(last_invite, sizeof(last_invite), "%s", txn);
			char sdp[1024];
			make_sdp(sdp, sizeof(sdp), "peer-answer", g_plain_audio);
			respond(buf, "200 OK", sdp);
			continue;
		}
		if (!strncmp(buf, "BYE ", 4) || !strncmp(buf, "OPTIONS ", 8)) {
			respond(buf, "200 OK", NULL);
			continue;
		}
		if (!strncmp(buf, "SIP/2.0 ", 8) && strstr(buf, " INVITE\r\n")) {
			int code = atoi(buf + 8);
			if (code < 200)
				continue;
			/* ACK the SDK's final response to our INVITE: a 2xx
			 * with a new branch, anything else in the INVITE's
			 * transaction (same branch). */
			char ack[4096], via[512] = "", hdrs[1536] = "";
			copy_header(buf, "Via", via, sizeof(via));
			if (code < 300) {
				char *br = strstr(via, "branch=");
				if (br)
					memcpy(br + 7, "z9hG4bK2x", 9);
			}
			copy_header(buf, "From", hdrs, sizeof(hdrs));
			copy_header(buf, "To", hdrs, sizeof(hdrs));
			copy_header(buf, "Call-ID", hdrs, sizeof(hdrs));
			mtx_lock(&g_clock);
			snprintf(ack, sizeof(ack),
			         "ACK %s SIP/2.0\r\n%s%s"
			         "CSeq: 1 ACK\r\nMax-Forwards: 70\r\n"
			         "Content-Length: 0\r\n\r\n",
			         g_contact, via, hdrs);
			mtx_unlock(&g_clock);
			send_to_sdk(ack);
		}
	}
	return 0;
}

/* Send the SDK an INVITE offering `sdp` (call number `n`). */
static void invite_sdk(int n, const char *sdp)
{
	char msg[4096];
	mtx_lock(&g_clock);
	snprintf(msg, sizeof(msg),
	         "INVITE %s SIP/2.0\r\n"
	         "Via: SIP/2.0/UDP %s:%u;branch=z9hG4bKsdpev%d;rport\r\n"
	         "Max-Forwards: 70\r\n"
	         "From: <sip:peer@%s:%u>;tag=peer%d\r\n"
	         "To: <%s>\r\n"
	         "Call-ID: sdpev-%d@%s\r\n"
	         "CSeq: 1 INVITE\r\n"
	         "Contact: <sip:peer@%s:%u>\r\n"
	         "Content-Type: application/sdp\r\n"
	         "Content-Length: %zu\r\n\r\n%s",
	         g_contact, g_host, g_port, n, g_host, g_port, n, g_contact,
	         n, g_host, g_host, g_port, strlen(sdp), sdp);
	mtx_unlock(&g_clock);
	send_to_sdk(msg);
}

static int nneg(void)
{
	mtx_lock(&g_lock);
	int n = g_nneg;
	mtx_unlock(&g_lock);
	return n;
}

static int nreasons(void)
{
	mtx_lock(&g_lock);
	int n = g_nreasons;
	mtx_unlock(&g_lock);
	return n;
}

static int registered(void) { return atomic_load(&g_registered); }
static int incoming(void)   { return atomic_load(&g_nincoming); }
static int ended(void)      { return atomic_load(&g_ended); }

/* Wait until `cond()` reaches `want`; false after 5 s. */
static bool wait_int(int (*cond)(void), int want)
{
	for (int i = 0; i < 500; i++) {
		if (cond() >= want)
			return true;
		usleep(10 * 1000);
	}
	return false;
}

/* This host's first up, non-loopback IPv4 address; false when it has none. */
static bool host_ipv4(struct in_addr *out)
{
	struct ifaddrs *ifs = NULL, *i;
	bool found = false;
	if (getifaddrs(&ifs))
		return false;
	for (i = ifs; i && !found; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
			continue;
		if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK))
			continue;
		*out = ((struct sockaddr_in *)i->ifa_addr)->sin_addr;
		found = true;
	}
	freeifaddrs(ifs);
	return found;
}

static int bind_udp(struct in_addr ip, unsigned *port)
{
	struct sockaddr_in a;
	socklen_t alen = sizeof(a);
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0)
		return -1;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_addr = ip;
	if (bind(s, (struct sockaddr *)&a, sizeof(a))) {
		close(s);
		return -1;
	}
	getsockname(s, (struct sockaddr *)&a, &alen);
	*port = ntohs(a.sin_port);
	return s;
}

#define CHECK(cond, ...) do {                       \
	if (!(cond)) {                              \
		printf("FAIL: " __VA_ARGS__);       \
		return 1;                           \
	}                                           \
} while (0)

/* The negotiation event of call `c`, or NULL. */
static const struct neg *neg_of(medut_call_handle_t c)
{
	const struct neg *found = NULL;
	mtx_lock(&g_lock);
	for (int i = 0; i < g_nneg; i++)
		if (g_neg[i].call == c)
			found = &g_neg[i];
	mtx_unlock(&g_lock);
	return found;
}

int main(void)
{
	medut_config_t cfg;
	medut_account_config_t acfg;
	medut_account_handle_t acct = NULL;
	medut_call_handle_t call = NULL;
	char uri[96], target[96], sdp[1024], want[160];
	thrd_t thr;
	int err;

	mtx_init(&g_lock, mtx_plain);
	mtx_init(&g_clock, mtx_plain);

	struct in_addr ip;
	if (!host_ipv4(&ip)) {
		printf("SKIP: no non-loopback IPv4 address\n");
		return 0;
	}
	inet_ntop(AF_INET, &ip, g_host, sizeof(g_host));

	g_sock = bind_udp(ip, &g_port);
	g_rtp  = bind_udp(ip, &g_rtp_port);   /* the peer's media port: takes
	                                          the SDK's RTP, unread */
	CHECK(g_sock >= 0 && g_rtp >= 0, "socket/bind\n");
	struct timeval tv = { .tv_sec = 0, .tv_usec = 100 * 1000 };
	setsockopt(g_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	snprintf(g_plain_audio, sizeof(g_plain_audio),
	         "m=audio %u RTP/AVP 0\r\n"
	         "a=rtpmap:0 PCMU/8000\r\n"
	         "a=sendrecv\r\n", g_rtp_port);
	thrd_create(&thr, peer, NULL);

	medut_config_init(&cfg);
	cfg.event_cb               = event_handler;
	cfg.log_level              = getenv("V") ? 3 : 0;
	cfg.trace_sdp_diff         = true;
	cfg.keepalive_interval     = 0;
	cfg.net_monitor_interval_s = 0;
	err = medut_init(&cfg);
	CHECK(!err, "medut_init: %d\n", err);
	medut_audio_use_external(true);   /* no sound device */

	snprintf(uri, sizeof(uri), "alice@%s:%u", g_host, g_port);
	memset(&acfg, 0, sizeof(acfg));
	acfg.uri       = uri;
	acfg.password  = "secret";
	acfg.transport = MEDUT_TRANSPORT_UDP;
	err = medut_account_create(&acfg, &acct);
	CHECK(!err, "account_create: %d\n", err);
	medut_account_register(acct);
	CHECK(wait_int(registered, 1), "never registered\n");
	CHECK(g_contact[0], "no Contact in the REGISTER\n");

	/* 1. Outgoing: our offer and the peer's answer. */
	snprintf(target, sizeof(target), "sip:bob@%s:%u", g_host, g_port);
	err = medut_call_invite(acct, target, &call);
	CHECK(!err, "call_invite: %d\n", err);
	CHECK(wait_int(nneg, 1), "outgoing call: no SDP_NEGOTIATION\n");
	const struct neg *n = neg_of(call);
	CHECK(n, "outgoing call: the negotiation event names another call\n");
	CHECK(strstr(n->local, "m=audio ") && strstr(n->local, g_host),
	      "outgoing call: local_sdp is not our offer: \"%s\"\n", n->local);
	CHECK(!strstr(n->local, "s=peer-answer"),
	      "outgoing call: local_sdp is the peer's\n");
	CHECK(strstr(n->remote, "s=peer-answer\r\n"),
	      "outgoing call: remote_sdp is not the answer: \"%s\"\n",
	      n->remote);
	medut_call_hangup(call);
	CHECK(wait_int(ended, 1), "outgoing call never ended\n");

	/* 2. Incoming: the peer's offer and our answer. */
	make_sdp(sdp, sizeof(sdp), "peer-offer", g_plain_audio);
	invite_sdk(1, sdp);
	CHECK(wait_int(incoming, 1), "incoming call never arrived\n");
	mtx_lock(&g_lock);
	call = g_incoming;
	mtx_unlock(&g_lock);
	err = medut_call_answer(call);
	CHECK(!err, "call_answer: %d\n", err);
	CHECK(wait_int(nneg, 2), "incoming call: no SDP_NEGOTIATION\n");
	n = neg_of(call);
	CHECK(n, "incoming call: the negotiation event names another call\n");
	CHECK(strstr(n->remote, "s=peer-offer\r\n"),
	      "incoming call: remote_sdp is not the offer: \"%s\"\n",
	      n->remote);
	CHECK(strstr(n->local, "m=audio ") && strstr(n->local, "PCMU/8000") &&
	      !strstr(n->local, "s=peer-offer"),
	      "incoming call: local_sdp is not our answer: \"%s\"\n",
	      n->local);
	usleep(300 * 1000);
	medut_call_hangup(call);
	CHECK(wait_int(ended, 2), "incoming call never ended\n");

	/* 3. Offers with nothing to answer, each refused with its reason. */
	static const struct {
		const char *media;
		const char *reason;
	} bad[] = {
		{ "",
		  "No common media: the offer has no audio stream" },
		{ "m=audio %u UDP/TLS/RTP/SAVPF 0\r\na=rtpmap:0 PCMU/8000\r\n",
		  "No common media: this account offers unencrypted RTP and "
		  "the peer requires encrypted media (set media_enc, e.g. "
		  "DTLS-SRTP)" },
		{ "m=audio %u RTP/AVP 18\r\na=rtpmap:18 G729/8000\r\n",
		  "No common audio codecs" },
		{ "m=audio 0 RTP/AVP 0\r\na=rtpmap:0 PCMU/8000\r\n",
		  "No common media: the offer's audio stream is disabled" },
	};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		char media[256];
		snprintf(media, sizeof(media), bad[i].media, g_rtp_port);
		make_sdp(sdp, sizeof(sdp), "peer-bad", media);
		invite_sdk(10 + (int)i, sdp);
		snprintf(want, sizeof(want), "offer %zu refused", i);
		/* reasons 0 and 1 are the two calls above */
		CHECK(wait_int(nreasons, 3 + (int)i), "%s: no event\n", want);
		mtx_lock(&g_lock);
		bool same = !strcmp(g_reasons[2 + i], bad[i].reason);
		char got[256];
		snprintf(got, sizeof(got), "%s", g_reasons[2 + i]);
		mtx_unlock(&g_lock);
		CHECK(same, "%s: reason \"%s\", want \"%s\"\n", want, got,
		      bad[i].reason);
		printf("  offer %zu: %s\n", i, got);
	}
	CHECK(incoming() == 1, "a refused offer reached the app as a call\n");

	/* 4. Plain RTP offered to an account that requires SDES-SRTP. */
	medut_account_destroy(acct);
	usleep(300 * 1000);
	snprintf(uri, sizeof(uri), "carol@%s:%u", g_host, g_port);
	acfg.uri       = uri;
	acfg.media_enc = MEDUT_MEDIA_ENC_SDES;
	err = medut_account_create(&acfg, &acct);
	CHECK(!err, "SDES account_create: %d\n", err);
	medut_account_register(acct);
	CHECK(wait_int(registered, 2), "SDES account never registered\n");
	make_sdp(sdp, sizeof(sdp), "peer-plain", g_plain_audio);
	invite_sdk(20, sdp);
	int before = 2 + (int)(sizeof(bad) / sizeof(bad[0]));
	CHECK(wait_int(nreasons, before + 1), "SDES offer: no event\n");
	const char *sdes_want = "No common media: the peer offers RTP/AVP and "
	                        "this account RTP/SAVP (media_enc)";
	mtx_lock(&g_lock);
	bool same = !strcmp(g_reasons[before], sdes_want);
	char got[256];
	snprintf(got, sizeof(got), "%.255s", g_reasons[before]);
	mtx_unlock(&g_lock);
	CHECK(same, "SDES offer: reason \"%s\", want \"%s\"\n", got,
	      sdes_want);
	printf("  plain offer to SDES: %s\n", got);
	CHECK(incoming() == 1, "the plain offer reached the app as a call\n");

	medut_account_destroy(acct);
	medut_shutdown();
	atomic_store(&g_stop, 1);
	thrd_join(thr, NULL);
	close(g_sock);
	close(g_rtp);
	printf("PASS: sdp_event_test\n");
	return 0;
}
