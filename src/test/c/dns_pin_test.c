/* dns_pin_test.c — host proof for the v14 DNS nameserver CSV parser
 * (stack.c: mdt_dns_parse_servers).  "ip[:port],..." with IPv6 as
 * [::1] or [::1]:53; a bare IPv6 address (no brackets, no port) parses
 * too.  No network, no Android.  Exit 0 = ALL PASSED. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>

#include <re.h>
#include "core/mdt.h"

static int fails = 0;

#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); \
		fails++; \
	} \
} while (0)

static void check_parse(const char *csv, size_t want_n)
{
	struct sa nsv[8];
	size_t nsn = 0;
	int err = mdt_dns_parse_servers(csv, nsv, 8, &nsn);
	CHECK(err == 0, "parse '%s' -> err %d, want 0", csv, err);
	CHECK(nsn == want_n, "parse '%s' -> %u servers, want %u",
	      csv, (unsigned)nsn, (unsigned)want_n);
}

int main(void)
{
	struct sa nsv[8];
	size_t nsn = 0;
	char buf[64];
	int err;

	libre_init();

	check_parse("8.8.8.8,1.1.1.1", 2);
	check_parse("8.8.8.8:5353", 1);
	check_parse("[2001:4860:4860::8888]:53", 1);
	check_parse("2001:4860:4860::8888", 1);
	check_parse("  8.8.8.8  ,  9.9.9.9 ", 2);
	check_parse("8.8.8.8, 1.1.1.1:5353, [::1]:53", 3);

	/* Ports and families come through. */
	err = mdt_dns_parse_servers("8.8.8.8:5353", nsv, 8, &nsn);
	CHECK(err == 0 && nsn == 1, "single parse err %d n %u", err,
	      (unsigned)nsn);
	if (nsn == 1) {
		CHECK(sa_af(&nsv[0]) == AF_INET, "v4 family %d",
		      sa_af(&nsv[0]));
		CHECK(sa_port(&nsv[0]) == 5353, "v4 port %u",
		      (unsigned)sa_port(&nsv[0]));
		CHECK(sa_ntop(&nsv[0], buf, sizeof(buf)) == 0 &&
		      strcmp(buf, "8.8.8.8") == 0, "v4 addr '%s'", buf);
	}
	err = mdt_dns_parse_servers("[2001:4860:4860::8888]", nsv, 8, &nsn);
	CHECK(err == 0 && nsn == 1, "v6 parse err %d n %u", err,
	      (unsigned)nsn);
	if (nsn == 1) {
		CHECK(sa_af(&nsv[0]) == AF_INET6, "v6 family %d",
		      sa_af(&nsv[0]));
		CHECK(sa_port(&nsv[0]) == 53, "v6 port %u (default 53)",
		      (unsigned)sa_port(&nsv[0]));
	}
	err = mdt_dns_parse_servers("8.8.8.8", nsv, 8, &nsn);
	CHECK(err == 0 && nsn == 1 && sa_port(&nsv[0]) == 53,
	      "default port %u, want 53",
	      nsn == 1 ? (unsigned)sa_port(&nsv[0]) : 0);

	/* Rejections. */
	err = mdt_dns_parse_servers("", nsv, 8, &nsn);
	CHECK(err != 0, "empty CSV accepted");
	err = mdt_dns_parse_servers("not-an-ip", nsv, 8, &nsn);
	CHECK(err != 0, "'not-an-ip' accepted");
	err = mdt_dns_parse_servers("[::1", nsv, 8, &nsn);
	CHECK(err != 0, "unclosed bracket accepted");
	err = mdt_dns_parse_servers("8.8.8.8:99999", nsv, 8, &nsn);
	/* 99999 truncates to a 16-bit port, not a parse error — but it
	 * must not crash and must still yield one server. */
	CHECK(err == 0 && nsn == 1, "odd port: err %d n %u", err,
	      (unsigned)nsn);

	libre_close();

	if (fails) {
		printf("dns_pin_test: %d FAILURES\n", fails);
		return 1;
	}
	printf("dns_pin_test: ALL PASSED\n");
	return 0;
}
