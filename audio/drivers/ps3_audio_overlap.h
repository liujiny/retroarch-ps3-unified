/* Insert a short stereo segment using a waveform-matched overlap.
 * The input and inserted segment both play at the device sample rate. */
#define PS3_OVERLAP_FRAMES 48
#define PS3_MAX_REPEAT 192
static unsigned ps3_audio_overlap(const float *input, unsigned frames,
      unsigned budget, float *tail)
{
   const unsigned overlap = PS3_OVERLAP_FRAMES;
   unsigned best = 0, lag, i;
   float best_error = 0.0f;
   if (frames < overlap + 32 || budget < 32)
      return 0;
   if (budget > PS3_MAX_REPEAT)
      budget = PS3_MAX_REPEAT;
   if (budget > frames - overlap)
      budget = frames - overlap;
   const float *end = input + (frames - overlap) * 2;
   for (lag = 32; lag <= budget; ++lag)
   {
      const float *candidate = end - lag * 2;
      float error = 0.0f;
      for (i = 0; i < overlap; i += 4)
      {
         float l = end[2*i] - candidate[2*i];
         float r = end[2*i+1] - candidate[2*i+1];
         error += l*l + r*r;
      }
      if (!best || error <= best_error)
      {
         best = lag;
         best_error = error;
      }
   }
   for (i = 0; i < overlap; ++i)
   {
      float w = (float)i / (float)(overlap-1);
      const float *early = end - best*2 + i*2;
      tail[2*i] = end[2*i] + w*(early[0]-end[2*i]);
      tail[2*i+1] = end[2*i+1] + w*(early[1]-end[2*i+1]);
   }
   return best;
}
