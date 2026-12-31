/*  RetroArch - A frontend for libretro.
 *  Copyright (C) 2010-2014 - Hans-Kristian Arntzen
 *  Copyright (C) 2011-2017 - Daniel De Matteis
 *
 *  RetroArch is free software: you can redistribute it and/or modify it under the terms
 *  of the GNU General Public License as published by the Free Software Found-
 *  ation, either version 3 of the License, or (at your option) any later version.
 *
 *  RetroArch is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
 *  without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
 *  PURPOSE.  See the GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along with RetroArch.
 *  If not, see <http://www.gnu.org/licenses/>.
 */

#include <stdlib.h>
#include <string.h>

#include <queues/fifo_queue.h>

#include <defines/ps3_defines.h>

#include "../audio_driver.h"

#define AUDIO_BLOCKS 8
#define AUDIO_CHANNELS 2
#define AUDIO_RATE 48000
#define AUDIO_MAX_LATENCY_MS 256
#ifndef PS3_AUDIO_THREAD_PRIORITY
#define PS3_AUDIO_THREAD_PRIORITY 1500
#endif

/* Bound on any wait for the audio thread to consume, in microseconds
 * (sysLwCondWait's unit; 0 there means no timeout at all), and how many
 * of them before the caller gets the pass back. */
#define PS3_AUDIO_WAIT_US            100000
#define PS3_AUDIO_WAIT_LAPS          8
#define PS3_AUDIO_FADEIN_FRAMES      64u
#define PS3_AUDIO_UNDERRUN_PATIENCE  4u

typedef struct
{
   fifo_buffer_t *buffer;
   size_t prime_bytes;
   size_t reprime_bytes;
   bool primed;
   bool underrun;
   unsigned underrun_hold;
   bool reset_last;
   sys_ppu_thread_t thread;
   sys_lwmutex_t lock;
   sys_lwcond_t cond;
   uint32_t audio_port;
   bool nonblock;
   bool started;
   volatile bool quit_thread;
} ps3_audio_t;


#ifdef __PSL1GHT__
static void ps3_event_loop(void *data)
#else
static void ps3_event_loop(uint64_t data)
#endif
{
   float out_tmp[AUDIO_BLOCK_SAMPLES * AUDIO_CHANNELS]
      __attribute__((aligned(16)));
   float last_l = 0.0f;
   float last_r = 0.0f;
   sys_event_queue_t id;
   sys_ipc_key_t key;
   sys_event_t event;
   ps3_audio_t *aud = (ps3_audio_t*)(uintptr_t)data;

   audioCreateNotifyEventQueue(&id, &key);
   audioSetNotifyEventQueue(key);

   while (!aud->quit_thread)
   {
      bool got_block = false;
      bool fade_in   = false;
      bool clear_last = false;
      unsigned i;

      sysEventQueueReceive(id, &event, PS3_SYS_NO_TIMEOUT);

      sysLwMutexLock(&aud->lock, PS3_SYS_NO_TIMEOUT);
      if (aud->quit_thread)
      {
         sysLwCondSignal(&aud->cond);
         sysLwMutexUnlock(&aud->lock);
         break;
      }
      if (aud->reset_last)
      {
         aud->reset_last = false;
         clear_last      = true;
      }
      {
         const size_t available = FIFO_READ_AVAIL(aud->buffer);
         if (!aud->primed && available >= aud->prime_bytes)
            aud->primed = true;
         if (aud->primed && available >= sizeof(out_tmp))
         {
            /* After an underrun, wait briefly for a 2-block reserve before
             * resuming so trickling frames do not cause rapid on/off clicks. */
            if (aud->underrun && available < aud->reprime_bytes
                  && aud->underrun_hold < PS3_AUDIO_UNDERRUN_PATIENCE)
            {
               aud->underrun_hold++;
            }
            else
            {
               fifo_read(aud->buffer, out_tmp, sizeof(out_tmp));
               got_block          = true;
               fade_in            = aud->underrun;
               aud->underrun      = false;
               aud->underrun_hold = 0;
            }
         }
         else
         {
            aud->underrun      = true;
            aud->underrun_hold = 0;
         }
      }
      sysLwCondSignal(&aud->cond);
      sysLwMutexUnlock(&aud->lock);

      if (clear_last)
      {
         last_l = 0.0f;
         last_r = 0.0f;
      }

      if (got_block)
      {
         if (fade_in)
         {
            for (i = 0; i < PS3_AUDIO_FADEIN_FRAMES; i++)
            {
               const float a   = (float)(i + 1u) * (1.0f / (float)PS3_AUDIO_FADEIN_FRAMES);
               const float inv = 1.0f - a;
               out_tmp[i * 2u + 0u] = last_l * inv + out_tmp[i * 2u + 0u] * a;
               out_tmp[i * 2u + 1u] = last_r * inv + out_tmp[i * 2u + 1u] * a;
            }
         }
         last_l = out_tmp[AUDIO_BLOCK_SAMPLES * 2u - 2u];
         last_r = out_tmp[AUDIO_BLOCK_SAMPLES * 2u - 1u];
      }
      else if (last_l == 0.0f && last_r == 0.0f)
      {
         memset(out_tmp, 0, sizeof(out_tmp));
      }
      else
      {
         /* Smooth exponential fade-out on underrun instead of hard-zero click. */
         for (i = 0; i < AUDIO_BLOCK_SAMPLES; i++)
         {
            last_l *= 0.97f;
            last_r *= 0.97f;
            out_tmp[i * 2u + 0u] = last_l;
            out_tmp[i * 2u + 1u] = last_r;
         }
         if (last_l < 1e-6f && last_l > -1e-6f)
            last_l = 0.0f;
         if (last_r < 1e-6f && last_r > -1e-6f)
            last_r = 0.0f;
      }

      audioAddData(aud->audio_port, out_tmp,
            AUDIO_BLOCK_SAMPLES, 1.0);
   }

   audioRemoveNotifyEventQueue(key);
   sysThreadExit(0);
}

static void *ps3_audio_init(const char *device,
      unsigned rate, unsigned latency,
      unsigned block_frames,
      unsigned *new_rate)
{
   audioPortParam params;
   size_t fifo_blocks;
   const size_t bytes_per_block =
         AUDIO_BLOCK_SAMPLES * AUDIO_CHANNELS * sizeof(float);
   ps3_audio_t *data                 = NULL;
#ifdef __PSL1GHT__
   sys_lwmutex_attr_t lock_attr      =
   {SYS_LWMUTEX_ATTR_PROTOCOL, SYS_LWMUTEX_ATTR_RECURSIVE, "\0"};
   sys_lwcond_attr_t cond_attr       = {"\0"};
#else
   sys_lwmutex_attr_t lock_attr;
   sys_lwcond_attr_t cond_attr;

   sys_lwmutex_attribute_initialize(lock_attr);
   sys_lwcond_attribute_initialize(cond_attr);
#endif

   data                              = calloc(1, sizeof(*data));
   if (!data)
      return NULL;

   audioInit();

   params.numChannels                = AUDIO_CHANNELS;
   params.numBlocks                  = AUDIO_BLOCKS;
   params.param_attrib               = 0;
#if 0
#ifdef HAVE_HEADSET
   if (global->console.sound.mode == SOUND_MODE_HEADSET)
      params.param_attrib            = CELL_AUDIO_PORTATTR_OUT_SECONDARY;
#endif
#endif

   if (audioPortOpen(&params, &data->audio_port) != CELL_OK)
   {
      audioQuit();
      free(data);
      return NULL;
   }

   /* Keep the physical CellAudio port at eight blocks. The frontend
    * latency setting controls the separate software queue in device frames. */
   if (latency > AUDIO_MAX_LATENCY_MS)
      latency = AUDIO_MAX_LATENCY_MS;
   fifo_blocks = (AUDIO_RATE * latency + AUDIO_BLOCK_SAMPLES * 1000 - 1)
      / (AUDIO_BLOCK_SAMPLES * 1000);
   if (fifo_blocks < AUDIO_BLOCKS)
      fifo_blocks = AUDIO_BLOCKS;
   data->buffer = fifo_new(bytes_per_block * fifo_blocks);
   if (!data->buffer)
   {
      audioPortClose(data->audio_port);
      audioQuit();
      free(data);
      return NULL;
   }
   /* A larger queue does not build reserve if vblank already paces the
    * producer. Gate the first real block until the requested reserve exists.
    * Retain the original low-latency start for an eight-block queue. */
   data->prime_bytes = fifo_blocks > AUDIO_BLOCKS
      ? bytes_per_block * (fifo_blocks - 1) : bytes_per_block;
   data->reprime_bytes = bytes_per_block * 2;
   data->underrun      = true;
   if (new_rate)
      *new_rate = AUDIO_RATE;

   sysLwMutexCreate(&data->lock, &lock_attr);
   sysLwCondCreate(&data->cond, &data->lock, &cond_attr);

   audioPortStart(data->audio_port);
   data->started = true;
   sysThreadCreate(&data->thread, ps3_event_loop,
#ifdef __PSL1GHT__
   data,
#else
   (uint64_t)(uintptr_t)data,
#endif
   PS3_AUDIO_THREAD_PRIORITY, 0x1000, SYS_THREAD_CREATE_JOINABLE, (char*)"sound");

   return data;
}

static ssize_t ps3_audio_write(void *data, const void *s, size_t len)
{
   ps3_audio_t *aud     = data;
   size_t written       = 0;
   const uint8_t *input = (const uint8_t*)s;

   sysLwMutexLock(&aud->lock, PS3_SYS_NO_TIMEOUT);
   while (written < len && !aud->quit_thread)
   {
      size_t avail = FIFO_WRITE_AVAIL(aud->buffer);
      size_t chunk = len - written;
      avail -= avail % (AUDIO_CHANNELS * sizeof(float));
      if (!avail)
      {
         int laps = PS3_AUDIO_WAIT_LAPS;
         if (aud->nonblock || !aud->started)
            break;
         while (!aud->quit_thread && aud->started)
         {
            sysLwCondWait(&aud->cond, PS3_AUDIO_WAIT_US);
            avail = FIFO_WRITE_AVAIL(aud->buffer);
            avail -= avail % (AUDIO_CHANNELS * sizeof(float));
            if (avail)
               break;
            if (--laps < 0)
               break;
         }
         if (!avail)
            break;
      }
      if (chunk > avail)
         chunk = avail;
      fifo_write(aud->buffer, input + written, chunk);
      written += chunk;
   }
   sysLwMutexUnlock(&aud->lock);
   return (ssize_t)written;
}

static bool ps3_audio_stop(void *data)
{
   ps3_audio_t *aud = data;
   if (aud->started)
   {
      audioPortStop(aud->audio_port);
      aud->started = false;
      sysLwMutexLock(&aud->lock, PS3_SYS_NO_TIMEOUT);
      aud->underrun      = true;
      aud->underrun_hold = 0;
      aud->reset_last    = true;
      sysLwMutexUnlock(&aud->lock);
   }
   return true;
}

static bool ps3_audio_start(void *data, bool is_shutdown)
{
   ps3_audio_t *aud = data;
   if (!aud->started)
   {
      audioPortStart(aud->audio_port);
      aud->started = true;
   }
   return true;
}

static bool ps3_audio_alive(void *data)
{
   ps3_audio_t *aud = data;
   if (!aud)
      return false;
   return aud->started;
}

static void ps3_audio_set_nonblock_state(void *data, bool toggle)
{
   ps3_audio_t *aud = data;
   if (aud)
      aud->nonblock = toggle;
}

static void ps3_audio_free(void *data)
{
   uint64_t val;
   ps3_audio_t *aud = data;

   aud->quit_thread = true;
   ps3_audio_start(aud, false);
   sysThreadJoin(aud->thread, &val);

   ps3_audio_stop(aud);
   audioPortClose(aud->audio_port);
   audioQuit();
   fifo_free(aud->buffer);

   sysLwMutexDestroy(&aud->lock);
   sysLwCondDestroy(&aud->cond);

   free(data);
}

static bool ps3_audio_use_float(void *data) { return true; }

static size_t ps3_audio_write_avail(void *data)
{
   size_t avail;
   ps3_audio_t *aud = data;
   sysLwMutexLock(&aud->lock, PS3_SYS_NO_TIMEOUT);
   avail = FIFO_WRITE_AVAIL(aud->buffer);
   sysLwMutexUnlock(&aud->lock);
   return avail;
}

static size_t ps3_audio_buffer_size(void *data)
{
   ps3_audio_t *aud = data;
   /* The fifo's capacity, one less than its slot count. */
   return aud->buffer->size - 1;
}

/* Sleep on the condition the output thread signals after every block
 * it takes from the fifo, until at least len bytes fit, len capped at
 * half the fifo so the wait always ends. Returns the free space then,
 * or 0 once the port has been stopped. */
static size_t ps3_audio_wait_writable(void *data, size_t len)
{
   ps3_audio_t *aud = data;
   size_t avail     = 0;
   int laps         = PS3_AUDIO_WAIT_LAPS;

   if (len > (aud->buffer->size - 1) / 2)
      len = (aud->buffer->size - 1) / 2;

   sysLwMutexLock(&aud->lock, PS3_SYS_NO_TIMEOUT);
   for (;;)
   {
      if (!aud->started || aud->quit_thread)
      {
         avail = 0;
         break;
      }
      avail = FIFO_WRITE_AVAIL(aud->buffer);
      if (avail >= len)
         break;
      /* Timed and capped, as in the write: no room after this many
       * waits is a thread that has stopped consuming, and the pass is
       * handed back as no space coming from this call. */
      sysLwCondWait(&aud->cond, PS3_AUDIO_WAIT_US);
      if (--laps < 0)
      {
         avail = 0;
         break;
      }
   }
   sysLwMutexUnlock(&aud->lock);
   return avail;
}

audio_driver_t audio_ps3 = {
   ps3_audio_init,
   ps3_audio_write,
   ps3_audio_stop,
   ps3_audio_start,
   ps3_audio_alive,
   ps3_audio_set_nonblock_state,
   ps3_audio_free,
   ps3_audio_use_float,
   "ps3",
   NULL,
   NULL,
   ps3_audio_write_avail,
   ps3_audio_buffer_size,
   NULL, /* write_raw */
   ps3_audio_wait_writable
};
