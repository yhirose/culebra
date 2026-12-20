// raylib's audio module as culebra compiles it: standalone, so the Audio
// namespace links neither raylib's core nor SDL (raylib itself is built with
// SUPPORT_MODULE_RAUDIO off, and this is the only copy of the module). The
// options live here, not in CMake, for the reason culebra_sqlite3.c gives.
// raudio.c includes "raudio.h" (src/runtime/raudio.h) in this mode.

#define RAUDIO_STANDALONE
#define SUPPORT_MODULE_RAUDIO 1
#define SUPPORT_FILEFORMAT_WAV 1
#define SUPPORT_FILEFORMAT_OGG 1
#define SUPPORT_FILEFORMAT_MP3 1
#define SUPPORT_FILEFORMAT_QOA 0
#define SUPPORT_FILEFORMAT_FLAC 0
#define SUPPORT_FILEFORMAT_XM 0
#define SUPPORT_FILEFORMAT_MOD 0

#include <stdarg.h>
#include <stdio.h>

#include "culebra_period.h"

// The period raudio asks for when it opens the device: Audio.latency's, in
// frames at the device's own rate (below).
static unsigned culebra_period_frames(void);
#define AUDIO_DEVICE_PERIOD_SIZE_IN_FRAMES culebra_period_frames()

// Standalone raudio logs through printf, onto the program's stdout. Only
// warnings and worse are worth a line, and they go to stderr, spelled the
// way raylib's own logger spells them (4 is raudio's LOG_WARNING).
static void culebra_raudio_trace(int level, const char* fmt, ...) {
  if (level < 4) return;
  va_list ap;
  va_start(ap, fmt);
  fputs(level >= 6 ? "FATAL: " : level >= 5 ? "ERROR: " : "WARNING: ", stderr);
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
}
#define TRACELOG(level, ...) culebra_raudio_trace(level, __VA_ARGS__)

// miniaudio is vendor/miniaudio's, not the copy raylib keeps beside raudio.c,
// so the device layer can move ahead of a raylib release (CMakeLists.txt
// checks it is the newer of the two). raudio.c includes its own copy by a path
// relative to itself, which no include path can redirect, so the copy is let
// through empty: miniaudio's declarations come first (they include no
// <windows.h>), defining the guard that skips the copy's, and miniaudio_c set
// here skips the copy's implementation. vendor/miniaudio's implementation then
// follows raudio.c, after raudio's own <windows.h> prelude, as raudio's include
// would have placed it, with the options raudio.c defined.
//
// Its null backend is left out: where no other backend starts, miniaudio falls
// back to it and reports a device, which plays to nobody.
#define MA_NO_NULL
#include "../../vendor/miniaudio/miniaudio.h"
#ifdef MA_HAS_NULL
#error "miniaudio's null backend is in, so a machine with no audio reports a device"
#endif
#define miniaudio_c
#include "../../vendor/raylib/src/raudio.c"
#undef miniaudio_c
#include "../../vendor/miniaudio/miniaudio.h"

// --- the output's period (culebra_period.h) ---------------------------------

static double culebra_period_asked = 0;

void culebra_period_ask(double seconds) { culebra_period_asked = seconds; }

// Read while InitAudioDevice builds its config, its context already open:
// the frames of the period asked for at the default output's own rate (the
// rate raudio opens it at), 0 for miniaudio's own.
static unsigned culebra_period_frames(void) {
  if (culebra_period_asked <= 0) return 0;
  ma_uint32 rate = 48000;
  ma_device_info info;
  if (ma_context_get_device_info(&AUDIO.System.context, ma_device_type_playback, NULL, &info) == MA_SUCCESS &&
      info.nativeDataFormatCount > 0 && info.nativeDataFormats[0].sampleRate > 0)
    rate = info.nativeDataFormats[0].sampleRate;
  unsigned frames = (unsigned)(culebra_period_asked * rate + 0.5);
  return frames > 0 ? frames : 1;
}

double culebra_period(void) {
  if (!IsAudioDeviceReady() || AUDIO.System.device.playback.internalSampleRate == 0) return 0;
  return (double)AUDIO.System.device.playback.internalPeriodSizeInFrames /
         AUDIO.System.device.playback.internalSampleRate;
}

// --- microphone capture (culebra_capture.h) ---------------------------------
//
// Playback keeps raudio's own context; capture opens a context of its own, so
// a program that only listens never touches the output device. The device
// thread writes into a ring and the caller reads from it: miniaudio's ring is
// single-producer single-consumer and lock-free, which is this shape exactly.

#include "culebra_capture.h"

struct CulebraCapture {
  ma_device device;
  ma_pcm_rb ring;
  unsigned channels;
};

static ma_context g_capture_ctx;

int culebra_capture_init(void) {
  ma_context_config cfg = ma_context_config_init();
  return ma_context_init(NULL, 0, &cfg, &g_capture_ctx) == MA_SUCCESS;
}

int culebra_capture_present(void) {
  ma_device_info* playback;
  ma_uint32 playback_count;
  ma_device_info* capture;
  ma_uint32 capture_count = 0;
  if (ma_context_get_devices(&g_capture_ctx, &playback, &playback_count,
                             &capture, &capture_count) != MA_SUCCESS)
    return 0;
  return capture_count > 0;
}

static void capture_callback(ma_device* device, void* out, const void* in,
                             ma_uint32 frames) {
  CulebraCapture* c = (CulebraCapture*)device->pUserData;
  const float* src = (const float*)in;
  (void)out;
  while (frames > 0) {
    ma_uint32 n = frames;
    void* dst = NULL;
    if (ma_pcm_rb_acquire_write(&c->ring, &n, &dst) != MA_SUCCESS || n == 0) {
      return;  // the reader fell behind: the newest frames are the ones lost
    }
    memcpy(dst, src, (size_t)n * c->channels * sizeof(float));
    ma_pcm_rb_commit_write(&c->ring, n);
    src += (size_t)n * c->channels;
    frames -= n;
  }
}

CulebraCapture* culebra_capture_open(unsigned rate, unsigned channels,
                                     unsigned ring_frames) {
  CulebraCapture* c = (CulebraCapture*)RL_CALLOC(1, sizeof(CulebraCapture));
  if (c == NULL) return NULL;
  c->channels = channels;
  if (ma_pcm_rb_init(ma_format_f32, channels, ring_frames, NULL, NULL,
                     &c->ring) != MA_SUCCESS) {
    RL_FREE(c);
    return NULL;
  }
  ma_device_config cfg = ma_device_config_init(ma_device_type_capture);
  cfg.capture.format = ma_format_f32;
  cfg.capture.channels = channels;
  cfg.sampleRate = rate;
  cfg.dataCallback = capture_callback;
  cfg.pUserData = c;
  if (ma_device_init(&g_capture_ctx, &cfg, &c->device) != MA_SUCCESS) {
    ma_pcm_rb_uninit(&c->ring);
    RL_FREE(c);
    return NULL;
  }
  return c;
}

void culebra_capture_close(CulebraCapture* c) {
  if (c == NULL) return;
  ma_device_uninit(&c->device);  // stops the thread before the ring goes
  ma_pcm_rb_uninit(&c->ring);
  RL_FREE(c);
}

// Both are no-ops on a device already in that state.
void culebra_capture_start(CulebraCapture* c) { ma_device_start(&c->device); }
void culebra_capture_stop(CulebraCapture* c) { ma_device_stop(&c->device); }

int culebra_capture_running(const CulebraCapture* c) {
  return ma_device_is_started(&c->device);
}

size_t culebra_capture_waiting(CulebraCapture* c) {
  return ma_pcm_rb_available_read(&c->ring);
}

size_t culebra_capture_read(CulebraCapture* c, float* out, size_t frames) {
  size_t got = 0;
  while (got < frames) {
    ma_uint32 n = (ma_uint32)(frames - got);
    void* src = NULL;
    if (ma_pcm_rb_acquire_read(&c->ring, &n, &src) != MA_SUCCESS || n == 0)
      break;
    memcpy(out + got * c->channels, src, (size_t)n * c->channels * sizeof(float));
    ma_pcm_rb_commit_read(&c->ring, n);
    got += n;
  }
  return got;
}

void culebra_capture_shutdown(void) { ma_context_uninit(&g_capture_ctx); }

// --- a recording read as floats (culebra_decode.h) ---------------------------

#include "culebra_decode.h"

#include <limits.h>

int culebra_decode(const char* fmt, const unsigned char* data, size_t len,
                   void (*sink)(void* ctx, unsigned rate, unsigned channels,
                                const float* frames, unsigned long long count),
                   void* ctx) {
  unsigned rate = 0, channels = 0;
  unsigned long long count = 0;
  float* frames = NULL;
  if (strcmp(fmt, ".wav") == 0) {
    drwav_uint64 n = 0;
    frames = drwav_open_memory_and_read_pcm_frames_f32(data, len, &channels, &rate, &n, NULL);
    count = n;
  } else if (strcmp(fmt, ".mp3") == 0) {
    drmp3_config config = {0};
    drmp3_uint64 n = 0;
    frames = drmp3_open_memory_and_read_pcm_frames_f32(data, len, &config, &n, NULL);
    rate = config.sampleRate;
    channels = config.channels;
    count = n;
  } else if (strcmp(fmt, ".ogg") == 0 && len <= INT_MAX) {
    int error = 0;
    stb_vorbis* v = stb_vorbis_open_memory(data, (int)len, &error, NULL);
    if (v == NULL) return 0;
    stb_vorbis_info info = stb_vorbis_get_info(v);
    size_t floats = (size_t)stb_vorbis_stream_length_in_samples(v) * (size_t)info.channels;
    rate = info.sample_rate;
    channels = (unsigned)info.channels;
    frames = floats <= INT_MAX ? RL_MALLOC(floats * sizeof(float)) : NULL;
    if (frames != NULL)
      count = (unsigned long long)stb_vorbis_get_samples_float_interleaved(
          v, info.channels, frames, (int)floats);
    stb_vorbis_close(v);
  }
  if (frames == NULL) return 0;
  sink(ctx, rate, channels, frames, count);
  RL_FREE(frames);
  return 1;
}
