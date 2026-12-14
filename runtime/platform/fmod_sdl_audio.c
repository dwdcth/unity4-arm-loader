/* Unity 4.7 Android FMODAudioDevice playback. Unity supplies the mixer via
 * RegisterNatives. SDL replaces AudioTrack and owns the output device. */
#include "fmod_sdl_audio.h"
#include "jni_base.h"
#include <SDL2/SDL.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum { SAMPLE_RATE, BLOCK_FRAMES, BLOCK_COUNT, MIXER_READY };
enum { CHANNELS = 2, MAX_FRAMES = 8192 };

typedef struct {
  void *env, *device;
  int (*info)(void *, void *, int);
  int (*mix)(void *, void *, void *);
  SDL_atomic_t stop;
  SDL_Thread *thread;
} FmodOutput;

static FmodOutput output;

static int info(FmodOutput *out, int key) {
  return out->info(out->env, out->device, key);
}

static int mixer(void *userdata) {
  FmodOutput *out = userdata;
  int16_t pcm[MAX_FRAMES * CHANNELS];
  SDL_AudioDeviceID dev = 0;
  int rate = 0, frames = 0, playing = 0, retries = 0;
  Uint32 target = 0;
  int trace = getenv("U4_AUDIOLOG") != NULL;
  unsigned mixed = 0;
  int peak = 0;
  while (!SDL_AtomicGet(&out->stop)) {
    int hz = info(out, SAMPLE_RATE);
    int block = hz > 0 ? info(out, BLOCK_FRAMES) : 0;
    int ready = hz >= 8000 && hz <= 192000 && block > 0 && block <= MAX_FRAMES &&
                info(out, MIXER_READY) == 1;
    if (dev && (!ready || hz != rate || block != frames ||
                (playing && SDL_GetAudioDeviceStatus(dev) == SDL_AUDIO_STOPPED))) {
      SDL_CloseAudioDevice(dev);
      dev = 0;
      playing = 0;
    }
    if (!ready) {
      SDL_Delay(20);
      continue;
    }
    Uint32 bytes = block * CHANNELS * sizeof *pcm;
    if (!dev) {
      SDL_AudioSpec want = {0};
      want.freq = hz;
      want.channels = CHANNELS;
      want.format = AUDIO_S16SYS;
      want.samples = 512;
      dev = SDL_OpenAudioDevice(NULL, 0, &want, NULL, 0);
      if (!dev) {
        if (!(retries++ % 10)) fprintf(stderr, "[FMOD] SDL open failed: %s\n", SDL_GetError());
        SDL_Delay(250);
        continue;
      }
      rate = hz;
      frames = block;
      int blocks = info(out, BLOCK_COUNT);
      target = bytes * SDL_clamp(blocks, 2, 4);
      if (target < 2 * want.samples * CHANNELS * sizeof *pcm)
        target = 2 * want.samples * CHANNELS * sizeof *pcm;
      fprintf(stderr, "[FMOD] %s %d Hz stereo S16, %d frames, queue %u bytes\n",
              SDL_GetCurrentAudioDriver(), rate, frames, target);
    }
    /* AudioTrack.write blocks for backpressure. Bound SDL's queue explicitly
     * and prefill it before starting playback, independently of nativeRender. */
    if (SDL_GetQueuedAudioSize(dev) >= target) {
      if (!playing) {
        SDL_PauseAudioDevice(dev, 0);
        playing = 1;
      }
      SDL_Delay(4);
      continue;
    }
    void *buffer = jni_shim_direct_buffer(pcm, bytes);
    if (out->mix(out->env, out->device, buffer) != 0) {
      SDL_Delay(10);
      continue;
    }
    if (SDL_QueueAudio(dev, pcm, bytes) != 0) {
      fprintf(stderr, "[FMOD] queue failed: %s\n", SDL_GetError());
      SDL_CloseAudioDevice(dev);
      dev = 0;
      playing = 0;
      SDL_Delay(100);
      continue;
    }
    if (trace) {
      for (int i = 0; i < frames * CHANNELS; ++i) {
        int value = abs((int)pcm[i]);
        if (value > peak) peak = value;
      }
      mixed += frames;
      if (mixed >= (unsigned)rate * 2) {
        fprintf(stderr, "[FMOD] peak=%d queued=%u\n", peak, SDL_GetQueuedAudioSize(dev));
        peak = 0;
        mixed = 0;
      }
    }
  }
  if (dev) SDL_CloseAudioDevice(dev);
  return 0;
}

void u4_audio_start(void *env) {
  static uintptr_t device[4];
  if (output.thread) return;
  int (*init)(void *, void *) = jni_shim_find_native("fmodInitJni");
  output.info = jni_shim_find_native("fmodGetInfo");
  output.mix = jni_shim_find_native("fmodProcess");
  if (!init || !output.info || !output.mix) {
    fprintf(stderr, "[FMOD] playback natives missing\n");
    return;
  }
  output.env = env;
  output.device = u4_make_fake_obj(device, sizeof device);
  init(env, output.device);
  SDL_AtomicSet(&output.stop, 0);
  output.thread = SDL_CreateThread(mixer, "FMODAudioDevice", &output);
  if (!output.thread) fprintf(stderr, "[FMOD] thread failed: %s\n", SDL_GetError());
}

void u4_audio_stop(void) {
  if (!output.thread) return;
  SDL_AtomicSet(&output.stop, 1);
  SDL_WaitThread(output.thread, NULL);
  output.thread = NULL;
}
