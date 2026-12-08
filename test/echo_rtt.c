/**
 * @file echo_rtt.c  Mouth-to-ear round trip and call quality against a PBX
 *                   echo test (*43 on FreePBX, Echo() on Asterisk).
 *
 * Registers, calls the echo extension with the app-owned audio device
 * (medut_audio_use_external), and every BURST_PERIOD_MS sends a tone burst
 * into the call.  The echo comes back through the PBX; the delay from the
 * first sample pushed to the first sample pulled above the threshold is the
 * round trip through everything but the sound card: our framing and
 * encoder lookahead, both network legs, the PBX, our jitter buffer and
 * decoder.  Both ends are counted in samples on one 10 ms clock, so the
 * figure does not depend on scheduling jitter in this process.
 *
 * At the end it prints the call's media stats (MOS, RTT, jitter, loss, JB
 * depth, PLC/FEC) and one CSV line for collecting runs.
 *
 * Build (from repo root, after scripts/build-linux.sh):
 *   gcc -O2 -std=gnu11 -Iinclude test/echo_rtt.c \
 *       -Wl,--whole-archive dist/linux/x86_64/medut.a -Wl,--no-whole-archive \
 *       -lssl -lcrypto -lz -lpthread -lm -lresolv -ldl -lstdc++ -l:libpulse.so.0 \
 *       -o build/echo_rtt
 *
 * Run (password from the environment, never argv):
 *   MEDUT_PASS=... build/echo_rtt --server wss://pbx:443/ws \
 *       --user sip:100@pbx [--call '*43'] [--secs 25] [--ptime 20] \
 *       [--app voip|audio|lowdelay] [--jbmin 40] [--jbmax 400] \
 *       [--jbfixed] [--bitrate 32000] [--settle 26] [--label name]
 */

#include <medut.h>

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TICK_MS          10
#define BURST_PERIOD_MS  1200
#define BURST_MS         160
#define BURST_HZ         700.0
#define BURST_AMP        8000.0   /* ~ -12 dBFS */
#define ONSET_WIN_MS     2        /* RMS window for onset detection */
#define ONSET_DBFS       -22.0   /* the tone returns near -15 dBFS */
#define MAX_RTT_MS       1000     /* an echo later than this is a miss */
#define MAX_BURSTS       256

static atomic_int g_registered, g_established, g_ended, g_failed;
static medut_account_handle_t g_acct;
static medut_call_handle_t    g_call;
static const char              *g_target = "*43";
static atomic_int               g_stop;

static void on_event(const medut_event_t *ev, void *ud)
{
	(void)ud;
	switch (ev->type) {
	case MEDUT_EV_REG_STATE:
		if (ev->u.reg.state == MEDUT_REG_REGISTERED &&
		    !atomic_exchange(&g_registered, 1)) {
			printf("[reg] registered\n");
			if (medut_call_invite(g_acct, g_target, &g_call)) {
				printf("[err] invite failed\n");
				atomic_store(&g_failed, 1);
			}
		}
		break;
	case MEDUT_EV_CALL_STATE:
		switch (ev->u.call_state.state) {
		case MEDUT_CALL_ESTABLISHED:
			printf("[call] established\n");
			atomic_store(&g_established, 1);
			break;
		case MEDUT_CALL_ENDED:
			atomic_store(&g_ended, 1);
			break;
		case MEDUT_CALL_FAILED:
			printf("[call] failed: %s\n", ev->u.call_state.reason
			       ? ev->u.call_state.reason : "?");
			atomic_store(&g_failed, 1);
			break;
		default:
			break;
		}
		break;
	case MEDUT_EV_SDP_NEGOTIATION:
		printf("[sdp] codec=%s crypto=%s\n",
		       ev->u.sdp.negotiated_codec ? ev->u.sdp.negotiated_codec : "?",
		       ev->u.sdp.negotiated_crypto ? ev->u.sdp.negotiated_crypto : "?");
		break;
	case MEDUT_EV_LOG:
		if (getenv("V"))
			printf("[log] %s", ev->u.log.message);
		break;
	default:
		break;
	}
}

/* ── Audio thread: push bursts, pull and time their echoes ─────────────── */

static double   g_rtt[MAX_BURSTS];
static int      g_nrtt, g_nsent, g_nmiss;
static uint32_t g_srate, g_ptime;
static uint8_t  g_ch;
static int      g_settle_s = 26;   /* FreePBX *43 prompt is ~23.5 s */
static FILE    *g_rxwav;   /* RXRAW=path: raw S16LE of what we pull */

static void ts_add_ms(struct timespec *t, long ms)
{
	t->tv_nsec += ms * 1000000L;
	while (t->tv_nsec >= 1000000000L) {
		t->tv_nsec -= 1000000000L;
		t->tv_sec++;
	}
}

static void *audio_thread(void *arg)
{
	(void)arg;
	struct timespec next;
	uint32_t srate = 0;
	uint8_t ch = 0;

	/* Wait for media: the format is known once the device opened. */
	while (!atomic_load(&g_stop)) {
		uint32_t pt = 0;
		if (medut_audio_external_format(&srate, &ch, &pt) == 0 &&
		    srate && ch) {
			g_srate = srate; g_ch = ch; g_ptime = pt;
			break;
		}
		usleep(5000);
	}
	if (atomic_load(&g_stop))
		return NULL;
	printf("[audio] %u Hz x%u, ptime %u ms\n", srate, ch, g_ptime);

	const size_t tick = (size_t)srate * TICK_MS / 1000;  /* frames/tick */
	const size_t win  = (size_t)srate * ONSET_WIN_MS / 1000;
	const double thr  = 32768.0 * pow(10.0, ONSET_DBFS / 20.0);
	int16_t *out = calloc(tick * ch, sizeof(int16_t));
	int16_t *in  = calloc(tick * ch, sizeof(int16_t));
	if (!out || !in)
		return NULL;

	uint64_t tx_pos = 0, rx_pos = 0;    /* frames pushed / pulled */
	uint64_t burst_at = 0;              /* tx frame of the pending burst */
	bool     pending  = false;
	uint64_t period   = (uint64_t)srate * BURST_PERIOD_MS / 1000;
	uint64_t blen     = (uint64_t)srate * BURST_MS / 1000;
	/* FreePBX's *43 plays a spoken prompt before Echo(); bursts start
	 * after it (--settle). */
	uint64_t first    = (uint64_t)srate * g_settle_s;
	double   lvl_acc  = 0; size_t lvl_n = 0;
	double   acc = 0; size_t accn = 0;
	bool     quiet = true;                  /* onset needs silence first */

	if (getenv("RXRAW"))
		g_rxwav = fopen(getenv("RXRAW"), "wb");
	clock_gettime(CLOCK_MONOTONIC, &next);
	while (!atomic_load(&g_stop)) {
		/* Generate one tick of TX. */
		for (size_t i = 0; i < tick; i++) {
			uint64_t p = tx_pos + i;
			double s = 0;
			if (p >= first) {
				uint64_t k = (p - first) % period;
				if (k == 0 && g_nsent < MAX_BURSTS) {
					if (pending)
						g_nmiss++;
					burst_at = p; pending = true;
					g_nsent++;
				}
				if (k < blen) {
					/* 5 ms raised-cosine edges keep the
					 * tone a tone through the encoder. */
					double e = 1.0, r = srate * 0.005;
					if (k < r) e = 0.5 - 0.5 * cos(M_PI * k / r);
					if (blen - k < r)
						e = 0.5 - 0.5 * cos(M_PI * (blen - k) / r);
					s = BURST_AMP * e *
					    sin(2 * M_PI * BURST_HZ * (double)k / srate);
				}
			}
			for (uint8_t c = 0; c < ch; c++)
				out[i * ch + c] = (int16_t)s;
		}
		(void)medut_audio_external_push(out, tick * ch);
		tx_pos += tick;

		(void)medut_audio_external_pull(in, tick * ch);
		for (size_t i = 0; i < tick; i++) {
			double v = in[i * ch];
			acc += v * v;
			if (++accn < win)
				continue;
			double rms = sqrt(acc / accn);
			uint64_t at = rx_pos + i;
			acc = 0; accn = 0;
			if (rms < thr * 0.5) {
				quiet = true;
			} else if (rms >= thr && quiet) {
				quiet = false;
				if (pending && at > burst_at) {
					double ms = (double)(at + 1 - win - burst_at)
					            * 1000.0 / srate;
					if (getenv("TRACE"))
						printf("[burst %d] %.1f ms (rms %.0f)\n",
						       g_nsent, ms, rms);
					if (ms <= MAX_RTT_MS && g_nrtt < MAX_BURSTS)
						g_rtt[g_nrtt++] = ms;
					else
						g_nmiss++;
					pending = false;
				}
			}
		}
		if (g_rxwav)
			fwrite(in, sizeof(int16_t), tick * ch, g_rxwav);
		if (getenv("LEVELS")) {
			for (size_t i = 0; i < tick; i++)
				lvl_acc += (double)in[i * ch] * in[i * ch];
			lvl_n += tick;
			if (lvl_n >= (size_t)srate / 2) {
				printf("[lvl %5.1fs] rx %.0f dBFS\n",
				       (double)rx_pos / srate,
				       10 * log10(lvl_acc / lvl_n / (32768.0 * 32768.0) + 1e-12));
				lvl_acc = 0; lvl_n = 0;
			}
		}
		rx_pos += tick;
		if (pending && rx_pos > burst_at + (uint64_t)srate * MAX_RTT_MS / 1000) {
			g_nmiss++;
			pending = false;
		}

		ts_add_ms(&next, TICK_MS);
		clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
	}
	if (g_rxwav)
		fclose(g_rxwav);
	free(out); free(in);
	return NULL;
}

static int cmp_d(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

static void usage(void)
{
	fprintf(stderr, "usage: MEDUT_PASS=... echo_rtt --server URL --user AOR "
	        "[--call X] [--secs N] [--ptime N] [--app voip|audio|lowdelay] "
	        "[--jbmin N] [--jbmax N] [--jbfixed] [--bitrate N] [--settle S] "
	        "[--label S]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	const char *server = NULL, *user = NULL, *label = "run";
	const char *pass = getenv("MEDUT_PASS");
	int secs = 25;
	medut_config_t cfg;

	medut_config_init(&cfg);
	const char *app = "voip";

	for (int i = 1; i < argc; i++) {
		const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
		if (!strcmp(a, "--jbfixed")) { cfg.jbuf_type = MEDUT_JBUF_FIXED; continue; }
		if (!v) usage();
		i++;
		if      (!strcmp(a, "--server"))  server = v;
		else if (!strcmp(a, "--user"))    user = v;
		else if (!strcmp(a, "--call"))    g_target = v;
		else if (!strcmp(a, "--secs"))    secs = atoi(v);
		else if (!strcmp(a, "--ptime"))   cfg.audio_ptime_ms = (uint32_t)atoi(v);
		else if (!strcmp(a, "--jbmin"))   cfg.jitter_buffer_min_ms = (uint32_t)atoi(v);
		else if (!strcmp(a, "--jbmax"))   cfg.jitter_buffer_max_ms = (uint32_t)atoi(v);
		else if (!strcmp(a, "--bitrate")) cfg.opus.bitrate = atoi(v);
		else if (!strcmp(a, "--label"))   label = v;
		else if (!strcmp(a, "--settle"))  g_settle_s = atoi(v);
		else if (!strcmp(a, "--app")) {
			app = v;
			cfg.opus_application =
				!strcmp(v, "audio")    ? MEDUT_OPUS_APP_AUDIO :
				!strcmp(v, "lowdelay") ? MEDUT_OPUS_APP_RESTRICTED_LOWDELAY :
				                         MEDUT_OPUS_APP_VOIP;
		} else usage();
	}
	if (!server || !user || !pass)
		usage();

	cfg.event_cb          = on_event;
	cfg.server_url        = server;
	cfg.log_level         = getenv("V") ? 3 : 0;
	cfg.stats_interval_ms = 1000;
	/* An echo test must hear itself: no canceller, no gate, no AGC. */
	cfg.aec_mode = MEDUT_AEC_OFF;
	cfg.ns  = false;
	cfg.agc = false;

	int err = medut_init(&cfg);
	if (err) {
		printf("[err] medut_init: %d\n", err);
		return 1;
	}
	medut_audio_use_external(true);

	medut_account_config_t acfg = {
		.uri = user, .password = pass, .server_url = server,
	};
	if (!strncmp(server, "ws", 2)) {   /* WebRTC endpoint on the PBX */
		acfg.media_enc    = MEDUT_MEDIA_ENC_DTLS_SRTP;
		acfg.ice_enabled  = true;
		acfg.rtcp_mux     = true;
		acfg.rtcp_mux_set = true;
	}
	if (medut_account_create(&acfg, &g_acct) ||
	    medut_account_register(g_acct)) {
		printf("[err] account\n");
		medut_shutdown();
		return 1;
	}

	pthread_t th;
	pthread_create(&th, NULL, audio_thread, NULL);

	time_t t0 = time(NULL);
	while (!atomic_load(&g_established) && !atomic_load(&g_failed) &&
	       time(NULL) - t0 < 20)
		usleep(20000);

	medut_ev_media_stats_t st;
	memset(&st, 0, sizeof st);
	int rc = 1;
	if (atomic_load(&g_established)) {
		time_t t1 = time(NULL);
		while (!atomic_load(&g_ended) && time(NULL) - t1 < secs)
			usleep(50000);
		if (!atomic_load(&g_ended))
			rc = medut_call_get_stats(g_call, &st) ? 1 : 0;
		medut_call_hangup(g_call);
	} else {
		printf("[err] no call within 20 s\n");
	}
	atomic_store(&g_stop, 1);
	pthread_join(th, NULL);
	medut_shutdown();

	qsort(g_rtt, (size_t)g_nrtt, sizeof g_rtt[0], cmp_d);
	double med = g_nrtt ? g_rtt[g_nrtt / 2] : NAN;
	double p10 = g_nrtt ? g_rtt[g_nrtt / 10] : NAN;
	double p90 = g_nrtt ? g_rtt[(g_nrtt * 9) / 10] : NAN;

	printf("\n== %s: ptime=%u app=%s jb=%s %u..%u ms ==\n", label,
	       g_ptime, app, cfg.jbuf_type == MEDUT_JBUF_FIXED ? "fixed" : "adaptive",
	       cfg.jitter_buffer_min_ms, cfg.jitter_buffer_max_ms);
	printf("echo round trip: median %.0f ms (p10 %.0f, p90 %.0f), "
	       "%d/%d bursts heard, %d missed\n",
	       med, p10, p90, g_nrtt, g_nsent, g_nmiss);
	if (!rc) {
		printf("codec %s %u Hz  RTT %.0f ms  jitter rx %.1f ms  "
		       "loss tx %.1f%% rx %.1f%%\n",
		       st.codec_name ? st.codec_name : "?", st.codec_sample_rate,
		       st.rtt_ms, st.jitter_ms, st.loss_pct, st.loss_pct_rx);
		printf("JB %u ms (target %u)  PLC %u (%.2f%%)  FEC %s %u%% "
		       "rec %u conc %u\n",
		       st.jitter_buffer_ms, st.jitter_buffer_target_ms,
		       st.plc_frames, st.plc_ratio * 100.0f,
		       st.fec_active ? "on" : "off", st.fec_level_pct,
		       st.fec_recovered, st.plc_concealed);
		printf("MOS LQ rx %.2f  CQ rx %.2f  (avg LQ %.2f, min %.2f)  "
		       "tx %u kbps avg %u\n",
		       st.mos_lq_rx, st.mos_cq_rx, st.mos_lq_avg, st.mos_lq_min,
		       st.bandwidth_kbps_tx, st.avg_bandwidth_kbps_tx);
	}
	printf("CSV,%s,%u,%s,%u,%u,%.0f,%.0f,%.0f,%d,%d,%.0f,%.1f,%.1f,%u,%u,%.2f,%.2f,%u\n",
	       label, g_ptime, app, cfg.jitter_buffer_min_ms,
	       cfg.jitter_buffer_max_ms, med, p10, p90, g_nrtt, g_nmiss,
	       st.rtt_ms, st.jitter_ms, st.loss_pct_rx, st.jitter_buffer_ms,
	       st.plc_frames, st.mos_lq_rx, st.mos_cq_rx, st.avg_bandwidth_kbps_tx);
	return (rc || !g_nrtt) ? 1 : 0;
}
