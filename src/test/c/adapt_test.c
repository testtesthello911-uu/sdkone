/* adapt_test.c — host proof for the v14 adaptive bitrate ladder (adapt.c).
 * One stats tick moves at most ONE rung — v13 halved (64k -> 32k in a
 * single 2 s tick) and +25%'d, which is audible pumping on a marginal
 * link.  Rungs: 20000/24000/32000/48000/64000; floor 20000
 * (BSDK_FEC_MIN_BR), ceiling the negotiated 64k.
 * Exit 0 = ALL PASSED. No network, no Android. */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>

#include "api/bsdk.h"

static int fails = 0;

#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); \
		fails++; \
	} \
} while (0)

int main(void)
{
	/* Down one rung at a time (never a halve). */
	CHECK(bsdk_adapt_ladder_step(64000, true) == 48000,
	      "down 64000 -> %u, want 48000",
	      bsdk_adapt_ladder_step(64000, true));
	CHECK(bsdk_adapt_ladder_step(48000, true) == 32000,
	      "down 48000 -> %u, want 32000",
	      bsdk_adapt_ladder_step(48000, true));
	CHECK(bsdk_adapt_ladder_step(32000, true) == 24000,
	      "down 32000 -> %u, want 24000",
	      bsdk_adapt_ladder_step(32000, true));
	CHECK(bsdk_adapt_ladder_step(24000, true) == 20000,
	      "down 24000 -> %u, want 20000",
	      bsdk_adapt_ladder_step(24000, true));
	/* Floor: already at 20000 stays there. */
	CHECK(bsdk_adapt_ladder_step(20000, true) == 20000,
	      "down 20000 -> %u, want 20000",
	      bsdk_adapt_ladder_step(20000, true));
	/* Off-ladder input lands on the rung below it. */
	CHECK(bsdk_adapt_ladder_step(25000, true) == 24000,
	      "down 25000 -> %u, want 24000",
	      bsdk_adapt_ladder_step(25000, true));
	CHECK(bsdk_adapt_ladder_step(10000, true) == 20000,
	      "down 10000 -> %u, want 20000 (floor)",
	      bsdk_adapt_ladder_step(10000, true));

	/* Up one rung at a time (never +25%). */
	CHECK(bsdk_adapt_ladder_step(20000, false) == 24000,
	      "up 20000 -> %u, want 24000",
	      bsdk_adapt_ladder_step(20000, false));
	CHECK(bsdk_adapt_ladder_step(24000, false) == 32000,
	      "up 24000 -> %u, want 32000",
	      bsdk_adapt_ladder_step(24000, false));
	CHECK(bsdk_adapt_ladder_step(32000, false) == 48000,
	      "up 32000 -> %u, want 48000",
	      bsdk_adapt_ladder_step(32000, false));
	CHECK(bsdk_adapt_ladder_step(48000, false) == 64000,
	      "up 48000 -> %u, want 64000",
	      bsdk_adapt_ladder_step(48000, false));
	/* Ceiling: already at 64000 stays there. */
	CHECK(bsdk_adapt_ladder_step(64000, false) == 64000,
	      "up 64000 -> %u, want 64000",
	      bsdk_adapt_ladder_step(64000, false));
	/* Off-ladder input lands on the rung above it. */
	CHECK(bsdk_adapt_ladder_step(25000, false) == 32000,
	      "up 25000 -> %u, want 32000",
	      bsdk_adapt_ladder_step(25000, false));

	/* The whole ladder, floor to ceiling, in four single steps. */
	{
		uint32_t cur = 20000;
		int steps = 0;
		while (cur < 64000 && steps < 10) {
			cur = bsdk_adapt_ladder_step(cur, false);
			steps++;
		}
		CHECK(cur == 64000 && steps == 4,
		      "floor->ceiling took %d steps to %u, want 4 to 64000",
		      steps, cur);
	}

	if (fails) {
		printf("adapt_test: %d FAILURES\n", fails);
		return 1;
	}
	printf("adapt_test: ALL PASSED\n");
	return 0;
}
