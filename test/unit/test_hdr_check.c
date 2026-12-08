/**
 * @file test_hdr_check.c  Unit tests for the per-call header rules
 *
 * Exercises the rule medut_call_invite_with_headers() applies
 * (src/api/sip_hdr_check.h), not a copy: a header the app hands in is printed
 * into the INVITE as "Name: value\r\n", so a name that is not a token or a
 * value with a line break would forge headers of its own.
 */

#include <stdio.h>
#include <string.h>

#include "../../src/api/sip_hdr_check.h"

static int g_pass = 0;
static int g_fail = 0;

#define ASSERT_TRUE(name, cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL: %s\n", name); \
		g_fail++; \
	} else { g_pass++; } \
} while (0)

static void test_names(void)
{
	ASSERT_TRUE("X-Caller-ID",     bsdk_hdr_name_ok("X-Caller-ID"));
	ASSERT_TRUE("token symbols",  bsdk_hdr_name_ok("X.a!b%c*d_e+f`g'h~i"));
	ASSERT_TRUE("empty",          !bsdk_hdr_name_ok(""));
	ASSERT_TRUE("null",           !bsdk_hdr_name_ok(NULL));
	ASSERT_TRUE("colon",          !bsdk_hdr_name_ok("X-A: b"));
	ASSERT_TRUE("space",          !bsdk_hdr_name_ok("X A"));
	ASSERT_TRUE("CRLF",           !bsdk_hdr_name_ok("X-A\r\nVia"));
	char longname[BSDK_HDR_NAME_MAX + 2];
	memset(longname, 'a', sizeof(longname) - 1);
	longname[sizeof(longname) - 1] = '\0';
	ASSERT_TRUE("too long",       !bsdk_hdr_name_ok(longname));
	longname[BSDK_HDR_NAME_MAX] = '\0';
	ASSERT_TRUE("at the limit",   bsdk_hdr_name_ok(longname));
}

static void test_values(void)
{
	ASSERT_TRUE("number",         bsdk_hdr_value_ok("+971507888430"));
	ASSERT_TRUE("empty",          bsdk_hdr_value_ok(""));
	ASSERT_TRUE("text and tab",   bsdk_hdr_value_ok("a b\tc; d=\"e\""));
	ASSERT_TRUE("null",           !bsdk_hdr_value_ok(NULL));
	ASSERT_TRUE("CR",             !bsdk_hdr_value_ok("5446\rVia: x"));
	ASSERT_TRUE("LF",             !bsdk_hdr_value_ok("5446\nVia: x"));
	ASSERT_TRUE("CRLF CRLF body", !bsdk_hdr_value_ok("5446\r\n\r\nv=0"));
	ASSERT_TRUE("DEL",            !bsdk_hdr_value_ok("a\x7f"));
	char longval[BSDK_HDR_VALUE_MAX + 2];
	memset(longval, 'v', sizeof(longval) - 1);
	longval[sizeof(longval) - 1] = '\0';
	ASSERT_TRUE("too long",       !bsdk_hdr_value_ok(longval));
}

int main(void)
{
	test_names();
	test_values();
	printf("test_hdr_check: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
