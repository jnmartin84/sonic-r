/* snd_resume.c — true pause/resume for a KOS snd_stream.
 * See snd_resume.h. */

#include <kos.h>
#include <arch/timer.h>
#include <dc/sound/sound.h>
#include <dc/sound/sfxmgr.h>
#include <stdlib.h>
#include <string.h>

#include "snd_resume.h"

/* How far before the pause point a .adp resume starts, muted, so that any
 * small error left in the decoder's signal value fades out unheard. The
 * decoder's 254/256 per-sample decay shrinks an error by e^-8 over 1024
 * samples (23 ms). */
#define ADPCM_PREROLL   1024

/* Lead-in codes at the reset step before the step-steering path, used to
 * bring the signal toward its target. */
#define ADPCM_LEAD      32

#define ADPCM_STEP_MIN  127
#define ADPCM_STEP_MAX  24576

/* ---------------------------------------------------------------------
 * AICA Yamaha ADPCM decoder model — the same arithmetic as adpcm2pcm()/
 * ymz_step() in KOS's utils/wav2adpcm/wav2adpcm.c, which matches the chip:
 * the signal decays by 254/256 every sample, then the 4-bit code (bit 3 =
 * sign, bits 0-2 = magnitude) moves it by (1+2m)*step/8, and the step is
 * scaled by a per-magnitude factor and clamped to 127..24576.
 * --------------------------------------------------------------------- */
static const int s_stepScale[8] = { 230, 230, 230, 230, 307, 409, 512, 614 };

static void adpcm_decode(snd_adpcm_state_t *st, int code)
{
    int mag = code & 7;
    int diff = ((1 + (mag << 1)) * st->step) >> 3;
    int sig = st->signal;
    int step;

    sig = (int16_t)(sig * 254 / 256);       /* the decoder's high-pass decay */
    if (diff > 32767) diff = 32767;
    sig += (code & 8) ? -diff : diff;
    if (sig > 32767) sig = 32767;
    if (sig < -32768) sig = -32768;

    step = (s_stepScale[mag] * st->step) >> 8;
    if (step < ADPCM_STEP_MIN) step = ADPCM_STEP_MIN;
    if (step > ADPCM_STEP_MAX) step = ADPCM_STEP_MAX;

    st->signal = (int16_t)sig;
    st->step = (int16_t)step;
}

static const snd_adpcm_state_t s_adpcmReset = { 0, ADPCM_STEP_MIN };

/* Step-size update alone — all the per-sample bookkeeping needs. The step
 * depends only on the codes, never on the signal, so it can be tracked
 * without the rest of the decoder. */
static inline int16_t adpcm_next_step(int step, int code)
{
    step = (s_stepScale[code & 7] * step) >> 8;
    if (step < ADPCM_STEP_MIN) step = ADPCM_STEP_MIN;
    if (step > ADPCM_STEP_MAX) step = ADPCM_STEP_MAX;
    return (int16_t)step;
}

/* The signal value, unlike the step, forgets its past: the decoder decays it
 * by 254/256 every sample, so after this many samples a wrong starting value
 * has shrunk by e^-16 and rounded away. Decoding this far through the history
 * from a checkpoint's (exact) step rebuilds the exact signal without having
 * tracked it continuously. */
#define ADPCM_SIGNAL_WARMUP 2048

/* ---------------------------------------------------------------------
 * Step-steering table. The step size evolves from 127 by the scale factors
 * alone, independent of the signal, so a breadth-first search over step
 * values gives the shortest code-magnitude sequence from the reset step to
 * any reachable step. Every step a real track arrives at was reached from
 * 127 this way, so the target is always in the table. Magnitudes 0-3 share
 * one factor, so they are one edge ("class 0").
 *
 * The table is about 120 KB and only needed at the moment of a resume, so it
 * is built then (a few milliseconds, while the game is still on the pause
 * menu) and freed straight after, rather than held for the whole game.
 * --------------------------------------------------------------------- */
typedef struct {
    int16_t prev[ADPCM_STEP_MAX + 1];    /* -1 = unreached */
    uint8_t cls[ADPCM_STEP_MAX + 1];     /* magnitude class used to arrive */
    int16_t queue[ADPCM_STEP_MAX + 1];
} step_table_t;

static step_table_t *build_step_table(void)
{
    static const uint8_t classes[5] = { 0, 4, 5, 6, 7 };
    step_table_t *t = malloc(sizeof(*t));
    int qh = 0, qt = 0;

    if (!t) {
        return NULL;
    }
    for (int s = 0; s <= ADPCM_STEP_MAX; s++) {
        t->prev[s] = -1;
    }
    t->prev[ADPCM_STEP_MIN] = ADPCM_STEP_MIN;        /* root marks itself */
    t->queue[qt++] = ADPCM_STEP_MIN;

    while (qh < qt) {
        int s = t->queue[qh++];
        for (int c = 0; c < 5; c++) {
            int n = (s_stepScale[classes[c]] * s) >> 8;
            if (n < ADPCM_STEP_MIN) n = ADPCM_STEP_MIN;
            if (n > ADPCM_STEP_MAX) n = ADPCM_STEP_MAX;
            if (t->prev[n] < 0) {
                t->prev[n] = (int16_t)s;
                t->cls[n] = classes[c];
                t->queue[qt++] = (int16_t)n;
            }
        }
    }
    return t;
}

/* Magnitude classes leading from step 127 to `target`, in playing order.
 * Returns the path length, or -1 if unreachable or longer than `max`. */
static int step_path(const step_table_t *t, int target, uint8_t *out, int max)
{
    uint8_t rev[SND_RESUME_PRIME_MAX];
    int n = 0;

    if (target < ADPCM_STEP_MIN || target > ADPCM_STEP_MAX || t->prev[target] < 0) {
        return -1;
    }
    for (int s = target; s != ADPCM_STEP_MIN; s = t->prev[s]) {
        if (n >= max || n >= SND_RESUME_PRIME_MAX) {
            return -1;
        }
        rev[n++] = t->cls[s];
    }
    for (int i = 0; i < n; i++) {
        out[i] = rev[n - 1 - i];
    }
    return n;
}

/* Codes for one channel: `lead` codes at the reset step, then the steering
 * path. Within each step class, the sign (and for class 0 the magnitude 0-3)
 * is free; pick whichever lands the signal nearest the target. The step
 * sequence — the part that must be exact — is fixed by the classes. */
static int build_channel_codes(const step_table_t *t, snd_adpcm_state_t want,
                               int total, uint8_t *codes)
{
    uint8_t path[SND_RESUME_PRIME_MAX];
    int plen = step_path(t, want.step, path, total);
    snd_adpcm_state_t st = s_adpcmReset;

    if (plen < 0) {
        return -1;
    }
    int lead = total - plen;
    for (int i = 0; i < total; i++) {
        int cls = (i < lead) ? 0 : path[i - lead];
        int lo = cls, hi = cls;
        if (cls == 0) {
            hi = 3;
        }
        int best = -1;
        int bestErr = 0x7fffffff;
        snd_adpcm_state_t bestSt = st;
        for (int mag = lo; mag <= hi; mag++) {
            for (int sign = 0; sign <= 8; sign += 8) {
                snd_adpcm_state_t t = st;
                adpcm_decode(&t, mag | sign);
                int err = abs((int)want.signal - (int)t.signal);
                if (err < bestErr) {
                    bestErr = err;
                    best = mag | sign;
                    bestSt = t;
                }
            }
        }
        codes[i] = (uint8_t)best;
        st = bestSt;
    }
    return (st.step == want.step) ? 0 : -1;
}

/* ------------------------------------------------------------------- */

int SndResume_Init(snd_resume_t *r, size_t ring_bytes_per_channel)
{
    memset(r, 0, sizeof(*r));
    r->ch0 = -1;
    r->ring_bytes = ring_bytes_per_channel;
    /* One full stereo ring is the most a single pause can need; double it so
     * a second pause that lands while an earlier replay is still pending
     * stays exact too. The extra 16 KB covers the .adp pre-roll, the signal
     * warm-up and a checkpoint's worth of chunk ahead of them. */
    r->size = ring_bytes_per_channel * 4 + 16384;
    r->hist = malloc(r->size);
    if (!r->hist) {
        r->size = 0;
        return -1;
    }

    /* snd_stream_alloc() takes its first channel with snd_sfx_chn_alloc(),
     * which hands out the lowest free channel. Claiming and releasing one
     * here, with nothing allocating in between, names the same channel.
     * Sound effects never take channels this way — they pick from those left
     * unreserved — so the answer holds for the life of the stream. */
    int ch = snd_sfx_chn_alloc();
    if (ch >= 0) {
        snd_sfx_chn_free(ch);
    }
    r->ch0 = ch;
    SndResume_Reset(r);
    return 0;
}

static void push_checkpoint(snd_resume_t *r)
{
    snd_adpcm_checkpoint_t *c = &r->cp[r->cp_head];
    c->index = r->recorded;
    c->l = r->track_l;
    c->r = r->track_r;
    r->cp_head = (r->cp_head + 1) % SND_RESUME_CHECKPOINTS;
    if (r->cp_count < SND_RESUME_CHECKPOINTS) {
        r->cp_count++;
    }
}

void SndResume_Reset(snd_resume_t *r)
{
    r->head = 0;
    r->filled = 0;
    r->behind = 0;
    r->recorded = 0;
    r->written = 0;
    r->pause_marked = 0;
    r->prime_len = r->prime_pos = 0;
    r->unmute_at = 0;
    /* The chip's decoder starts every track from its reset state. */
    r->track_l = s_adpcmReset;
    r->track_r = s_adpcmReset;
    r->cp_head = r->cp_count = 0;
    push_checkpoint(r);
}

/* Song byte at absolute recorded index `idx` (must still be in the history). */
static uint8_t hist_byte(const snd_resume_t *r, uint32_t idx)
{
    size_t back = (size_t)(r->recorded - idx);          /* 1..filled */
    return r->hist[(r->head + r->size - back) % r->size];
}

/* Decoder state just before recorded index `idx`. Checkpoints hold the exact
 * step but not the signal, so start from the latest checkpoint at least
 * ADPCM_SIGNAL_WARMUP samples before `idx` whose data is still in the
 * history, with the signal at 0, and decode forward: the step is exact all
 * the way, and the signal has converged by the time it reaches `idx`. A
 * checkpoint at the track start (index 0) has the exact signal too, so it
 * needs no warm-up. */
static int state_at(const snd_resume_t *r, uint32_t idx,
                    snd_adpcm_state_t *l, snd_adpcm_state_t *rr)
{
    uint32_t oldest = r->recorded - (uint32_t)r->filled;
    const snd_adpcm_checkpoint_t *best = NULL;

    if (idx < oldest || idx > r->recorded) {
        return -1;
    }
    for (int k = 0; k < r->cp_count; k++) {
        const snd_adpcm_checkpoint_t *c = &r->cp[k];
        int warm = (c->index == 0) || (idx - c->index >= ADPCM_SIGNAL_WARMUP);
        if (c->index <= idx && c->index >= oldest && warm &&
            (!best || c->index > best->index)) {
            best = c;
        }
    }
    if (!best) {
        return -1;
    }
    *l = best->l;
    *rr = best->r;
    if (best->index != 0) {
        l->signal = 0;
        rr->signal = 0;
    }
    for (uint32_t i = best->index; i < idx; i++) {
        uint8_t b = hist_byte(r, i);
        adpcm_decode(l, b >> 4);       /* interleaved .adp: left in the high nibble */
        adpcm_decode(rr, b & 15);      /* right in the low nibble */
    }
    return 0;
}

/* Build the prefix that walks the chip's decoders to their state at
 * recorded index `idx`. One interleaved byte per stereo sample, left code
 * in the high nibble, right in the low — the .adp layout. */
static int build_prime(snd_resume_t *r, uint32_t idx)
{
    snd_adpcm_state_t l, rr;
    uint8_t codes_l[SND_RESUME_PRIME_MAX], codes_r[SND_RESUME_PRIME_MAX];
    uint8_t path[SND_RESUME_PRIME_MAX];

    if (state_at(r, idx, &l, &rr) != 0) {
        return -1;
    }
    step_table_t *t = build_step_table();
    if (!t) {
        return -1;
    }
    int rc = -1;
    int pl = step_path(t, l.step, path, SND_RESUME_PRIME_MAX);
    int pr = step_path(t, rr.step, path, SND_RESUME_PRIME_MAX);
    int total = ((pl > pr) ? pl : pr) + ADPCM_LEAD;
    if (pl >= 0 && pr >= 0 && total <= SND_RESUME_PRIME_MAX &&
        build_channel_codes(t, l, total, codes_l) == 0 &&
        build_channel_codes(t, rr, total, codes_r) == 0) {
        for (int i = 0; i < total; i++) {
            r->prime[i] = (uint8_t)((codes_l[i] << 4) | codes_r[i]);
        }
        r->prime_len = (size_t)total;
        rc = 0;
    }
    free(t);
    return rc;
}

void SndResume_OnStart(snd_resume_t *r, int bits, int channels)
{
    r->bits = bits;
    r->channels = (channels == 2) ? 2 : 1;
    r->written = 0;
    r->pause_marked = 0;
    r->prime_len = r->prime_pos = 0;
    r->unmute_at = 0;

    if (r->behind == 0 || r->size == 0) {
        return;                         /* a fresh start: decoder state is right */
    }
    if (bits != 4 || r->channels != 2) {
        return;                         /* PCM has no decoder state to restore */
    }

    /* Resume point, and a pre-roll start a little before it. */
    uint32_t resume_at = r->recorded - (uint32_t)r->behind;
    uint32_t oldest = r->recorded - (uint32_t)r->filled;
    uint32_t start = (resume_at - oldest > ADPCM_PREROLL) ? resume_at - ADPCM_PREROLL : oldest;

    if (build_prime(r, start) != 0) {
        start = resume_at;              /* no pre-roll available: restore at the point */
        if (build_prime(r, start) != 0) {
            r->prime_len = 0;           /* cannot restore: plain restart */
            return;
        }
    }
    r->behind = (size_t)(r->recorded - start);
    r->unmute_at = (uint32_t)r->prime_len + (resume_at - start);
}

void SndResume_HoldMutedUntilPausePoint(snd_resume_t *r, void (*set_volume)(int vol))
{
    if (r->unmute_at == 0 || r->ch0 < 0) {
        return;
    }
    set_volume(0);

    /* The prefix and pre-roll are a few dozen milliseconds long; wait for the
     * chip to reach the pause point, then let the caller unmute. A stopped
     * channel keeps its old position until the restart lands, so first wait
     * to see the position back below the unmute point. Both waits are
     * bounded so a stalled channel can't hang the audio thread. */
    uint64_t deadline = timer_ms_gettime64() + 50;
    while ((uint32_t)snd_get_pos((unsigned int)r->ch0) >= r->unmute_at) {
        if (timer_ms_gettime64() > deadline) {
            break;
        }
        thd_pass();
    }
    deadline = timer_ms_gettime64() + 250;
    while ((uint32_t)snd_get_pos((unsigned int)r->ch0) < r->unmute_at) {
        if (timer_ms_gettime64() > deadline) {
            break;
        }
        thd_pass();
    }
}

/* Samples per channel <-> bytes as handed to the callback (all channels). */
static uint32_t bytes_to_samples(const snd_resume_t *r, size_t bytes)
{
    size_t per_ch = bytes / (size_t)r->channels;
    return (uint32_t)((r->bits == 4) ? per_ch * 2 : per_ch / 2);
}

static size_t samples_to_bytes(const snd_resume_t *r, uint32_t samples)
{
    size_t per_ch = (r->bits == 4) ? samples / 2 : (size_t)samples * 2;
    return per_ch * (size_t)r->channels;
}

size_t SndResume_Take(snd_resume_t *r, uint8_t *dst, size_t want)
{
    size_t n = 0;

    /* The state-restoring prefix goes out first. */
    if (r->prime_pos < r->prime_len) {
        size_t k = r->prime_len - r->prime_pos;
        if (k > want) {
            k = want;
        }
        memcpy(dst, r->prime + r->prime_pos, k);
        r->prime_pos += k;
        n += k;
    }

    if (n < want && r->behind > 0 && r->size > 0) {
        size_t k = want - n;
        if (k > r->behind) {
            k = r->behind;
        }
        /* Start of the replay region: `behind` bytes back from the write head. */
        size_t pos = (r->head + r->size - r->behind) % r->size;
        size_t first = r->size - pos;
        if (first > k) {
            first = k;
        }
        memcpy(dst + n, r->hist + pos, first);
        memcpy(dst + n + first, r->hist, k - first);
        r->behind -= k;
        n += k;
    }
    return n;
}

void SndResume_Record(snd_resume_t *r, const uint8_t *src, size_t n)
{
    if (r->size == 0) {
        return;
    }

    /* Decoder bookkeeping for stereo .adp: a checkpoint at the start of every
     * chunk, then the step size (only) advanced through it. */
    if (r->bits == 4 && r->channels == 2) {
        push_checkpoint(r);
        int sl = r->track_l.step, sr = r->track_r.step;
        for (size_t i = 0; i < n; i++) {
            sl = adpcm_next_step(sl, src[i] >> 4);
            sr = adpcm_next_step(sr, src[i] & 15);
        }
        r->track_l.step = (int16_t)sl;
        r->track_r.step = (int16_t)sr;
    }
    r->recorded += (uint32_t)n;

    if (n >= r->size) {
        src += n - r->size;
        n = r->size;
    }
    size_t first = r->size - r->head;
    if (first > n) {
        first = n;
    }
    memcpy(r->hist + r->head, src, first);
    memcpy(r->hist, src + first, n - first);
    r->head = (r->head + n) % r->size;
    r->filled += n;
    if (r->filled > r->size) {
        r->filled = r->size;
    }
}

void SndResume_Delivered(snd_resume_t *r, size_t n)
{
    if (r->channels == 0) {
        return;
    }
    r->written += bytes_to_samples(r, n);
}

void SndResume_MarkPause(snd_resume_t *r)
{
    r->pause_marked = 0;
    if (r->size == 0 || r->ch0 < 0 || r->channels == 0) {
        return;
    }

    uint32_t ring = (r->bits == 4) ? (uint32_t)(r->ring_bytes * 2)
                                   : (uint32_t)(r->ring_bytes / 2);

    /* Play position first, then the delivered count. A refill landing in
     * between only adds data ahead of the play head, which leaves the result
     * below unchanged. */
    uint32_t play = snd_get_pos((unsigned int)r->ch0);
    uint32_t written = r->written;
    if (play >= ring || written == 0) {
        return;
    }

    /* Queued but not yet heard. KOS keeps its write head behind the play
     * head, so write == play means the ring is full (just after a start). */
    uint32_t unplayed = (written % ring + ring - play) % ring;
    if (unplayed == 0) {
        unplayed = ring;
    }
    if (unplayed > written) {
        unplayed = written;
    }
    r->pause_at = written - unplayed;
    r->pause_marked = 1;
}

void SndResume_OnStopped(snd_resume_t *r)
{
    if (!r->pause_marked) {
        return;
    }
    r->pause_marked = 0;

    /* Nothing before the unmute point was heard (prefix and pre-roll), so a
     * pause inside it resumes from the unmute point. Everything delivered
     * from the paused sample on is song data to replay; bytes still waiting
     * from an earlier, unfinished replay come after it, so they stay queued.
     * Any prefix not yet delivered is rebuilt at the next start. */
    uint32_t paused = r->pause_at;
    if (paused < r->unmute_at) {
        paused = r->unmute_at;
    }
    uint32_t again = (r->written > paused) ? r->written - paused : 0;
    size_t rewind = samples_to_bytes(r, again) + r->behind;
    if (rewind > r->filled) {
        rewind = r->filled;
    }
    r->behind = rewind;
    r->prime_len = r->prime_pos = 0;
    r->unmute_at = 0;
}
