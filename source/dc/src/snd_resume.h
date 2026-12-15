/* snd_resume.h — true pause/resume for a KOS snd_stream.
 *
 * KOS streams have no pause: snd_stream_stop() discards whatever is already
 * queued in the AICA ring, and snd_stream_start() refills it from the data
 * callback. So a pause really stops the stream (the music is frozen for as
 * long as the game stays paused), and resuming restarts it so that it carries
 * on from the exact sample it stopped on.
 *
 * Exact position. This keeps a copy of the most recent bytes the callback
 * handed to KOS. When a pause is requested it notes which sample was playing;
 * once the stream has been stopped it works out how much of what was handed
 * over was never heard, and the next start feeds those bytes again before
 * going back to the decoder/file.
 *
 * Exact decoding (.adp). The AICA decodes Yamaha ADPCM in hardware with a
 * running state per channel — a signal value and an adaptive step size — and
 * resets it (signal 0, step 127) whenever a channel starts. Restarting in the
 * middle of a song would decode the following data with the wrong step size:
 * muffled, at the wrong level, until the step happened to resynchronise. So
 * the CPU tracks the step size as the data is handed over (bookkeeping only;
 * the chip still decodes every sample) and rebuilds the signal value from
 * recent history when it's needed, and on resume a
 * short prefix of computed ADPCM codes walks the chip's decoder from its reset
 * state to the exact step size, and close to the signal value, it had at that
 * point. The step only depends on the codes, so it can be hit exactly; the
 * signal decays by 254/256 per sample in the decoder, so any small error in
 * it fades away. To let it fade unheard, the restart begins a little before
 * the pause point (audio that was already heard) and stays muted until the
 * pause point is reached.
 *
 * Positions are kept as an absolute count of samples (per channel) delivered
 * since the last start. KOS's ring write position isn't exposed, but it is
 * that count modulo the ring length: the ring is prefilled whole, then topped
 * up strictly in order.
 *
 * Threading: SndResume_MarkPause() takes no lock, because the game calls
 * PauseCD() from the VMU code while holding io_lock, and the audio thread can
 * be holding the stream mutex while waiting on io_lock inside the callback.
 * Everything else runs under the backend's stream mutex (the callback and the
 * audio thread already do).
 */
#ifndef SND_RESUME_H
#define SND_RESUME_H

#include <stddef.h>
#include <stdint.h>

/* One channel's ADPCM decoder state, as the AICA keeps it. */
typedef struct {
    int16_t signal;
    int16_t step;
} snd_adpcm_state_t;

/* Decoder state at an absolute position in the recorded song data. */
typedef struct {
    uint32_t          index;      /* recorded byte index (one byte per stereo sample) */
    snd_adpcm_state_t l, r;
} snd_adpcm_checkpoint_t;

#define SND_RESUME_CHECKPOINTS 64
#define SND_RESUME_PRIME_MAX   512

typedef struct {
    uint8_t *hist;              /* last `size` song bytes delivered to KOS */
    size_t   size;              /* = two full stereo rings */
    size_t   head;              /* next write index into hist */
    size_t   filled;            /* valid bytes in hist (<= size) */
    size_t   behind;            /* song bytes to replay from hist before new data */
    uint32_t recorded;          /* song bytes recorded since the track started */
    int      ch0;               /* AICA channel carrying the left/mono stream */
    size_t   ring_bytes;        /* KOS ring bytes per channel (the alloc size) */
    int      bits;              /* 4 = ADPCM, 16 = PCM16 (set at start) */
    int      channels;          /* 1 or 2 (set at start) */
    volatile uint32_t written;  /* samples per channel delivered since start */
    volatile uint32_t pause_at; /* absolute sample that was playing at pause */
    volatile int      pause_marked;

    /* ADPCM bookkeeping (stereo .adp only). */
    snd_adpcm_state_t      track_l, track_r;   /* state after all recorded data */
    snd_adpcm_checkpoint_t cp[SND_RESUME_CHECKPOINTS];
    int                    cp_head, cp_count;

    /* State-restoring prefix for the current start. */
    uint8_t  prime[SND_RESUME_PRIME_MAX];
    size_t   prime_len, prime_pos;
    uint32_t unmute_at;         /* samples since start; 0 = don't hold muted */
} snd_resume_t;

/* Allocate the history. Call right before snd_stream_alloc(), which it uses
 * to learn the AICA channel the stream will be given. Returns 0 on success;
 * on failure pause/resume falls back to a plain restart. */
int  SndResume_Init(snd_resume_t *r, size_t ring_bytes_per_channel);

/* New track or full stop: nothing from before is worth replaying, and the
 * chip's decoder starts from its reset state. */
void SndResume_Reset(snd_resume_t *r);

/* Call immediately before snd_stream_start*(). Builds the state-restoring
 * prefix when resuming .adp from a pause. */
void SndResume_OnStart(snd_resume_t *r, int bits, int channels);

/* Call immediately after snd_stream_start*() and the backend's volume
 * setup: if this start replays from a pause, mutes the stream until the
 * pause point is reached. Returns once it is safe to set the real volume. */
void SndResume_HoldMutedUntilPausePoint(snd_resume_t *r, void (*set_volume)(int vol));

/* Callback helpers. Take() fills dst with the prefix and any pending replay
 * and returns how many bytes it wrote; Record() appends freshly produced song
 * bytes to the history (and, for .adp, advances the decoder bookkeeping);
 * Delivered() is told the total handed to KOS by this callback. */
size_t SndResume_Take(snd_resume_t *r, uint8_t *dst, size_t want);
void   SndResume_Record(snd_resume_t *r, const uint8_t *src, size_t n);
void   SndResume_Delivered(snd_resume_t *r, size_t n);

/* Pause requested while streaming: note the sample playing now. Lock-free. */
void SndResume_MarkPause(snd_resume_t *r);

/* The stream has just been stopped for that pause: queue for replay
 * everything delivered from the marked sample on. */
void SndResume_OnStopped(snd_resume_t *r);

#endif
