/**
 * @file sip_hdr_check.h  Is this a header an app may put on a request?
 *
 * Header-only and free of libre, like sip_status.h, so the rule the SDK
 * applies is the rule test/unit/test_hdr_check.c exercises.
 *
 * A header the app hands in is printed into the request as "Name: value\r\n".
 * A name that is not a SIP token, or a value holding a line break, would end
 * that line early and let the rest read as headers (or a body) of its own:
 * both are refused instead of being cleaned up.
 */

#ifndef MEDUT_SIP_HDR_CHECK_H
#define MEDUT_SIP_HDR_CHECK_H

#include <stdbool.h>
#include <string.h>

/** Longest header name and value accepted. */
#define BSDK_HDR_NAME_MAX   64
#define BSDK_HDR_VALUE_MAX  1024

/** Most per-call headers medut_call_invite_with_headers() takes. */
#define BSDK_CALL_HDRS_MAX  16

/* RFC 3261 25.1: token = 1*(alphanum / "-" / "." / "!" / "%" / "*" / "_" /
 * "+" / "`" / "'" / "~"). */
static inline bool bsdk_hdr_name_ok(const char *name)
{
	if (!name || !*name)
		return false;
	size_t n = strlen(name);
	if (n > BSDK_HDR_NAME_MAX)
		return false;
	for (size_t i = 0; i < n; i++) {
		char c = name[i];
		bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		             (c >= '0' && c <= '9');
		if (!alnum && !strchr("-.!%*_+`'~", c))
			return false;
	}
	return true;
}

/* Any printable text on one line: no CR, LF or other control character
 * (a tab is allowed, as folding whitespace inside a value). */
static inline bool bsdk_hdr_value_ok(const char *value)
{
	if (!value)
		return false;
	size_t n = strlen(value);
	if (n > BSDK_HDR_VALUE_MAX)
		return false;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)value[i];
		if ((c < 0x20 && c != '\t') || c == 0x7f)
			return false;
	}
	return true;
}

#endif /* MEDUT_SIP_HDR_CHECK_H */
