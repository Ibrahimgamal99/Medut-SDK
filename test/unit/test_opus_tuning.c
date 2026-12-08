/**
 * @file test_opus_tuning.c  Unit tests for Opus application mode, voice signal
 *                           hint, lookahead, and multi-ptime frame encoding.
 */

#include <assert.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <re.h>
#include <rem.h>
#include <opus/opus.h>
#include "media/mdt_media.h"
#include "codec/opus.h"

/* ── Minimal stubs for stack symbols referenced by src/codec/opus*.c ────── */

int32_t g_mdt_opus_loss = 0;

static struct list s_codecl = LIST_INIT;

struct list *mdt_aucodecl(void)
{
	return &s_codecl;
}

void mdt_aucodec_register(struct list *aucodecl, struct mdt_aucodec *ac)
{
	if (!aucodecl || !ac)
		return;
	list_append(aucodecl, &ac->le, ac);
}

void mdt_aucodec_unregister(struct mdt_aucodec *ac)
{
	if (!ac)
		return;
	list_unlink(&ac->le);
}

void mdt_logf(bool safe, enum mdt_log_level level, const char *fmt, ...)
{
	(void)safe;
	(void)level;
	(void)fmt;
}

/* Match struct layout of src/codec/opus_enc.c so we can inspect OpusEncoder. */
struct opus_enc_peek {
	OpusEncoder *enc;
	unsigned ch;
};

static void fill_sine(int16_t *pcm, size_t samples, uint32_t srate)
{
	for (size_t i = 0; i < samples; i++) {
		double t = (double)i / (double)srate;
		pcm[i] = (int16_t)(12000.0 * sin(2.0 * 3.14159265358979323846 * 440.0 * t));
	}
}

/* The SDP fmtp the last create_and_query() registered Opus with. */
static char s_last_fmtp[256];

static opus_int32 create_and_query(medut_opus_application_t app,
				   opus_int32 *out_app,
				   opus_int32 *out_sig,
				   opus_int32 *out_lookahead)
{
	medut_opus_config_t ocfg;
	memset(&ocfg, 0, sizeof(ocfg));
	ocfg.bitrate    = 32000;
	ocfg.complexity = 9;
	ocfg.fec        = true;
	ocfg.dtx        = false;
	ocfg.stereo     = false;

	assert(mdt_opus_init(&ocfg, 0, app) == 0);
	struct mdt_aucodec *ac = list_ledata(list_head(&s_codecl));
	assert(ac != NULL);
	snprintf(s_last_fmtp, sizeof(s_last_fmtp), "%s", ac->fmtp);

	struct mdt_auenc_state *st = NULL;
	struct mdt_auenc_param prm = { .bitrate = 32000 };
	assert(mdt_opus_encode_update(&st, ac, &prm, "useinbandfec=1") == 0);
	assert(st != NULL);

	struct opus_enc_peek *peek = (struct opus_enc_peek *)st;
	assert(peek->enc != NULL);

	opus_int32 got_app = 0, got_sig = 0, got_la = 0;
	assert(opus_encoder_ctl(peek->enc, OPUS_GET_APPLICATION(&got_app)) == OPUS_OK);
	assert(opus_encoder_ctl(peek->enc, OPUS_GET_SIGNAL(&got_sig)) == OPUS_OK);
	assert(opus_encoder_ctl(peek->enc, OPUS_GET_LOOKAHEAD(&got_la)) == OPUS_OK);

	if (out_app)       *out_app = got_app;
	if (out_sig)       *out_sig = got_sig;
	if (out_lookahead) *out_lookahead = got_la;

	/* Verify encoding across 10, 20, 40 and 60 ms ptimes at 48 kHz mono. */
	const uint32_t ptimes[] = { 10, 20, 40, 60 };
	int16_t pcm[48000 * 60 / 1000];
	uint8_t out[1500];

	for (size_t i = 0; i < sizeof(ptimes) / sizeof(ptimes[0]); i++) {
		size_t nsamp = (size_t)48000 * ptimes[i] / 1000;
		size_t len = sizeof(out);
		bool marker = false;
		fill_sine(pcm, nsamp, 48000);
		assert(mdt_opus_encode_frm(st, &marker, out, &len,
					    AUFMT_S16LE, pcm, nsamp) == 0);
		assert(len > 2);
	}

	mem_deref(st);
	mdt_opus_close();
	return got_la;
}

int main(void)
{
	assert(libre_init() == 0);

	opus_int32 app = 0, sig = 0;
	opus_int32 la_voip = 0, la_audio = 0, la_low = 0;

	/* 1. Default VOIP mode: OPUS_APPLICATION_VOIP + OPUS_SIGNAL_VOICE */
	create_and_query(MEDUT_OPUS_APP_VOIP, &app, &sig, &la_voip);
	assert(app == OPUS_APPLICATION_VOIP);
	assert(sig == OPUS_SIGNAL_VOICE);
	assert(mdt_opus_application == OPUS_APPLICATION_VOIP);
	assert(mdt_opus_signal == OPUS_SIGNAL_VOICE);
	assert(strstr(s_last_fmtp, "useinbandfec=1") != NULL);

	/* 2. AUDIO mode: OPUS_APPLICATION_AUDIO + OPUS_AUTO */
	create_and_query(MEDUT_OPUS_APP_AUDIO, &app, &sig, &la_audio);
	assert(app == OPUS_APPLICATION_AUDIO);
	assert(sig == OPUS_AUTO);
	assert(mdt_opus_application == OPUS_APPLICATION_AUDIO);
	assert(mdt_opus_signal == OPUS_AUTO);

	/* 3. RESTRICTED_LOWDELAY: lower algorithmic lookahead than VOIP/AUDIO */
	create_and_query(MEDUT_OPUS_APP_RESTRICTED_LOWDELAY, &app, &sig, &la_low);
	assert(app == OPUS_APPLICATION_RESTRICTED_LOWDELAY);
	assert(sig == OPUS_AUTO);
	assert(la_low < la_voip);
	assert(la_low < la_audio);
	/* CELT only: no in-band FEC, so none is offered even with fec = true. */
	assert(strstr(s_last_fmtp, "useinbandfec") == NULL);

	printf("test_opus_tuning: PASS (lookahead samples @48kHz: voip=%d audio=%d lowdelay=%d)\n",
	       (int)la_voip, (int)la_audio, (int)la_low);

	libre_close();
	return 0;
}
