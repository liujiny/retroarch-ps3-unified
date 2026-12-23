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

#ifdef PS3_AUDIO_STARVATION_TRACE
#include <sys/sys_time.h>
#endif

#ifdef PS3_AUDIO_OVERLAP
#include "ps3_audio_overlap.h"
#endif
typedef struct
{
#ifdef PS3_AUDIO_OVERLAP
   unsigned repeat_budget;
#ifdef PS3_AUDIO_STARVATION_TRACE
   unsigned overlap_count;
   uint64_t overlap_frames;
#endif
#endif
   fifo_buffer_t *buffer;
   size_t prime_bytes;
   bool primed;
#ifdef PS3_AUDIO_STARVATION_TRACE
   size_t fifo_bytes, high_water, written_bytes;
   unsigned underrun_blocks, trace_count;
   bool in_underrun, recording_episode;
#ifdef PS3_AUDIO_NOTIFY_PROBE
   uint64_t prior_notify;
   unsigned late_count, late_saved;
   struct { uint64_t time, gap; size_t written, available; } late[1024];
#endif
   struct
   {
      uint64_t time;
      size_t available, written;
      unsigned blocks;
   } trace[2048];
#ifdef PS3_AUDIO_PORT_TRACE
   struct {
      uint64_t time;
      size_t written, available;
      int rc;
      unsigned peak_milli;
   } sent[1200];
   int16_t monitor[1200][64][2];
   unsigned sent_count;
#endif
#endif
   sys_ppu_thread_t thread;
   sys_lwmutex_t lock;
   sys_lwcond_t cond;
   uint32_t audio_port;
   bool nonblock;
   bool started;
   volatile bool quit_thread;
} ps3_audio_t;


#ifdef __PSL1GHT__
static void event_loop(void *data)
#else
static void event_loop(uint64_t data)
#endif
{
   float out_tmp[AUDIO_BLOCK_SAMPLES * AUDIO_CHANNELS]
      __attribute__((aligned(16)));
   sys_event_queue_t id;
   sys_ipc_key_t key;
   sys_event_t event;
   ps3_audio_t *aud = (ps3_audio_t*)(uintptr_t)data;

   audioCreateNotifyEventQueue(&id, &key);
   audioSetNotifyEventQueue(key);

   for (;;)
   {
#ifdef PS3_AUDIO_PORT_TRACE
      unsigned trace_slot = 1200;
#endif
      sysEventQueueReceive(id, &event, PS3_SYS_NO_TIMEOUT);

      sysLwMutexLock(&aud->lock, PS3_SYS_NO_TIMEOUT);
      if (aud->quit_thread)
      {
         sysLwMutexUnlock(&aud->lock);
         break;
      }
      {
         const size_t available = FIFO_READ_AVAIL(aud->buffer);
#ifdef PS3_AUDIO_NOTIFY_PROBE
         uint64_t now = sys_time_get_system_time();
         if (aud->primed && aud->prior_notify && now-aud->prior_notify>8000)
         {
            ++aud->late_count;
            if (aud->late_saved < sizeof(aud->late)/sizeof(aud->late[0]))
            {
               unsigned n=aud->late_saved++;
               aud->late[n].time=now;
               aud->late[n].gap=now-aud->prior_notify;
               aud->late[n].written=aud->written_bytes;
               aud->late[n].available=available;
            }
         }
         aud->prior_notify=now;
#endif
#ifdef PS3_AUDIO_PORT_TRACE
         if (aud->written_bytes >= 1780u * 6406u &&
             aud->written_bytes <= 2070u * 6406u && aud->sent_count < 1200)
         {
            trace_slot = aud->sent_count++;
            aud->sent[trace_slot].time = sys_time_get_system_time();
            aud->sent[trace_slot].written = aud->written_bytes;
            aud->sent[trace_slot].available = available;
         }
#endif
         if (!aud->primed && available >= aud->prime_bytes)
            aud->primed = true;
#ifdef PS3_AUDIO_STARVATION_TRACE
         if (available > aud->high_water)
            aud->high_water = available;
         if (aud->primed && available < sizeof(out_tmp))
         {
            ++aud->underrun_blocks;
            if (!aud->in_underrun)
               aud->recording_episode = aud->trace_count < sizeof(aud->trace) / sizeof(aud->trace[0]);
            if (!aud->in_underrun && aud->recording_episode)
            {
               const unsigned i = aud->trace_count++;
               aud->trace[i].time = sys_time_get_system_time();
               aud->trace[i].available = available;
               aud->trace[i].written = aud->written_bytes;
            }
            if (aud->recording_episode)
               ++aud->trace[aud->trace_count - 1].blocks;
            aud->in_underrun = true;
         }
         else
            aud->in_underrun = false;
#endif
         if (aud->primed && available >= sizeof(out_tmp))
            fifo_read(aud->buffer, out_tmp, sizeof(out_tmp));
         else
            memset(out_tmp, 0, sizeof(out_tmp));
      }
      sysLwCondSignal(&aud->cond);
      sysLwMutexUnlock(&aud->lock);

#ifdef PS3_AUDIO_PORT_TRACE
      int port_rc =
#endif
      audioAddData(aud->audio_port, out_tmp,
            AUDIO_BLOCK_SAMPLES, 1.0);
#ifdef PS3_AUDIO_PORT_TRACE
      if (trace_slot < 1200)
      {
         unsigned sample, channel;
         float peak = 0.0f;
         aud->sent[trace_slot].rc = port_rc;
         for (sample=0; sample<64; ++sample)
            for (channel=0; channel<2; ++channel)
            {
               unsigned j;
               float sum=0.0f;
               for (j=0;j<4;++j)
               {
                  float value=out_tmp[(sample*4+j)*2+channel];
                  float magnitude=value<0?-value:value;
                  if(magnitude>peak) peak=magnitude;
                  sum+=value;
               }
               sum*=0.25f;
               if(sum>1.0f) sum=1.0f;
               if(sum< -1.0f) sum= -1.0f;
               aud->monitor[trace_slot][sample][channel]=(int16_t)(sum*32767.0f);
            }
         aud->sent[trace_slot].peak_milli=(unsigned)(peak*1000.0f);
      }
#endif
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
   if(global->console.sound.mode == SOUND_MODE_HEADSET)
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
#ifdef PS3_AUDIO_STARVATION_TRACE
   data->fifo_bytes = bytes_per_block * fifo_blocks;
#endif
   if (new_rate)
      *new_rate = AUDIO_RATE;

   sysLwMutexCreate(&data->lock, &lock_attr);
   sysLwCondCreate(&data->cond, &data->lock, &cond_attr);

   audioPortStart(data->audio_port);
   data->started = true;
   sysThreadCreate(&data->thread, event_loop,
#ifdef __PSL1GHT__
   data,
#else
   (uint64_t)(uintptr_t)data,
#endif
   PS3_AUDIO_THREAD_PRIORITY, 0x1000, SYS_THREAD_CREATE_JOINABLE, (char*)"sound");

   return data;
}

static ssize_t ps3_audio_write(void *data, const void *buf, size_t size)
{
   ps3_audio_t *aud = data;
   size_t written = 0;
   const uint8_t *input = (const uint8_t*)buf;
   sysLwMutexLock(&aud->lock, PS3_SYS_NO_TIMEOUT);
#ifdef PS3_AUDIO_OVERLAP
   if (aud->primed && !aud->nonblock && !aud->quit_thread &&
       size % (2*sizeof(float)) == 0 && size <= 16384)
   {
      const size_t frame_bytes = 2*sizeof(float);
      size_t queued = FIFO_READ_AVAIL(aud->buffer);
      unsigned frames = (unsigned)(size/frame_bytes);
      if (queued < aud->prime_bytes/2)
      {
         unsigned lag;
         float mixed[2*PS3_OVERLAP_FRAMES];
         aud->repeat_budget += frames/6;
         if (aud->repeat_budget > PS3_MAX_REPEAT)
            aud->repeat_budget = PS3_MAX_REPEAT;
         if (FIFO_WRITE_AVAIL(aud->buffer) >= size + aud->repeat_budget*frame_bytes &&
             (lag=ps3_audio_overlap((const float*)buf,frames,aud->repeat_budget,mixed)) != 0)
         {
            fifo_write(aud->buffer,input,(frames-PS3_OVERLAP_FRAMES)*frame_bytes);
            fifo_write(aud->buffer,mixed,PS3_OVERLAP_FRAMES*frame_bytes);
            fifo_write(aud->buffer,input+(frames-lag)*frame_bytes,lag*frame_bytes);
            aud->repeat_budget -= lag;
#ifdef PS3_AUDIO_STARVATION_TRACE
            ++aud->overlap_count;
            aud->overlap_frames += lag;
            aud->written_bytes += size + lag*frame_bytes;
#endif
            sysLwMutexUnlock(&aud->lock);
            return size;
         }
      }
      else
         aud->repeat_budget=0;
   }
#endif
   while (written < size && !aud->quit_thread)
   {
      size_t avail = FIFO_WRITE_AVAIL(aud->buffer);
      size_t chunk = size - written;
      avail -= avail % (AUDIO_CHANNELS * sizeof(float));
      if (!avail)
      {
         if (aud->nonblock)
            break;
         if (sysLwCondWait(&aud->cond, 0) != CELL_OK)
         {
            sysLwMutexUnlock(&aud->lock);
            return written ? (ssize_t)written : -1;
         }
         continue;
      }
      if (chunk > avail)
         chunk = avail;
      fifo_write(aud->buffer, input + written, chunk);
      written += chunk;
#ifdef PS3_AUDIO_STARVATION_TRACE
      aud->written_bytes += chunk;
#endif
   }
   sysLwMutexUnlock(&aud->lock);
   return written;
}

static bool ps3_audio_stop(void *data)
{
   ps3_audio_t *aud = data;
   if (aud->started)
   {
      audioPortStop(aud->audio_port);
      aud->started = false;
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
   {
      sysLwMutexLock(&aud->lock, PS3_SYS_NO_TIMEOUT);
      aud->nonblock = toggle;
      sysLwCondSignal(&aud->cond);
      sysLwMutexUnlock(&aud->lock);
   }
}

static void ps3_audio_free(void *data)
{
   uint64_t val;
   ps3_audio_t *aud = data;

   sysLwMutexLock(&aud->lock, PS3_SYS_NO_TIMEOUT);
   aud->quit_thread = true;
   sysLwCondSignal(&aud->cond);
   sysLwMutexUnlock(&aud->lock);
   ps3_audio_start(aud, false);
   sysThreadJoin(aud->thread, &val);

   ps3_audio_stop(aud);
   audioPortClose(aud->audio_port);
   audioQuit();
#ifdef PS3_AUDIO_STARVATION_TRACE
   {
      FILE *log = aud->written_bytes ? fopen("/dev_hdd0/tmp/ps3_audio_starvation.csv", "w") : NULL;
      if (log)
      {
         unsigned i;
         fprintf(log, "# fifo_bytes=%lu prime_bytes=%lu high_water=%lu total_written=%lu underrun_blocks=%u\n",
               (unsigned long)aud->fifo_bytes, (unsigned long)aud->prime_bytes,
               (unsigned long)aud->high_water, (unsigned long)aud->written_bytes,
               aud->underrun_blocks);
         fprintf(log, "time_us,available_bytes,written_bytes,blocks\n");
         for (i = 0; i < aud->trace_count; ++i)
            fprintf(log, "%llu,%lu,%lu,%u\n", (unsigned long long)aud->trace[i].time,
                  (unsigned long)aud->trace[i].available, (unsigned long)aud->trace[i].written,
                  aud->trace[i].blocks);
         fclose(log);
      }
   }
#endif
#ifdef PS3_AUDIO_NOTIFY_PROBE
   {
      FILE *log=aud->written_bytes ? fopen("/dev_hdd0/tmp/ddpdfk_audio_service.csv","w") : NULL;
      if (log)
      {
         unsigned n;
         fprintf(log,"# total_late=%u recorded=%u total_written=%lu\n",aud->late_count,aud->late_saved,(unsigned long)aud->written_bytes);
#ifdef PS3_AUDIO_OVERLAP
         fprintf(log,"# overlap_calls=%u overlap_frames=%llu\n",aud->overlap_count,(unsigned long long)aud->overlap_frames);
#endif
         fprintf(log,"time_us,gap_us,written_bytes,queued_bytes\n");
         for(n=0;n<aud->late_saved;++n)
            fprintf(log,"%llu,%llu,%lu,%lu\n",(unsigned long long)aud->late[n].time,
                  (unsigned long long)aud->late[n].gap,(unsigned long)aud->late[n].written,
                  (unsigned long)aud->late[n].available);
         fclose(log);
      }
   }
#endif
#ifdef PS3_AUDIO_PORT_TRACE
   {
      unsigned i;
      FILE *out=fopen("/dev_hdd0/tmp/ddpdfk_port.s16be","wb");
      if(out) {
         fwrite(aud->monitor,sizeof(aud->monitor[0]),aud->sent_count,out);
         fclose(out);
      }
      out=fopen("/dev_hdd0/tmp/ddpdfk_port.csv","w");
      if(out) {
         fprintf(out,"time_us,written,available,port_rc,peak_milli\n");
         for(i=0;i<aud->sent_count;++i)
            fprintf(out,"%llu,%lu,%lu,%d,%u\n",(unsigned long long)aud->sent[i].time,
                    (unsigned long)aud->sent[i].written,(unsigned long)aud->sent[i].available,
                    aud->sent[i].rc,aud->sent[i].peak_milli);
         fclose(out);
      }
   }
#endif
   fifo_free(aud->buffer);

   sysLwCondDestroy(&aud->cond);
   sysLwMutexDestroy(&aud->lock);

   free(data);
}

static bool ps3_audio_use_float(void *data)
{
   return true;
}

#ifdef PS3_AUDIO_RECOVERY_PACING
bool ps3_audio_needs_refill(void *data)
{
   ps3_audio_t *aud = (ps3_audio_t*)data;
   bool refill;
   sysLwMutexLock(&aud->lock, PS3_SYS_NO_TIMEOUT);
   refill = aud->started && !aud->nonblock &&
         FIFO_READ_AVAIL(aud->buffer) < aud->prime_bytes;
   sysLwMutexUnlock(&aud->lock);
   return refill;
}
#endif

static size_t ps3_audio_write_avail(void *data)
{
   ps3_audio_t *aud = (ps3_audio_t*)data;
   size_t bytes;
   sysLwMutexLock(&aud->lock, PS3_SYS_NO_TIMEOUT);
   bytes = FIFO_WRITE_AVAIL(aud->buffer);
   sysLwMutexUnlock(&aud->lock);
   return bytes;
}

static size_t ps3_audio_buffer_size(void *data)
{
   ps3_audio_t *aud = (ps3_audio_t*)data;
   /* fifo_new reserves one extra sentinel byte. Capacity is immutable. */
   return aud->buffer->size - 1;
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
   ps3_audio_buffer_size
};
