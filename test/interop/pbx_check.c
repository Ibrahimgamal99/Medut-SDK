/**
 * @file pbx_check.c  Calls through a real PBX: per-call headers, the RINGING
 *                    reason, the SDP event, Opus mode and packet time, ICE
 *
 * Against the PBXs of test/interop/docker-compose.yml (UDP, no encryption):
 *
 *   1. account 1 calls account 2 through the PBX with a per-call header
 *      (medut_call_invite_with_headers): the INVITE we send carries it, the
 *      PBX takes it, account 2 rings and answers, and account 1's RINGING
 *      carries the provisional response ("180 Ringing" from Asterisk,
 *      "183 Session Progress" from FreeSWITCH);
 *   2. account 1 calls the echo extension with Opus only, the configured
 *      opus_application and audio_ptime_ms: the call is Opus, RTP flows both
 *      ways, a tone pushed through the app-owned audio device comes back,
 *      the offer says our a=ptime, packets go out at the ptime the answer
 *      asks for (Asterisk answers 20 whatever we offer; FreeSWITCH takes
 *      10, 20 and 40), RESTRICTED_LOWDELAY offers no in-band FEC, and
 *      MEDUT_EV_SDP_NEGOTIATION carries both SDP bodies;
 *   3. account 3 (ICE on) calls the echo extension: ICE connects and media
 *      flows over the selected pair.
 *
 *   PBX         host            accounts               echo
 *   asterisk    172.31.250.10   plain1 plain2 ice1     600
 *   freeswitch  172.31.250.20   1000 1001 1002         9196
 *
 * Every account's password is "medut" (test/interop).  No sound device is
 * opened.  FreeSWITCH bridges a 60 ms Opus offer to the second account with
 * an INVITE that has no audio stream, so at ptime 60 step 1 fails there.
 *
 * Build and run (from repo root, after scripts/build-linux.sh and with the
 * containers up):
 *   gcc -g -O1 -std=gnu11 -Iinclude test/interop/pbx_check.c \
 *       "$PWD/dist/linux/x86_64/medut.so" -lm -o build/pbx_check
 *   build/pbx_check asterisk   172.31.250.10 medut voip 20
 *   build/pbx_check freeswitch 172.31.250.20 medut lowdelay 10
 *
 * Arguments: <asterisk|freeswitch> <host> <password>
 *            [voip|audio|lowdelay (voip)] [ptime 0/10/20/40/60 (0 = 20)]
 * V=1 prints the SDK's log.  Exit 0 when every check passes.
 */

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <threads.h>
#include <time.h>
#include "../../include/medut.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static mtx_t       g_lock;
static char        g_rings[8][96];        /* RINGING reasons, outgoing leg */
static int         g_nrings;
static char        g_sent_invite[8192];   /* the last INVITE we sent */
static char        g_answer[8192];        /* the last 200 OK with SDP */
static char        g_ev_local[4096], g_ev_remote[4096];  /* SDP event */
static atomic_int  g_registered;
static atomic_int  g_state = -1;          /* outgoing leg's last state */
static medut_call_handle_t g_out;         /* the outgoing leg */
static medut_call_handle_t g_incoming;
static atomic_int  g_have_incoming;
static atomic_int  g_stop_audio;
static double      g_rx_energy;           /* sum of per-frame mean square */
static long        g_rx_frames;
static int         g_failures;

#define CHECK(c, ...) do {                                   \
	if (c) printf("  ok    " __VA_ARGS__);                \
	else { printf("  FAIL  " __VA_ARGS__); g_failures++; } \
} while (0)

static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
	nanosleep(&ts, NULL);
}

static void on_event(const medut_event_t *ev, void *ud)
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
		else if (ev->u.reg.state == MEDUT_REG_FAILED)
			printf("  registration failed: %s\n",
			       ev->u.reg.error_str ? ev->u.reg.error_str : "");
		break;
	case MEDUT_EV_INCOMING_CALL:
		mtx_lock(&g_lock);
		g_incoming = ev->u.incoming.call;
		mtx_unlock(&g_lock);
		atomic_store(&g_have_incoming, 1);
		break;
	case MEDUT_EV_CALL_STATE: {
		medut_call_state_t st = ev->u.call_state.state;
		mtx_lock(&g_lock);
		bool out = ev->u.call_state.call == g_out;
		if (out && st == MEDUT_CALL_RINGING && g_nrings < 8)
			snprintf(g_rings[g_nrings++], sizeof(g_rings[0]), "%s",
			         ev->u.call_state.reason ?
			         ev->u.call_state.reason : "(none)");
		mtx_unlock(&g_lock);
		if (out)
			atomic_store(&g_state, st);
		if (st == MEDUT_CALL_FAILED || (st == MEDUT_CALL_ENDED &&
		    ev->u.call_state.reason &&
		    strcmp(ev->u.call_state.reason, "Remote hangup") &&
		    strcmp(ev->u.call_state.reason, "Local hangup")))
			printf("        %s leg %s: %s\n", out ? "outgoing" : "incoming",
			       st == MEDUT_CALL_FAILED ? "failed" : "ended",
			       ev->u.call_state.reason ? ev->u.call_state.reason
			                               : "-");
		break;
	}
	case MEDUT_EV_SIP_TRACE: {
		const char *m = ev->u.sip_trace.raw_message;
		mtx_lock(&g_lock);
		if (ev->u.sip_trace.dir == MEDUT_MEDIA_DIR_TX &&
		    !strncmp(m, "INVITE ", 7))
			snprintf(g_sent_invite, sizeof(g_sent_invite), "%s", m);
		if (ev->u.sip_trace.dir == MEDUT_MEDIA_DIR_RX &&
		    !strncmp(m, "SIP/2.0 200", 11) && strstr(m, "m=audio"))
			snprintf(g_answer, sizeof(g_answer), "%s", m);
		mtx_unlock(&g_lock);
		break;
	}
	case MEDUT_EV_SDP_NEGOTIATION:
		mtx_lock(&g_lock);
		if (ev->u.sdp.call == g_out) {
			snprintf(g_ev_local, sizeof(g_ev_local), "%s",
			         ev->u.sdp.local_sdp ? ev->u.sdp.local_sdp : "");
			snprintf(g_ev_remote, sizeof(g_ev_remote), "%s",
			         ev->u.sdp.remote_sdp ? ev->u.sdp.remote_sdp : "");
		}
		mtx_unlock(&g_lock);
		break;
	default:
		break;
	}
}

/* The app-owned audio device: push a 440 Hz tone, measure what comes back,
 * one frame per ptime. */
static int audio_thread(void *arg)
{
	(void)arg;
	int16_t buf[48 * 60 * 2];
	double ph = 0;

	while (!atomic_load(&g_stop_audio)) {
		uint32_t sr = 0, pt = 0;
		uint8_t ch = 0;
		if (medut_audio_external_format(&sr, &ch, &pt) || !sr || !pt ||
		    !ch) {
			msleep(10);
			continue;
		}
		size_t n = (size_t)sr * pt / 1000 * ch;
		if (n > sizeof(buf) / sizeof(buf[0]))
			n = sizeof(buf) / sizeof(buf[0]);
		for (size_t i = 0; i + ch <= n; i += ch) {
			int16_t v = (int16_t)(8000 * sin(ph));
			ph += 2 * M_PI * 440.0 / sr;
			for (uint8_t c = 0; c < ch; c++)
				buf[i + c] = v;
		}
		medut_audio_external_push(buf, n);
		if (!medut_audio_external_pull(buf, n)) {
			double e = 0;
			for (size_t i = 0; i < n; i++)
				e += (double)buf[i] * buf[i];
			g_rx_energy += e / n;
			g_rx_frames++;
		}
		msleep((int)pt);
	}
	return 0;
}

static bool wait_state(int want, int ms)
{
	for (int t = 0; t < ms; t += 20) {
		if (atomic_load(&g_state) == want)
			return true;
		msleep(20);
	}
	return false;
}

/* The a=ptime value in the SDP of a SIP message, 0 if none. */
static unsigned sdp_ptime(const char *msg)
{
	const char *p = strstr(msg, "a=ptime:");
	return p ? (unsigned)atoi(p + 8) : 0;
}

/* Hang up the outgoing leg, unless it has already ended: the SDK frees a
 * call's handle once its terminal CALL_STATE event has been delivered. */
static void hang_up(void)
{
	int s = atomic_load(&g_state);
	if (s != MEDUT_CALL_ENDED && s != MEDUT_CALL_FAILED &&
	    s != MEDUT_CALL_CANCELLED)
		medut_call_hangup(g_out);
	wait_state(MEDUT_CALL_ENDED, 5000);
	msleep(500);
}

int main(int argc, char **argv)
{
	if (argc < 4) {
		fprintf(stderr, "usage: %s <asterisk|freeswitch> <host> "
		        "<password> [voip|audio|lowdelay] [ptime]\n", argv[0]);
		return 2;
	}
	bool fs = !strcmp(argv[1], "freeswitch");
	const char *host = argv[2], *pass = argv[3];
	const char *mode = argc > 4 ? argv[4] : "voip";
	unsigned ptime = argc > 5 ? (unsigned)atoi(argv[5]) : 0;
	const char *n1 = fs ? "1000" : "plain1", *n2 = fs ? "1001" : "plain2";
	const char *n3 = fs ? "1002" : "ice1", *echo = fs ? "9196" : "600";
	medut_opus_application_t app =
		!strcmp(mode, "audio")    ? MEDUT_OPUS_APP_AUDIO :
		!strcmp(mode, "lowdelay") ? MEDUT_OPUS_APP_RESTRICTED_LOWDELAY :
		                            MEDUT_OPUS_APP_VOIP;
	char u1[128], u2[128], u3[128], target[128], want[32];
	medut_account_handle_t a1, a2, a3;
	medut_ev_media_stats_t st;
	thrd_t at;
	int err;

	mtx_init(&g_lock, mtx_plain);

	medut_config_t cfg;
	medut_config_init(&cfg);
	cfg.event_cb          = on_event;
	cfg.log_level         = getenv("V") ? 3 : 0;
	cfg.trace_sip         = true;
	cfg.trace_sdp_diff    = true;
	cfg.opus_application  = app;
	cfg.audio_ptime_ms    = ptime;
	cfg.audio_codecs[0]   = MEDUT_CODEC_OPUS;
	cfg.audio_codec_count = 1;
	err = medut_init(&cfg);
	if (err) {
		printf("medut_init: %d\n", err);
		return 1;
	}
	medut_audio_use_external(true);
	printf("medut %s against %s %s: Opus %s, ptime %u\n", medut_version(),
	       argv[1], host, mode, ptime ? ptime : 20);

	snprintf(u1, sizeof(u1), "%s@%s", n1, host);
	snprintf(u2, sizeof(u2), "%s@%s", n2, host);
	snprintf(u3, sizeof(u3), "%s@%s", n3, host);
	medut_account_config_t a = {0};
	a.password  = pass;
	a.transport = MEDUT_TRANSPORT_UDP;
	a.uri = u1;
	medut_account_create(&a, &a1);
	a.uri = u2;
	medut_account_create(&a, &a2);
	a.uri = u3;
	a.ice_enabled = true;
	medut_account_create(&a, &a3);
	medut_account_register(a1);
	medut_account_register(a2);
	medut_account_register(a3);
	for (int t = 0; t < 100 && atomic_load(&g_registered) < 3; t++)
		msleep(100);
	CHECK(atomic_load(&g_registered) >= 3, "three accounts registered\n");

	thrd_create(&at, audio_thread, NULL);

	/* 1. A call between two accounts, with a per-call header. */
	printf("%s -> %s, X-Caller-ID: 1000\n", n1, n2);
	snprintf(target, sizeof(target), "sip:%s@%s", n2, host);
	medut_header_t h = { "X-Caller-ID", "1000" };
	mtx_lock(&g_lock);
	err = medut_call_invite_with_headers(a1, target, &h, 1, &g_out);
	mtx_unlock(&g_lock);
	CHECK(!err, "medut_call_invite_with_headers\n");
	for (int t = 0; t < 100 && !atomic_load(&g_have_incoming); t++)
		msleep(50);
	CHECK(atomic_load(&g_have_incoming), "%s rings\n", n2);
	msleep(800);
	if (atomic_load(&g_have_incoming))
		medut_call_answer(g_incoming);
	CHECK(wait_state(MEDUT_CALL_ESTABLISHED, 5000), "answered\n");
	mtx_lock(&g_lock);
	CHECK(strstr(g_sent_invite, "\r\nX-Caller-ID: 1000\r\n") != NULL,
	      "the INVITE carried X-Caller-ID\n");
	bool provisional = false;
	for (int i = 0; i < g_nrings; i++) {
		printf("        RINGING: %s\n", g_rings[i]);
		if (!strncmp(g_rings[i], "180 ", 4) ||
		    !strncmp(g_rings[i], "183 ", 4))
			provisional = true;
	}
	mtx_unlock(&g_lock);
	CHECK(provisional, "RINGING carries the 180/183 status line\n");
	msleep(1000);
	hang_up();

	/* 2. Opus to the echo extension. */
	printf("%s -> %s (echo)\n", n1, echo);
	snprintf(target, sizeof(target), "sip:%s@%s", echo, host);
	atomic_store(&g_state, -1);
	mtx_lock(&g_lock);
	g_answer[0] = g_ev_local[0] = g_ev_remote[0] = '\0';
	err = medut_call_invite_with_headers(a1, target, NULL, 0, &g_out);
	mtx_unlock(&g_lock);
	CHECK(!err, "medut_call_invite_with_headers, no headers\n");
	CHECK(wait_state(MEDUT_CALL_ESTABLISHED, 5000), "answered\n");
	g_rx_energy = 0;
	g_rx_frames = 0;
	msleep(4000);
	memset(&st, 0, sizeof(st));
	err = medut_call_get_stats(g_out, &st);
	double rms = g_rx_frames ? sqrt(g_rx_energy / g_rx_frames) : 0;
	double ms_per_packet = st.packets_sent ?
		(double)st.call_duration_ms / st.packets_sent : 0;
	mtx_lock(&g_lock);
	unsigned offered = sdp_ptime(g_sent_invite);
	unsigned answered = sdp_ptime(g_answer);
	unsigned expect = answered ? answered : (ptime ? ptime : 20);
	printf("        %s/%u, %u packets in %.1f s (%.1f ms each), "
	       "offer ptime %u, answer ptime %u, echo RMS %.0f\n",
	       st.codec_name ? st.codec_name : "?", st.codec_clock_rate,
	       st.packets_sent, st.call_duration_ms / 1000.0, ms_per_packet,
	       offered, answered, rms);
	CHECK(!err && st.codec_name && !strcasecmp(st.codec_name, "opus"),
	      "the call is Opus\n");
	CHECK(st.bytes_sent > 1000 && st.bytes_received > 1000,
	      "RTP both ways\n");
	CHECK(rms > 500, "the tone comes back\n");
	snprintf(want, sizeof(want), "a=ptime:%u", ptime ? ptime : 20);
	CHECK(strstr(g_sent_invite, want) != NULL, "the offer says %s\n", want);
	CHECK(ms_per_packet > expect * 0.8 && ms_per_packet < expect * 1.25,
	      "a packet every %u ms, as the answer asks\n", expect);
	if (app == MEDUT_OPUS_APP_RESTRICTED_LOWDELAY)
		CHECK(!strstr(g_sent_invite, "useinbandfec=1") &&
		      !st.fec_active, "LOWDELAY: no in-band FEC\n");
	CHECK(strstr(g_ev_local, "m=audio") && strstr(g_ev_remote, "m=audio") &&
	      strcmp(g_ev_local, g_ev_remote),
	      "the SDP event carries our offer and the answer\n");
	mtx_unlock(&g_lock);
	hang_up();

	/* 3. ICE. */
	printf("%s -> %s (echo), ICE\n", n3, echo);
	atomic_store(&g_state, -1);
	mtx_lock(&g_lock);
	err = medut_call_invite_with_headers(a3, target, NULL, 0, &g_out);
	mtx_unlock(&g_lock);
	CHECK(wait_state(MEDUT_CALL_ESTABLISHED, 5000), "answered\n");
	msleep(3000);
	memset(&st, 0, sizeof(st));
	medut_call_get_stats(g_out, &st);
	printf("        selected pair %s -> %s\n", st.ice_local_addr,
	       st.ice_remote_addr);
	CHECK(st.ice_state == MEDUT_ICE_CONNECTED ||
	      st.ice_state == MEDUT_ICE_COMPLETED, "ICE connected\n");
	CHECK(st.bytes_received > 1000, "media over the selected pair\n");
	hang_up();

	atomic_store(&g_stop_audio, 1);
	thrd_join(at, NULL);
	medut_account_destroy(a1);
	medut_account_destroy(a2);
	medut_account_destroy(a3);
	medut_shutdown();
	printf("%s (%d failed)\n", g_failures ? "FAIL" : "PASS", g_failures);
	return g_failures ? 1 : 0;
}
