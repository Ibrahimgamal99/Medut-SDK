/**
 * @file invite_headers_test.c  Per-call INVITE headers and the RINGING reason
 *
 * Against a PBX of our own (UDP, on this host's first non-loopback IPv4: the
 * stack will not take a loopback address as a call's media address) that
 * answers REGISTER 200 and
 * every INVITE with 183 Session Progress, 180 Ringing, then 486 Busy Here:
 *
 *   1. medut_call_invite_with_headers() puts its headers on that call's
 *      INVITE, after the account's, and nowhere else: not on the REGISTER,
 *      and not on the next call placed with medut_call_invite();
 *   2. an outgoing call's RINGING says which provisional response it was —
 *      "183 Session Progress" (early media only) then "180 Ringing" (the far
 *      end rings), one RINGING each — so an app can tell a carrier message
 *      from real ringing;
 *   3. a header that would break the request (not a token, a line break in
 *      the value, too many) is refused with MEDUT_ERR_INVAL and nothing is
 *      sent.
 *
 * Build (from repo root, after scripts/build-linux.sh):
 *   gcc -g -O1 -std=gnu11 \
 *       -Iinclude test/invite_headers_test.c \
 *       dist/linux/x86_64/medut.so \
 *       -Wl,-rpath,'$ORIGIN/../dist/linux/x86_64' \
 *       -o test/invite_headers_test && ./test/invite_headers_test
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

#define MAX_INVITES 8
#define MAX_RINGS   8

static mtx_t       g_lock;
static char        g_register[8192];             /* the first REGISTER */
static char        g_invites[MAX_INVITES][8192];
static int         g_ninvites;
static char        g_rings[MAX_RINGS][128];      /* RINGING reasons */
static int         g_nrings;
static atomic_int  g_registered;
static atomic_int  g_failed;                     /* FAILED / ENDED seen */
static atomic_int  g_stop;
static int         g_sock = -1;

static void event_handler(const medut_event_t *ev, void *ud)
{
	(void)ud;
	if (ev->type == MEDUT_EV_LOG && getenv("V"))
		printf("[log] %s", ev->u.log.message);
	if (ev->type == MEDUT_EV_REG_STATE &&
	    ev->u.reg.state == MEDUT_REG_REGISTERED)
		atomic_fetch_add(&g_registered, 1);
	if (ev->type != MEDUT_EV_CALL_STATE)
		return;
	if (ev->u.call_state.state == MEDUT_CALL_RINGING) {
		mtx_lock(&g_lock);
		if (g_nrings < MAX_RINGS)
			snprintf(g_rings[g_nrings++], sizeof(g_rings[0]), "%s",
			         ev->u.call_state.reason ? ev->u.call_state.reason
			                                 : "(null)");
		mtx_unlock(&g_lock);
	}
	else if (ev->u.call_state.state == MEDUT_CALL_FAILED ||
	         ev->u.call_state.state == MEDUT_CALL_ENDED) {
		atomic_fetch_add(&g_failed, 1);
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

/* A response to `req` with status line `status`; `to_tag` adds a tag to To. */
static void respond(const char *req, const char *status, bool to_tag,
                    const struct sockaddr_in *to, socklen_t tolen)
{
	char resp[8192];
	snprintf(resp, sizeof(resp), "SIP/2.0 %s\r\n", status);
	copy_header(req, "Via", resp, sizeof(resp));
	copy_header(req, "From", resp, sizeof(resp));
	if (to_tag) {
		char t[1024] = "";
		copy_header(req, "To", t, sizeof(t));
		size_t l = strlen(t);
		if (l >= 2 && !strstr(t, ";tag=")) {
			t[l - 2] = '\0';
			strncat(t, ";tag=pbx1\r\n", sizeof(t) - strlen(t) - 1);
		}
		strncat(resp, t, sizeof(resp) - strlen(resp) - 1);
	}
	else {
		copy_header(req, "To", resp, sizeof(resp));
	}
	copy_header(req, "Call-ID", resp, sizeof(resp));
	copy_header(req, "CSeq", resp, sizeof(resp));
	copy_header(req, "Contact", resp, sizeof(resp));
	strncat(resp, "Content-Length: 0\r\n\r\n", sizeof(resp) - strlen(resp) - 1);
	sendto(g_sock, resp, strlen(resp), 0, (const struct sockaddr *)to, tolen);
}

/* REGISTER: 200.  INVITE: 183, 180, then 486.  Anything else (ACK,
 * OPTIONS) is ignored. */
static int pbx(void *arg)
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
			mtx_lock(&g_lock);
			if (!g_register[0])
				snprintf(g_register, sizeof(g_register), "%s", buf);
			mtx_unlock(&g_lock);
			respond(buf, "200 OK", false, &from, flen);
			continue;
		}
		if (strncmp(buf, "INVITE ", 7) != 0)
			continue;

		char txn[512] = "";
		copy_header(buf, "Call-ID", txn, sizeof(txn));
		copy_header(buf, "CSeq", txn, sizeof(txn));
		if (!strcmp(txn, last_invite))
			continue;   /* a UDP retransmission */
		snprintf(last_invite, sizeof(last_invite), "%s", txn);

		mtx_lock(&g_lock);
		if (g_ninvites < MAX_INVITES)
			snprintf(g_invites[g_ninvites++], sizeof(g_invites[0]),
			         "%s", buf);
		mtx_unlock(&g_lock);

		respond(buf, "183 Session Progress", true, &from, flen);
		usleep(150 * 1000);
		respond(buf, "180 Ringing", true, &from, flen);
		usleep(150 * 1000);
		respond(buf, "486 Busy Here", true, &from, flen);
	}
	return 0;
}

static int ninvites(void)
{
	mtx_lock(&g_lock);
	int n = g_ninvites;
	mtx_unlock(&g_lock);
	return n;
}

static bool invite_has(int i, const char *text)
{
	mtx_lock(&g_lock);
	bool has = i < g_ninvites && strstr(g_invites[i], text) != NULL;
	mtx_unlock(&g_lock);
	return has;
}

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

static int registered(void) { return atomic_load(&g_registered); }
static int failed(void)     { return atomic_load(&g_failed); }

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

#define CHECK(cond, ...) do {                       \
	if (!(cond)) {                              \
		printf("FAIL: " __VA_ARGS__);       \
		return 1;                           \
	}                                           \
} while (0)

int main(void)
{
	medut_config_t cfg;
	medut_account_config_t acfg;
	medut_account_handle_t acct = NULL;
	medut_call_handle_t call = NULL;
	struct sockaddr_in addr;
	socklen_t alen = sizeof(addr);
	char uri[64], target[64];
	thrd_t thr;
	int err;

	mtx_init(&g_lock, mtx_plain);

	struct in_addr ip;
	if (!host_ipv4(&ip)) {
		printf("SKIP: no non-loopback IPv4 address\n");
		return 0;
	}
	char host[INET_ADDRSTRLEN];
	inet_ntop(AF_INET, &ip, host, sizeof(host));

	g_sock = socket(AF_INET, SOCK_DGRAM, 0);
	CHECK(g_sock >= 0, "socket\n");
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr = ip;
	CHECK(!bind(g_sock, (struct sockaddr *)&addr, sizeof(addr)), "bind\n");
	getsockname(g_sock, (struct sockaddr *)&addr, &alen);
	struct timeval tv = { .tv_sec = 0, .tv_usec = 100 * 1000 };
	setsockopt(g_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	thrd_create(&thr, pbx, NULL);

	medut_config_init(&cfg);
	cfg.event_cb               = event_handler;
	cfg.log_level              = getenv("V") ? 3 : 0;
	cfg.keepalive_interval     = 0;
	cfg.net_monitor_interval_s = 0;
	err = medut_init(&cfg);
	CHECK(!err, "medut_init: %d\n", err);

	snprintf(uri, sizeof(uri), "alice@%s:%u", host, ntohs(addr.sin_port));
	snprintf(target, sizeof(target), "sip:0507888430@%s:%u", host,
	         ntohs(addr.sin_port));
	memset(&acfg, 0, sizeof(acfg));
	acfg.uri       = uri;
	acfg.password  = "secret";
	acfg.transport = MEDUT_TRANSPORT_UDP;
	err = medut_account_create(&acfg, &acct);
	CHECK(!err, "account_create: %d\n", err);
	err = medut_account_add_header(acct, "X-Tenant", "acme");
	CHECK(!err, "account_add_header: %d\n", err);

	medut_account_register(acct);
	CHECK(wait_int(registered, 1), "never registered\n");

	/* 3. Headers that would break the request are refused, nothing sent. */
	medut_header_t crlf = { "X-Caller-ID", "5447\r\nVia: forged" };
	err = medut_call_invite_with_headers(acct, target, &crlf, 1, &call);
	CHECK(err == MEDUT_ERR_INVAL, "CRLF value: %d, want INVAL\n", err);
	medut_header_t colon = { "X-Caller-ID: 1", "5447" };
	err = medut_call_invite_with_headers(acct, target, &colon, 1, &call);
	CHECK(err == MEDUT_ERR_INVAL, "non-token name: %d, want INVAL\n", err);
	medut_header_t many[17];
	for (int i = 0; i < 17; i++)
		many[i] = (medut_header_t){ "X-A", "b" };
	err = medut_call_invite_with_headers(acct, target, many, 17, &call);
	CHECK(err == MEDUT_ERR_INVAL, "17 headers: %d, want INVAL\n", err);
	usleep(200 * 1000);
	CHECK(ninvites() == 0, "a refused call still sent an INVITE\n");

	/* 1 + 2. One call with its own header. */
	medut_header_t cid = { "X-Caller-ID", "5447" };
	err = medut_call_invite_with_headers(acct, target, &cid, 1, &call);
	CHECK(!err && call, "invite_with_headers: %d\n", err);
	CHECK(wait_int(ninvites, 1), "no INVITE\n");
	CHECK(invite_has(0, "\r\nX-Caller-ID: 5447\r\n"), "INVITE lacks the call's header\n");
	CHECK(invite_has(0, "\r\nX-Tenant: acme\r\n"), "INVITE lost the account's header\n");
	mtx_lock(&g_lock);
	bool reg_clean = !strstr(g_register, "X-Caller-ID");
	mtx_unlock(&g_lock);
	CHECK(reg_clean, "the REGISTER carries the call's header\n");

	CHECK(wait_int(failed, 1), "the call never ended (486)\n");
	mtx_lock(&g_lock);
	int nr = g_nrings;
	char r0[128] = "", r1[128] = "";
	if (nr > 0) snprintf(r0, sizeof(r0), "%s", g_rings[0]);
	if (nr > 1) snprintf(r1, sizeof(r1), "%s", g_rings[1]);
	mtx_unlock(&g_lock);
	printf("[2] RINGING x%d: \"%s\", \"%s\"\n", nr, r0, r1);
	CHECK(nr == 2, "%d RINGING events, want 2 (183 then 180)\n", nr);
	CHECK(!strcmp(r0, "183 Session Progress"), "first RINGING reason \"%s\"\n", r0);
	CHECK(!strcmp(r1, "180 Ringing"), "second RINGING reason \"%s\"\n", r1);

	/* 1. The next call, placed plainly, carries no per-call header. */
	call = NULL;
	err = medut_call_invite(acct, target, &call);
	CHECK(!err && call, "invite: %d\n", err);
	CHECK(wait_int(ninvites, 2), "no second INVITE\n");
	CHECK(!invite_has(1, "X-Caller-ID"), "the next call kept the last call's header\n");
	CHECK(invite_has(1, "\r\nX-Tenant: acme\r\n"), "second INVITE lost the account's header\n");
	CHECK(wait_int(failed, 2), "the second call never ended\n");

	medut_account_destroy(acct);
	medut_shutdown();
	atomic_store(&g_stop, 1);
	thrd_join(thr, NULL);
	close(g_sock);
	mtx_destroy(&g_lock);

	printf("PASS\n");
	return 0;
}
