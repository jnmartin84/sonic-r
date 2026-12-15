# How the Dreamcast music pause works

When the game is paused, the music stops dead and stays stopped for as long as
the game is paused. When it's resumed, the music carries on from **the exact
sample it stopped on**, decoded exactly as it would have been without the
pause. On the desktop builds that's one call to SDL_mixer (`Mix_PauseMusic` /
`Mix_ResumeMusic`). On the Dreamcast it takes real work, because KallistiOS has
no way to pause a music stream, and the sound chip can't save its decoder
state. This document explains exactly how it's done.

Files involved:

| File | Role |
|---|---|
| `source/sdl/src/input/input.c` | Calls `PauseCD()` when the pause menu opens, `ResumeCD()` when you pick Resume |
| `source/dc/src/music_dc.c` | `PauseCD()` / `ResumeCD()`, and keeps a paused track counted as "still playing" |
| `source/dc/src/sndwav.c` | `.adp` music backend (decoded by the sound chip) |
| `source/dc/src/sndadx.c` | `.adx` music backend (decoded by the SH4 CPU) |
| `source/dc/src/snd_resume.c` / `.h` | Exact position and decoder-state restore, shared by both backends |

---

## 1. What KOS gives us

Music is streamed with KOS's `snd_stream` API (`kernel/arch/dreamcast/sound/snd_stream.c`):

- **The ring.** Each audio channel (left and right) gets a fixed-size ring buffer in the
  sound chip's memory (the AICA's RAM), which the chip plays in a loop. In both
  backends the ring holds 16,384 samples per channel, about **0.37 s**.
- **Refilling.** Our audio thread calls `snd_stream_poll()` every 20 ms. It reads where the
  chip is playing and tops the ring up from our data callback, so the ring is
  kept nearly full of music that hasn't been heard yet.
- **Start and stop.** `snd_stream_start()` fills the whole ring from the callback and starts
  the chip's channels at the beginning of it. `snd_stream_stop()` halts them.
  There is no pause, and the chip has no pause either. KOS's sound driver can
  only start, stop, and change the volume, pan or rate of a channel.

So a pause has to be a real stop, and a resume has to be a restart. Two
problems have to be solved for that restart to sound like nothing happened.

## 2. Problem one: the position

Stopping throws away everything queued in the ring, which is up to 0.37 s of
music that hasn't been heard yet. Restarting from the file would skip it.

**Solution: keep a copy and replay it.** `snd_resume.c` keeps a history of the
song data handed to KOS. When a pause is requested it reads the chip's current
play position, works out exactly which sample was playing, and on resume feeds
the unheard part again from the history before carrying on with the file.

- **Play position:** `snd_get_pos(channel)` reads the chip's play position. KOS doesn't say
  which channel a stream got, but `snd_stream_alloc()` takes the lowest free
  one with `snd_sfx_chn_alloc()`, so `SndResume_Init()` claims and frees one
  just before the stream is allocated to learn which.
- **Write position:** KOS keeps this private, but it follows from what we've delivered: the
  ring is prefilled whole, then topped up strictly in order, so
  `write = samples delivered since start mod ring size`.
- **Unheard music:** `(write − play) mod ring` is what was queued but not heard; subtracting it
  from the delivered count gives the absolute sample that was playing.
- **No locks:** the pause request itself takes no lock. The VMU save code calls `PauseCD()`
  while holding the file I/O lock, and the audio thread can hold the stream
  lock while waiting for that same file lock, so locking here could deadlock.
  The request just records the position, and the audio thread does the stop.

This is all that's needed for `.adx`: the CPU decodes it into plain PCM, which
has no hidden state, so replaying the bytes reproduces the audio exactly.

## 3. Problem two: the decoder state (`.adp`)

`.adp` is Yamaha ADPCM, decoded by the sound chip itself. ADPCM doesn't store
samples. Each 4-bit code tells the decoder how far to move from where it is,
and the decoder keeps a running **state** per channel:

- **Signal:** the current output value, which decays by 254/256 every sample.
- **Step size:** how big a move each code means, scaled up or down by every code and
  clamped between 127 and 24,576.

The arithmetic is the same as `ymz_step()` / `adpcm2pcm()` in KOS's
`utils/wav2adpcm/wav2adpcm.c`:

```
signal = signal × 254/256
signal += ± (1 + 2·m) × step / 8          (m = code bits 0-2, sign = bit 3)
step    = step × {230,230,230,230,307,409,512,614}[m] / 256,  clamped 127..24576
```

That state exists only inside the chip, and **starting a channel resets it**
to signal 0, step 127. Restart in the middle of a song and the chip decodes the
following codes with the wrong step size, so the music comes out at the wrong
level, muffled and distorted, with left and right wrong in different ways. The
step size never corrects itself, so it can stay wrong until the music happens
to pass through a stretch quiet enough to pin it at the minimum. (An earlier
version of this feature restored the position exactly but not this state,
and pausing made the music muffled.)

The state can't be written to the chip directly. But it can be **steered**.

## 4. The fix: walk the chip's decoder back to where it was

**Bookkeeping.** As each new chunk of `.adp` goes to the chip, the CPU tracks
just the step size through it (34 SH4 instructions per stereo sample, under 1%
of the CPU) and saves it at the start of every chunk as a checkpoint. This
decodes no audio; the chip still decodes every sample it plays.

The signal doesn't need tracking: because the decoder decays it by 254/256
every sample, its value depends only on the last couple of thousand codes. So
when a resume needs the exact state at some sample, it starts from a
checkpoint at least 2,048 samples earlier (exact step, signal guessed as 0)
and decodes forward through the history. The step is exact throughout, and by
the time it arrives, the wrong starting signal has decayed away completely.

**Steering the step size.** The step size moves only by those fixed factors,
regardless of the music, so where it can go from 127 is a fixed map. A
breadth-first search over all 24,450 step values (built when resuming, a few
milliseconds while still on the pause menu, then freed) gives the
shortest sequence of code sizes from 127 to any step. Every step a track
actually reaches was reached from 127 that way, so the target is always on
the map. On real tracks the path is 2 to 8 codes long.

**Steering the signal.** Within each step of the path, the code's sign (and,
for the small codes, its exact size 0 to 3) doesn't affect the step size, so
it's chosen to bring the signal as close as possible to its target. A few
dozen extra codes at the starting step give it time to get there.

**Resuming.** When the music resumes:

1. The restart begins **1,024 samples (23 ms) before the pause point**, music that was
   already heard before the pause.
2. In front of that goes a short prefix of computed codes, 34 to 40 samples on
   real tracks, that walks the chip's decoder from its reset state to the
   exact state at the start of that pre-roll: the step size exactly right,
   the signal very close.
3. The stream is held at **volume 0** through the prefix and the pre-roll. Any
   tiny remaining signal error decays away unheard, since the decoder's
   254/256 decay shrinks it to almost nothing over 1,024 samples.
4. The audio thread watches the chip's play position and **unmutes it as it
   reaches the paused sample**.

From there the chip is decoding the original song data from the original
state. The music continues as if it had never stopped.

## 5. Tested

A host test runs the real `snd_resume.c` (with stand-ins for the KOS headers)
against `.adp` tracks encoded from the original soundtrack. It pauses at
thousands of random points, decodes what the resume hands the chip, starting
from the chip's reset state, and compares it with an uninterrupted decode of
the track:

| | Result |
|---|---|
| Pause points (7 tracks × 1,500) | 10,500 |
| Step size exactly restored | **10,500 / 10,500** |
| Prefix length | 34 to 40 samples (under 1 ms) |
| Worst difference after unmuting | 14 / 32,768 (0.04%), fading to zero |

## 6. What else the restart has to respect

- **The game restarting the track.** While paused, the race loop still asks the music system every frame
  whether the track is playing (`GetLogicalCDTrack()`). `music_dc.c` treats a
  paused track as still current, so the game never decides the track has
  ended and starts it again from the beginning.
- **A quick pause and resume.** If the resume arrives before the audio thread has handled the stop, the
  thread finishes the stop first, then restarts. `wav_play()` doesn't unmute
  while a pause is still pending.
- **Saves and slow loads.** `PauseCD()` / `ResumeCD()` were already used around VMU access and big
  loads on slow media. Those pauses use the same mechanism, so the music no
  longer skips or garbles after a save either.
