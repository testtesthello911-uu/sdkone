/**
 * @file jbuf.c  Jitter Buffer implementation
 *
 * This is an adaptive jitter buffer implementation. See doc/jbuf for further
 * details!
 *
 * Copyright (C) 2010 Alfred E. Heggestad
 *
 * Adapted from baresip's src/jbuf.c (BSD-3-Clause); see THIRD_PARTY_NOTICES.
 */

#undef RE_TRACE_ENABLED
#if JBUF_TRACE
#define RE_TRACE_ENABLED 1
#endif
#include <string.h>

#include <re.h>
#include "mdt_media.h"

#define DEBUG_MODULE "jbuf"
#define DEBUG_LEVEL 5
#include <re_dbg.h>


#ifndef RELEASE
#define JBUF_STAT 1  /**< Jitter buffer statistics */
#endif


#if JBUF_STAT
#define STAT_SET(var, value)  (jb->stat.var) = (value)  /**< Stats set */
#define STAT_ADD(var, value)  (jb->stat.var) += (value) /**< Stats add */
#define STAT_INC(var)         ++(jb->stat.var)          /**< Stats inc */
#define STAT_DEC(var)         --(jb->stat.var)          /**< Stats dec */
#else
#define STAT_SET(var, value)
#define STAT_ADD(var, value)
#define STAT_INC(var)
#define STAT_DEC(var)
#endif

enum {
	JBUF_LATE_TRESHOLD = 3,
	JBUF_MAX_DRIFT	   = 20,       /* [ms] */
	JBUF_DRIFT_WINDOW  = 10 * 1000 /* [ms] */
};

/* adaptive sizing, see delay_target() */
enum {
	JB_HIST_BIN_MS     = 10,    /* delay histogram bin [ms]           */
	JB_HIST_BINS       = 128,   /* bins; the last also holds above    */
	JB_MARGIN_MS       = 10,    /* on top of the covering delay [ms]  */
	JB_SHRINK_MS       = 10,    /* most one shrink step takes [ms]    */
	JB_SHRINK_EVERY_MS = 1000,  /* between shrink steps [ms]          */
	JB_DISCONT_MS      = 1000,  /* transit step that is not delay [ms] */
	/* v14 (SoftDial v5.19): after a delay spike grows the target, hold
	 * it for 2 s before any shrink step.  A burst that lasts a second
	 * and a half used to watch the buffer shrink under it (a shrink
	 * step every 1 s, 10 ms at a time, from the moment the spike
	 * passed) and lose the next burst's first frames to lateness. */
	JB_HOLD_AFTER_SPIKE_MS = 2000,
};
#define JB_QUANTILE 0.97f   /* share of recent packets the delay covers */
#define JB_TAU_S    10.f    /* histogram memory [s] at 20 ms packets    */

/** Defines a packet frame */
struct packet {
	struct le le;           /**< Linked list element       */
	uint32_t playout_time;  /**< Playout time              */
	struct rtp_header hdr;  /**< RTP Header                */
	void *mem;              /**< Reference counted pointer */
};


/**
 * Defines a jitter buffer
 *
 * The jitter buffer is for incoming RTP packets, which are sorted by
 * sequence number.
 */
struct mdt_jbuf {
	struct pl *id;       /**< Jitter buffer Identifier                   */
	struct rtp_sock *gnack_rtp; /**< Generic NACK RTP Socket             */
	struct list pooll;   /**< List of free packets in pool               */
	struct list packetl; /**< List of buffered packets                   */
	uint32_t n;          /**< [# packets] Current # of packets in buffer */
	uint32_t mind;       /**< Minimum time in [ms] to delay              */
	uint32_t maxd;       /**< Maximum time in [ms] to delay              */
	uint32_t maxsz;      /**< [# packets] Maximum # of packets to buffer */
	uint16_t seq_put;    /**< Sequence number for last mdt_jbuf_put()        */
	uint16_t seq_get;    /**< Sequence number of last played frame       */
	uint32_t ssrc;       /**< Previous ssrc                              */
	uint32_t srate;      /**< Clockrate                                  */
	uint32_t init_ms;    /**< v14 (B-05 A3): initial depth [ms], 0 = min */
	bool     init_applied; /**< initial depth already applied        */
	struct {
		uint32_t offset;         /**< min. timestamp clock offset    */
		uint32_t last_transit;	 /**< Last frame transit             */
		uint32_t jitter;	 /**< Interarrival jitter            */
		uint32_t jitter_offset;	 /**< Offset in timestamp units      */
		uint32_t delay_estimate; /**< Skew delay estimation          */
		uint32_t active_delay;	 /**< Skew first delay               */
		uint16_t late_pkts;	 /**< Late packet counter            */
		uint64_t skewt;		 /**< Last skew window time          */
		int32_t max_skew_ms;	 /**< Max. skew in [ms]              */
		/* see delay_target() */
		float hist[JB_HIST_BINS]; /**< Decaying histogram of delay
					   over the fastest packet      */
		float hist_sum;		 /**< Total weight in hist           */
		uint64_t shrink_t;	 /**< Last grow or shrink step [ms]  */
		uint64_t hold_until; /**< No shrink before this [ms] (v14:
					 * 2 s hold after a spike grows
					 * the target)                  */
	} p;                 /**< Playout specific values                    */
	mdt_jbuf_next_play_h *next_play_h;   /**< Next playout function          */
	bool running;        /**< Jitter buffer is running                   */

	mtx_t *lock;         /**< Makes jitter buffer thread safe            */
	enum mdt_jbuf_type jbtype;  /**< Jitter buffer type                      */
#if JBUF_STAT
	struct mdt_jbuf_stat stat; /**< Jitter buffer Statistics                 */
#endif
};


/** Calculate delay in ms from clock rate */
static inline int32_t delay_ms(int32_t delay_clock, uint32_t srate)
{
	return (delay_clock * 1000LL) / srate;
}


/** Calculate next play based on samplerate **/
static uint64_t next_play(const struct mdt_jbuf *jb)
{
	if (!jb)
		return 0;

	return tmr_jiffies() * (jb->srate / 1000);
}


/**
 * Get a frame from the pool
 */
static void packet_alloc(struct mdt_jbuf *jb, struct packet **f)
{
	struct le *le;

	le = jb->pooll.head;
	if (le) {
		list_unlink(le);
		++jb->n;
		STAT_INC(c_packets);
	}
	else {
		struct packet *f0;

		/* Steal an old frame */
		le = jb->packetl.head;
		f0 = le->data;

#if JBUF_STAT
		STAT_INC(n_overflow);
		DEBUG_WARNING("drop 1 old frame seq=%u (total dropped %u)\n",
			   f0->hdr.seq, jb->stat.n_overflow);
#else
		DEBUG_WARNING("drop 1 old frame seq=%u\n", f0->hdr.seq);
#endif

		RE_TRACE_ID_INSTANT("jbuf", "overflow", jb->id);
		f0->mem = mem_deref(f0->mem);
		list_unlink(le);
	}

	*f = le->data;
}


/**
 * Release a packet, put it back in the pool
 */
static void packet_deref(struct mdt_jbuf *jb, struct packet *f)
{
	f->mem = mem_deref(f->mem);
	list_unlink(&f->le);
	list_append(&jb->pooll, &f->le, f);
	--jb->n;
	STAT_DEC(c_packets);
}


static void jbuf_destructor(void *data)
{
	struct mdt_jbuf *jb = data;

	mdt_jbuf_flush(jb);

	/* Free all packets in the pool list */
	list_flush(&jb->pooll);
	mem_deref(jb->lock);
	mem_deref(jb->id);
}


/**
 * Allocate a new jitter buffer
 *
 * @param jbp    Pointer to returned jitter buffer
 * @param mind   Minimum delay in [ms]
 * @param maxd   Maximum delay in [ms]
 * @param maxsz  Maximum size in [packets]
 *
 * @return 0 if success, otherwise errorcode
 */
int mdt_jbuf_alloc(struct mdt_jbuf **jbp, uint32_t mind, uint32_t maxd, uint32_t maxsz)
{
	struct mdt_jbuf *jb;
	uint32_t i;
	int err = 0;

	if (!jbp)
		return EINVAL;

	/* self-test: x < y (also handle wrap around) */
	if (!rtp_seq_less(10, 20) || rtp_seq_less(20, 10) ||
	    !rtp_seq_less(65535, 0)) {
		DEBUG_WARNING("seq_less() is broken\n");
		return ENOSYS;
	}

	jb = mem_zalloc(sizeof(*jb), NULL);
	if (!jb)
		return ENOMEM;

	list_init(&jb->pooll);
	list_init(&jb->packetl);

	jb->jbtype	= MDT_JBUF_FIXED;
	jb->mind	= mind;
	jb->maxd	= maxd;
	jb->maxsz	= maxsz;
	jb->next_play_h = next_play;

	DEBUG_INFO("alloc: delay=%u-%u [ms] maxsz=%u\n", mind, maxd, maxsz);

	err = mutex_alloc(&jb->lock);
	if (err)
		goto out;

	mem_destructor(jb, jbuf_destructor);

	/* Allocate all packets now */
	for (i = 0; i < jb->maxsz; i++) {
		struct packet *f = mem_zalloc(sizeof(*f), NULL);
		if (!f) {
			err = ENOMEM;
			break;
		}

		list_append(&jb->pooll, &f->le, f);
		DEBUG_INFO("alloc: adding to pool list %u\n", i);
	}

out:
	if (err)
		mem_deref(jb);
	else
		*jbp = jb;

	return err;
}


/**
 * Set jitter samplerate (clockrate).
 *
 * @param jb     The jitter buffer.
 * @param srate  The jitter buffer type.
 */
void mdt_jbuf_set_srate(struct mdt_jbuf *jb, uint32_t srate)
{
	if (!jb)
		return;

	mtx_lock(jb->lock);
	jb->srate = srate;

	/* v14 (B-05 A3): apply the configured initial depth once the rate
	 * is known, clamped to [mind, maxd].  Before this the buffer
	 * started at jitter_offset 0 and only the min_lat clamp in
	 * calc_playout_time kept the first frames from playing at once. */
	if (!jb->init_applied && jb->init_ms > 0) {
		uint32_t init = jb->init_ms;
		if (init < jb->mind)
			init = jb->mind;
		if (init > jb->maxd)
			init = jb->maxd;
		jb->p.jitter_offset = init * (srate / 1000);
		jb->init_applied = true;
	}
	mtx_unlock(jb->lock);
}


/* v14 (B-05 A3): initial JB depth in ms (0 = the minimum depth).
 * Applied in mdt_jbuf_set_srate, once, clamped to [mind, maxd]. */
void mdt_jbuf_set_init(struct mdt_jbuf *jb, uint32_t init_ms)
{
	if (!jb)
		return;

	mtx_lock(jb->lock);
	jb->init_ms = init_ms;
	jb->init_applied = false;
	mtx_unlock(jb->lock);
}


/**
 * Set jitter buffer id.
 *
 * @param jb  The jitter buffer.
 * @param id  Identifier.
 */
int mdt_jbuf_set_id(struct mdt_jbuf *jb, const char *id)
{
	if (!jb)
		return EINVAL;

	mtx_lock(jb->lock);
	jb->id = pl_alloc_str(id);
	mtx_unlock(jb->lock);
	return jb->id ? 0 : ENOMEM;
}


/**
 * Set jitter buffer type.
 *
 * @param jb      The jitter buffer.
 * @param jbtype  The jitter buffer type.
 *
 * @return 0 if success, otherwise errorcode
 */
int mdt_jbuf_set_type(struct mdt_jbuf *jb, enum mdt_jbuf_type jbtype)
{
	if (!jb)
		return EINVAL;

	jb->jbtype = jbtype;

	return 0;
}


/* one packet's delay over the fastest packet seen
 * (jb->p.offset) goes into a histogram that forgets with JB_TAU_S. */
static void delay_note(struct mdt_jbuf *jb, uint32_t transit)
{
	const float f = 1.f - 1.f / (JB_TAU_S * 50.f);
	int32_t rel = (int32_t)(transit - jb->p.offset);
	uint32_t ms = rel > 0 ? (uint32_t)delay_ms(rel, jb->srate) : 0;
	uint32_t bin = ms / JB_HIST_BIN_MS;

	if (bin >= JB_HIST_BINS)
		bin = JB_HIST_BINS - 1;

	for (uint32_t i = 0; i < JB_HIST_BINS; i++)
		jb->p.hist[i] *= f;

	jb->p.hist[bin] += 1.f - f;
	jb->p.hist_sum = jb->p.hist_sum * f + (1.f - f);
}


/* the delay that JB_QUANTILE of recent packets arrived
 * within, plus JB_MARGIN_MS, in timestamp units.  Grows at once; shrinks
 * by at most JB_SHRINK_MS per JB_SHRINK_EVERY_MS, so a quiet second does
 * not throw away the buffer the next burst needs, and each step is small.
 * v14: a grow also arms a 2 s hold (JB_HOLD_AFTER_SPIKE_MS) — no shrink
 * step at all while the hold runs, so a burst's tail does not watch the
 * buffer shrink under it. */
static uint32_t delay_target(struct mdt_jbuf *jb)
{
	uint32_t cur = jb->p.jitter_offset;
	uint64_t now = tmr_jiffies();
	float need = JB_QUANTILE * jb->p.hist_sum;
	float acc = 0.f;
	uint32_t i;

	if (jb->p.hist_sum <= 0.f)
		return cur;

	for (i = 0; i < JB_HIST_BINS - 1; i++) {
		acc += jb->p.hist[i];
		if (acc >= need)
			break;
	}

	uint32_t ms = (i + 1) * JB_HIST_BIN_MS + JB_MARGIN_MS;
	if (ms < jb->mind)
		ms = jb->mind;
	if (ms > jb->maxd)
		ms = jb->maxd;

	uint32_t want = ms * (jb->srate / 1000);
	uint32_t step = JB_SHRINK_MS * (jb->srate / 1000);

	if (want > cur) {
		cur = want;
		jb->p.shrink_t = now;
		jb->p.hold_until = now + JB_HOLD_AFTER_SPIKE_MS;
	}
	else if (want < cur && now >= jb->p.hold_until &&
	         now - jb->p.shrink_t >= JB_SHRINK_EVERY_MS) {
		cur = cur - want > step ? cur - step : want;
		jb->p.shrink_t = now;
	}

	return cur;
}


static uint32_t adjust_due_to_jitter(struct mdt_jbuf *jb, struct packet *p)
{
	const int transit = (uint32_t)p->hdr.ts_arrive - p->hdr.ts;

	/* Check for first frame */
	if (!jb->p.last_transit) {
		jb->p.last_transit = transit;
		/* No jitter history yet: the best estimate is the
		 * configured initial depth (v14, B-05 A3) — 0 when no
		 * initial depth was set, i.e. the old behaviour. */
		return jb->p.jitter_offset;
	}

	int d = transit - jb->p.last_transit;
	if (d < 0)
		d = -d;

	uint32_t d_ms = delay_ms(d, jb->srate);

	/* a timestamp jump with the sequence running on (a
	 * PBX prompt handing over to an echo, say) is a new timeline, not
	 * delay: start the fastest-packet baseline over instead of letting a
	 * one-second step count as jitter. */
	if (d_ms > JB_DISCONT_MS && d_ms > 2 * jb->maxd) {
		jb->p.offset       = transit;
		jb->p.last_transit = transit;
		return jb->p.jitter_offset;
	}

	RE_TRACE_ID_INSTANT_I("jbuf", "recv_delay", d_ms, jb->id);

	if (d_ms > (jb->mind / 2)) {
		jb->p.jitter += d - ((jb->p.jitter + 8) >> 4);
	}

	uint32_t jitter = (jb->p.jitter >> 4);

	RE_TRACE_ID_INSTANT_I("jbuf", "jitter", delay_ms(jitter, jb->srate),
			      jb->id);
	STAT_SET(c_jitter, delay_ms(jitter, jb->srate));

	/* size the buffer from the delays actually seen.
	 * Upstream reset it to 2x the mean jitter on every third late packet,
	 * which on a link whose delay comes in spikes sits far below the
	 * spikes — and could shrink the buffer in answer to lateness. */
	(void)jitter;
	delay_note(jb, (uint32_t)transit);
	jb->p.jitter_offset = delay_target(jb);
	RE_TRACE_ID_INSTANT_I("jbuf", "jitter_adjust",
			      delay_ms(jb->p.jitter_offset, jb->srate), jb->id);

	jb->p.last_transit = transit;

	return jb->p.jitter_offset;
}


static int adjust_due_to_skew(struct mdt_jbuf *jb, struct packet *p)
{
	uint32_t delay = (uint32_t)p->hdr.ts_arrive - p->hdr.ts;

	if (!jb->p.active_delay) {
		jb->p.active_delay   = delay;
		jb->p.delay_estimate = delay;
		jb->p.max_skew_ms    = INT_MIN;
		jb->p.skewt	     = tmr_jiffies();
		return 0;
	}
	else {
		jb->p.delay_estimate =
			((31LL * jb->p.delay_estimate) + delay) / 32;
	}

	int32_t skew	= jb->p.active_delay - jb->p.delay_estimate;
	int32_t skew_ms = delay_ms(skew, jb->srate);

	RE_TRACE_ID_INSTANT_I("jbuf", "clock_skew", skew_ms, jb->id);
	STAT_SET(c_skew, skew_ms);

	if (skew_ms > jb->p.max_skew_ms)
		jb->p.max_skew_ms = skew_ms;

	if ((tmr_jiffies() - jb->p.skewt) > JBUF_DRIFT_WINDOW) {
		RE_TRACE_ID_INSTANT_I("jbuf", "clock_max_drift",
				      jb->p.max_skew_ms, jb->id);

		int32_t max_skew  = jb->p.max_skew_ms;
		jb->p.skewt	  = tmr_jiffies();
		jb->p.max_skew_ms = INT_MIN;

		if (max_skew > JBUF_MAX_DRIFT) {
			/* Receiver clock is slower than sender */
			jb->p.active_delay = jb->p.delay_estimate;
			return -JBUF_MAX_DRIFT;
		}

		if (max_skew < -JBUF_MAX_DRIFT) {
			/* Receiver clock is faster than sender */
			jb->p.active_delay = jb->p.delay_estimate;
			return JBUF_MAX_DRIFT;
		}
	}

	return 0;
}


static inline uint32_t offset_min(uint32_t a, uint32_t b)
{
	/* Works only if the difference between a and b is not greater than
	 * UINT32_MAX/2
	 */
	if ((a - b) & 0x80000000)
		return a; /* a < b */

	return b; /* b <= a */
}


static inline uint32_t offset(struct packet *p)
{
	return (uint32_t)p->hdr.ts_arrive - p->hdr.ts;
}


static uint32_t calc_playout_time(struct mdt_jbuf *jb, struct packet *p)
{
	/* Fragmented frames (like video) have equal playout_time.
	 * If a packet is missed here (late/reorder), playout time calculation
	 * should be fine too, since its based on same sender hdr.ts.
	 * This is also needed to prevent jitter miscalculations
	 */
	if (p->le.prev) {
		struct packet *prevp = p->le.prev->data;
		if (prevp->hdr.ts == p->hdr.ts) {
			return prevp->playout_time;
		}
	}

	/* Compensating relative clock offset between sender and receiver */
	if (!jb->p.offset)
		jb->p.offset = offset(p);
	else
		jb->p.offset = offset_min(jb->p.offset, offset(p));

	/* Calculate base playout point */
	uint32_t play_time_base = p->hdr.ts + jb->p.offset;

	uint32_t jitter_offset = 0;
	if (jb->jbtype == MDT_JBUF_ADAPTIVE) {
		/* Jitter compensation */
		jitter_offset = adjust_due_to_jitter(jb, p);
	}

	/* Check min/max latency requirements */
	uint32_t min_lat = (jb->srate / 1000) * jb->mind;
	uint32_t max_lat = (jb->srate / 1000) * jb->maxd;

	if (jitter_offset < min_lat)
		jitter_offset = min_lat;
	else if (jitter_offset > max_lat)
		jitter_offset = max_lat;

	RE_TRACE_ID_INSTANT_I("jbuf", "play_delay",
			      delay_ms(jitter_offset, jb->srate), jb->id);
	STAT_SET(c_delay, delay_ms(jitter_offset, jb->srate));

	return play_time_base + jitter_offset;
}


static inline void send_gnack(struct mdt_jbuf *jb, uint16_t pid, int16_t blp_pkts)
{
	uint16_t blp = 0;

	if (blp_pkts > 16) {
		MDT_WARN("jbuf: RTCP_GNACK too big blp_pkts %d\n", blp_pkts);
		blp_pkts = 16;
	}

	if (blp_pkts > 0)
		blp = (1u << blp_pkts) - 1u;

	MDT_DBG("jbuf: RTCP_GNACK missing: %u diff: %d blp: %02X\n", pid,
	      blp_pkts, blp);

	rtcp_send_gnack(jb->gnack_rtp, jb->ssrc, pid, blp);
	STAT_INC(n_gnacks);
}


/**
 * Put one packet into the jitter buffer
 *
 * @param jb   Jitter buffer
 * @param hdr  RTP Header
 * @param mem  Memory pointer - will be referenced
 *
 * @return 0 if success, otherwise errorcode
 */
int mdt_jbuf_put(struct mdt_jbuf *jb, const struct rtp_header *hdr, void *mem)
{
	struct packet *f;
	struct le *le, *tail;
	uint16_t seq;
	int err = 0;

	if (!jb || !hdr)
		return EINVAL;

	if (!hdr->ts_arrive) {
		DEBUG_WARNING("invalid ts_arrive header!\n");
		return EINVAL;
	}

	seq = hdr->seq;

	if (jb->ssrc && jb->ssrc != hdr->ssrc) {
		DEBUG_INFO("ssrc changed %u %u\n", jb->ssrc, hdr->ssrc);
		mdt_jbuf_flush(jb);
	}

	mtx_lock(jb->lock);

	if (!jb->srate) {
		DEBUG_WARNING("no clock srate set!\n");
		err = EINVAL;
		goto out;
	}

	jb->ssrc = hdr->ssrc;

	if (jb->running) {
		/* Packet arrived too late by sequence to be put into buffer */
		if (jb->seq_get && rtp_seq_less(seq, jb->seq_get + 1)) {
			STAT_INC(n_late_lost);
			jb->p.late_pkts++;

			/* the packets that came too late are
			 * the ones the buffer most needs to hear about. */
			if (jb->jbtype == MDT_JBUF_ADAPTIVE && jb->p.offset) {
				delay_note(jb, (uint32_t)hdr->ts_arrive -
					   hdr->ts);
				jb->p.jitter_offset = delay_target(jb);
			}

			DEBUG_INFO("packet too late: seq=%u "
				   "(seq_put=%u seq_get=%u)\n",
				   seq, jb->seq_put, jb->seq_get);
			err = ETIMEDOUT;
			goto out;
		}
	}

	STAT_INC(n_put);

	packet_alloc(jb, &f);

	tail = jb->packetl.tail;

	/* If buffer is empty -> append to tail */
	if (!tail) {
		list_append(&jb->packetl, &f->le, f);
		goto success;
	}

	uint16_t last_seq = ((struct packet *)tail->data)->hdr.seq;

	/* Frame is later than tail -> append to tail */
	if (rtp_seq_less(last_seq, seq)) {
		const int16_t seq_diff = seq - last_seq;

		/* SoftStudio: RTCP feedback (GNACK) is gated by
		 * SOFTSTUDIO_RTCP_FEEDBACK (ss_rtcp_feedback, default on).
		 * When off, the jitter buffer still works — it just never
		 * asks the peer to retransmit. */
#ifdef SOFTSTUDIO_RTCP_FEEDBACK
		if (jb->gnack_rtp && seq_diff > 1)
			send_gnack(jb, last_seq + 1, seq_diff - 2);
#endif

		list_append(&jb->packetl, &f->le, f);
		goto success;
	}

	/* Out-of-sequence, find right position */
	for (le = tail; le; le = le->prev) {
		const uint16_t seq_le = ((struct packet *)le->data)->hdr.seq;

		if (rtp_seq_less(seq_le, seq)) { /* most likely */
			DEBUG_PRINTF("put: out-of-sequence"
				   " - inserting after seq=%u (seq=%u)\n",
				   seq_le, seq);
			list_insert_after(&jb->packetl, le, &f->le, f);
			break;
		}
		else if (seq == seq_le) { /* less likely */
			/* Detect duplicates */
			DEBUG_INFO("duplicate: seq=%u\n", seq);
			STAT_INC(n_dups);
			RE_TRACE_ID_INSTANT("jbuf", "duplicate", jb->id);
			list_insert_after(&jb->packetl, le, &f->le, f);
			packet_deref(jb, f);
			err = EALREADY;
			goto out;
		}

		/* sequence number less than current seq, continue */
	}

	/* no earlier sequence found, put in head */
	if (!le) {
		DEBUG_PRINTF("put: out-of-sequence"
			   " - put in head (seq=%u)\n", seq);
		list_prepend(&jb->packetl, &f->le, f);
	}

	STAT_INC(n_oos);
	RE_TRACE_ID_INSTANT("jbuf", "out-of-sequence", jb->id);

success:
	/* Update last sequence */
	jb->running = true;
	jb->seq_put = seq;

	/* Success */
	f->hdr = *hdr;
	f->mem = mem_ref(mem);
	f->playout_time = calc_playout_time(jb, f);

	/* Calculate clock skew */
	int32_t skew_adjust = adjust_due_to_skew(jb, f);
	if (skew_adjust > 0) {
		/* This delays next playout, it's likely that aubuf
		 * underruns, maybe a dummy packet can be added in the
		 * future. */
		jb->p.offset = 0;
		goto out;
	}
	else if (skew_adjust < 0) {
		jb->p.offset = 0;
		packet_deref(jb, f);
		err = ETIME;
		goto out;
	}

	/* Late Playout check: */
	uint32_t next = (uint32_t)jb->next_play_h(jb);

#if JBUF_TRACE
	int32_t delay =
		delay_ms((int32_t)((int64_t)f->playout_time - (int64_t)next),
			 jb->srate);
	RE_TRACE_ID_INSTANT_I("jbuf", "playout_diff", delay, jb->id);
#endif

	if (f->playout_time < next) {
		/* Since there is a chance that aubuf can compensate the jitter
		 * no late loss drop here */
		jb->p.late_pkts++;
		STAT_INC(n_late);
		RE_TRACE_ID_INSTANT_I(
			"jbuf", "late_play",
			delay_ms((next - f->playout_time), jb->srate),
			jb->id);
		goto out;
	}

out:
	mtx_unlock(jb->lock);
	return err;
}


/**
 * Get one packet from the jitter buffer
 *
 * @param jb   Jitter buffer
 * @param hdr  Returned RTP Header
 * @param mem  Pointer to memory object storage - referenced on success
 *
 * @return 0 if success, EAGAIN if it should be called again in order to avoid
 * a jitter buffer overflow, otherwise errorcode
 */
int mdt_jbuf_get(struct mdt_jbuf *jb, struct rtp_header *hdr, void **mem)
{
	struct packet *f;
	struct packet *nextp = NULL;

	int err = 0;

	if (!jb || !hdr || !mem)
		return EINVAL;

	mtx_lock(jb->lock);
	STAT_INC(n_get);

	RE_TRACE_ID_INSTANT_I("jbuf", "get", jb->n, jb->id);

	if (!jb->packetl.head) {
		err = ENOENT;
		goto out;
	}

	f = jb->packetl.head->data;

	uint32_t next_playout = (uint32_t)jb->next_play_h(jb);

	/* Check playout time */
	if (f->playout_time > next_playout) {
		err = ENOENT;
		goto out;
	}

	*hdr = f->hdr;
	*mem = mem_ref(f->mem);

#if JBUF_STAT
	/* Check sequence of previously played packet */
	if (jb->seq_get) {
		const int16_t seq_diff = f->hdr.seq - jb->seq_get;
		if (rtp_seq_less(f->hdr.seq, jb->seq_get)) {
			DEBUG_WARNING("get: seq=%u too late\n", f->hdr.seq);
		}
		else if (seq_diff > 1) {
			int16_t lost = seq_diff - 1;
			STAT_ADD(n_lost, lost);
			RE_TRACE_ID_INSTANT_I("jbuf", "lost", lost, jb->id);
			DEBUG_INFO("get: n_lost: diff=%d,seq=%u,seq_get=%u\n",
				   seq_diff, f->hdr.seq, jb->seq_get);
		}
	}
#endif

	/* Update sequence number for 'get' */
	jb->seq_get = f->hdr.seq;

	if (f->le.next)
		nextp = f->le.next->data;

	packet_deref(jb, f);

	/* Check if next packet (maybe same frame) can also be played */
	if (nextp && nextp->playout_time <= next_playout) {
		err = EAGAIN;
		goto out;
	}

out:
	mtx_unlock(jb->lock);
	return err;
}


/**
 * Flush all frames in the jitter buffer
 *
 * @param jb   Jitter buffer
 */
void mdt_jbuf_flush(struct mdt_jbuf *jb)
{
	struct le *le;
#if JBUF_STAT
	uint32_t n_flush;
#endif

	if (!jb)
		return;

	mtx_lock(jb->lock);
	if (jb->packetl.head) {
		DEBUG_INFO("flush: %u frames\n", jb->n);
	}

	/* put all buffered frames back in free list */
	for (le = jb->packetl.head; le; le = jb->packetl.head) {
		DEBUG_INFO(" flush frame: seq=%u\n",
			   ((struct packet *)(le->data))->hdr.seq);

		packet_deref(jb, le->data);
	}

	jb->n       = 0;
	jb->running = false;
	jb->seq_get = 0;

	/* Reset playout */
	memset(&jb->p, 0, sizeof(jb->p));

#if JBUF_STAT
	n_flush = STAT_INC(n_flush);
	memset(&jb->stat, 0, sizeof(jb->stat));
	jb->stat.n_flush = n_flush;
#endif
	RE_TRACE_ID_INSTANT("jbuf", "flush", jb->id);
	mtx_unlock(jb->lock);
}


/**
 * Get number of current packets
 *
 * @param jb Jitter buffer
 *
 * @return number of packets
 */
uint32_t mdt_jbuf_packets(const struct mdt_jbuf *jb)
{
	if (!jb)
		return 0;

	mtx_lock(jb->lock);
	uint32_t n = jb->n;
	mtx_unlock(jb->lock);

	return n;
}


/**
 * Determine the next play time for a jitter buffer.
 *
 * @param jb Jitter buffer
 *
 * @return
 * - 0 if the packet is already late and should be played immediately.
 * - A positive number indicating the delay (in milliseconds) before trying the
 * next packet.
 * - -EINVAL if the provided jitter buffer pointer is NULL.
 * - -ENOENT if there are no packets in the jitter buffer.
 * - -EPROTO if the next packet is not in the expected sequence order.
 */
int32_t mdt_jbuf_next_play(const struct mdt_jbuf *jb)
{
	int32_t ret;

	if (!jb)
		return -EINVAL;

	mtx_lock(jb->lock);

	if (!jb->packetl.head) {
		ret = -ENOENT;
		goto out;
	}

	struct packet *p = jb->packetl.head->data;

	/* Wrong sequence order (late/reorder), next play would be to high */
	if (p->hdr.seq != (uint16_t)(jb->seq_get + 1)) {
		ret = -EPROTO;
		goto out;
	}

	uint32_t current = (uint32_t)jb->next_play_h(jb);

	if (p->playout_time <= current) {
		ret = 0;
		goto out; /* already late */
	}

	ret = delay_ms((p->playout_time - current), jb->srate);
	if (!ret) {
		ret = 1; /* rounding up */
		goto out;
	}

out:
	mtx_unlock(jb->lock);
	return ret;
}


/**
 * Get jitter buffer statistics
 *
 * @param jb    Jitter buffer
 * @param jstat Pointer to statistics storage
 *
 * @return 0 if success, otherwise errorcode
 */
int mdt_jbuf_stats(const struct mdt_jbuf *jb, struct mdt_jbuf_stat *jstat)
{
	if (!jb || !jstat)
		return EINVAL;

#if JBUF_STAT
	mtx_lock(jb->lock);
	*jstat = jb->stat;
	mtx_unlock(jb->lock);

	return 0;
#else
	return ENOSYS;
#endif
}

