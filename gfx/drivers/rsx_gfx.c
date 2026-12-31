/*  RetroArch - A frontend for libretro.
 *  Copyright (C) 2020 Google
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

#include <stdio.h>
#include <string.h>
#include <malloc.h>
#include <unistd.h>

#include <time.h>
#include <math.h>

#include <retro_inline.h>
#include <retro_math.h>
#include <encodings/utf.h>
#include <formats/image.h>
#include <string/stdstring.h>
#include <gfx/math/matrix_4x4.h>

#ifdef HAVE_CONFIG_H
#include "../../config.h"
#endif

#ifdef HAVE_MENU
#include "../../menu/menu_driver.h"
#endif

#ifdef HAVE_GFX_WIDGETS
#include "../gfx_widgets.h"
#endif

#ifdef __PSL1GHT__
#include <fcntl.h>
#include <rsx/rsx.h>
#include <rsx/nv40.h>
#include <ppu-types.h>
#include <sys/mutex.h>
#endif

#include "../../driver.h"
#include "../../retroarch.h"
#ifdef HAVE_THREADS
#include "../video_thread_wrapper.h"
#endif

#define RSX_MAX_BUFFERS 2
#define RSX_MAX_MENU_BUFFERS 2
#define RSX_MAX_TEXTURES 4
#define RSX_MAX_SHADERS 6
#define RSX_MAX_VERTICES 256
#define RSX_MAX_TEXTURE_VERTICES 8192 /* Cross-frame ring buffer for menu/UI quads */
#define RSX_MAX_FONT_VERTICES 16380 /* 2730 * 6, triangle/glyph aligned per-font ring */

#define RSX_SHADER_CRT_EASYMODE 0
#define RSX_SHADER_ZFAST_CRT    1
#define RSX_SHADER_CRT_GDV_MINI 2
#define RSX_SHADER_FAKELOTTES   3
#define RSX_CRT_SHADER_COUNT    4
#define RSX_SHADER_MENU         (RSX_MAX_SHADERS - 2)
#define RSX_SHADER_STOCK_BLEND  (RSX_MAX_SHADERS - 1)

/* Shader objects */
extern const u8 modern_opaque_vpo_end[];
extern const u8 modern_opaque_vpo[];
extern const u32 modern_opaque_vpo_size;
extern const u8 modern_opaque_fpo_end[];
extern const u8 modern_opaque_fpo[];
extern const u32 modern_opaque_fpo_size;

extern const u8 modern_alpha_blend_vpo_end[];
extern const u8 modern_alpha_blend_vpo[];
extern const u32 modern_alpha_blend_vpo_size;
extern const u8 modern_alpha_blend_fpo_end[];
extern const u8 modern_alpha_blend_fpo[];
extern const u32 modern_alpha_blend_fpo_size;

extern const u8 crt_easymode_vpo[];
extern const u8 crt_easymode_fpo[];
extern const u8 zfast_crt_fpo[];
extern const u8 crt_gdv_mini_fpo[];
extern const u8 fakelottes_fpo[];

typedef struct
{
   float x, y;
   float w, h;
   float min, max;
   float scale[4];
   float offset[4];
} rsx_viewport_t;

/* Packed: vertex arrays already get 128-byte base alignment from rsxMemalign;
 * dropping per-vertex 128B padding cuts vertex VRAM usage by 75%. */
typedef struct
{
   float x, y;
   float u, v;
   float r, g, b, a;
} rsx_vertex_t;

typedef struct
{
   gcmTexture tex;
   u32 *data;
   u32 offset;
   u32 alloc_size;
   u32 wrap_s;
   u32 wrap_t;
   u32 min_filter;
   u32 mag_filter;
   u32 width;
   u32 height;
   bool in_main_pool;
} rsx_texture_t;

#ifdef HAVE_OVERLAY
typedef struct
{
   rsx_vertex_t *vertices;
   rsx_texture_t texture;
} rsx_overlay_t;
#endif

typedef struct
{
   int height;
   int width;
   int id;
   uint32_t *ptr;
   /* Internal stuff */
   uint32_t offset;
} rsx_buffer;

typedef struct
{
   video_viewport_t vp;
   rsx_buffer buffers[RSX_MAX_BUFFERS];
#if defined(HAVE_MENU_BUFFER)
   rsx_buffer menuBuffers[RSX_MAX_MENU_BUFFERS];
   int menuBuffer;
#endif
   int currentBuffer, nextBuffer;
   gcmContextData* context;
   u32* depth_buffer;

#if defined(HAVE_MENU_BUFFER)
   gcmSurface surface[RSX_MAX_BUFFERS + RSX_MAX_MENU_BUFFERS];
#else
   gcmSurface surface[RSX_MAX_BUFFERS];
#endif
   rsx_texture_t texture[RSX_MAX_TEXTURES];
   rsx_texture_t menu_texture;
   rsx_vertex_t *vertices;
   rsx_vertex_t *texture_vertices;
   int tex_index;
   int vert_idx;
   int texture_vert_idx;
   int font_vert_idx;
   u32 pos_offset[RSX_MAX_SHADERS];
   u32 uv_offset[RSX_MAX_SHADERS];
   u32 col_offset[RSX_MAX_SHADERS];
   rsxProgramConst  *proj_matrix[RSX_MAX_SHADERS];
   rsxProgramConst  *bgcolor[RSX_MAX_SHADERS];
   rsxProgramConst  *crt_texture_size[RSX_CRT_SHADER_COUNT];
   rsxProgramConst  *crt_output_size[RSX_CRT_SHADER_COUNT];
   int crt_shader_id; /* -1 = off, 0..RSX_CRT_SHADER_COUNT-1 = built-in CRT (.cgp) */
   unsigned crt_filter_mode; /* video_rsx_crt: 0=off/.cgp, 1=zfast, 2=gdv, 3=lottes, 4=easymode */
   float crt_tex_w, crt_tex_h, crt_out_w, crt_out_h;
   bool  crt_params_valid[RSX_CRT_SHADER_COUNT];
   float crt_cached_tex_w[RSX_CRT_SHADER_COUNT];
   float crt_cached_tex_h[RSX_CRT_SHADER_COUNT];
   float crt_cached_out_w[RSX_CRT_SHADER_COUNT];
   float crt_cached_out_h[RSX_CRT_SHADER_COUNT];
   float crt_cached_is_vert[RSX_CRT_SHADER_COUNT];
   rsxProgramAttrib *pos_index[RSX_MAX_SHADERS];
   rsxProgramAttrib *col_index[RSX_MAX_SHADERS];
   rsxProgramAttrib *uv_index[RSX_MAX_SHADERS];
   rsxProgramAttrib *tex_unit[RSX_MAX_SHADERS];
   void *vp_ucode[RSX_MAX_SHADERS];
   void *fp_ucode[RSX_MAX_SHADERS];
   rsxVertexProgram *vpo[RSX_MAX_SHADERS];
   rsxFragmentProgram *fpo[RSX_MAX_SHADERS];
   u32 *fp_buffer[RSX_MAX_SHADERS];
   u32 fp_offset[RSX_MAX_SHADERS];
   math_matrix_4x4 mvp, mvp_no_rot;
   const shader_backend_t* shader;
   void* shader_data;
   void* renderchain_data;
   void* ctx_data;
   const gfx_ctx_driver_t* ctx_driver;

   video_info_t video_info;

   float menu_texture_alpha;

#ifdef HAVE_OVERLAY
   rsx_overlay_t *overlay;
   unsigned overlays;
   bool overlay_enable;
   bool overlay_full_screen;
#endif

   unsigned rotation;

   u16 width;
   u16 height;
   u16 menu_width;
   u16 menu_height;
   u32 depth_pitch;
   u32 depth_offset;

   bool menu_frame_enable;
#if defined(HAVE_MENU_BUFFER)
   bool has_menu_buffers;
#endif
   /* The menu's scissor rectangle (top-down), kept so that text, which
    * moves the viewport, can put it back */
   bool menu_scissor_on;
   unsigned menu_scissor[4];
   bool rgb32;
   bool vsync;
   bool flip_pending;
   bool smooth;
   bool keep_aspect;
   bool should_resize;
   bool msg_rendering_enabled;
   bool shared_context_use;
   u8 surface_dirty_mask;
   int last_clear_vp_x;
   int last_clear_vp_y;
   unsigned last_clear_vp_w;
   unsigned last_clear_vp_h;
   unsigned last_clear_rot;
} rsx_t;

#include "../font_driver.h"

#include "../../configuration.h"
#include "../../command.h"
#include "../../driver.h"

#include "../../retroarch.h"
#include "../../runloop.h"
#include "../../verbosity.h"

#ifndef HAVE_THREADS
#include "../../tasks/tasks_internal.h"
#endif

#include <defines/ps3_defines.h>

#define CB_SIZE		0x100000
/* PSL1GHT librsx only uses CB_SIZE (1 MiB) from host_addr for the command FIFO;
 * core DMA engines map their own 1 MiB bounce buffers via gcmMapMainMemory.
 * Shrinking HOST_SIZE from 32 MiB to 4 MiB reclaims 28 MiB of XDR RAM, and
 * [1 MiB, 3 MiB) inside host_addr serves as a zero-extra-XDR 2 MiB
 * GCM_LOCATION_CELL ring pool (4 x 512 KiB) for arcade game frame textures. */
#define HOST_SIZE                (4*1024*1024)
#define RSX_MAIN_TEX_POOL_OFFSET (1*1024*1024)
#define RSX_MAIN_TEX_SLOT_BYTES  (512*1024)

static u8  *ps3_rsx_main_tex_base   = NULL;
static u32  ps3_rsx_main_tex_offset = 0;

#ifdef __PSL1GHT__
#include <rsx/rsx.h>
#include <rsx/nv40.h>
#include <ppu-types.h>
#include <ppu-lv2.h>
#include <sys/systime.h>
#include <sysutil/video.h>
#include <rsx/gcm_sys.h>
#include <io/pad.h>
#endif
#include "../bitmapfont.h"

#define rsx_context_bind_hw_render(rsx, enable) \
   if (rsx->shared_context_use) \
      rsx->ctx_driver->bind_hw_render(rsx->ctx_data, enable)

#define RSX_FONT_EMIT(c, vx, vy) \
   font_vertex[     2 * (6 * i + c) + 0] = (x + (delta_x + off_x + vx * width) * scale) * inv_win_width; \
   font_vertex[     2 * (6 * i + c) + 1] = (y + (delta_y - off_y - vy * height) * scale) * inv_win_height; \
   font_tex_coords[ 2 * (6 * i + c) + 0] = (tex_x + vx * width) * inv_tex_size_x; \
   font_tex_coords[ 2 * (6 * i + c) + 1] = (tex_y + vy * height) * inv_tex_size_y

#define MAX_MSG_LEN_CHUNK 64

typedef struct
{
   rsx_t *rsx;
   rsx_vertex_t *vertices;
   rsx_texture_t texture;
   rsxProgramConst *proj_matrix;
   rsxProgramAttrib *pos_index;
   rsxProgramAttrib *uv_index;
   rsxProgramAttrib *col_index;
   rsxProgramAttrib *tex_unit;
   rsxVertexProgram* vpo;
   rsxFragmentProgram* fpo;
   void *vp_ucode;
   void *fp_ucode;
   const font_renderer_driver_t *font_driver;
   void *font_data;
   struct font_atlas *atlas;
   video_font_raster_block_t *block;
   u32 tex_width;
   u32 tex_height;
   u32 fp_offset;
   u32 pos_offset;
   u32 uv_offset;
   u32 col_offset;
   int vert_idx;
} rsx_font_t;

static void rsx_wait_rsx_idle(gcmContextData *context);
static void rsx_clear_surface(rsx_t* rsx);
#ifdef __PSL1GHT__
void ps3_rsx_ctx_lock(void);
void ps3_rsx_ctx_unlock(void);
static void ps3_rsx_free_early_loading_buf(void);
static rsx_t *ps3_rsx_active_drv = NULL;

#ifndef RSX_INIT_DIAG_LOG
#define RSX_INIT_DIAG_LOG 0
#endif

#if RSX_INIT_DIAG_LOG
#include <sys/stat.h>
#include <sys/systime.h>
static int rsx_diag_budget       = 128;
static int rsx_diag_trans_budget = 24;
static int rsx_diag_err_budget   = 16;
static int rsx_diag_wf_tries     = -1;
static int rsx_diag_flip_ok      = -1;
static int rsx_diag_flip_buf     = -1;
static unsigned rsx_diag_fnum    = 0;
static unsigned rsx_diag_skip_cnt = 0;
static unsigned rsx_diag_crt_patch_cnt = 0;
static int rsx_diag_prev_menu    = -1;
static int rsx_diag_prev_sid     = -1;

static void rsx_diag_rotate_if_needed(void)
{
   struct stat st;
   if (stat("/dev_hdd0/tmp/rsx_init_diag.log", &st) == 0 && st.st_size >= 65536)
   {
      unlink("/dev_hdd0/tmp/rsx_init_diag.prev.log");
      rename("/dev_hdd0/tmp/rsx_init_diag.log", "/dev_hdd0/tmp/rsx_init_diag.prev.log");
   }
}

static void rsx_diag_log(const char *msg)
{
   char line[320];
   int fd, n;
   if (!msg || rsx_diag_budget <= 0)
      return;
   rsx_diag_budget--;
   n = snprintf(line, sizeof(line), "[%llu] %s",
         (unsigned long long)((uint64_t)sysGetSystemTime() / 1000ULL), msg);
   if (n <= 0)
      return;
   if (n >= (int)sizeof(line))
      n = (int)sizeof(line) - 1;
   fd = open("/dev_hdd0/tmp/rsx_init_diag.log",
         O_WRONLY | O_CREAT | O_APPEND, 0666);
   if (fd < 0)
      return;
   if (write(fd, line, (size_t)n) < 0) { }
   close(fd);
}
#endif
#endif

static const float rsx_vertexes[8] = {
   0, 0,
   1, 0,
   0, 1,
   1, 1
};

static const float rsx_tex_coords[8] = {
   0, 1,
   1, 1,
   0, 0,
   1, 0
};


/*
 * FORWARD DECLARATIONS
 */

static void rsx_set_viewport(void *data, unsigned vp_width,
      unsigned vp_height, bool force_full, bool allow_rotate);

/*
 * DISPLAY DRIVER
 */

static const float *gfx_display_rsx_get_default_vertices(void)
{
   return &rsx_vertexes[0];
}

static const float *gfx_display_rsx_get_default_tex_coords(void)
{
   return &rsx_tex_coords[0];
}

static void *gfx_display_rsx_get_default_mvp(void *data)
{
   rsx_t *rsx = (rsx_t*)data;

   if (!rsx)
      return NULL;

   return &rsx->mvp_no_rot;
}

static void gfx_display_rsx_draw(gfx_display_ctx_draw_t *draw,
      void *data, unsigned video_width, unsigned video_height)
{
   unsigned i;
   rsx_viewport_t vp;
   int end_vert_idx;
   rsx_vertex_t *vertices   = NULL;
   rsx_texture_t *texture   = NULL;
   const float *vertex      = NULL;
   const float *tex_coord   = NULL;
   const float *color       = NULL;
   rsx_t             *rsx   = (rsx_t*)data;

   if (!rsx || !draw)
      return;

   texture                  = (rsx_texture_t *)draw->texture;
   vertex                   = draw->coords->vertex;
   tex_coord                = draw->coords->tex_coord;
   color                    = draw->coords->color;

   if (!vertex)
      vertex                = &rsx_vertexes[0];
   if (!tex_coord)
      tex_coord             = &rsx_tex_coords[0];
   if (!draw->texture)
      return;

   {
      /* Keep viewport scale/offset in float precision to match font rendering
       * (roundf) and avoid truncation jitter during scrolling/zooming. */
      float fx = draw->x;
      float fy = (float)rsx->height - draw->y - draw->height;
      float fw = draw->width;
      float fh = draw->height;
      int cx0, cy0, cx1, cy1;

      if (     fw <= 0.0f || fh <= 0.0f
            || fx >= (float)rsx->width || fy >= (float)rsx->height
            || fx + fw <= 0.0f || fy + fh <= 0.0f)
         return;
      cx0 = MAX((int)floorf(fx), 0);
      cy0 = MAX((int)floorf(fy), 0);
      cx1 = MIN((int)ceilf(fx + fw), (int)rsx->width);
      cy1 = MIN((int)ceilf(fy + fh), (int)rsx->height);
      if (cx1 <= cx0 || cy1 <= cy0)
         return;

      vp.min                = 0.0f;
      vp.max                = 1.0f;
      vp.scale[0]           = fw *  0.5f;
      vp.scale[1]           = fh * -0.5f;
      vp.scale[2]           = (vp.max - vp.min) * 0.5f;
      vp.scale[3]           = 0.0f;
      vp.offset[0]          = fx + fw * 0.5f;
      vp.offset[1]          = fy + fh * 0.5f;
      vp.offset[2]          = (vp.max + vp.min) * 0.5f;
      vp.offset[3]          = 0.0f;

      rsxSetViewport(rsx->context, cx0, cy0, cx1 - cx0, cy1 - cy0,
            vp.min, vp.max, vp.scale, vp.offset);
   }

   rsxInvalidateTextureCache(rsx->context, GCM_INVALIDATE_TEXTURE);
   rsxLoadTexture(rsx->context, rsx->tex_unit[RSX_SHADER_STOCK_BLEND]->index, &texture->tex);
   rsxTextureControl(rsx->context, rsx->tex_unit[RSX_SHADER_STOCK_BLEND]->index,
         GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
   rsxTextureFilter(rsx->context, rsx->tex_unit[RSX_SHADER_STOCK_BLEND]->index, 0,
         texture->min_filter, texture->mag_filter, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
   rsxTextureWrapMode(rsx->context, rsx->tex_unit[RSX_SHADER_STOCK_BLEND]->index, texture->wrap_s,
         texture->wrap_t, GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);

#if RSX_MAX_TEXTURE_VERTICES > 0
   if (draw->coords->vertices > RSX_MAX_TEXTURE_VERTICES)
      return;
   /* Cross-frame ring buffer: only stall GPU when wrapping back to slot 0 so
    * PPU never overwrites vertices the RSX is still reading from prior frames. */
   end_vert_idx             = rsx->texture_vert_idx + draw->coords->vertices;
   if (end_vert_idx > RSX_MAX_TEXTURE_VERTICES)
   {
      rsx_wait_rsx_idle(rsx->context);
      rsx->texture_vert_idx = 0;
      end_vert_idx          = draw->coords->vertices;
   }
   vertices                 = &rsx->texture_vertices[rsx->texture_vert_idx];
#else
   /* Smoother gfx at the cost of unmanaged rsx memory */
   rsx->texture_vert_idx    = 0;
   end_vert_idx             = draw->coords->vertices;
   vertices                 = (rsx_vertex_t *)rsxMemalign(128, sizeof(rsx_vertex_t) * draw->coords->vertices);
#endif
   for (i = 0; i < (int)draw->coords->vertices; i++)
   {
      vertices[i].x         = *vertex++;
      vertices[i].y         = *vertex++;
      vertices[i].u         = *tex_coord++;
      vertices[i].v         = *tex_coord++;
      vertices[i].r         = *color++;
      vertices[i].g         = *color++;
      vertices[i].b         = *color++;
      vertices[i].a         = *color++;
   }
   rsxAddressToOffset(&vertices[0].x,
         &rsx->pos_offset[RSX_SHADER_STOCK_BLEND]);
   rsxAddressToOffset(&vertices[0].u,
         &rsx->uv_offset[RSX_SHADER_STOCK_BLEND]);
   rsxAddressToOffset(&vertices[0].r,
         &rsx->col_offset[RSX_SHADER_STOCK_BLEND]);
   rsx->texture_vert_idx  = end_vert_idx;

   rsxBindVertexArrayAttrib(rsx->context, rsx->pos_index[RSX_SHADER_STOCK_BLEND]->index, 0,
         rsx->pos_offset[RSX_SHADER_STOCK_BLEND], sizeof(rsx_vertex_t), 2,
         GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
   rsxBindVertexArrayAttrib(rsx->context, rsx->uv_index[RSX_SHADER_STOCK_BLEND]->index, 0,
         rsx->uv_offset[RSX_SHADER_STOCK_BLEND], sizeof(rsx_vertex_t), 2,
         GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
   rsxBindVertexArrayAttrib(rsx->context, rsx->col_index[RSX_SHADER_STOCK_BLEND]->index, 0,
         rsx->col_offset[RSX_SHADER_STOCK_BLEND], sizeof(rsx_vertex_t), 4,
         GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);

   rsxLoadVertexProgram(rsx->context, rsx->vpo[RSX_SHADER_STOCK_BLEND],
         rsx->vp_ucode[RSX_SHADER_STOCK_BLEND]);
   rsxSetVertexProgramParameter(rsx->context,
         rsx->vpo[RSX_SHADER_STOCK_BLEND], rsx->proj_matrix[RSX_SHADER_STOCK_BLEND],
         (float *)&rsx->mvp_no_rot);
   rsxLoadFragmentProgramLocation(rsx->context,
         rsx->fpo[RSX_SHADER_STOCK_BLEND], rsx->fp_offset[RSX_SHADER_STOCK_BLEND],
         GCM_LOCATION_RSX);

   rsxClearSurface(rsx->context, GCM_CLEAR_Z);
   rsxDrawVertexArray(rsx->context, GCM_TYPE_TRIANGLE_STRIP, 0, draw->coords->vertices);
}

static void gfx_display_rsx_scissor_begin(void *data,
      unsigned video_width,
      unsigned video_height,
      int x, int y,
      unsigned width, unsigned height)
{
   rsx_t *rsx = (rsx_t *)data;
   int max_w  = (rsx && rsx->width  > 0) ? (int)rsx->width  : (int)video_width;
   int max_h  = (rsx && rsx->height > 0) ? (int)rsx->height : (int)video_height;
   int x0     = MAX(x, 0);
   int y0     = MAX(y, 0);
   int x1     = MIN(x + (int)width,  max_w);
   int y1     = MIN(y + (int)height, max_h);
   int sw     = (x1 > x0) ? (x1 - x0) : ((max_w > 0) ? 1 : 0);
   int sh     = (y1 > y0) ? (y1 - y0) : ((max_h > 0) ? 1 : 0);
   if (x1 <= x0) x0 = 0;
   if (y1 <= y0) y0 = 0;
   /* @y counts from the top, as the surface does (the draw flips the
    * menu's bottom-up positions the same way) */
   rsx->menu_scissor_on = true;
   rsx->menu_scissor[0] = (unsigned)x0;
   rsx->menu_scissor[1] = (unsigned)y0;
   rsx->menu_scissor[2] = (unsigned)sw;
   rsx->menu_scissor[3] = (unsigned)sh;
   rsxSetScissor(rsx->context, (u16)x0, (u16)y0, (u16)sw, (u16)sh);
}

static void gfx_display_rsx_scissor_end(
      void *data,
      unsigned video_width,
      unsigned video_height)
{
   rsx_t *rsx = (rsx_t *)data;
   rsx->menu_scissor_on = false;
   rsxSetScissor(rsx->context, 0, 0, video_width, video_height);
}

/* rsx_set_viewport leaves the scissor on the game's viewport. Text and
 * menu drawing must not inherit that: with a 4:3 game loaded it cut the
 * menu drawn after a line of text to the middle of the screen, and text
 * ignored the menu's own clipping. Back to the menu's scissor, or the
 * whole screen. */
static void rsx_menu_scissor_restore(rsx_t *rsx)
{
   if (rsx->menu_scissor_on)
      rsxSetScissor(rsx->context, rsx->menu_scissor[0],
            rsx->menu_scissor[1], rsx->menu_scissor[2],
            rsx->menu_scissor[3]);
   else
      rsxSetScissor(rsx->context, 0, 0, rsx->width, rsx->height);
}

static void gfx_display_rsx_blend_begin(void *data)
{
   rsx_t *rsx = (rsx_t *)data;
   rsxSetBlendEnable(rsx->context,     GCM_TRUE);
   rsxSetBlendFunc(rsx->context,       GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA, GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA);
   rsxSetBlendEquation(rsx->context,   GCM_FUNC_ADD,  GCM_FUNC_ADD);
#if 0
   rsxSetBlendEnableMrt(rsx->context,  GCM_TRUE, GCM_TRUE, GCM_TRUE);
   rsxSetDepthFunc(rsx->context,       GCM_LESS);
   rsxSetDepthTestEnable(rsx->context, GCM_FALSE);
   rsxSetAlphaFunc(rsx->context,       GCM_ALWAYS, 0);
   rsxSetAlphaTestEnable(rsx->context, GCM_TRUE);
#endif
}

static void gfx_display_rsx_blend_end(void *data)
{
   rsx_t *rsx = (rsx_t *)data;
   rsxSetBlendEnable(rsx->context, GCM_FALSE);
#if 0
   rsxSetBlendEnableMrt(rsx->context, GCM_FALSE, GCM_FALSE, GCM_FALSE);
#endif
}

/*
 * FONT DRIVER
 */

static void rsx_font_free(void *data,
      bool is_threaded)
{
   rsx_font_t *font = (rsx_font_t*)data;
   if (!font)
      return;

   if (font->font_driver && font->font_data)
      font->font_driver->free(font->font_data);

   if (is_threaded)
   {
      if (
            font->rsx &&
            font->rsx->ctx_driver &&
            font->rsx->ctx_driver->make_current)
         font->rsx->ctx_driver->make_current(true);
   }

   if (font->rsx && font->rsx->context)
   {
#ifdef __PSL1GHT__
      ps3_rsx_ctx_lock();
#endif
      rsxClearSurface(font->rsx->context, GCM_CLEAR_Z);

      /* Drain the RSX command queue before freeing font memory.
       * Do NOT queue gcmSetWaitFlip() here: without a pending flip (especially
       * in HSYNC mode or across core/pixel-format reinits), gcmSetWaitFlip
       * deadlocks the RSX command processor and leaves the screen permanently
       * black while audio keeps playing. rsx_wait_rsx_idle() uses a unique
       * backend label serial to wait until all queued GPU work finishes. */
      rsx_wait_rsx_idle(font->rsx->context);
#ifdef __PSL1GHT__
      ps3_rsx_ctx_unlock();
#endif
   }

   if (font->texture.data)
      rsxFree(font->texture.data);
   if (font->vertices)
      rsxFree(font->vertices);

   free(font);
}

static bool rsx_font_upload_atlas(rsx_t *rsx, rsx_font_t *font)
{
   u8 *texbuffer               = (u8 *)font->texture.data;
   const u8 *atlas_data        = (u8 *)font->atlas->buffer;
   /* Texture pitch equals the atlas width, so the dirty row band is
    * contiguous in both buffers and one memcpy of just that band
    * suffices; the initial upload (dirty rect covering everything
    * after the renderer pre-cache) still transfers the full atlas. */
   unsigned y0                 = font->atlas->dirty_y0;
   unsigned y1                 = font->atlas->dirty_y1;
   if (y1 > font->atlas->height || y1 <= y0)
   {
      y0 = 0;
      y1 = font->atlas->height;
   }
   memcpy(texbuffer   + (size_t)y0 * font->atlas->width,
          atlas_data  + (size_t)y0 * font->atlas->width,
          (size_t)(y1 - y0) * font->atlas->width);

   font->texture.tex.format    = GCM_TEXTURE_FORMAT_B8 | GCM_TEXTURE_FORMAT_LIN;
   font->texture.tex.mipmap    = 1;
   font->texture.tex.dimension = GCM_TEXTURE_DIMS_2D;
   font->texture.tex.cubemap   = GCM_FALSE;
   font->texture.tex.remap     = (
           (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT)
         | (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT)
         | (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT)
         | (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT)
         | (GCM_TEXTURE_REMAP_COLOR_B    << GCM_TEXTURE_REMAP_COLOR_B_SHIFT)
         | (GCM_TEXTURE_REMAP_COLOR_B    << GCM_TEXTURE_REMAP_COLOR_G_SHIFT)
         | (GCM_TEXTURE_REMAP_COLOR_B    << GCM_TEXTURE_REMAP_COLOR_R_SHIFT)
         | (GCM_TEXTURE_REMAP_COLOR_B    << GCM_TEXTURE_REMAP_COLOR_A_SHIFT));
   font->texture.tex.width     = font->tex_width;
   font->texture.tex.height    = font->tex_height;
   font->texture.tex.depth     = 1;
   font->texture.tex.pitch     = font->tex_width;
   font->texture.tex.location  = GCM_LOCATION_RSX;
   font->texture.tex.offset    = font->texture.offset;
   font->texture.wrap_s        = GCM_TEXTURE_CLAMP_TO_EDGE;
   font->texture.wrap_t        = GCM_TEXTURE_CLAMP_TO_EDGE;
   font->texture.min_filter    = GCM_TEXTURE_LINEAR;
   font->texture.mag_filter    = GCM_TEXTURE_LINEAR;

   rsxInvalidateTextureCache(rsx->context, GCM_INVALIDATE_TEXTURE);
   rsxLoadTexture(rsx->context, font->tex_unit->index, &font->texture.tex);
   rsxTextureControl(rsx->context, font->tex_unit->index,
         GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
   rsxTextureFilter(rsx->context, font->tex_unit->index,
         0, font->texture.min_filter,
         font->texture.mag_filter, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
   rsxTextureWrapMode(rsx->context, font->tex_unit->index,
         font->texture.wrap_s, font->texture.wrap_t,
         GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);

   return true;
}

static void *rsx_font_init(void *data,
      const char *font_path, float font_size,
      bool is_threaded)
{
   rsx_font_t *font         = (rsx_font_t*)calloc(1, sizeof(*font));

   if (!font)
      return NULL;

   font->rsx                = (rsx_t *)data;

   if (!font_renderer_create_default(
            &font->font_driver,
            &font->font_data, font_path, font_size, FONT_ATLAS_FORMAT_A8))
   {
      free(font);
      return NULL;
   }

   if (is_threaded)
      if (
               font->rsx
            && font->rsx->ctx_driver
            && font->rsx->ctx_driver->make_current)
         font->rsx->ctx_driver->make_current(false);

   font->atlas              = font->font_driver->get_atlas(font->font_data);

   font->vpo                = font->rsx->vpo[RSX_SHADER_STOCK_BLEND];
   font->fpo                = font->rsx->fpo[RSX_SHADER_STOCK_BLEND];
   font->fp_ucode           = font->rsx->fp_ucode[RSX_SHADER_STOCK_BLEND];
   font->vp_ucode           = font->rsx->vp_ucode[RSX_SHADER_STOCK_BLEND];
   font->fp_offset          = font->rsx->fp_offset[RSX_SHADER_STOCK_BLEND];

   font->proj_matrix        = font->rsx->proj_matrix[RSX_SHADER_STOCK_BLEND];
   font->pos_index          = font->rsx->pos_index[RSX_SHADER_STOCK_BLEND];
   font->uv_index           = font->rsx->uv_index[RSX_SHADER_STOCK_BLEND];
   font->col_index          = font->rsx->col_index[RSX_SHADER_STOCK_BLEND];
   font->tex_unit           = font->rsx->tex_unit[RSX_SHADER_STOCK_BLEND];

   font->vertices           = (rsx_vertex_t *)rsxMemalign(128,
         sizeof(rsx_vertex_t) * RSX_MAX_FONT_VERTICES);
   if (!font->vertices)
      goto error;
   font->vert_idx           = 0;
   font->rsx->font_vert_idx = 0;

   font->tex_width          = font->atlas->width;
   font->tex_height         = font->atlas->height;
   font->texture.data       = (u32*)rsxMemalign(128, (font->tex_height * font->tex_width));
   if (!font->texture.data)
      goto error;
   rsxAddressToOffset(font->texture.data, &font->texture.offset);

   if (!rsx_font_upload_atlas(font->rsx, font))
      goto error;

   font->atlas->dirty = false;

   rsxTextureControl(font->rsx->context, font->tex_unit->index,
         GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
   return font;

error:
   rsx_font_free(font, is_threaded);
   return NULL;
}

static int rsx_font_get_message_width(void *data, const char *msg,
      size_t msg_len, float scale)
{
   const struct font_glyph* glyph_q = NULL;
   rsx_font_t *font    = (rsx_font_t*)data;
   const char* msg_end = msg + msg_len;
   int delta_x         = 0;

   if (     !font
         || !font->font_driver
         || !font->font_data )
      return 0;

   glyph_q = font->font_driver->get_glyph(font->font_data, '?');

   while (msg < msg_end)
   {
      const struct font_glyph *glyph;
      unsigned code = utf8_walk(&msg);

      /* Do something smarter here ... */
      if (!(glyph = font->font_driver->get_glyph(
                  font->font_data, code)))
         if (!(glyph = glyph_q))
            continue;

      delta_x += glyph->advance_x;
   }

   return delta_x * scale;
}

static void rsx_font_draw_vertices(
      rsx_t *rsx,
      rsx_font_t *font,
      const video_coords_t *coords)
{
   int i, end_vert_idx;
   rsx_vertex_t *vertices           = NULL;
   const float *vertex              = coords->vertex;
   const float *tex_coord           = coords->tex_coord;
   const float *color               = coords->color;

   unsigned remaining = coords->vertices;

   if (font->atlas->dirty)
   {
      rsx_font_upload_atlas(rsx, font);
      font->atlas->dirty            = false;
   }

   const unsigned max_chunk = RSX_MAX_FONT_VERTICES; /* 2730 * 6, triangle/glyph aligned */

   while (remaining > 0)
   {
      unsigned chunk = remaining;
      if (chunk > max_chunk)
         chunk = max_chunk;

      end_vert_idx = font->vert_idx + (int)chunk;
      if (end_vert_idx > RSX_MAX_FONT_VERTICES)
      {
         /* Cross-frame per-font ring: drain GPU only on wrap before reusing slot 0. */
         rsx_wait_rsx_idle(rsx->context);
         font->vert_idx = 0;
         end_vert_idx   = (int)chunk;
      }

      vertices = &font->vertices[font->vert_idx];

      for (i = 0; i < (int)chunk; i++)
      {
         vertices[i].x = *vertex++;
         vertices[i].y = *vertex++;
         vertices[i].u = *tex_coord++;
         vertices[i].v = *tex_coord++;
         vertices[i].r = *color++;
         vertices[i].g = *color++;
         vertices[i].b = *color++;
         vertices[i].a = *color++;
      }

      rsxAddressToOffset(&vertices[0].x, &font->pos_offset);
      rsxAddressToOffset(&vertices[0].u, &font->uv_offset);
      rsxAddressToOffset(&vertices[0].r, &font->col_offset);
      font->vert_idx = end_vert_idx;

      rsxBindVertexArrayAttrib(rsx->context, font->pos_index->index, 0,
            font->pos_offset, sizeof(rsx_vertex_t), 2,
            GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
      rsxBindVertexArrayAttrib(rsx->context, font->uv_index->index, 0,
            font->uv_offset, sizeof(rsx_vertex_t), 2,
            GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
      rsxBindVertexArrayAttrib(rsx->context, font->col_index->index, 0,
            font->col_offset, sizeof(rsx_vertex_t), 4,
            GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);

      rsxLoadVertexProgram(rsx->context, font->vpo, font->vp_ucode);
      rsxSetVertexProgramParameter(rsx->context, font->vpo,
            font->proj_matrix, (float *)&rsx->mvp_no_rot);
      rsxLoadFragmentProgramLocation(rsx->context, font->fpo,
            font->fp_offset, GCM_LOCATION_RSX);

      rsxClearSurface(rsx->context, GCM_CLEAR_Z);
      rsxDrawVertexArray(rsx->context, GCM_TYPE_TRIANGLES, 0, chunk);
      remaining -= chunk;
   }
}

static void rsx_font_render_line(rsx_t *rsx,
      rsx_font_t *font,
      const struct font_glyph* glyph_q,
      const char *msg,
      size_t msg_len,
      float scale,
      const float color[4],
      float pos_x,
      float pos_y,
      int pre_x,
      float inv_tex_size_x,
      float inv_tex_size_y,
      float inv_win_width,
      float inv_win_height,
      unsigned vp_height,
      unsigned text_align)
{
   int i;
   struct video_coords coords;
   float font_tex_coords[2 * 6 * MAX_MSG_LEN_CHUNK];
   float font_vertex    [2 * 6 * MAX_MSG_LEN_CHUNK];
   float font_color     [4 * 6 * MAX_MSG_LEN_CHUNK];
   float color_block[4 * 6];
   int n;
   const char* msg_end  = msg + msg_len;
   int x                = pre_x;
   int y                = roundf(pos_y * vp_height);
   int delta_x          = 0;
   int delta_y          = 0;

   /* For right/center alignment, compute width with a lightweight pass
    * that only accumulates advance_x — avoids the redundant glyph lookups
    * and atlas dirty checks that rsx_font_get_message_width would repeat. */
   if (text_align == TEXT_ALIGN_RIGHT || text_align == TEXT_ALIGN_CENTER)
   {
      int width_accum     = 0;
      const char *scan    = msg;
      const char *scan_end = msg_end;
      while (scan < scan_end)
      {
         const struct font_glyph *glyph;
         uint32_t code       = utf8_walk(&scan);
         if (!(glyph = font->font_driver->get_glyph(font->font_data, code)))
            if (!(glyph = glyph_q))
               continue;
         width_accum += glyph->advance_x;
      }

      if (text_align == TEXT_ALIGN_RIGHT)
         x -= (int)(width_accum * scale);
      else
         x -= (int)(width_accum * scale) / 2;
   }

   for (n = 0; n < 6; n++)
   {
      color_block[4 * n + 0] = color[0];
      color_block[4 * n + 1] = color[1];
      color_block[4 * n + 2] = color[2];
      color_block[4 * n + 3] = color[3];
   }

   while (msg < msg_end)
   {
      i = 0;
      while ((i < MAX_MSG_LEN_CHUNK) && (msg < msg_end))
      {
         const struct font_glyph *glyph;
         int off_x, off_y, tex_x, tex_y, width, height;
         unsigned                  code = utf8_walk(&msg);

         /* Do something smarter here ... */
         if (!(glyph = font->font_driver->get_glyph(
               font->font_data, code)))
            if (!(glyph = glyph_q))
               continue;

         off_x  = glyph->draw_offset_x;
         off_y  = glyph->draw_offset_y;
         tex_x  = glyph->atlas_offset_x;
         tex_y  = glyph->atlas_offset_y;
         width  = glyph->width;
         height = glyph->height;

         RSX_FONT_EMIT(0, 0, 1); /* Bottom-left */
         RSX_FONT_EMIT(1, 1, 1); /* Bottom-right */
         RSX_FONT_EMIT(2, 0, 0); /* Top-left */

         RSX_FONT_EMIT(3, 1, 0); /* Top-right */
         RSX_FONT_EMIT(4, 0, 0); /* Top-left */
         RSX_FONT_EMIT(5, 1, 1); /* Bottom-right */

         memcpy(&font_color[4 * 6 * i], color_block,
               sizeof(color_block));

         i++;

         delta_x += glyph->advance_x;
         delta_y -= glyph->advance_y;
      }

      coords.tex_coord     = font_tex_coords;
      coords.vertex        = font_vertex;
      coords.color         = font_color;
      coords.vertices      = i * 6;
      coords.lut_tex_coord = font_tex_coords;

      if (font->block)
         video_coord_array_append(
               &font->block->carr, &coords, coords.vertices);
      else
         rsx_font_draw_vertices(rsx, font, &coords);
   }
}

static void rsx_font_render_message(rsx_t *rsx,
      rsx_font_t *font, const char *msg, float scale,
      const float color[4], float pos_x, float pos_y,
      unsigned text_align, unsigned vp_width, unsigned vp_height)
{
   float line_height;
   struct font_line_metrics *line_metrics = NULL;
   const struct font_glyph* glyph_q       = font->font_driver->get_glyph(font->font_data, '?');
   int lines                              = 0;
   int x                                  = roundf(pos_x * vp_width);
   float inv_tex_size_x                   = 1.0f / font->tex_width;
   float inv_tex_size_y                   = 1.0f / font->tex_height;
   float inv_win_width                    = 1.0f / vp_width;
   float inv_win_height                   = 1.0f / vp_height;
   font->font_driver->get_line_metrics(font->font_data, &line_metrics);
   line_height = line_metrics->height * scale / vp_height;
   for (;;)
   {
      const char *delim = msg;
      while (*delim != '\n' && *delim != '\0')
         delim++;
      size_t msg_len = delim - msg;
      /* Draw the line */
      rsx_font_render_line(rsx, font, glyph_q,
            msg, msg_len, scale, color, pos_x,
            pos_y - (float)lines*line_height,
            x,
            inv_tex_size_x,
            inv_tex_size_y,
            inv_win_width,
            inv_win_height,
            vp_height,
            text_align);
      if (*delim == '\0')
         break;
      msg = delim + 1;
      lines++;
   }
}

static void rsx_font_setup_viewport(
      rsx_t *rsx, rsx_font_t *font,
      unsigned width, unsigned height,
      bool full_screen)
{
   rsx_set_viewport(rsx, width, height, full_screen, false);
   rsx_menu_scissor_restore(rsx);

   rsxSetBlendEnable(rsx->context, GCM_TRUE);
   rsxSetBlendFunc(rsx->context, GCM_SRC_ALPHA,
         GCM_ONE_MINUS_SRC_ALPHA, GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA);
   rsxSetBlendEquation(rsx->context, GCM_FUNC_ADD, GCM_FUNC_ADD);

   rsxLoadTexture(rsx->context, font->tex_unit->index, &font->texture.tex);
   rsxTextureControl(rsx->context, font->tex_unit->index,
         GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
}

static void rsx_font_render_msg(
      void *userdata,
      void *data,
      const char *msg, size_t msg_len,
      const struct font_params *params)
{
   float color[4];
   int drop_x, drop_y;
   unsigned width, height, vp_width, vp_height;
   float x, y, scale, drop_mod, drop_alpha;
   enum text_alignment text_align   = TEXT_ALIGN_LEFT;
   bool full_screen                 = false;
   rsx_font_t *font                 = (rsx_font_t*)data;
   settings_t *settings             = config_get_ptr();
   float video_msg_pos_x            = settings->floats.video_msg_pos_x;
   float video_msg_pos_y            = settings->floats.video_msg_pos_y;
   float video_msg_color_r          = settings->floats.video_msg_color_r;
   float video_msg_color_g          = settings->floats.video_msg_color_g;
   float video_msg_color_b          = settings->floats.video_msg_color_b;
   rsx_t *rsx                       = (rsx_t*)userdata;

   if (!font || !msg || !*msg || !rsx)
      return;

   width                            = rsx->width;
   height                           = rsx->height;

   if (params)
   {
      x           = params->x;
      y           = params->y;
      scale       = params->scale;
      full_screen = params->full_screen;
      text_align  = params->text_align;
      drop_x      = params->drop_x;
      drop_y      = params->drop_y;
      drop_mod    = params->drop_mod;
      drop_alpha  = params->drop_alpha;

      color[0]    = FONT_COLOR_GET_RED(params->color)   / 255.0f;
      color[1]    = FONT_COLOR_GET_GREEN(params->color) / 255.0f;
      color[2]    = FONT_COLOR_GET_BLUE(params->color)  / 255.0f;
      color[3]    = FONT_COLOR_GET_ALPHA(params->color) / 255.0f;

      /* If alpha is 0.0f, turn it into default 1.0f */
      if (color[3] <= 0.0f)
         color[3] = 1.0f;
   }
   else
   {
      x                    = video_msg_pos_x;
      y                    = video_msg_pos_y;
      scale                = 1.0f;
      full_screen          = true;
      text_align           = TEXT_ALIGN_LEFT;

      color[0]             = video_msg_color_r;
      color[1]             = video_msg_color_g;
      color[2]             = video_msg_color_b;
      color[3]             = 1.0f;

      drop_x               = -2;
      drop_y               = -2;
      drop_mod             = 0.3f;
      drop_alpha           = 1.0f;
   }

   if (font->block)
      font->block->fullscreen = full_screen;
   else
      rsx_font_setup_viewport(rsx, font, width, height, full_screen);

   /* A block is laid out now and drawn later, in the viewport its flush
    * sets: until then the game's may be the current one */
   vp_width  = (font->block && full_screen) ? width  : rsx->vp.width;
   vp_height = (font->block && full_screen) ? height : rsx->vp.height;
   if (vp_width == 0)
      vp_width  = width  ? width  : (rsx->width  ? rsx->width  : 1);
   if (vp_height == 0)
      vp_height = height ? height : (rsx->height ? rsx->height : 1);

   if (     (msg && *msg)
         && font->font_data
         && font->font_driver)
   {
      if (drop_x || drop_y)
      {
         float color_dark[4];

         color_dark[0] = color[0] * drop_mod;
         color_dark[1] = color[1] * drop_mod;
         color_dark[2] = color[2] * drop_mod;
         color_dark[3] = color[3] * drop_alpha;

         rsx_font_render_message(rsx, font, msg, scale, color_dark,
               x + scale * drop_x / vp_width, y +
               scale * drop_y / vp_height, text_align,
               vp_width, vp_height);
      }

      rsx_font_render_message(rsx, font, msg, scale, color,
            x, y, text_align, vp_width, vp_height);
   }

   if (!font->block)
   {
      /* Restore viewport */
      rsxTextureControl(rsx->context, font->tex_unit->index,
            GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
      rsxSetBlendEnable(rsx->context, GCM_FALSE);
      rsx_set_viewport(rsx, width, height, false, true);
      rsx_menu_scissor_restore(rsx);
   }
}

static const struct font_glyph *rsx_font_get_glyph(
      void *data, uint32_t code)
{
   rsx_font_t *font = (rsx_font_t*)data;
   if (font && font->font_driver)
      return font->font_driver->get_glyph((void*)font->font_data, code);
   return NULL;
}

static void rsx_font_flush_block(unsigned width, unsigned height,
      void *data)
{
   rsx_font_t          *font        = (rsx_font_t*)data;
   video_font_raster_block_t *block = font ? font->block : NULL;
   rsx_t *rsx                       = font ? font->rsx   : NULL;

   if (!font || !block || !block->carr.coords.vertices || !rsx)
      return;

   rsx_font_setup_viewport(rsx, font, width, height, block->fullscreen);
   rsx_font_draw_vertices (rsx, font, (video_coords_t*)&block->carr.coords);

   /* Restore viewport: use the game's viewport, as after a single message;
    * left full screen, the next frame drew the game stretched */
   rsxTextureControl(rsx->context, font->tex_unit->index,
         GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
   rsxSetBlendEnable(rsx->context, GCM_FALSE);
   rsx_set_viewport(rsx, width, height, false, true);
   rsx_menu_scissor_restore(rsx);
}

static void rsx_font_bind_block(void *data, void *userdata)
{
   rsx_font_t                *font = (rsx_font_t*)data;
   video_font_raster_block_t *block = (video_font_raster_block_t*)userdata;

   if (font)
      font->block = block;
}

static bool rsx_font_get_line_metrics(void* data, struct font_line_metrics **metrics)
{
   rsx_font_t *font = (rsx_font_t*)data;
   if (font && font->font_driver && font->font_data)
   {
      font->font_driver->get_line_metrics(font->font_data, metrics);
      return true;
   }
   return false;
}

/*
 * VIDEO DRIVER
 */

static bool rsx_load_texture_data(rsx_t* rsx, rsx_texture_t *texture,
      const void *frame, unsigned width, unsigned height, unsigned pitch,
      bool rgb32, bool menu, enum texture_filter_type filter_type)
{
   u8 *texbuffer;
   u32 mag_filter, min_filter;
   const u8 *data         = (u8*)frame;
   u32 bpp                = rgb32 ? 4U : 2U;
   u32 row_bytes          = width * bpp;
   u32 aligned_row        = (row_bytes + 127U) & ~127U;
   bool compact_rows      = (pitch > aligned_row) && (row_bytes > 0);
   u32 dst_pitch          = compact_rows ? aligned_row : pitch;
   u32 needed             = height * dst_pitch;
   int main_slot          = -1;
   bool want_main         = false;

   if (!menu && rsx
         && texture >= &rsx->texture[0]
         && texture <  &rsx->texture[RSX_MAX_TEXTURES])
      main_slot = (int)(texture - &rsx->texture[0]);

   want_main = (main_slot >= 0
         && needed > 0
         && needed <= RSX_MAIN_TEX_SLOT_BYTES
         && ps3_rsx_main_tex_base != NULL);

   if (want_main)
   {
      if (texture->data && !texture->in_main_pool)
      {
         if (rsx && rsx->context)
            rsx_wait_rsx_idle(rsx->context);
         rsxFree(texture->data);
         texture->data       = NULL;
         texture->alloc_size = 0;
      }
      texture->data          = (u32*)(ps3_rsx_main_tex_base
                               + (size_t)main_slot * RSX_MAIN_TEX_SLOT_BYTES);
      texture->offset        = ps3_rsx_main_tex_offset
                               + (u32)main_slot * RSX_MAIN_TEX_SLOT_BYTES;
      texture->alloc_size    = RSX_MAIN_TEX_SLOT_BYTES;
      texture->in_main_pool  = true;
   }
   else
   {
      if (texture->in_main_pool)
      {
         texture->data         = NULL;
         texture->offset       = 0;
         texture->alloc_size   = 0;
         texture->in_main_pool = false;
      }

      if (!texture->data || needed > texture->alloc_size)
      {
         /* Allocate only the actual frame footprint instead of scaling by the
          * display height (1080p), saving several MiB of RSX local VRAM when a
          * core (e.g. PGM2 KOV3) holds large ROM tables in VRAM. */
         u32 alloc_bytes     = needed;
         if (texture->data)
         {
            if (rsx && rsx->context)
               rsx_wait_rsx_idle(rsx->context);
            rsxFree(texture->data);
            texture->data       = NULL;
            texture->alloc_size = 0;
         }
         texture->data       = (u32*)rsxMemalign(128, alloc_bytes);
         if (!texture->data)
         {
            RARCH_ERR("[RSX] rsx_load_texture_data: rsxMemalign(%u) failed.\n", alloc_bytes);
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
            if (rsx_diag_err_budget > 0)
            {
               char buf[160];
               rsx_diag_err_budget--;
               snprintf(buf, sizeof(buf),
                     "[RSX] tex_alloc_fail bytes=%u wh=%ux%u menu=%d\n",
                     (unsigned)alloc_bytes, width, height, (int)menu);
               rsx_diag_log(buf);
            }
#endif
            return false;
         }
         texture->alloc_size = alloc_bytes;
         rsxAddressToOffset(texture->data, &texture->offset);
      }
   }

   texbuffer              = (u8*)texture->data;
   if (compact_rows)
   {
      unsigned y;
      u8 *dst_row         = texbuffer;
      const u8 *src_row   = data;
      for (y = 0; y < height; y++, dst_row += dst_pitch, src_row += pitch)
         memcpy(dst_row, src_row, row_bytes);
   }
   else
      memcpy(texbuffer, data, needed);
#ifdef __PSL1GHT__
   if (texture->in_main_pool)
   {
      /* Push dirty PPU cache lines to XDR before RSX samples via FlexIO. */
      uintptr_t p   = (uintptr_t)texbuffer & ~(uintptr_t)127u;
      uintptr_t end = (uintptr_t)texbuffer + (uintptr_t)needed;
      for (; p < end; p += 128u)
         __asm__ volatile("dcbst 0, %0" :: "r"(p) : "memory");
      __asm__ volatile("sync" ::: "memory");
   }
   else
      __asm__ volatile("eieio" ::: "memory");
#endif

   texture->tex.format    = (rgb32
                            ? GCM_TEXTURE_FORMAT_A8R8G8B8 :
                            (menu)
                            ? GCM_TEXTURE_FORMAT_A4R4G4B4
                            : GCM_TEXTURE_FORMAT_R5G6B5)
                            | GCM_TEXTURE_FORMAT_LIN;
   texture->tex.mipmap    = 1;
   texture->tex.dimension = GCM_TEXTURE_DIMS_2D;
   texture->tex.cubemap   = GCM_FALSE;
   texture->tex.remap     =  ((GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT)
                            | (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT)
                            | (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT)
                            | (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT)
                            | (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT)
                            | (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT)
                            | (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT)
                            | (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT));
   texture->tex.width     = width;
   texture->tex.height    = height;
   texture->tex.depth     = 1;
   texture->tex.location  = texture->in_main_pool ? GCM_LOCATION_CELL : GCM_LOCATION_RSX;
   texture->tex.pitch     = dst_pitch;
   texture->tex.offset    = texture->offset;

   switch (filter_type)
   {
      case TEXTURE_FILTER_MIPMAP_NEAREST:
      case TEXTURE_FILTER_NEAREST:
         min_filter       = GCM_TEXTURE_NEAREST;
         mag_filter       = GCM_TEXTURE_NEAREST;
         break;
      case TEXTURE_FILTER_MIPMAP_LINEAR:
      case TEXTURE_FILTER_LINEAR:
         default:
         min_filter       = GCM_TEXTURE_LINEAR;
         mag_filter       = GCM_TEXTURE_LINEAR;
         break;
   }
   texture->min_filter    = min_filter;
   texture->mag_filter    = mag_filter;
   texture->wrap_s        = GCM_TEXTURE_CLAMP_TO_EDGE;
   texture->wrap_t        = GCM_TEXTURE_CLAMP_TO_EDGE;
   return true;
}

static void rsx_set_projection(rsx_t *rsx,
      struct video_ortho *ortho, bool allow_rotate)
{
   static math_matrix_4x4 rot     = {
      { 0.0f,     0.0f,    0.0f,    0.0f ,
        0.0f,     0.0f,    0.0f,    0.0f ,
        0.0f,     0.0f,    0.0f,    0.0f ,
        0.0f,     0.0f,    0.0f,    1.0f }
   };
   float radians, cosine, sine;

   /* Calculate projection. */
   matrix_4x4_ortho(rsx->mvp_no_rot, ortho->left, ortho->right,
         ortho->bottom, ortho->top, ortho->znear, ortho->zfar);

   if (!allow_rotate)
   {
      rsx->mvp             = rsx->mvp_no_rot;
      return;
   }

   radians                 = M_PI * rsx->rotation / 180.0f;
   cosine                  = cosf(radians);
   sine                    = sinf(radians);
   MAT_ELEM_4X4(rot, 0, 0) = cosine;
   MAT_ELEM_4X4(rot, 0, 1) = -sine;
   MAT_ELEM_4X4(rot, 1, 0) = sine;
   MAT_ELEM_4X4(rot, 1, 1) = cosine;
   matrix_4x4_multiply(rsx->mvp, rot, rsx->mvp_no_rot);
}

/* Clamp RSX hardware viewport & scissor strictly inside [0, width] x [0, height]
 * using signed arithmetic (avoiding unsigned underflow when vp.height > rsx->height
 * or vp.x/vp.y < 0, e.g. Custom/Overscan aspect ratios on 720p/480p) while keeping
 * unclipped float scale/offset for accurate cropping. Caller must hold RSX lock. */
static void rsx_apply_clamped_viewport(rsx_t *rsx,
      float vx, float vy, float vw, float vh,
      bool update_clip, bool set_scissor, rsx_viewport_t *out_vp)
{
   int max_w = (int)rsx->width;
   int max_h = (int)rsx->height;
   int cx0, cy0, cx1, cy1;
   u16 hw_x, hw_y, hw_w, hw_h;
   rsx_viewport_t vp;

   if (max_w <= 0 || max_h <= 0)
      return;

   if (     !(vw >= 1.0f && vw <= 16384.0f)
         || !(vh >= 1.0f && vh <= 16384.0f)
         || !(vx >= -16384.0f && vx <= 16384.0f)
         || !(vy >= -16384.0f && vy <= 16384.0f))
   {
      vx = 0.0f;
      vy = 0.0f;
      vw = (float)max_w;
      vh = (float)max_h;
   }

   vp.min       = 0.0f;
   vp.max       = 1.0f;
   vp.x         = vx;
   vp.y         = vy;
   vp.w         = vw;
   vp.h         = vh;
   vp.scale[0]  = vw *  0.5f;
   vp.scale[1]  = vh * -0.5f;
   vp.scale[2]  = (vp.max - vp.min) * 0.5f;
   vp.scale[3]  = 0.0f;
   vp.offset[0] = vx + vw * 0.5f;
   vp.offset[1] = vy + vh * 0.5f;
   vp.offset[2] = (vp.max + vp.min) * 0.5f;
   vp.offset[3] = 0.0f;

   cx0 = (int)floorf(vx);
   cy0 = (int)floorf(vy);
   cx1 = (int)ceilf(vx + vw);
   cy1 = (int)ceilf(vy + vh);
   if (cx0 < 0)     cx0 = 0;
   if (cy0 < 0)     cy0 = 0;
   if (cx1 > max_w) cx1 = max_w;
   if (cy1 > max_h) cy1 = max_h;
   if (cx1 <= cx0 || cy1 <= cy0)
   {
      cx0 = 0;
      cy0 = 0;
      cx1 = 1;
      cy1 = 1;
   }

   hw_x = (u16)cx0;
   hw_y = (u16)cy0;
   hw_w = (u16)(cx1 - cx0);
   hw_h = (u16)(cy1 - cy0);

   rsxSetViewport(rsx->context, hw_x, hw_y, hw_w, hw_h,
         vp.min, vp.max, vp.scale, vp.offset);
   if (update_clip)
   {
      int i;
      for (i = 0; i < 8; i++)
         rsxSetViewportClip(rsx->context, i, rsx->width, rsx->height);
   }
   if (set_scissor)
      rsxSetScissor(rsx->context, hw_x, hw_y, hw_w, hw_h);

   if (out_vp)
      *out_vp = vp;
}

static void rsx_set_viewport(void *data, unsigned vp_width, unsigned vp_height,
      bool force_full, bool allow_rotate)
{
   struct video_ortho ortho  = {0, 1, 0, 1, -1, 1};
   rsx_t *rsx                = (rsx_t*)data;
   float vx, vy, vw, vh;

   rsx->vp.full_width         = vp_width;
   rsx->vp.full_height        = vp_height;
   video_driver_update_viewport(&rsx->vp, force_full, rsx->keep_aspect, true);

   vx = (float)rsx->vp.x;
   vy = (float)((int)rsx->height - rsx->vp.y - (int)rsx->vp.height);
   vw = (float)rsx->vp.width;
   vh = (float)rsx->vp.height;

#ifdef __PSL1GHT__
   extern void ps3_rsx_ctx_lock(void);
   extern void ps3_rsx_ctx_unlock(void);
   ps3_rsx_ctx_lock();
#endif
   rsx_apply_clamped_viewport(rsx, vx, vy, vw, vh, true, true, NULL);
#ifdef __PSL1GHT__
   ps3_rsx_ctx_unlock();
#endif

   rsx_set_projection(rsx, &ortho, allow_rotate);
}

static const gfx_ctx_driver_t* rsx_get_context(rsx_t* rsx)
{
   const gfx_ctx_driver_t* gfx_ctx      = NULL;
   void* ctx_data                       = NULL;
   settings_t* settings                 = config_get_ptr();
   struct retro_hw_render_callback* hwr = video_driver_get_hw_context();
   bool video_shared_context            = settings->bools.video_shared_context;
   enum gfx_ctx_api api                 = GFX_CTX_RSX_API;

   rsx->shared_context_use              = (video_shared_context && (hwr->context_type != RETRO_HW_CONTEXT_NONE));

   if ((runloop_get_flags() & RUNLOOP_FLAG_CORE_SET_SHARED_CONTEXT)
      && (hwr->context_type != RETRO_HW_CONTEXT_NONE))
      rsx->shared_context_use           = true;

   gfx_ctx = video_context_driver_init_first(rsx,
      settings->arrays.video_context_driver,
      api, 1, 0, rsx->shared_context_use, &ctx_data);

   if (ctx_data)
      rsx->ctx_data                     = ctx_data;

   return gfx_ctx;
}

#ifndef HAVE_THREADS
static bool rsx_tasks_finder(retro_task_t *task,void *userdata) { return task; }
task_finder_data_t rsx_tasks_finder_data = {rsx_tasks_finder, NULL};
#endif

static int rsx_make_buffer(rsx_buffer *buffer, u16 width, u16 height, int id)
{
   int depth         = sizeof(u32);
   int pitch         = depth * width;
   int size          = depth * width * height;
   s32 rc_off        = 0;
   s32 rc_disp       = 0;
   if (!(buffer->ptr = (uint32_t*)rsxMemalign (64, size)))
      goto error;

   if ((rc_off = rsxAddressToOffset(buffer->ptr, &buffer->offset)) != 0)
      goto error;

   /* Register the display buffer with the RSX */
   if ((rc_disp = gcmSetDisplayBuffer(id, buffer->offset, pitch, width, height)) != 0)
      goto error;

   buffer->width  = width;
   buffer->height = height;
   buffer->id     = id;

   return 1;

error:
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
   {
      char buf[160];
      snprintf(buf, sizeof(buf),
            "[RSX] make_buffer_fail id=%d wh=%ux%u ptr=%p rc_off=%d rc_disp=%d\n",
            id, (unsigned)width, (unsigned)height, buffer->ptr, (int)rc_off, (int)rc_disp);
      rsx_diag_log(buf);
   }
#else
   (void)rc_off;
   (void)rc_disp;
#endif
   if (buffer->ptr)
      rsxFree (buffer->ptr);
   return 0;
}

static int rsx_flip(gcmContextData *context, s32 buffer)
{
   s32 rc;
   /* Never reset flip status or stack a second gcmSetFlip() while a prior
    * display flip is still pending in hardware; stacking flips can trip the
    * LV1 RSX watchdog and blank video output permanently. */
   if (gcmGetFlipStatus() != 0)
   {
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
      if (rsx_diag_err_budget > 0)
      {
         char buf[128];
         rsx_diag_err_budget--;
         snprintf(buf, sizeof(buf),
               "[RSX] flip_skip_busy buf=%d fst=%u\n",
               (int)buffer, (unsigned)gcmGetFlipStatus());
         rsx_diag_log(buf);
      }
#endif
      return 0;
   }
   /* Arm flip status right before queueing gcmSetFlip() so gcmGetFlipStatus()
    * stays 0 whenever no flip is in flight (prevents stale fst=1 across
    * rsx_free() / exitspawn handoffs). */
   gcmResetFlipStatus();
   rc = gcmSetFlip(context, buffer);
   if (rc != 0)
   {
      /* Recover from a transient busy status only after confirming hardware
       * flip status has actually cleared. */
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
      s32 rc1       = rc;
      u32 st_before = gcmGetFlipStatus();
#endif
      int tries     = 250; /* <= 50 ms bounded wait */
      while (gcmGetFlipStatus() != 0 && --tries > 0)
         usleep(200);
      if (gcmGetFlipStatus() == 0)
      {
         gcmResetFlipStatus();
         rc = gcmSetFlip(context, buffer);
      }
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
      if (rsx_diag_err_budget > 0)
      {
         char buf[160];
         rsx_diag_err_budget--;
         snprintf(buf, sizeof(buf),
               "[RSX] flip_retry buf=%d rc1=%d st_before=%u tries_left=%d rc2=%d fst=%u\n",
               (int)buffer, (int)rc1, (unsigned)st_before, tries, (int)rc, (unsigned)gcmGetFlipStatus());
         rsx_diag_log(buf);
      }
#endif
   }
   if (rc == 0)
   {
      rsxFlushBuffer(context);
      /* Do NOT queue gcmSetWaitFlip(context) here: stalling the RSX FIFO until
       * VBLANK blocks async core M2MF VRAM DMA transfers for up to 16 ms.
       * Backbuffer reuse is synchronized on CPU via rsx_wait_flip() at the
       * start of the next rsx_frame() before binding and clearing the surface. */
      return 1;
   }
   return 0;
}

#define GCM_LABEL_INDEX		255

static u32 rsx_idle_serial;
static gcmContextData *ps3_rsx_saved_context = NULL;
#ifdef __PSL1GHT__
static sys_mutex_t ps3_rsx_ctx_mutex;
static int ps3_rsx_ctx_mutex_ready = 0;

static void ps3_rsx_ctx_mutex_init(void)
{
   if (!ps3_rsx_ctx_mutex_ready)
   {
      sys_mutex_attr_t attr;
      sysMutexAttrInitialize(attr);
      attr.attr_protocol  = SYS_MUTEX_PROTOCOL_PRIO_INHERIT;
      attr.attr_recursive = SYS_MUTEX_ATTR_RECURSIVE;
      if (sysMutexCreate(&ps3_rsx_ctx_mutex, &attr) == 0)
         ps3_rsx_ctx_mutex_ready = 1;
   }
}

void ps3_rsx_ctx_lock(void)
{
   if (ps3_rsx_ctx_mutex_ready)
      sysMutexLock(ps3_rsx_ctx_mutex, 0);
}

void ps3_rsx_ctx_unlock(void)
{
   if (ps3_rsx_ctx_mutex_ready)
      sysMutexUnlock(ps3_rsx_ctx_mutex);
}
#endif

/* Wait until the RSX is past everything issued. Each wait uses a unique
 * serial: with a constant value, the label left by the previous wait would
 * end subsequent waits immediately while the RSX is still reading memory. */
static void rsx_wait_rsx_idle(gcmContextData *context)
{
   volatile u32 *label = (volatile u32 *)gcmGetLabelAddress(GCM_LABEL_INDEX);
   int tries = 16667; /* <= 500 ms bounded GPU idle wait */
   if (!context || !label)
      return;
#ifdef __PSL1GHT__
   ps3_rsx_ctx_lock();
#endif
   if (!rsx_idle_serial)
      *label = 0;
   if (!++rsx_idle_serial)
      rsx_idle_serial = 1;
   rsxSetWriteBackendLabel(context, GCM_LABEL_INDEX, rsx_idle_serial);
   rsxFlushBuffer(context);
   while (*label != rsx_idle_serial && --tries > 0)
      usleep(30);
#ifdef __PSL1GHT__
   ps3_rsx_ctx_unlock();
#endif
}

void ps3_rsx_drain_before_exitspawn(void)
{
   int ftries = 500;
   int ltries = 16667;
   u32 fst_before = 0;
#ifdef __PSL1GHT__
   ps3_rsx_free_early_loading_buf();
#endif
   if (!ps3_rsx_saved_context)
      return;
   fst_before = gcmGetFlipStatus();
   {
      while (gcmGetFlipStatus() != 0 && --ftries > 0)
         usleep(200);
   }
   {
      volatile u32 *label = (volatile u32 *)gcmGetLabelAddress(GCM_LABEL_INDEX);
      if (label)
      {
#ifdef __PSL1GHT__
         ps3_rsx_ctx_lock();
#endif
         /* Restore VSYNC flip mode and finish all RSX work before exitspawn
          * hands the display controller to the next SELF process. */
         gcmSetFlipMode(GCM_FLIP_VSYNC);
         if (!rsx_idle_serial)
            *label = 0;
         if (!++rsx_idle_serial)
            rsx_idle_serial = 1;
         rsxSetWriteBackendLabel(ps3_rsx_saved_context, GCM_LABEL_INDEX, rsx_idle_serial);
         rsxFlushBuffer(ps3_rsx_saved_context);
         while (*label != rsx_idle_serial && --ltries > 0)
            usleep(30);
         rsxFinish(ps3_rsx_saved_context, rsx_idle_serial);
#ifdef __PSL1GHT__
         ps3_rsx_ctx_unlock();
#endif
      }
   }
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
   {
      gcmControlRegister *ctrl = gcmGetControlRegister();
      char buf[192];
      snprintf(buf, sizeof(buf),
            "[RSX] drain_exitspawn fst0=%u fst1=%u ftries=%d ltries=%d get=%x put=%x\n",
            (unsigned)fst_before, (unsigned)gcmGetFlipStatus(), ftries, ltries,
            ctrl ? (unsigned)ctrl->get : 0u, ctrl ? (unsigned)ctrl->put : 0u);
      rsx_diag_log(buf);
   }
#else
   (void)fst_before;
#endif
}

static bool rsx_wait_flip(void)
{
   int tries = 500; /* <= 100 ms bounded wait so flip sync can never hang */
   while (gcmGetFlipStatus() != 0 && --tries > 0)
      usleep(200);  /* Sleep, to not stress the cpu. */
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
   rsx_diag_wf_tries = tries;
#endif
   return (gcmGetFlipStatus() == 0);
}

gcmContextData *ps3_rsx_ensure_context(void)
{
#ifdef __PSL1GHT__
   ps3_rsx_ctx_mutex_init();
#endif
   if (!ps3_rsx_saved_context)
   {
      /* Allocate a 1MB-aligned buffer to be our shared I/O memory with the RSX. */
      void *host_addr = memalign(1024*1024, HOST_SIZE);

      if (!host_addr)
         return NULL;

      /* Initialise Reality, which sets up the
       * command buffer and shared I/O memory */
#ifdef NV40TCL_RENDER_ENABLE
      /* There was an API breakage on 2020-07-10, let's
       * workaround this by using one of the new defines */
      rsxInit(&ps3_rsx_saved_context, CB_SIZE, HOST_SIZE, host_addr);
#else
      ps3_rsx_saved_context = rsxInit(CB_SIZE, HOST_SIZE, host_addr);
#endif
      if (ps3_rsx_saved_context && !ps3_rsx_main_tex_base)
      {
         u8 *pool_ptr = (u8 *)host_addr + RSX_MAIN_TEX_POOL_OFFSET;
         u32 pool_off = 0;
         if (rsxAddressToOffset(pool_ptr, &pool_off) == 0)
         {
            ps3_rsx_main_tex_base   = pool_ptr;
            ps3_rsx_main_tex_offset = pool_off;
         }
      }
   }

   return ps3_rsx_saved_context;
}

static gcmContextData *rsx_init_screen(rsx_t* gcm)
{
   videoState state;
   videoConfiguration vconfig;
   videoResolution res; /* Screen Resolution */
   /* Context to keep track of the RSX buffer. */
   gcmContextData              *context = ps3_rsx_ensure_context();

   if (!context)
      goto error;

   /* Get the state of the display (retry briefly if transient VIDEO_STATE_BUSY
    * immediately after Salamander/core exitspawn). */
   {
      int tries;
      int rc = -1;
      for (tries = 0; tries < 200; tries++)
      {
         rc = videoGetState(0, 0, &state);
         if (rc == 0 && state.state == 0)
            break;
         usleep(1000);
      }
      if (rc != 0 || state.state != 0)
      {
         RARCH_ERR("[RSX] videoGetState failed or busy (rc=%d state=%u).\n",
               rc, (unsigned)state.state);
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
         {
            char buf[128];
            snprintf(buf, sizeof(buf),
                  "[RSX] pre-config videoGetState failed rc=%d state=%u\n",
                  rc, (unsigned)state.state);
            rsx_diag_log(buf);
         }
#endif
         goto error;
      }
   }

   /* Get the current resolution */
   if (videoGetResolution(state.displayMode.resolution, &res) != 0)
      goto error;

   /* Configure the buffer format to xRGB */
   memset(&vconfig, 0, sizeof(videoConfiguration));
   vconfig.resolution = state.displayMode.resolution;
   vconfig.format     = VIDEO_BUFFER_FORMAT_XRGB;
   vconfig.pitch      = res.width * sizeof(u32);
   vconfig.aspect     = state.displayMode.aspect;

   gcm->width         = res.width;
   gcm->height        = res.height;

   rsx_wait_rsx_idle(context);

   {
      int vc_rc = videoConfigure(0, &vconfig, NULL, 1);
      if (vc_rc != 0)
      {
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
         char buf[128];
         snprintf(buf, sizeof(buf),
               "[RSX] videoConfigure(blocking=1) failed rc=%d\n", vc_rc);
         rsx_diag_log(buf);
#endif
         goto error;
      }
   }

   {
      int tries;
      int rc = -1;
      for (tries = 0; tries < 200; tries++)
      {
         rc = videoGetState(0, 0, &state);
         if (rc == 0 && state.state == 0)
            break;
         usleep(1000);
      }
      if (rc != 0 || state.state != 0)
      {
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
         char buf[128];
         snprintf(buf, sizeof(buf),
               "[RSX] post-config videoGetState rc=%d state=%u\n",
               rc, (unsigned)state.state);
         rsx_diag_log(buf);
#endif
         goto error;
      }
   }

   gcmSetFlipMode(GCM_FLIP_VSYNC); /* Wait for VSYNC to flip */

   gcm->depth_pitch  = res.width * sizeof(u32);
   gcm->depth_buffer = (u32 *)rsxMemalign(64, (res.height * gcm->depth_pitch));  /* Beware, if was (res.height * gcm->depth_pitch) * 2 */
   if (!gcm->depth_buffer)
   {
      RARCH_ERR("[RSX] Failed to allocate depth buffer (%ux%u).\n",
            (unsigned)res.width, (unsigned)res.height);
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
      rsx_diag_log("[RSX] depth_buffer alloc failed\n");
#endif
      goto error;
   }

   rsxAddressToOffset(gcm->depth_buffer, &gcm->depth_offset);

   return context;

error:
#if 0
   if (context)
      rsxFinish(context, 0);

   if (gcm->host_addr)
      free(gcm->host_addr);
#endif

   return NULL;
}

static void rsx_init_render_target(rsx_t *rsx, rsx_buffer *buffer, int id)
{
   u32 i;
   memset(&rsx->surface[id], 0, sizeof(gcmSurface));
   rsx->surface[id].colorFormat		      = GCM_SURFACE_X8R8G8B8;
   rsx->surface[id].colorTarget		      = GCM_SURFACE_TARGET_0;
   rsx->surface[id].colorLocation[0]	   = GCM_LOCATION_RSX;
   rsx->surface[id].colorOffset[0]	      = buffer->offset;
   rsx->surface[id].colorPitch[0]	      = rsx->width * 4;
   for (i = 1; i < GCM_MAX_MRT_COUNT; i++)
   {
      rsx->surface[id].colorLocation[i]	= GCM_LOCATION_RSX;
      rsx->surface[id].colorOffset[i]		= buffer->offset;
      rsx->surface[id].colorPitch[i]		= 64;
   }
   rsx->surface[id].depthFormat		      = GCM_SURFACE_ZETA_Z24S8;
   rsx->surface[id].depthLocation	      = GCM_LOCATION_RSX;
   rsx->surface[id].depthOffset		      = rsx->depth_offset;
   rsx->surface[id].depthPitch		      = rsx->width * 4;
   rsx->surface[id].type			         = GCM_SURFACE_TYPE_LINEAR;
   rsx->surface[id].antiAlias		         = GCM_SURFACE_CENTER_1;
   rsx->surface[id].width			         = rsx->width;
   rsx->surface[id].height			         = rsx->height;
   rsx->surface[id].x				         = 0;
   rsx->surface[id].y				         = 0;
}

static void rsx_init_vertices(rsx_t *rsx)
{
   rsx->vertices         = (rsx_vertex_t *)rsxMemalign(128, sizeof(rsx_vertex_t) * RSX_MAX_VERTICES); /* vertices for menu and core */
   rsx->vert_idx         = 0;
   if (!rsx->vertices)
   {
      RARCH_ERR("[RSX] Failed to allocate vertices.\n");
      return;
   }

   rsx->vertices[0].x    = 0.0f;
   rsx->vertices[0].y    = 0.0f;
   rsx->vertices[0].u    = 0.0f;
   rsx->vertices[0].v    = 1.0f;
   rsx->vertices[0].r    = 1.0f;
   rsx->vertices[0].g    = 1.0f;
   rsx->vertices[0].b    = 1.0f;
   rsx->vertices[0].a    = 1.0f;

   rsx->vertices[1].x    = 1.0f;
   rsx->vertices[1].y    = 0.0f;
   rsx->vertices[1].u    = 1.0f;
   rsx->vertices[1].v    = 1.0f;
   rsx->vertices[1].r    = 1.0f;
   rsx->vertices[1].g    = 1.0f;
   rsx->vertices[1].b    = 1.0f;
   rsx->vertices[1].a    = 1.0f;

   rsx->vertices[2].x    = 0.0f;
   rsx->vertices[2].y    = 1.0f;
   rsx->vertices[2].u    = 0.0f;
   rsx->vertices[2].v    = 0.0f;
   rsx->vertices[2].r    = 1.0f;
   rsx->vertices[2].g    = 1.0f;
   rsx->vertices[2].b    = 1.0f;
   rsx->vertices[2].a    = 1.0f;

   rsx->vertices[3].x    = 1.0f;
   rsx->vertices[3].y    = 1.0f;
   rsx->vertices[3].u    = 1.0f;
   rsx->vertices[3].v    = 0.0f;
   rsx->vertices[3].r    = 1.0f;
   rsx->vertices[3].g    = 1.0f;
   rsx->vertices[3].b    = 1.0f;
   rsx->vertices[3].a    = 1.0f;

#if RSX_MAX_TEXTURE_VERTICES > 0
   /* Using preallocated texture vertices */
   rsx->texture_vertices = (rsx_vertex_t *)rsxMemalign(128, sizeof(rsx_vertex_t) * RSX_MAX_TEXTURE_VERTICES);
   rsx->texture_vert_idx = 0;
#endif
}

static void rsx_init_shader(rsx_t *rsx)
{
   u32 fpsize                               = 0;
   u32 vpsize                               = 0;
   rsx->vp_ucode[RSX_SHADER_MENU]           = NULL;
   rsx->fp_ucode[RSX_SHADER_MENU]           = NULL;
   rsx->vpo[RSX_SHADER_MENU]                = (rsxVertexProgram*)modern_opaque_vpo;
   rsx->fpo[RSX_SHADER_MENU]                = (rsxFragmentProgram*)modern_opaque_fpo;
   rsxVertexProgramGetUCode(  rsx->vpo[RSX_SHADER_MENU], &rsx->vp_ucode[RSX_SHADER_MENU], &vpsize);
   rsxFragmentProgramGetUCode(rsx->fpo[RSX_SHADER_MENU], &rsx->fp_ucode[RSX_SHADER_MENU], &fpsize);
   rsx->fp_buffer[RSX_SHADER_MENU]          = (u32*)rsxMemalign(64, fpsize);
   if (!rsx->fp_buffer[RSX_SHADER_MENU])
   {
      RARCH_ERR("[RSX] Failed to allocate fp_buffer.\n");
      return;
   }
   memcpy(rsx->fp_buffer[RSX_SHADER_MENU], rsx->fp_ucode[RSX_SHADER_MENU], fpsize);
   rsxAddressToOffset(rsx->fp_buffer[RSX_SHADER_MENU], &rsx->fp_offset[RSX_SHADER_MENU]);
   rsx->proj_matrix[RSX_SHADER_MENU]        = rsxVertexProgramGetConst(rsx->vpo[RSX_SHADER_MENU], "modelViewProj");
   rsx->pos_index[RSX_SHADER_MENU]          = rsxVertexProgramGetAttrib(rsx->vpo[RSX_SHADER_MENU], "position");
   rsx->col_index[RSX_SHADER_MENU]          = rsxVertexProgramGetAttrib(rsx->vpo[RSX_SHADER_MENU], "color");
   rsx->uv_index[RSX_SHADER_MENU]           = rsxVertexProgramGetAttrib(rsx->vpo[RSX_SHADER_MENU], "texcoord");
   rsx->tex_unit[RSX_SHADER_MENU]           = rsxFragmentProgramGetAttrib(rsx->fpo[RSX_SHADER_MENU], "texture");

   rsx->vp_ucode[RSX_SHADER_STOCK_BLEND]    = NULL;
   rsx->fp_ucode[RSX_SHADER_STOCK_BLEND]    = NULL;
   rsx->vpo[RSX_SHADER_STOCK_BLEND]         = (rsxVertexProgram *)modern_alpha_blend_vpo;
   rsx->fpo[RSX_SHADER_STOCK_BLEND]         = (rsxFragmentProgram *)modern_alpha_blend_fpo;
   rsxVertexProgramGetUCode(rsx->vpo[RSX_SHADER_STOCK_BLEND], &rsx->vp_ucode[RSX_SHADER_STOCK_BLEND], &vpsize);
   rsxFragmentProgramGetUCode(rsx->fpo[RSX_SHADER_STOCK_BLEND], &rsx->fp_ucode[RSX_SHADER_STOCK_BLEND], &fpsize);
   rsx->fp_buffer[RSX_SHADER_STOCK_BLEND]   = (u32 *)rsxMemalign(64, fpsize);
   if (!rsx->fp_buffer[RSX_SHADER_STOCK_BLEND])
   {
      RARCH_ERR("[RSX] Failed to allocate fp_buffer.\n");
      return;
   }
   memcpy(rsx->fp_buffer[RSX_SHADER_STOCK_BLEND], rsx->fp_ucode[RSX_SHADER_STOCK_BLEND], fpsize);
   rsxAddressToOffset(rsx->fp_buffer[RSX_SHADER_STOCK_BLEND], &rsx->fp_offset[RSX_SHADER_STOCK_BLEND]);
   rsx->proj_matrix[RSX_SHADER_STOCK_BLEND] = rsxVertexProgramGetConst(rsx->vpo[RSX_SHADER_STOCK_BLEND], "modelViewProj");
   rsx->pos_index[RSX_SHADER_STOCK_BLEND]   = rsxVertexProgramGetAttrib(rsx->vpo[RSX_SHADER_STOCK_BLEND], "position");
   rsx->col_index[RSX_SHADER_STOCK_BLEND]   = rsxVertexProgramGetAttrib(rsx->vpo[RSX_SHADER_STOCK_BLEND], "color");
   rsx->uv_index[RSX_SHADER_STOCK_BLEND]    = rsxVertexProgramGetAttrib(rsx->vpo[RSX_SHADER_STOCK_BLEND], "texcoord");
   rsx->tex_unit[RSX_SHADER_STOCK_BLEND]    = rsxFragmentProgramGetAttrib(rsx->fpo[RSX_SHADER_STOCK_BLEND], "texture");
   rsx->bgcolor[RSX_SHADER_STOCK_BLEND]     = rsxFragmentProgramGetConst(rsx->fpo[RSX_SHADER_STOCK_BLEND], "bgcolor");

   {
      static const u8 *crt_fpos[RSX_CRT_SHADER_COUNT] = {
         crt_easymode_fpo,
         zfast_crt_fpo,
         crt_gdv_mini_fpo,
         fakelottes_fpo
      };
      unsigned s;
      for (s = 0; s < RSX_CRT_SHADER_COUNT; s++)
      {
         rsx->vp_ucode[s]    = NULL;
         rsx->fp_ucode[s]    = NULL;
         rsx->vpo[s]         = (rsxVertexProgram *)crt_easymode_vpo;
         rsx->fpo[s]         = (rsxFragmentProgram *)crt_fpos[s];
         rsxVertexProgramGetUCode(rsx->vpo[s], &rsx->vp_ucode[s], &vpsize);
         rsxFragmentProgramGetUCode(rsx->fpo[s], &rsx->fp_ucode[s], &fpsize);
         rsx->fp_buffer[s]   = (u32 *)rsxMemalign(64, fpsize);
         if (rsx->fp_buffer[s])
         {
            memcpy(rsx->fp_buffer[s], rsx->fp_ucode[s], fpsize);
            rsxAddressToOffset(rsx->fp_buffer[s], &rsx->fp_offset[s]);
         }
         rsx->crt_params_valid[s] = false;
         rsx->proj_matrix[s]      = rsxVertexProgramGetConst(rsx->vpo[s], "modelViewProj");
         rsx->pos_index[s]        = rsxVertexProgramGetAttrib(rsx->vpo[s], "position");
         rsx->col_index[s]        = rsxVertexProgramGetAttrib(rsx->vpo[s], "color");
         rsx->uv_index[s]         = rsxVertexProgramGetAttrib(rsx->vpo[s], "texcoord");
         rsx->tex_unit[s]         = rsxFragmentProgramGetAttrib(rsx->fpo[s], "texture");
         rsx->crt_texture_size[s] = rsxFragmentProgramGetConst(rsx->fpo[s], "texture_size");
         rsx->crt_output_size[s]  = rsxFragmentProgramGetConst(rsx->fpo[s], "output_size");
      }
      rsx->crt_shader_id = -1;
   }
#ifdef __PSL1GHT__
   __asm__ volatile("eieio" ::: "memory");
   __asm__ volatile("sync" ::: "memory");
#endif
}

static void* rsx_init(const video_info_t* video,
      input_driver_t** input, void** input_data)
{
   int i;
   const gfx_ctx_driver_t* ctx_driver = NULL;
   rsx_t* rsx                         = NULL;

#ifdef __PSL1GHT__
   ps3_rsx_free_early_loading_buf();
#endif

   rsx                                = (rsx_t*)malloc(sizeof(rsx_t));

   if (!rsx)
      return NULL;

   memset(rsx, 0, sizeof(rsx_t));

   rsx->context = rsx_init_screen(rsx);
   if (!rsx->context)
   {
      RARCH_ERR("[RSX] rsx_init_screen failed.\n");
      free(rsx);
      return NULL;
   }

   if (!(ctx_driver = rsx_get_context(rsx)))
   {
      free(rsx);
      return NULL;
   }

   video_context_driver_set((const gfx_ctx_driver_t*)ctx_driver);
   rsx->ctx_driver = ctx_driver;
   rsx->video_info = *video;

   for (i = 0; i < RSX_MAX_BUFFERS; i++)
   {
      if (!rsx_make_buffer(&rsx->buffers[i], rsx->width, rsx->height, i))
         RARCH_ERR("[RSX] Failed to allocate display buffer %d (%ux%u).\n", i, rsx->width, rsx->height);
      rsx_init_render_target(rsx, &rsx->buffers[i], i);
   }

#if defined(HAVE_MENU_BUFFER)
   rsx->has_menu_buffers = true;
   for (i = 0; i < RSX_MAX_MENU_BUFFERS; i++)
   {
      if (!rsx_make_buffer(&rsx->menuBuffers[i], rsx->width, rsx->height, i+RSX_MAX_BUFFERS))
      {
         int j;
         RARCH_WARN("[RSX] Menu buffer %d (%ux%u) unavailable; sharing primary buffers.\n",
               i, rsx->width, rsx->height);
         for (j = 0; j < i; j++)
         {
            if (rsx->menuBuffers[j].ptr)
            {
               rsxFree(rsx->menuBuffers[j].ptr);
               rsx->menuBuffers[j].ptr    = NULL;
               rsx->menuBuffers[j].offset = 0;
            }
         }
         rsx->has_menu_buffers = false;
         break;
      }
      rsx_init_render_target(rsx, &rsx->menuBuffers[i], i+RSX_MAX_BUFFERS);
   }
#endif

   for (i = 0; i < RSX_MAX_TEXTURES; i++)
   {
      rsx->texture[i].data   = NULL;
      rsx->texture[i].height = rsx->height;
      rsx->texture[i].width  = rsx->width;
   }
   rsx->menu_texture.data    = NULL;
   rsx->menu_texture.height  = rsx->height;
   rsx->menu_texture.width   = rsx->width;

   rsx_init_shader(rsx);
   rsx_init_vertices(rsx);

   rsx->vsync                = video->vsync;
   /* Always keep hardware flip mode locked to GCM_FLIP_VSYNC. Switching to
    * GCM_FLIP_HSYNC on PS3 1080p HDMI triggers intermittent LV1 flip-controller
    * timeouts (~2.6 s watchdog abort -> permanent audio-only black screen)
    * after exitspawn / Close Content reloads. Non-blocking behavior when
    * video_vsync is false is handled safely in rsx_frame() without HSYNC. */
   gcmSetFlipMode(GCM_FLIP_VSYNC);
   {
      int flip0_ok    = rsx_flip(rsx->context, RSX_MAX_BUFFERS - 1);
      bool flip0_done = false;
      if (flip0_ok != 0)
         flip0_done = rsx_wait_flip();
      else
         RARCH_ERR("[RSX] Initial rsx_flip(buffer=%d) returned busy/error.\n", RSX_MAX_BUFFERS - 1);
      rsx->flip_pending         = (flip0_ok != 0 && !flip0_done) || (gcmGetFlipStatus() != 0);
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
      {
         unsigned fp_mask = 0;
         char buf[240];
         rsx_diag_rotate_if_needed();
         rsx_diag_budget        = 128;
         rsx_diag_trans_budget  = 24;
         rsx_diag_err_budget    = 16;
         rsx_diag_fnum          = 0;
         rsx_diag_skip_cnt      = 0;
         rsx_diag_crt_patch_cnt = 0;
         rsx_diag_prev_menu     = -1;
         rsx_diag_prev_sid      = -1;
         for (i = 0; i < RSX_MAX_SHADERS; i++)
            if (rsx->fp_buffer[i]) fp_mask |= (1u << i);
         snprintf(buf, sizeof(buf),
               "[RSX] init ok w=%u h=%u rgb32=%d vsync=%d(hw=VSYNC) b0=%d(0x%x) b1=%d(0x%x) mb=%d fp=0x%x f0=%d wf0=%d fst=%u\n",
               (unsigned)rsx->width, (unsigned)rsx->height,
               (int)video->rgb32, (int)video->vsync,
               rsx->buffers[0].ptr ? 1 : 0, (unsigned)rsx->buffers[0].offset,
               rsx->buffers[1].ptr ? 1 : 0, (unsigned)rsx->buffers[1].offset,
#if defined(HAVE_MENU_BUFFER)
               (int)rsx->has_menu_buffers,
#else
               0,
#endif
               fp_mask, flip0_ok, rsx_diag_wf_tries, (unsigned)gcmGetFlipStatus());
         rsx_diag_log(buf);
      }
#endif
   }

   /* Explicitly bind initial render target surface[0] and clean raster state
    * so Frame 1 draws to a valid surface even across exitspawn transitions. */
   rsxSetSurface(rsx->context, &rsx->surface[0]);
   rsxSetBlendEnable(rsx->context, GCM_FALSE);
   rsxSetDepthTestEnable(rsx->context, GCM_FALSE);
   rsx_clear_surface(rsx);
   rsx->surface_dirty_mask = 0xffu;

   rsx->vp.x                 = 0;
   rsx->vp.y                 = 0;
   rsx->vp.width             = rsx->width;
   rsx->vp.height            = rsx->height;
   rsx->vp.full_width        = rsx->width;
   rsx->vp.full_height       = rsx->height;
   rsx->rgb32                = video->rgb32;
   rsx->smooth               = video->smooth;
   video_driver_set_output_size(rsx->vp.width, rsx->vp.height);
   rsx_set_viewport(rsx, rsx->vp.width, rsx->vp.height, false, true);

   if (input && input_data)
   {
      void *ps3input         = input_driver_init_wrap(&input_ps3, ps3_joypad.ident);
      *input                 = ps3input ? &input_ps3 : NULL;
      *input_data            = ps3input;
   }

   rsx_context_bind_hw_render(rsx, true);

   if (video->font_enable)
      rsx->msg_rendering_enabled = true;

#ifdef __PSL1GHT__
   ps3_rsx_active_drv = rsx;
#endif

   return rsx;
}

static void rsx_update_viewport(rsx_t* rsx)
{
   rsx->vp.full_width  = rsx->width;
   rsx->vp.full_height = rsx->height;
   video_driver_update_viewport(&rsx->vp, false, rsx->keep_aspect, true);

   rsx->should_resize  = false;
}

static unsigned rsx_wrap_type_to_enum(enum gfx_wrap_type type)
{
   switch (type)
   {
      case RARCH_WRAP_BORDER:
      case RARCH_WRAP_EDGE:
         return GCM_TEXTURE_CLAMP_TO_EDGE;
      case RARCH_WRAP_REPEAT:
         return GCM_TEXTURE_REPEAT;
      case RARCH_WRAP_MIRRORED_REPEAT:
         return GCM_TEXTURE_MIRRORED_REPEAT;
      default:
	       break;
   }

   return 0;
}

static uintptr_t rsx_load_texture_internal(void *video_data, void *data,
      enum texture_filter_type filter_type)
{
   rsx_t *rsx                     = (rsx_t *)video_data;
   struct texture_image *image    = (struct texture_image*)data;
   rsx_texture_t *texture         = (rsx_texture_t *)malloc(sizeof(rsx_texture_t));
   texture->width                 = image->width;
   texture->height                = image->height;
   texture->alloc_size            = image->height * image->width * 4;
   texture->data                  = (u32*)rsxMemalign(128, texture->alloc_size);
   if (!texture->data)
   {
      free(texture);
      return 0;
   }
   rsxAddressToOffset(texture->data, &texture->offset);
   rsx_load_texture_data(rsx, texture, image->pixels, image->width, image->height, image->width*4, true, false, filter_type);

   return (uintptr_t)texture;
}

static void rsx_unload_texture_internal(void *data, uintptr_t handle)
{
   rsx_texture_t *texture = (rsx_texture_t *)handle;
   if (texture)
   {
      if (texture->data)
      {
         rsx_t *rsx = (rsx_t *)data;
         /* Drain the RSX command queue before freeing texture
          * memory.  The GPU may still be reading this memory for
          * the current frame's draw.  rsxFinish blocks until all
          * submitted commands complete — equivalent to
          * vkQueueWaitIdle / D3D12 Signal+Wait.
          *
          * This was previously #if 0'd out, leaking every menu
          * texture's RSX memory permanently.  On PS3 with 256MB
          * RAM, menu navigation would eventually exhaust memory. */
         if (rsx && rsx->context)
            rsx_wait_rsx_idle(rsx->context);
         rsxFree(texture->data);
      }
      free(texture);
   }
}

#ifdef HAVE_THREADS
typedef struct
{
   void                         *video_data;
   struct texture_image         *image;
   enum texture_filter_type      filter_type;
   uintptr_t                     handle;
} rsx_texture_cmd_t;

static uintptr_t rsx_texture_load_wrap(void *data)
{
   rsx_texture_cmd_t *cmd = (rsx_texture_cmd_t*)data;
   cmd->handle = rsx_load_texture_internal(
         cmd->video_data, cmd->image, cmd->filter_type);
   return 0;
}

static uintptr_t rsx_texture_unload_wrap(void *data)
{
   rsx_texture_cmd_t *cmd = (rsx_texture_cmd_t*)data;
   rsx_unload_texture_internal(cmd->video_data, cmd->handle);
   return 0;
}
#endif

static uintptr_t rsx_load_texture(void *video_data, void *data,
      bool threaded, enum texture_filter_type filter_type)
{
#ifdef HAVE_THREADS
   if (threaded)
   {
      rsx_texture_cmd_t cmd;
      cmd.video_data  = video_data;
      cmd.image       = (struct texture_image *)data;
      cmd.filter_type = filter_type;
      cmd.handle      = 0;
      video_thread_texture_handle(&cmd, rsx_texture_load_wrap);
      return cmd.handle;
   }
#endif
   return rsx_load_texture_internal(video_data, data, filter_type);
}

static void rsx_unload_texture(void *data,
      bool threaded, uintptr_t handle)
{
   if (!handle)
      return;
#ifdef HAVE_THREADS
   if (threaded)
   {
      rsx_texture_cmd_t cmd;
      cmd.video_data  = data;
      cmd.image       = NULL;
      cmd.filter_type = TEXTURE_FILTER_LINEAR;
      cmd.handle      = handle;
      video_thread_texture_handle(&cmd, rsx_texture_unload_wrap);
      return;
   }
#endif
   rsx_unload_texture_internal(data, handle);
}

#if 0
/* TODO/FIXME - commenting this code out for now until it gets used */
static void rsx_fill_black(uint32_t *dst, uint32_t *dst_end, size_t sz)
{
  if (sz > dst_end - dst)
    sz = dst_end - dst;
  memset(dst, 0, sz * 4);
}

static void rsx_blit_buffer(
      rsx_buffer *buffer, const void *frame, unsigned width,
      unsigned height, unsigned pitch, int rgb32, bool do_scaling)
{
   int i;
   uint32_t *dst;
   uint32_t *dst_end;
   int pre_clean;
   int scale = 1, xofs = 0, yofs = 0;
   if (width > buffer->width)
      width = buffer->width;
   if (height > buffer->height)
      height = buffer->height;

   if (do_scaling)
   {
      scale    = buffer->width / width;
      if (scale > buffer->height / height)
         scale = buffer->height / height;
      if (scale >= 10)
         scale = 10;
      if (scale >= 1)
      {
         xofs  = (buffer->width - width * scale)   / 2;
         yofs  = (buffer->height - height * scale) / 2;
      }
      else
         scale = 1;
   }

   /* TODO/FIXME: let RSX do the copy */
   pre_clean   = xofs + buffer->width * yofs;
   dst         = buffer->ptr;
   dst_end     = buffer->ptr + buffer->width * buffer->height;

   memset(dst, 0, pre_clean * 4);
   dst        += pre_clean;

   if (scale == 1)
   {
      if (rgb32)
      {
         const uint8_t *src = frame;
         for (i = 0; i < height; i++)
         {
            memcpy(dst, src, width * 4);
            rsx_fill_black(dst + width, dst_end, buffer->width - width);
            dst += buffer->width;
            src += pitch;
         }
      }
      else
      {
         const uint16_t *src = frame;
         for (i = 0; i < height; i++)
         {
            int j;
            for (j = 0; j < width; j++, src++, dst++)
            {
               u16 rgb565 = *src;
               u8 r       = ((rgb565 >> 8) & 0xf8);
               u8 g       = ((rgb565 >> 3) & 0xfc);
               u8 b       = ((rgb565 << 3) & 0xfc);
               *dst       = (r<<16) | (g<<8) | b;
            }
            rsx_fill_black(dst, dst_end, buffer->width - width);

            dst += buffer->width - width;
            src += pitch / 2 - width;
         }
      }
   }
   else
   {
      if (rgb32)
      {
         const uint32_t *src = frame;
         for (i = 0; i < height; i++)
         {
            int j, l;
            for (j = 0; j < width; j++, src++)
            {
               int k;
               u32 c = *src;
               for (k = 0; k < scale; k++, dst++)
                  for (l = 0; l < scale; l++)
                     dst[l * buffer->width] = c;
            }
            for (l = 0; l < scale; l++)
               rsx_fill_black(dst + l * buffer->width, dst_end, buffer->width - width * scale);

            dst += buffer->width * scale - width * scale;
            src += pitch / 4 - width;
         }
      }
      else
      {
         const uint16_t *src = frame;
         for (i = 0; i < height; i++)
         {
            int j, l;
            for (j = 0; j < width; j++, src++)
            {
               int k;
               u16 rgb565 = *src;
               u8 r       = ((rgb565 >> 8) & 0xf8);
               u8 g       = ((rgb565 >> 3) & 0xfc);
               u8 b       = ((rgb565 << 3) & 0xfc);
               u32 c      = (r<<16) | (g<<8) | b;
               for (k = 0; k < scale; k++, dst++)
                  for (l = 0; l < scale; l++)
                     dst[l * buffer->width] = c;
            }
            for (l = 0; l < scale; l++)
               rsx_fill_black(dst + l * buffer->width, dst_end, buffer->width - width * scale);

            dst += buffer->width * scale - width * scale;
            src += pitch / 2 - width;
         }
      }
   }

   if (dst < dst_end)
      memset(dst, 0, 4 * (dst_end - dst));
}
#endif

static inline unsigned rsx_active_game_shader(const rsx_t *rsx)
{
   int sid = rsx->crt_shader_id;
   if (rsx->crt_filter_mode >= 1 && rsx->crt_filter_mode <= RSX_CRT_SHADER_COUNT)
   {
      static const int mode_to_sid[RSX_CRT_SHADER_COUNT] = {
         RSX_SHADER_ZFAST_CRT,
         RSX_SHADER_CRT_GDV_MINI,
         RSX_SHADER_FAKELOTTES,
         RSX_SHADER_CRT_EASYMODE
      };
      sid = mode_to_sid[rsx->crt_filter_mode - 1];
   }
   if (sid >= 0 && sid < RSX_CRT_SHADER_COUNT && rsx->fp_buffer[sid])
      return (unsigned)sid;
   return RSX_SHADER_MENU;
}

static void rsx_set_texture(rsx_t* rsx, rsx_texture_t *texture)
{
   unsigned sid  = rsx_active_game_shader(rsx);
   u8 filter_min = texture->min_filter;
   u8 filter_mag = texture->mag_filter;
   if (sid == RSX_SHADER_CRT_EASYMODE)
   {
      filter_min = GCM_TEXTURE_NEAREST;
      filter_mag = GCM_TEXTURE_NEAREST;
   }
   else if (sid < RSX_CRT_SHADER_COUNT)
   {
      /* zfast-crt, crt-gdv-mini and fakelottes use hardware bilinear filtering
       * for Quilez sharp-bilinear and 2-tap Gaussian scanline sampling. */
      filter_min = GCM_TEXTURE_LINEAR;
      filter_mag = GCM_TEXTURE_LINEAR;
   }
   rsxInvalidateTextureCache(rsx->context, GCM_INVALIDATE_TEXTURE);
   rsxLoadTexture(rsx->context, rsx->tex_unit[sid]->index, &texture->tex);
   rsxTextureControl(rsx->context, rsx->tex_unit[sid]->index, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
   rsxTextureFilter(rsx->context, rsx->tex_unit[sid]->index, 0, filter_min, filter_mag, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
   rsxTextureWrapMode(rsx->context, rsx->tex_unit[sid]->index, texture->wrap_s, texture->wrap_t, GCM_TEXTURE_CLAMP_TO_EDGE,
         0, GCM_TEXTURE_ZFUNC_LESS, 0);
}

static void rsx_set_menu_texture(rsx_t* rsx, rsx_texture_t *texture)
{
   rsxInvalidateTextureCache(rsx->context, GCM_INVALIDATE_TEXTURE);
   rsxLoadTexture(rsx->context, rsx->tex_unit[RSX_SHADER_STOCK_BLEND]->index, &texture->tex);
   rsxTextureControl(rsx->context, rsx->tex_unit[RSX_SHADER_STOCK_BLEND]->index, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
   rsxTextureFilter(rsx->context, rsx->tex_unit[RSX_SHADER_STOCK_BLEND]->index, 0, texture->min_filter,
         texture->mag_filter, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
   rsxTextureWrapMode(rsx->context, rsx->tex_unit[RSX_SHADER_STOCK_BLEND]->index, texture->wrap_s,
         texture->wrap_t, GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);
}

static void rsx_clear_surface(rsx_t* rsx)
{
   rsxSetColorMask(rsx->context,
                 GCM_COLOR_MASK_R
               | GCM_COLOR_MASK_G
               | GCM_COLOR_MASK_B
               | GCM_COLOR_MASK_A);

   rsxSetColorMaskMrt(rsx->context, 0);

   rsxSetUserClipPlaneControl(rsx->context,
               GCM_USER_CLIP_PLANE_DISABLE,
               GCM_USER_CLIP_PLANE_DISABLE,
               GCM_USER_CLIP_PLANE_DISABLE,
               GCM_USER_CLIP_PLANE_DISABLE,
               GCM_USER_CLIP_PLANE_DISABLE,
               GCM_USER_CLIP_PLANE_DISABLE);

   rsxSetClearColor(rsx->context, 0);
   rsxSetClearDepthStencil(rsx->context, 0xffffff00);
   rsxClearSurface(rsx->context,
                    GCM_CLEAR_R
                  | GCM_CLEAR_G
                  | GCM_CLEAR_B
                  | GCM_CLEAR_A
                  | GCM_CLEAR_S
                  | GCM_CLEAR_Z);
   rsxSetZMinMaxControl(rsx->context, 0, 1, 1);
}

static void rsx_patch_fp_const_cpu(u8 *fp_buf,
      const rsxFragmentProgram *fp,
      const rsxProgramConst *param,
      const float vals[4])
{
   u32 count = 0;
   const u32 *offsets;
   u32 sw[4];
   unsigned i;

   if (!fp_buf || !fp || !param)
      return;
   offsets = rsxFragmentProgramGetConstOffsets(fp, param, &count);
   if (!offsets || !count)
      return;

   for (i = 0; i < 4; i++)
   {
      union { float f; u32 u; } cvt;
      cvt.f = vals[i];
      sw[i] = (cvt.u << 16) | (cvt.u >> 16);
   }

   for (i = 0; i < count; i++)
   {
      u32 *dst = (u32 *)(fp_buf + offsets[i]);
      dst[0] = sw[0];
      dst[1] = sw[1];
      dst[2] = sw[2];
      dst[3] = sw[3];
   }
}

static void rsx_draw_vertices(rsx_t* rsx)
{
   rsx_vertex_t *vertices      = NULL;
   int end_vert_idx            = rsx->vert_idx + 4;
   if (end_vert_idx > RSX_MAX_VERTICES)
   {
      rsx_wait_rsx_idle(rsx->context);
      rsx->vert_idx            = 0;
      end_vert_idx             = 4;
   }
   vertices      = &rsx->vertices[rsx->vert_idx];

   vertices[0].x = 0.0f;
   vertices[0].y = 0.0f;
   vertices[0].u = 0.0f;
   vertices[0].v = 1.0f;
   vertices[0].r = 1.0f;
   vertices[0].g = 1.0f;
   vertices[0].b = 1.0f;
   vertices[0].a = 1.0f;

   vertices[1].x = 1.0f;
   vertices[1].y = 0.0f;
   vertices[1].u = 1.0f;
   vertices[1].v = 1.0f;
   vertices[1].r = 1.0f;
   vertices[1].g = 1.0f;
   vertices[1].b = 1.0f;
   vertices[1].a = 1.0f;

   vertices[2].x = 0.0f;
   vertices[2].y = 1.0f;
   vertices[2].u = 0.0f;
   vertices[2].v = 0.0f;
   vertices[2].r = 1.0f;
   vertices[2].g = 1.0f;
   vertices[2].b = 1.0f;
   vertices[2].a = 1.0f;

   vertices[3].x = 1.0f;
   vertices[3].y = 1.0f;
   vertices[3].u = 1.0f;
   vertices[3].v = 0.0f;
   vertices[3].r = 1.0f;
   vertices[3].g = 1.0f;
   vertices[3].b = 1.0f;
   vertices[3].a = 1.0f;
#ifdef __PSL1GHT__
   __asm__ volatile("eieio" ::: "memory");
#endif

   unsigned sid = rsx_active_game_shader(rsx);

   rsxAddressToOffset(&vertices[0].x, &rsx->pos_offset[sid]);
   rsxAddressToOffset(&vertices[0].u, &rsx->uv_offset[sid]);
   rsxAddressToOffset(&vertices[0].r, &rsx->col_offset[sid]);
   rsx->vert_idx               = end_vert_idx;

   rsxBindVertexArrayAttrib(rsx->context, rsx->pos_index[sid]->index, 0,
         rsx->pos_offset[sid], sizeof(rsx_vertex_t), 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
   rsxBindVertexArrayAttrib(rsx->context, rsx->uv_index[sid]->index, 0,
         rsx->uv_offset[sid], sizeof(rsx_vertex_t), 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
   rsxBindVertexArrayAttrib(rsx->context, rsx->col_index[sid]->index, 0,
         rsx->col_offset[sid], sizeof(rsx_vertex_t), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);

   rsxLoadVertexProgram(rsx->context, rsx->vpo[sid], rsx->vp_ucode[sid]);
   rsxSetVertexProgramParameter(rsx->context, rsx->vpo[sid], rsx->proj_matrix[sid], (float *)&rsx->mvp);
   if (sid < RSX_CRT_SHADER_COUNT)
   {
      float is_vert = (rsx->rotation == 90 || rsx->rotation == 270) ? 1.0f : 0.0f;
      if (     !rsx->crt_params_valid[sid]
            || rsx->crt_cached_tex_w[sid]   != rsx->crt_tex_w
            || rsx->crt_cached_tex_h[sid]   != rsx->crt_tex_h
            || rsx->crt_cached_out_w[sid]   != rsx->crt_out_w
            || rsx->crt_cached_out_h[sid]   != rsx->crt_out_h
            || rsx->crt_cached_is_vert[sid] != is_vert)
      {
         float inv_w     = (rsx->crt_tex_w > 0.0f) ? (1.0f / rsx->crt_tex_w) : 0.0f;
         float inv_h     = (rsx->crt_tex_h > 0.0f) ? (1.0f / rsx->crt_tex_h) : 0.0f;
         float tex_sz[4] = { rsx->crt_tex_w, rsx->crt_tex_h, inv_w, inv_h };
         float out_sz[4] = { rsx->crt_out_w, rsx->crt_out_h, is_vert, 0.0f };

         /* Drain RSX before patching VRAM fragment microcode directly from CPU,
          * avoiding per-frame subchannel-3 rsxInlineTransfer self-modification
          * races with in-flight 3D draws (especially sensitive under RSX OC). */
         rsx_wait_rsx_idle(rsx->context);
         rsx_patch_fp_const_cpu((u8 *)rsx->fp_buffer[sid], rsx->fpo[sid],
               rsx->crt_texture_size[sid], tex_sz);
         rsx_patch_fp_const_cpu((u8 *)rsx->fp_buffer[sid], rsx->fpo[sid],
               rsx->crt_output_size[sid], out_sz);
#ifdef __PSL1GHT__
         __asm__ volatile("eieio" ::: "memory");
         __asm__ volatile("sync" ::: "memory");
#endif
         rsx->crt_cached_tex_w[sid]   = rsx->crt_tex_w;
         rsx->crt_cached_tex_h[sid]   = rsx->crt_tex_h;
         rsx->crt_cached_out_w[sid]   = rsx->crt_out_w;
         rsx->crt_cached_out_h[sid]   = rsx->crt_out_h;
         rsx->crt_cached_is_vert[sid] = is_vert;
         rsx->crt_params_valid[sid]   = true;
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
         rsx_diag_crt_patch_cnt++;
#endif
      }
   }
   rsxLoadFragmentProgramLocation(rsx->context, rsx->fpo[sid], rsx->fp_offset[sid], GCM_LOCATION_RSX);

   rsxDrawVertexArray(rsx->context, GCM_TYPE_TRIANGLE_STRIP, 0, 4);
}

#if defined(HAVE_MENU)
static void rsx_draw_menu_vertices(rsx_t* rsx)
{
   rsx_vertex_t *vertices      = NULL;
   int end_vert_idx            = rsx->vert_idx + 4;
   if (end_vert_idx > RSX_MAX_VERTICES)
   {
      rsx_wait_rsx_idle(rsx->context);
      rsx->vert_idx            = 0;
      end_vert_idx             = 4;
   }
   vertices      = &rsx->vertices[rsx->vert_idx];

   vertices[0].x = 0.0f;
   vertices[0].y = 0.0f;
   vertices[0].u = 0.0f;
   vertices[0].v = 1.0f;
   vertices[0].r = 1.0f;
   vertices[0].g = 1.0f;
   vertices[0].b = 1.0f;
   vertices[0].a = rsx->menu_texture_alpha;

   vertices[1].x = 1.0f;
   vertices[1].y = 0.0f;
   vertices[1].u = 1.0f;
   vertices[1].v = 1.0f;
   vertices[1].r = 1.0f;
   vertices[1].g = 1.0f;
   vertices[1].b = 1.0f;
   vertices[1].a = rsx->menu_texture_alpha;

   vertices[2].x = 0.0f;
   vertices[2].y = 1.0f;
   vertices[2].u = 0.0f;
   vertices[2].v = 0.0f;
   vertices[2].r = 1.0f;
   vertices[2].g = 1.0f;
   vertices[2].b = 1.0f;
   vertices[2].a = rsx->menu_texture_alpha;

   vertices[3].x = 1.0f;
   vertices[3].y = 1.0f;
   vertices[3].u = 1.0f;
   vertices[3].v = 0.0f;
   vertices[3].r = 1.0f;
   vertices[3].g = 1.0f;
   vertices[3].b = 1.0f;
   vertices[3].a = rsx->menu_texture_alpha;

   rsxAddressToOffset(&vertices[0].x, &rsx->pos_offset[RSX_SHADER_STOCK_BLEND]);
   rsxAddressToOffset(&vertices[0].u, &rsx->uv_offset[RSX_SHADER_STOCK_BLEND]);
   rsxAddressToOffset(&vertices[0].r, &rsx->col_offset[RSX_SHADER_STOCK_BLEND]);
   rsx->vert_idx               = end_vert_idx;

   rsxBindVertexArrayAttrib(rsx->context, rsx->pos_index[RSX_SHADER_STOCK_BLEND]->index, 0,
         rsx->pos_offset[RSX_SHADER_STOCK_BLEND], sizeof(rsx_vertex_t), 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
   rsxBindVertexArrayAttrib(rsx->context, rsx->uv_index[RSX_SHADER_STOCK_BLEND]->index, 0,
         rsx->uv_offset[RSX_SHADER_STOCK_BLEND], sizeof(rsx_vertex_t), 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
   rsxBindVertexArrayAttrib(rsx->context, rsx->col_index[RSX_SHADER_STOCK_BLEND]->index, 0,
         rsx->col_offset[RSX_SHADER_STOCK_BLEND], sizeof(rsx_vertex_t), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);

   rsxLoadVertexProgram(rsx->context, rsx->vpo[RSX_SHADER_STOCK_BLEND], rsx->vp_ucode[RSX_SHADER_STOCK_BLEND]);
   rsxSetVertexProgramParameter(rsx->context, rsx->vpo[RSX_SHADER_STOCK_BLEND], rsx->proj_matrix[RSX_SHADER_STOCK_BLEND], (float *)&rsx->mvp_no_rot);
   rsxLoadFragmentProgramLocation(rsx->context, rsx->fpo[RSX_SHADER_STOCK_BLEND], rsx->fp_offset[RSX_SHADER_STOCK_BLEND], GCM_LOCATION_RSX);

   rsxSetBlendEnable(rsx->context, GCM_TRUE);
   rsxSetBlendFunc(rsx->context, GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA, GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA);
   rsxSetBlendEquation(rsx->context, GCM_FUNC_ADD, GCM_FUNC_ADD);

   rsxClearSurface(rsx->context, GCM_CLEAR_Z);
   rsxDrawVertexArray(rsx->context, GCM_TYPE_TRIANGLE_STRIP, 0, 4);

   rsxSetBlendEnable(rsx->context, GCM_FALSE);
}
#endif

#ifdef HAVE_OVERLAY
static void rsx_draw_overlay_vertices(rsx_t* rsx, unsigned image)
{
   rsx_vertex_t *vertices = &rsx->overlay[image].vertices[0];

   rsxAddressToOffset(&vertices[0].x, &rsx->pos_offset[RSX_SHADER_STOCK_BLEND]);
   rsxAddressToOffset(&vertices[0].u, &rsx->uv_offset[RSX_SHADER_STOCK_BLEND]);
   rsxAddressToOffset(&vertices[0].r, &rsx->col_offset[RSX_SHADER_STOCK_BLEND]);

   rsxBindVertexArrayAttrib(rsx->context, rsx->pos_index[RSX_SHADER_STOCK_BLEND]->index, 0,
         rsx->pos_offset[RSX_SHADER_STOCK_BLEND], sizeof(rsx_vertex_t), 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
   rsxBindVertexArrayAttrib(rsx->context, rsx->uv_index[RSX_SHADER_STOCK_BLEND]->index, 0,
         rsx->uv_offset[RSX_SHADER_STOCK_BLEND], sizeof(rsx_vertex_t), 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
   rsxBindVertexArrayAttrib(rsx->context, rsx->col_index[RSX_SHADER_STOCK_BLEND]->index, 0,
         rsx->col_offset[RSX_SHADER_STOCK_BLEND], sizeof(rsx_vertex_t), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);

   rsxLoadVertexProgram(rsx->context, rsx->vpo[RSX_SHADER_STOCK_BLEND], rsx->vp_ucode[RSX_SHADER_STOCK_BLEND]);
   rsxSetVertexProgramParameter(rsx->context, rsx->vpo[RSX_SHADER_STOCK_BLEND], rsx->proj_matrix[RSX_SHADER_STOCK_BLEND], (float *)&rsx->mvp_no_rot);
   rsxLoadFragmentProgramLocation(rsx->context, rsx->fpo[RSX_SHADER_STOCK_BLEND], rsx->fp_offset[RSX_SHADER_STOCK_BLEND], GCM_LOCATION_RSX);

   rsxSetBlendEnable(rsx->context, GCM_TRUE);
   rsxSetBlendFunc(rsx->context, GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA, GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA);
   rsxSetBlendEquation(rsx->context, GCM_FUNC_ADD, GCM_FUNC_ADD);

   rsxClearSurface(rsx->context, GCM_CLEAR_Z);
   rsxDrawVertexArray(rsx->context, GCM_TYPE_TRIANGLE_STRIP, 0, 4);

   rsxSetBlendEnable(rsx->context, GCM_FALSE);
}

static void rsx_overlay_vertex_geom(void *data,
      unsigned image,
      float x, float y,
      float w, float h)
{
   rsx_t              *rsx = (rsx_t *)data;
   rsx_overlay_t *o = NULL;

   if (rsx)
      o = (rsx_overlay_t *)&rsx->overlay[image];

   if (!o)
      return;

   /* Flipped, so we preserve top-down semantics. */
   y                      = 1.0f - y;
   h                      = -h;

   o->vertices[0].x       = x;
   o->vertices[0].y       = y;
   o->vertices[1].x       = x + w;
   o->vertices[1].y       = y;
   o->vertices[2].x       = x;
   o->vertices[2].y       = y + h;
   o->vertices[3].x       = x + w;
   o->vertices[3].y       = y + h;
}

static void rsx_overlay_tex_geom(void *data,
      unsigned image,
      float x, float y,
      float w, float h)
{
   rsx_t              *rsx = (rsx_t *)data;
   rsx_overlay_t *o = NULL;

   if (rsx)
      o = (rsx_overlay_t *)&rsx->overlay[image];

   if (!o)
      return;

   o->vertices[0].u       = x;
   o->vertices[0].v       = y;
   o->vertices[1].u       = x + w;
   o->vertices[1].v       = y;
   o->vertices[2].u       = x;
   o->vertices[2].v       = y + h;
   o->vertices[3].u       = x + w;
   o->vertices[3].v       = y + h;
}

static void rsx_free_overlay(rsx_t *rsx)
{
   unsigned i;

   for (i = 0; i < rsx->overlays; i++)
   {
      if (rsx->overlay[i].texture.data)
         rsxFree(rsx->overlay[i].texture.data);
      if (rsx->overlay[i].vertices)
         rsxFree(rsx->overlay[i].vertices);
   }

   free(rsx->overlay);
   rsx->overlay = NULL;
   rsx->overlays = 0;
}

static bool rsx_overlay_load(void *data,
      const void *image_data, unsigned num_images)
{
   unsigned i, j;
   rsx_t *rsx = (rsx_t *)data;
   const struct texture_image *images = (const struct texture_image *)image_data;

   rsx_free_overlay(rsx);
   rsx->overlay = (rsx_overlay_t *)calloc(num_images, sizeof(rsx_overlay_t));

   if (!rsx->overlay)
      return false;

   rsx->overlays = num_images;

   for (i = 0; i < num_images; i++)
   {
      rsx_overlay_t *o = (rsx_overlay_t *)&rsx->overlay[i];
      o->vertices = (rsx_vertex_t *)rsxMemalign(128, sizeof(rsx_vertex_t) * RSX_MAX_VERTICES);

      /* Default. Stretch to whole screen. */
      rsx_overlay_tex_geom(rsx, i, 0, 0, 1, 1);
      rsx_overlay_vertex_geom(rsx, i, 0, 0, 1, 1);
      for (j = 0; j < RSX_MAX_VERTICES; j++)
      {
         o->vertices[j].r = 1.0f;
         o->vertices[j].g = 1.0f;
         o->vertices[j].b = 1.0f;
         o->vertices[j].a = 1.0f;
      }
      o->texture.data = NULL;
      o->texture.height = images[i].height;
      o->texture.width = images[i].width;
      rsx_load_texture_data(rsx, &o->texture, images[i].pixels, images[i].width, images[i].height, images[i].width*4,
                            true, false, TEXTURE_FILTER_LINEAR);
   }

   return true;
}

static void rsx_overlay_enable(void *data, bool state)
{
   rsx_t *rsx = (rsx_t *)data;
   rsx->overlay_enable = state;
}

static void rsx_overlay_full_screen(void *data, bool enable)
{
   rsx_t *rsx = (rsx_t *)data;
   rsx->overlay_full_screen = enable;
}

static void rsx_overlay_set_alpha(void *data, unsigned image, float mod)
{
   rsx_t *rsx = (rsx_t *)data;

   if (rsx)
   {
      rsx->overlay[image].vertices[0].a = mod;
      rsx->overlay[image].vertices[1].a = mod;
      rsx->overlay[image].vertices[2].a = mod;
      rsx->overlay[image].vertices[3].a = mod;
   }
}

static void rsx_render_overlay(void *data)
{
   unsigned i;

   rsx_t *rsx = (rsx_t *)data;

   rsx_set_viewport(rsx, rsx->width, rsx->height, true, true);

   for (i = 0; i < rsx->overlays; i++)
   {
      rsx_set_texture(rsx, &rsx->overlay[i].texture);
      rsx_draw_overlay_vertices(rsx, i);
   }
}

static const video_overlay_interface_t rsx_overlay_interface =
{
   rsx_overlay_enable,
   rsx_overlay_load,
   rsx_overlay_tex_geom,
   rsx_overlay_vertex_geom,
   rsx_overlay_full_screen,
   rsx_overlay_set_alpha,
};

static void rsx_get_overlay_interface(void *data,
      const video_overlay_interface_t **iface) {*iface = &rsx_overlay_interface;}
#endif

static void rsx_update_screen(rsx_t* gcm)
{
   rsx_buffer *buffer    = NULL;
#if defined(HAVE_MENU_BUFFER)
   bool use_menu_buf     = false;
#endif

   /* Ensure the prior display flip has truly completed before queueing another
    * gcmSetFlip(). Never clear flip_pending or stack flips on timeout. */
   if (gcm->flip_pending || gcmGetFlipStatus() != 0)
   {
      if (gcmGetFlipStatus() != 0)
      {
#ifdef __PSL1GHT__
         /* Release RSX context mutex during VSYNC wait so core worker DMA threads
          * can issue short (~10 us) M2MF transfers without stalling on display flip. */
         ps3_rsx_ctx_unlock();
#endif
         if (!rsx_wait_flip())
         {
#ifdef __PSL1GHT__
            ps3_rsx_ctx_lock();
#endif
            gcm->flip_pending = true;
            rsxFlushBuffer(gcm->context);
#ifdef HAVE_SYSUTILS
            cellSysutilCheckCallback();
#endif
            return;
         }
#ifdef __PSL1GHT__
         ps3_rsx_ctx_lock();
#endif
      }
      gcm->flip_pending = false;
   }

#if defined(HAVE_MENU_BUFFER)
   if (gcm->menu_frame_enable && gcm->has_menu_buffers)
   {
      use_menu_buf       = true;
      buffer             = &gcm->menuBuffers[gcm->menuBuffer];
   }
   else
#endif
      buffer             = &gcm->buffers[gcm->currentBuffer];

   {
      int fok = rsx_flip(gcm->context, buffer->id);
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
      rsx_diag_flip_ok  = fok;
      rsx_diag_flip_buf = buffer->id;
#endif
      if (fok)
      {
         gcm->flip_pending = true;
#if defined(HAVE_MENU_BUFFER)
         if (use_menu_buf)
         {
            gcm->menuBuffer    = (gcm->menuBuffer + 1) % RSX_MAX_MENU_BUFFERS;
            gcm->nextBuffer    = RSX_MAX_BUFFERS + gcm->menuBuffer;
         }
         else
#endif
         {
            gcm->currentBuffer = (gcm->currentBuffer + 1) % RSX_MAX_BUFFERS;
            gcm->nextBuffer    = gcm->currentBuffer;
         }
      }
      else
         rsxFlushBuffer(gcm->context);
   }
#ifdef HAVE_SYSUTILS
   cellSysutilCheckCallback();
#endif
}

static bool rsx_frame(void* data, const void* frame,
      unsigned width, unsigned height,
      uint64_t frame_count,
      unsigned pitch, const char* msg, video_frame_info_t *video_info)
{
   rsx_viewport_t vp;
   rsx_t *gcm                       = (rsx_t*)data;
#ifdef HAVE_MENU
   bool statistics_show             = video_info->statistics_show;
   struct font_params *osd_params   = (struct font_params*)
      &video_info->osd_stat_params;
   bool menu_is_alive               = (video_info->menu_st_flags & MENU_ST_FLAG_ALIVE) ? true : false;
#endif
#ifdef HAVE_GFX_WIDGETS
   bool widgets_active              = video_info->widgets_active;
#endif
   bool draw                        = false;
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
   int  diag_tex_ok                 = -1;
   int  diag_sid                    = -1;
#endif
   bool did_resize;

   /* Complete prior flip on CPU BEFORE locking the RSX context and touching
    * the next backbuffer, keeping the RSX FIFO free for core DMA during VSYNC.
    * With hardware flip mode locked to GCM_FLIP_VSYNC, only skip redundant
    * presents non-blockingly during explicit fast-forward (RUNLOOP_FLAG_FASTMOTION)
    * so normal audio-paced gameplay never phase-locks into ~39 Hz frame skipping. */
   if (gcm->flip_pending || gcmGetFlipStatus() != 0)
   {
      bool fastmotion = false;
      bool skip_busy  = false;
      {
         runloop_state_t *runloop_st = runloop_state_get_ptr();
         if (runloop_st && (runloop_st->flags & RUNLOOP_FLAG_FASTMOTION))
            fastmotion = true;
      }
      skip_busy = fastmotion && !gcm->menu_frame_enable
#ifdef HAVE_MENU
            && !menu_is_alive
#endif
            ;
      if (gcmGetFlipStatus() == 0)
      {
         gcm->flip_pending = false;
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
         rsx_diag_wf_tries = 500;
#endif
      }
      else if (skip_busy)
      {
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
         rsx_diag_skip_cnt++;
#endif
#ifdef HAVE_SYSUTILS
         cellSysutilCheckCallback();
#endif
         return true;
      }
      else if (rsx_wait_flip())
         gcm->flip_pending = false;
      else
      {
         gcm->flip_pending = true;
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
         if (rsx_diag_err_budget > 0)
         {
            gcmControlRegister *ctrl = gcmGetControlRegister();
            char buf[192];
            rsx_diag_err_budget--;
            snprintf(buf, sizeof(buf),
                  "[RSX] frame_skip_busy f#%u vs=%d menu=%d fst=%u get=%x put=%x\n",
                  rsx_diag_fnum, (int)gcm->vsync, (int)gcm->menu_frame_enable,
                  (unsigned)gcmGetFlipStatus(),
                  ctrl ? (unsigned)ctrl->get : 0u,
                  ctrl ? (unsigned)ctrl->put : 0u);
            rsx_diag_log(buf);
         }
#endif
#ifdef HAVE_SYSUTILS
         cellSysutilCheckCallback();
#endif
         return true;
      }
   }

   did_resize = gcm->should_resize;

   if (did_resize)
      rsx_update_viewport(gcm);

   {
      float vx = (float)gcm->vp.x;
      float vy = (float)((int)gcm->height - gcm->vp.y - (int)gcm->vp.height);
      float vw = (float)gcm->vp.width;
      float vh = (float)gcm->vp.height;
#ifdef __PSL1GHT__
      ps3_rsx_ctx_lock();
#endif
      {
#if defined(HAVE_MENU_BUFFER)
         int target_idx = (gcm->menu_frame_enable && gcm->has_menu_buffers)
            ? (RSX_MAX_BUFFERS + gcm->menuBuffer)
            : gcm->currentBuffer;
#else
         int target_idx = gcm->currentBuffer;
#endif
         bool need_clear      = false;
         bool force_all_dirty = false;
         bool has_aux_draw    =
               gcm->menu_frame_enable
#ifdef HAVE_MENU
            || menu_is_alive
            || statistics_show
#endif
#ifdef HAVE_OVERLAY
            || gcm->overlay_enable
#endif
#ifdef HAVE_GFX_WIDGETS
            || widgets_active
#endif
            || (msg != NULL)
            || (!frame || !width || !height);

         if (did_resize
               || gcm->vp.x      != gcm->last_clear_vp_x
               || gcm->vp.y      != gcm->last_clear_vp_y
               || gcm->vp.width  != gcm->last_clear_vp_w
               || gcm->vp.height != gcm->last_clear_vp_h
               || gcm->rotation  != gcm->last_clear_rot)
         {
            gcm->last_clear_vp_x = gcm->vp.x;
            gcm->last_clear_vp_y = gcm->vp.y;
            gcm->last_clear_vp_w = gcm->vp.width;
            gcm->last_clear_vp_h = gcm->vp.height;
            gcm->last_clear_rot  = gcm->rotation;
            force_all_dirty      = true;
         }

         if (has_aux_draw || force_all_dirty)
         {
            gcm->surface_dirty_mask = 0xffu;
            need_clear              = true;
         }
         else if (gcm->surface_dirty_mask & (1u << target_idx))
         {
            need_clear               = true;
            gcm->surface_dirty_mask &= (u8)~(1u << target_idx);
         }

         rsxSetSurface(gcm->context, &gcm->surface[target_idx]);
         rsxSetScissor(gcm->context, 0, 0, gcm->width, gcm->height);
         if (need_clear)
            rsx_clear_surface(gcm);
      }
      rsx_apply_clamped_viewport(gcm, vx, vy, vw, vh, did_resize, true, &vp);
   }

   if (frame && width && height)
   {
      rsx_texture_t *active_tex;
      bool tex_ok;
      gcm->tex_index  = ((gcm->tex_index + 1) % RSX_MAX_TEXTURES);
      active_tex      = &gcm->texture[gcm->tex_index];
      tex_ok          = rsx_load_texture_data(gcm,
            active_tex,
            frame, width, height, pitch, gcm->rgb32, false,
            gcm->smooth
            ? TEXTURE_FILTER_LINEAR
            : TEXTURE_FILTER_NEAREST);
      if (!tex_ok && gcm->tex_index != 0 && gcm->texture[0].data)
      {
         /* Fallback to texture[0] under tight VRAM so we never draw an
          * uninitialized black texture. */
         rsx_wait_rsx_idle(gcm->context);
         gcm->tex_index = 0;
         active_tex     = &gcm->texture[0];
         tex_ok         = rsx_load_texture_data(gcm,
               active_tex,
               frame, width, height, pitch, gcm->rgb32, false,
               gcm->smooth
               ? TEXTURE_FILTER_LINEAR
               : TEXTURE_FILTER_NEAREST);
      }
      if (tex_ok)
      {
         /* TODO/FIXME - pipeline ID being used here is RSX_SHADER_MENU,
          * shouldn't this be RSX_SHADER_STOCK_BLEND instead? */
         gcm->crt_tex_w = (float)width;
         gcm->crt_tex_h = (float)height;
         gcm->crt_out_w = vp.w;
         gcm->crt_out_h = vp.h;
         {
            settings_t *settings = config_get_ptr();
            gcm->crt_filter_mode = settings ? settings->uints.video_rsx_crt : 0;
         }
         rsx_set_texture(gcm, active_tex);
         rsx_draw_vertices(gcm);
         draw = true;
      }
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
      diag_tex_ok = tex_ok ? 1 : 0;
      diag_sid    = (int)rsx_active_game_shader(gcm);
#endif
   }

#ifdef HAVE_MENU
   if (gcm->menu_frame_enable && menu_is_alive)
   {
      rsx_menu_scissor_restore(gcm);
      menu_driver_frame(menu_is_alive, video_info);
      if (gcm->menu_texture.data)
      {
         /* TODO/FIXME - pipeline ID being used here
          * is RSX_SHADER_STOCK_BLEND, shouldn't
          * this be RSX_SHADER_MENU instead? */
         rsx_set_menu_texture(gcm, &gcm->menu_texture);
         rsx_draw_menu_vertices(gcm);
      }
      /* XMB/Ozone renders via hardware quads without menu_texture.data;
       * always flip while the menu is alive so the UI stays visible. */
      draw = true;
   };

   if (statistics_show)
      if (osd_params)
         font_driver_render_msg(gcm,
               video_info->stat_text, video_info->stat_text_len,
               osd_params, NULL);
#endif

#ifdef HAVE_OVERLAY
   if (gcm->overlay_enable)
      rsx_render_overlay(gcm);
#endif

#ifdef HAVE_GFX_WIDGETS
   if (widgets_active)
      gfx_widgets_frame(video_info);
#endif

   if (msg)
      font_driver_render_msg(gcm, msg, strlen(msg), NULL, NULL);

#if 0
   /* TODO: translucid menu */
#endif
   if (draw)
   {
      /* Only update when we draw to prevent flickering when core frame duping is enabled */
      rsx_update_screen(gcm);
   }
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
   {
      unsigned fn = ++rsx_diag_fnum;
      int cur_menu = ((int)gcm->menu_frame_enable << 1) |
#ifdef HAVE_MENU
            (menu_is_alive ? 1 : 0);
#else
            0;
#endif
      bool milestone = (fn <= 3 || fn == 60);
      bool changed   = (cur_menu != rsx_diag_prev_menu) ||
                       (diag_sid >= 0 && diag_sid != rsx_diag_prev_sid);
      bool anomaly   = (!draw || diag_tex_ok == 0 || rsx_diag_flip_ok == 0 || rsx_diag_wf_tries == 0);
      if (milestone || (changed && rsx_diag_trans_budget > 0) || (anomaly && rsx_diag_err_budget > 0))
      {
         gcmControlRegister *ctrl = gcmGetControlRegister();
         char buf[256];
         if (!milestone)
         {
            if (anomaly && rsx_diag_err_budget > 0)
               rsx_diag_err_budget--;
            else if (changed && rsx_diag_trans_budget > 0)
               rsx_diag_trans_budget--;
         }
         rsx_diag_prev_menu = cur_menu;
         if (diag_sid >= 0)
            rsx_diag_prev_sid = diag_sid;
         snprintf(buf, sizeof(buf),
               "[RSX] f#%u wh=%ux%u rgb32=%d vs=%d draw=%d tex=%d menu=%d/%d crt=%d sid=%d cp=%u vp=(%d,%d,%u,%u) fbuf=%d fok=%d wf=%d skip=%u fst=%u get=%x put=%x\n",
               fn, width, height, (int)gcm->rgb32, (int)gcm->vsync,
               (int)draw, diag_tex_ok, (int)gcm->menu_frame_enable,
#ifdef HAVE_MENU
               (int)menu_is_alive,
#else
               0,
#endif
               (int)gcm->crt_filter_mode, diag_sid, rsx_diag_crt_patch_cnt,
               (int)gcm->vp.x, (int)gcm->vp.y, (unsigned)gcm->vp.width, (unsigned)gcm->vp.height,
               rsx_diag_flip_buf, rsx_diag_flip_ok, rsx_diag_wf_tries, rsx_diag_skip_cnt,
               (unsigned)gcmGetFlipStatus(),
               ctrl ? (unsigned)ctrl->get : 0u,
               ctrl ? (unsigned)ctrl->put : 0u);
         rsx_diag_log(buf);
      }
      else
      {
         rsx_diag_prev_menu = cur_menu;
         if (diag_sid >= 0)
            rsx_diag_prev_sid = diag_sid;
      }
   }
#endif
#ifdef __PSL1GHT__
   ps3_rsx_ctx_unlock();
#endif

   return true;
}

static void rsx_set_nonblock_state(void* data, bool toggle,
      bool a, unsigned b)
{
   rsx_t* gcm = (rsx_t*)data;
   if (gcm)
   {
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
      bool new_vs = !toggle;
      if (gcm->vsync != new_vs && rsx_diag_trans_budget > 0)
      {
         char buf[128];
         rsx_diag_trans_budget--;
         snprintf(buf, sizeof(buf),
               "[RSX] set_nonblock vsync=%d->%d f#%u fst=%u\n",
               (int)gcm->vsync, (int)new_vs, rsx_diag_fnum, (unsigned)gcmGetFlipStatus());
         rsx_diag_log(buf);
      }
#endif
      gcm->vsync = !toggle;
   }
}

static bool rsx_alive(void* data) { return true; }
static bool rsx_focus(void* data) { return true; }
static bool rsx_suppress_screensaver(void* data, bool enable) { return false; }

#ifdef __PSL1GHT__
static u32  *ps3_early_fb_ptr      = NULL;
static u32   ps3_early_fb_offset   = 0;
static u16   ps3_early_fb_w        = 0;
static u16   ps3_early_fb_h        = 0;
static bool  ps3_early_fb_ready    = false;
static bool  ps3_early_fb_bg_drawn = false;
static u64   ps3_prog_last_us      = 0;
static int   ps3_prog_last_pct     = -999;
static char  ps3_prog_last_detail[96];

static void ps3_rsx_free_early_loading_buf(void)
{
   if (ps3_early_fb_ptr)
   {
      if (gcmGetFlipStatus() != 0)
         rsx_wait_flip();
      if (ps3_rsx_saved_context)
         rsx_wait_rsx_idle(ps3_rsx_saved_context);
      rsxFree(ps3_early_fb_ptr);
      ps3_early_fb_ptr      = NULL;
      ps3_early_fb_offset   = 0;
      ps3_early_fb_w        = 0;
      ps3_early_fb_h        = 0;
      ps3_early_fb_ready    = false;
      ps3_early_fb_bg_drawn = false;
   }
   ps3_prog_last_us        = 0;
   ps3_prog_last_pct       = -999;
   ps3_prog_last_detail[0] = '\0';
}

static void ps3_fb_fill_rect(u32 *fb, int pitch_px, int fb_w, int fb_h,
      int x0, int y0, int w, int h, u32 color)
{
   int x1, y1, y, x;
   if (!fb || w <= 0 || h <= 0)
      return;
   if (x0 < 0) { w += x0; x0 = 0; }
   if (y0 < 0) { h += y0; y0 = 0; }
   x1 = x0 + w;
   y1 = y0 + h;
   if (x1 > fb_w) x1 = fb_w;
   if (y1 > fb_h) y1 = fb_h;
   for (y = y0; y < y1; y++)
   {
      u32 *row = fb + y * pitch_px;
      for (x = x0; x < x1; x++)
         row[x] = color;
   }
}

static void ps3_fb_draw_bmp_str_centered(u32 *fb, int pitch_px, int fb_w, int fb_h,
      int center_x, int top_y, int scale, u32 color, const char *str)
{
   size_t len, idx;
   int glyph_w, total_w, cur_x;
   if (!fb || !str || !*str || scale < 1)
      return;
   len     = strlen(str);
   glyph_w = FONT_WIDTH_STRIDE * scale;
   total_w = (int)len * glyph_w - scale;
   cur_x   = center_x - (total_w / 2);

   for (idx = 0; idx < len; idx++)
   {
      unsigned char ch = (unsigned char)str[idx];
      if (ch < 32 || ch > 126)
         ch = ' ';
      if (ch != ' ')
      {
         const unsigned char *g = &bitmap_bin[FONT_OFFSET(ch)];
         int j, i;
         for (j = 0; j < FONT_HEIGHT; j++)
         {
            int py = top_y + j * scale;
            if (py + scale <= 0 || py >= fb_h)
               continue;
            for (i = 0; i < FONT_WIDTH; i++)
            {
               int bit_idx = i + j * FONT_WIDTH;
               if (g[bit_idx >> 3] & (1u << (bit_idx & 7)))
               {
                  int px = cur_x + i * scale;
                  ps3_fb_fill_rect(fb, pitch_px, fb_w, fb_h, px, py, scale, scale, color);
               }
            }
         }
      }
      cur_x += glyph_w;
   }
}

static bool ps3_rsx_ensure_early_loading_buf(gcmContextData *ctx)
{
   videoState state;
   videoConfiguration vconfig;
   videoResolution res;
   int tries, rc = -1;
   u32 sz;

   if (ps3_early_fb_ready && ps3_early_fb_ptr)
      return true;
   if (!ctx)
      return false;

   for (tries = 0; tries < 100; tries++)
   {
      rc = videoGetState(0, 0, &state);
      if (rc == 0 && state.state == 0)
         break;
      usleep(1000);
   }
   if (rc != 0 || state.state != 0)
      return false;
   if (videoGetResolution(state.displayMode.resolution, &res) != 0)
      return false;

   memset(&vconfig, 0, sizeof(vconfig));
   vconfig.resolution = state.displayMode.resolution;
   vconfig.format     = VIDEO_BUFFER_FORMAT_XRGB;
   vconfig.pitch      = res.width * sizeof(u32);
   vconfig.aspect     = state.displayMode.aspect;
   rsx_wait_rsx_idle(ctx);
   if (videoConfigure(0, &vconfig, NULL, 1) != 0)
      return false;
   for (tries = 0; tries < 100; tries++)
   {
      rc = videoGetState(0, 0, &state);
      if (rc == 0 && state.state == 0)
         break;
      usleep(1000);
   }
   gcmSetFlipMode(GCM_FLIP_VSYNC);

   sz = (u32)res.width * (u32)res.height * sizeof(u32);
   ps3_early_fb_ptr = (u32 *)rsxMemalign(64, sz);
   if (!ps3_early_fb_ptr)
      return false;
   if (rsxAddressToOffset(ps3_early_fb_ptr, &ps3_early_fb_offset) != 0 ||
         gcmSetDisplayBuffer(0, ps3_early_fb_offset, res.width * sizeof(u32),
            res.width, res.height) != 0)
   {
      rsxFree(ps3_early_fb_ptr);
      ps3_early_fb_ptr    = NULL;
      ps3_early_fb_offset = 0;
      return false;
   }
   ps3_early_fb_w        = res.width;
   ps3_early_fb_h        = res.height;
   ps3_early_fb_ready    = true;
   ps3_early_fb_bg_drawn = false;
   return true;
}

static void rsx_clear_rect_color(gcmContextData *ctx,
      int x, int y, int w, int h, int fb_w, int fb_h, u32 color)
{
   if (w <= 0 || h <= 0)
      return;
   if (x < 0) { w += x; x = 0; }
   if (y < 0) { h += y; y = 0; }
   if (x + w > fb_w) w = fb_w - x;
   if (y + h > fb_h) h = fb_h - y;
   if (w <= 0 || h <= 0)
      return;
   rsxSetScissor(ctx, (u16)x, (u16)y, (u16)w, (u16)h);
   rsxSetClearColor(ctx, color);
   rsxClearSurface(ctx,
         GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A);
}

int ps3_rsx_is_video_initialized(void)
{
   return (ps3_rsx_active_drv && ps3_rsx_active_drv->context) ? 1 : 0;
}

/* Public PS3 loading progress bar helper callable by libretro cores during
 * heavy retro_load_game() cache construction / RSX VRAM streaming.
 * Pass percent < 0 to reset progress throttle state; any early-boot display
 * buffer stays live until rsx_init() or exitspawn reconfigures display scanout. */
void ps3_rsx_show_loading_progress(const char *title, const char *detail, int percent)
{
   u64 now_us;
   const char *tstr;
   const char *dstr;
   char pct_buf[16];
   bool detail_changed;
   bool force_draw;

   if (percent < 0)
   {
      ps3_prog_last_us        = 0;
      ps3_prog_last_pct       = -999;
      ps3_prog_last_detail[0] = '\0';
      return;
   }
   if (percent > 100)
      percent = 100;

   tstr           = (title  && title[0])  ? title  : "Loading...";
   dstr           = (detail && detail[0]) ? detail : "Preparing cache...";
   now_us         = (u64)sysGetSystemTime();
   detail_changed = (strncmp(dstr, ps3_prog_last_detail, sizeof(ps3_prog_last_detail) - 1) != 0);
   force_draw     = (percent == 0 || percent == 100 || detail_changed
         || ps3_prog_last_pct < 0);

   if (!force_draw)
   {
      u64 elapsed = (now_us >= ps3_prog_last_us) ? (now_us - ps3_prog_last_us) : 0ULL;
      int dpct    = percent - ps3_prog_last_pct;
      if (dpct < 0) dpct = -dpct;
      if (elapsed < 120000ULL || (dpct < 1 && elapsed < 500000ULL))
         return;
   }

   ps3_prog_last_us  = now_us;
   ps3_prog_last_pct = percent;
   strlcpy(ps3_prog_last_detail, dstr, sizeof(ps3_prog_last_detail));
   snprintf(pct_buf, sizeof(pct_buf), "%d%%", percent);

   /* Path A: RetroArch RSX video driver is already initialized (launched from menu). */
   if (ps3_rsx_active_drv && ps3_rsx_active_drv->context)
   {
      rsx_t *gcm = ps3_rsx_active_drv;
      int fb_w   = (int)gcm->width;
      int fb_h   = (int)gcm->height;
      int card_w = (fb_w * 68) / 100;
      int card_h = (fb_h * 28) / 100;
      int card_x, card_y;
      int bar_w, bar_h, bar_x, bar_y, fill_w;
      int target_idx;
      bool saved_menu_scissor;
      bool has_osd_font;

      if (card_w < 420) card_w = fb_w - 40;
      if (card_h < 140) card_h = 140;
      card_x = (fb_w - card_w) / 2;
      card_y = (fb_h - card_h) / 2;
      bar_w  = card_w - (card_w / 7);
      bar_h  = (fb_h >= 900) ? 28 : ((fb_h >= 680) ? 22 : 16);
      bar_x  = (fb_w - bar_w) / 2;
      bar_y  = card_y + (card_h * 58) / 100;
      fill_w = ((bar_w - 4) * percent) / 100;

      if (gcm->flip_pending || gcmGetFlipStatus() != 0)
      {
         if (rsx_wait_flip())
            gcm->flip_pending = false;
      }

      ps3_rsx_ctx_lock();
#if defined(HAVE_MENU_BUFFER)
      target_idx = (gcm->menu_frame_enable && gcm->has_menu_buffers)
         ? (RSX_MAX_BUFFERS + gcm->menuBuffer)
         : gcm->currentBuffer;
#else
      target_idx = gcm->currentBuffer;
#endif
      saved_menu_scissor   = gcm->menu_scissor_on;
      gcm->menu_scissor_on = false;

      rsxSetSurface(gcm->context, &gcm->surface[target_idx]);
      rsxSetColorMask(gcm->context,
            GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B | GCM_COLOR_MASK_A);
      rsxSetColorMaskMrt(gcm->context, 0);
      rsxSetUserClipPlaneControl(gcm->context,
            GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
            GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
            GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE);
      rsxSetDepthTestEnable(gcm->context, GCM_FALSE);

      /* Backdrop, card border, card body, bar frame, track & fill */
      rsx_clear_rect_color(gcm->context, 0, 0, fb_w, fb_h, fb_w, fb_h, 0xFF0E131B);
      rsx_clear_rect_color(gcm->context, card_x - 2, card_y - 2, card_w + 4, card_h + 4,
            fb_w, fb_h, 0xFF3B4D6B);
      rsx_clear_rect_color(gcm->context, card_x, card_y, card_w, card_h,
            fb_w, fb_h, 0xFF1A2230);
      rsx_clear_rect_color(gcm->context, bar_x - 2, bar_y - 2, bar_w + 4, bar_h + 4,
            fb_w, fb_h, 0xFF475C7D);
      rsx_clear_rect_color(gcm->context, bar_x, bar_y, bar_w, bar_h,
            fb_w, fb_h, 0xFF0D1118);
      if (fill_w > 0)
         rsx_clear_rect_color(gcm->context, bar_x + 2, bar_y + 2, fill_w, bar_h - 4,
               fb_w, fb_h, 0xFF38BDF8);

      rsxSetScissor(gcm->context, 0, 0, (u16)fb_w, (u16)fb_h);
      has_osd_font = (video_state_get_ptr()->osd_font != NULL);
      if (has_osd_font)
      {
         struct font_params fp;
         memset(&fp, 0, sizeof(fp));
         fp.x           = 0.5f;
         fp.full_screen = true;
         fp.text_align  = TEXT_ALIGN_CENTER;
         fp.drop_x      = -2;
         fp.drop_y      = -2;
         fp.drop_mod    = 0.3f;
         fp.drop_alpha  = 1.0f;

         /* Note: rsx_font_render_msg uses bottom-up Y (0=bottom, 1=top) */
         fp.y     = 1.0f - ((float)(card_y + (card_h * 26) / 100) / (float)fb_h);
         fp.scale = (fb_h >= 900) ? 1.15f : 1.0f;
         fp.color = 0xFFFFFFFFu;
         font_driver_render_msg(gcm, tstr, strlen(tstr), &fp, NULL);

         fp.y     = 1.0f - ((float)(card_y + (card_h * 45) / 100) / (float)fb_h);
         fp.scale = (fb_h >= 900) ? 0.95f : 0.85f;
         fp.color = 0xD0DCEBFFu;
         font_driver_render_msg(gcm, dstr, strlen(dstr), &fp, NULL);

         fp.y     = 1.0f - ((float)(bar_y + bar_h + (card_h * 16) / 100) / (float)fb_h);
         fp.scale = (fb_h >= 900) ? 1.05f : 0.95f;
         fp.color = 0x7DD3FCFFu;
         font_driver_render_msg(gcm, pct_buf, strlen(pct_buf), &fp, NULL);
      }
      else
      {
         u32 *fb_ptr = NULL;
#if defined(HAVE_MENU_BUFFER)
         fb_ptr = (gcm->menu_frame_enable && gcm->has_menu_buffers)
            ? gcm->menuBuffers[gcm->menuBuffer].ptr
            : gcm->buffers[gcm->currentBuffer].ptr;
#else
         fb_ptr = gcm->buffers[gcm->currentBuffer].ptr;
#endif
         if (fb_ptr)
         {
            int sc_t = (fb_w >= 1200) ? 3 : 2;
            int sc_d = (fb_w >= 1200) ? 2 : 1;
            rsx_wait_rsx_idle(gcm->context);
            ps3_fb_draw_bmp_str_centered(fb_ptr, fb_w, fb_w, fb_h,
                  fb_w / 2, card_y + (card_h * 16) / 100, sc_t, 0x00FFFFFF, tstr);
            ps3_fb_draw_bmp_str_centered(fb_ptr, fb_w, fb_w, fb_h,
                  fb_w / 2, card_y + (card_h * 38) / 100, sc_d, 0x00D0DCEB, dstr);
            ps3_fb_draw_bmp_str_centered(fb_ptr, fb_w, fb_w, fb_h,
                  fb_w / 2, bar_y + bar_h + 12, sc_d, 0x007DD3FC, pct_buf);
            __asm__ volatile("eieio" ::: "memory");
            __asm__ volatile("sync" ::: "memory");
         }
      }

      gcm->menu_scissor_on    = saved_menu_scissor;
      gcm->surface_dirty_mask = 0xffu;
      rsx_update_screen(gcm);
      ps3_rsx_ctx_unlock();
      return;
   }

   /* Path B: Early boot / cross-core exitspawn (core_load_game runs before rsx_init). */
   {
      gcmContextData *ctx = ps3_rsx_ensure_context();
      int fb_w, fb_h, card_w, card_h, card_x, card_y;
      int bar_w, bar_h, bar_x, bar_y, fill_w;
      int sc_t, sc_d;

      if (!ctx || !ps3_rsx_ensure_early_loading_buf(ctx))
      {
#ifdef HAVE_SYSUTILS
         cellSysutilCheckCallback();
#endif
         return;
      }

      fb_w   = (int)ps3_early_fb_w;
      fb_h   = (int)ps3_early_fb_h;
      card_w = (fb_w * 68) / 100;
      card_h = (fb_h * 28) / 100;
      if (card_w < 420) card_w = fb_w - 40;
      if (card_h < 140) card_h = 140;
      card_x = (fb_w - card_w) / 2;
      card_y = (fb_h - card_h) / 2;
      bar_w  = card_w - (card_w / 7);
      bar_h  = (fb_h >= 900) ? 28 : ((fb_h >= 680) ? 22 : 16);
      bar_x  = (fb_w - bar_w) / 2;
      bar_y  = card_y + (card_h * 58) / 100;
      fill_w = ((bar_w - 4) * percent) / 100;
      sc_t   = (fb_w >= 1200) ? 3 : 2;
      sc_d   = (fb_w >= 1200) ? 2 : 1;

      if (!ps3_early_fb_bg_drawn)
      {
         ps3_fb_fill_rect(ps3_early_fb_ptr, fb_w, fb_w, fb_h, 0, 0, fb_w, fb_h, 0x000E131B);
         ps3_fb_fill_rect(ps3_early_fb_ptr, fb_w, fb_w, fb_h,
               card_x - 2, card_y - 2, card_w + 4, card_h + 4, 0x003B4D6B);
         ps3_early_fb_bg_drawn = true;
      }
      ps3_fb_fill_rect(ps3_early_fb_ptr, fb_w, fb_w, fb_h,
            card_x, card_y, card_w, card_h, 0x001A2230);
      ps3_fb_fill_rect(ps3_early_fb_ptr, fb_w, fb_w, fb_h,
            bar_x - 2, bar_y - 2, bar_w + 4, bar_h + 4, 0x00475C7D);
      ps3_fb_fill_rect(ps3_early_fb_ptr, fb_w, fb_w, fb_h,
            bar_x, bar_y, bar_w, bar_h, 0x000D1118);
      if (fill_w > 0)
         ps3_fb_fill_rect(ps3_early_fb_ptr, fb_w, fb_w, fb_h,
               bar_x + 2, bar_y + 2, fill_w, bar_h - 4, 0x0038BDF8);

      ps3_fb_draw_bmp_str_centered(ps3_early_fb_ptr, fb_w, fb_w, fb_h,
            fb_w / 2, card_y + (card_h * 16) / 100, sc_t, 0x00FFFFFF, tstr);
      ps3_fb_draw_bmp_str_centered(ps3_early_fb_ptr, fb_w, fb_w, fb_h,
            fb_w / 2, card_y + (card_h * 38) / 100, sc_d, 0x00D0DCEB, dstr);
      ps3_fb_draw_bmp_str_centered(ps3_early_fb_ptr, fb_w, fb_w, fb_h,
            fb_w / 2, bar_y + bar_h + 12, sc_d, 0x007DD3FC, pct_buf);

      __asm__ volatile("eieio" ::: "memory");
      __asm__ volatile("sync" ::: "memory");

      ps3_rsx_ctx_lock();
      if (gcmGetFlipStatus() != 0)
      {
         ps3_rsx_ctx_unlock();
         rsx_wait_flip();
         ps3_rsx_ctx_lock();
      }
      if (rsx_flip(ctx, 0))
      {
         ps3_rsx_ctx_unlock();
         rsx_wait_flip();
      }
      else
      {
         rsxFlushBuffer(ctx);
         ps3_rsx_ctx_unlock();
      }
#ifdef HAVE_SYSUTILS
      cellSysutilCheckCallback();
#endif
   }
}
#endif

static void rsx_free(void* data)
{
   unsigned i;
   rsx_t* gcm = (rsx_t*)data;

   if (!gcm)
      return;

#ifdef __PSL1GHT__
   if (ps3_rsx_active_drv == gcm)
      ps3_rsx_active_drv = NULL;
#endif

   if (gcm->context)
   {
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
      u32 fst0 = gcmGetFlipStatus();
      int fp0  = (int)gcm->flip_pending;
#endif
      if (gcm->flip_pending || gcmGetFlipStatus() != 0)
      {
         rsx_wait_flip();
         gcm->flip_pending = false;
      }
#ifdef __PSL1GHT__
      ps3_rsx_ctx_lock();
#endif
      rsxClearSurface(gcm->context, GCM_CLEAR_Z);
      /* Do NOT issue gcmSetWaitFlip() here: rsx_update_screen() already waits
       * for the last flip, so queuing another wait without a pending flip
       * deadlocks the RSX command processor and hangs exit/webMAN quit. */
      rsx_wait_rsx_idle(gcm->context);
#ifdef __PSL1GHT__
      ps3_rsx_ctx_unlock();
#endif
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
      {
         gcmControlRegister *ctrl = gcmGetControlRegister();
         char buf[160];
         snprintf(buf, sizeof(buf),
               "[RSX] rsx_free() fp=%d fst0=%u fst1=%u fnum=%u get=%x put=%x\n",
               fp0, (unsigned)fst0, (unsigned)gcmGetFlipStatus(), rsx_diag_fnum,
               ctrl ? (unsigned)ctrl->get : 0u, ctrl ? (unsigned)ctrl->put : 0u);
         rsx_diag_log(buf);
      }
#endif
   }

#ifdef HAVE_OVERLAY
   rsx_free_overlay(gcm);
#endif
   if (gcm->vertices)
      rsxFree(gcm->vertices);
#if RSX_MAX_TEXTURE_VERTICES > 0
   if (gcm->texture_vertices)
      rsxFree(gcm->texture_vertices);
#endif
   for (i = 0; i < RSX_MAX_TEXTURES; i++)
   {
      if (gcm->texture[i].data && !gcm->texture[i].in_main_pool)
         rsxFree(gcm->texture[i].data);
   }
   if (gcm->menu_texture.data)
      rsxFree(gcm->menu_texture.data);
   for (i = 0; i < RSX_MAX_BUFFERS; i++)
   {
      if (gcm->buffers[i].ptr)
         rsxFree(gcm->buffers[i].ptr);
   }
#if defined(HAVE_MENU_BUFFER)
   for (i = 0; i < RSX_MAX_MENU_BUFFERS; i++)
   {
      if (gcm->menuBuffers[i].ptr)
         rsxFree(gcm->menuBuffers[i].ptr);
   }
#endif
   if (gcm->depth_buffer)
      rsxFree(gcm->depth_buffer);
   for (i = 0; i < RSX_MAX_SHADERS; i++)
   {
      if (gcm->fp_buffer[i])
         rsxFree(gcm->fp_buffer[i]);
   }
   free(gcm);
}

static void rsx_set_texture_frame(void* data, const void* frame, bool rgb32,
      unsigned width, unsigned height, float alpha)
{
   rsx_t* gcm              = (rsx_t*)data;
   gcm->menu_texture_alpha = alpha;
   gcm->menu_width         = width;
   gcm->menu_height        = height;
   rsx_load_texture_data(gcm, &gcm->menu_texture, frame, width, height, width * (rgb32 ? 4 : 2),
                         rgb32, true, gcm->smooth ? TEXTURE_FILTER_LINEAR : TEXTURE_FILTER_NEAREST);
}

static void rsx_set_texture_enable(void* data, bool state, bool full_screen)
{
   rsx_t* gcm = (rsx_t*)data;
   if (gcm)
   {
      bool changed = (gcm->menu_frame_enable != state);
      gcm->menu_frame_enable = state;
      if (changed && gcm->context)
      {
         gcm->surface_dirty_mask = 0xffu;
#if defined(HAVE_MENU_BUFFER)
         int idx = (state && gcm->has_menu_buffers) ? (RSX_MAX_BUFFERS + gcm->menuBuffer) : gcm->currentBuffer;
#ifdef __PSL1GHT__
         ps3_rsx_ctx_lock();
#endif
         rsxSetSurface(gcm->context, &gcm->surface[idx]);
#ifdef __PSL1GHT__
         ps3_rsx_ctx_unlock();
#endif
#endif
      }
   }
}

static void rsx_set_rotation(void* data, unsigned rotation)
{
   rsx_t* gcm               = (rsx_t*)data;
   struct video_ortho ortho = {0, 1, 0, 1, -1, 1};

   if (!gcm)
      return;

   gcm->rotation            = 90 * rotation;
   gcm->should_resize       = true;
   rsx_set_projection(gcm, &ortho, true);
}

static void rsx_set_filtering(void* data, unsigned index, bool smooth, bool ctx_scaling)
{
   unsigned i;
   rsx_t* gcm = (rsx_t*)data;
   u8 filter  = smooth ? GCM_TEXTURE_LINEAR : GCM_TEXTURE_NEAREST;

   if (!gcm)
      return;

   gcm->smooth = smooth;
   for (i = 0; i < RSX_MAX_TEXTURES; i++)
   {
      gcm->texture[i].min_filter = filter;
      gcm->texture[i].mag_filter = filter;
   }
   gcm->menu_texture.min_filter = filter;
   gcm->menu_texture.mag_filter = filter;
}

static void rsx_set_aspect_ratio(void* data, unsigned aspect_ratio_idx)
{
   rsx_t* gcm         = (rsx_t*)data;

   if (!gcm)
      return;

   gcm->keep_aspect   = true;
   gcm->should_resize = true;
}

static void rsx_apply_state_changes(void* data)
{
   rsx_t* gcm = (rsx_t*)data;
   if (gcm)
      gcm->should_resize = true;
}

static void rsx_viewport_info(void* data, struct video_viewport* vp)
{
   rsx_t* gcm = (rsx_t*)data;
   if (gcm)
      *vp = gcm->vp;
}

/* Read the image last flipped to the screen back from RSX local memory as
 * bottom-up BGR24 of the full screen (CRT filter, menu and overlays included). */
static bool rsx_read_viewport(void *data, uint8_t *buffer, bool is_idle)
{
   rsx_t *gcm = (rsx_t*)data;
   const rsx_buffer *shown;
   unsigned x, y, vw, vh;

   if (!gcm || !buffer)
      return false;
#if defined(HAVE_MENU_BUFFER)
   if (gcm->menu_frame_enable && gcm->has_menu_buffers)
      shown = &gcm->menuBuffers[(gcm->menuBuffer + RSX_MAX_MENU_BUFFERS - 1)
            % RSX_MAX_MENU_BUFFERS];
   else
#endif
      shown = &gcm->buffers[(gcm->currentBuffer + RSX_MAX_BUFFERS - 1)
            % RSX_MAX_BUFFERS];
   if (!shown->ptr || shown->width <= 0 || shown->height <= 0)
      return false;

   vw = gcm->vp.full_width;
   vh = gcm->vp.full_height;
   if (!vw || !vh || vw > (unsigned)shown->width || vh > (unsigned)shown->height)
      return false;

   (void)is_idle;
   rsx_wait_rsx_idle(gcm->context);

   for (y = 0; y < vh; y++)
   {
      const uint32_t *src = shown->ptr
            + (size_t)(shown->height - 1 - y) * shown->width;
      for (x = 0; x < vw; x++)
      {
         uint32_t p = src[x];
         *buffer++  = (uint8_t)(p);
         *buffer++  = (uint8_t)(p >> 8);
         *buffer++  = (uint8_t)(p >> 16);
      }
   }
   return true;
}

#if 0
/* TODO/FIXME - does this function have to be hooked up as a function callback
 * or can it be removed? */
static void rsx_set_osd_msg(void *data,
      video_frame_info_t *video_info,
      const char *msg, size_t msg_len,
      const struct font_params *params, void *font)
{
   rsx_t* gcm = (rsx_t*)data;
   if (gcm && gcm->msg_rendering_enabled)
      font_driver_render_msg(data, msg, msg_len, params, font);
}
#endif

static uint32_t rsx_get_flags(void *data) { return 0; }

/* --- GPU-native BCn compressed-texture upload (PoC) --- */
/* RSX (NV47/G70) natively samples DXT1/DXT23/DXT45 == BC1/BC2/BC3.
 * Nothing above BC3 exists on this GPU. */
static bool rsx_gcm_compressed_format(enum texture_gpu_format fmt,
      u32 *gcm_out, u32 *block_bytes)
{
   switch (fmt)
   {
      case TEXTURE_GPU_FORMAT_BC1:
         *gcm_out = GCM_TEXTURE_FORMAT_DXT1;  *block_bytes = 8;  return true;
      case TEXTURE_GPU_FORMAT_BC2:
         *gcm_out = GCM_TEXTURE_FORMAT_DXT23; *block_bytes = 16; return true;
      case TEXTURE_GPU_FORMAT_BC3:
         *gcm_out = GCM_TEXTURE_FORMAT_DXT45; *block_bytes = 16; return true;
      default:
         break;
   }
   return false;
}

static bool rsx_supports_texture_format(void *data, enum texture_gpu_format fmt)
{
   u32 gcm, bb;
   (void)data;
   return rsx_gcm_compressed_format(fmt, &gcm, &bb);
}

static uintptr_t rsx_load_texture_compressed(void *video_data,
      const struct texture_compressed *tc, bool threaded,
      enum texture_filter_type filter_type)
{
   rsx_t         *rsx = (rsx_t*)video_data;
   rsx_texture_t *texture;
   u8            *dst;
   size_t         total       = 0;
   size_t         off         = 0;
   u32            gcm_fmt      = 0;
   u32            block_bytes  = 16;
   u32            min_filter, mag_filter;
   unsigned       blocks_w0;
   unsigned       i;

   /* Regular texture loads on this driver marshal to the video thread;
    * the compressed path does not yet, so under threading decline here
    * and let the CPU-decode fallback go through the marshalled path. */
   if (threaded)
      return 0;
   if (!rsx || !tc || tc->num_mips == 0)
      return 0;
   if (!rsx_gcm_compressed_format(tc->format, &gcm_fmt, &block_bytes))
      return 0;

   if (!(texture = (rsx_texture_t*)malloc(sizeof(rsx_texture_t))))
      return 0;

   for (i = 0; i < tc->num_mips; i++)
      total += tc->mips[i].size;

   texture->width      = tc->mips[0].width;
   texture->height     = tc->mips[0].height;
   texture->alloc_size = (u32)total;
   texture->data       = (u32*)rsxMemalign(128, total);
   if (!texture->data)
   {
      free(texture);
      return 0;
   }
   rsxAddressToOffset(texture->data, &texture->offset);

   /* Mip chain is stored contiguously; the RSX derives per-level
    * offsets from the base offset and mip count. */
   dst = (u8*)texture->data;
   for (i = 0; i < tc->num_mips; i++)
   {
      memcpy(dst + off, tc->mips[i].data, tc->mips[i].size);
      off += tc->mips[i].size;
   }

   blocks_w0              = (tc->mips[0].width + 3u) >> 2;

   texture->tex.format    = gcm_fmt | GCM_TEXTURE_FORMAT_LIN;
   texture->tex.mipmap    = tc->num_mips;
   texture->tex.dimension = GCM_TEXTURE_DIMS_2D;
   texture->tex.cubemap   = GCM_FALSE;
   /* DXT decodes to RGBA on-chip; reuse the driver's remap.  NOTE: RPCS3
    * uses an identity R,G,B,A swizzle for the DXT formats -- if colours
    * come out with R/B swapped on hardware, this remap is why. */
   texture->tex.remap     =  ((GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT)
                            | (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT)
                            | (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT)
                            | (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT)
                            | (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT)
                            | (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT)
                            | (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT)
                            | (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT));
   texture->tex.width     = tc->mips[0].width;
   texture->tex.height    = tc->mips[0].height;
   texture->tex.depth     = 1;
   texture->tex.location  = GCM_LOCATION_RSX;
   /* Linear compressed surface: pitch is the byte width of one row of
    * 4x4 blocks at mip 0. */
   texture->tex.pitch     = blocks_w0 * block_bytes;
   texture->tex.offset    = texture->offset;

   if (     filter_type == TEXTURE_FILTER_NEAREST
         || filter_type == TEXTURE_FILTER_MIPMAP_NEAREST)
   {
      min_filter = GCM_TEXTURE_NEAREST;
      mag_filter = GCM_TEXTURE_NEAREST;
   }
   else
   {
      min_filter = GCM_TEXTURE_LINEAR;
      mag_filter = GCM_TEXTURE_LINEAR;
   }
   texture->min_filter    = min_filter;
   texture->mag_filter    = mag_filter;
   texture->wrap_s        = GCM_TEXTURE_CLAMP_TO_EDGE;
   texture->wrap_t        = GCM_TEXTURE_CLAMP_TO_EDGE;

   return (uintptr_t)texture;
}

static const video_poke_interface_t rsx_poke_interface = {
   rsx_get_flags,
   rsx_load_texture,
   rsx_unload_texture,
   NULL, /* set_video_mode */
   NULL, /* get_refresh_rate */
   rsx_set_filtering,
   NULL, /* get_video_output_size */
   NULL, /* get_video_output_prev */
   NULL, /* get_video_output_next */
   NULL, /* get_current_framebuffer */
   NULL, /* get_proc_address */
   rsx_set_aspect_ratio,
   rsx_apply_state_changes,
   rsx_set_texture_frame,
   rsx_set_texture_enable,
   font_driver_render_msg,
   NULL, /* show_mouse */
   NULL, /* grab_mouse_toggle */
   NULL, /* get_current_shader */
   NULL, /* get_current_software_framebuffer */
   NULL, /* get_hw_render_interface */
   NULL, /* set_hdr_menu_nits */
   NULL, /* set_hdr_paper_white_nits */
   NULL, /* set_hdr_expand_gamut */
   NULL, /* set_hdr_scanlines */
   NULL, /* set_hdr_subpixel_layout */
   rsx_supports_texture_format,
   rsx_load_texture_compressed
};

static void rsx_get_poke_interface(void* data,
      const video_poke_interface_t** iface) { *iface = &rsx_poke_interface; }

static bool rsx_str_contains_ci(const char *haystack, const char *needle)
{
   size_t i;
   if (!haystack || !needle || !*needle)
      return false;
   for (; *haystack; haystack++)
   {
      for (i = 0; needle[i]; i++)
      {
         char a = haystack[i];
         char b = needle[i];
         if (!a)
            return false;
         if (a >= 'A' && a <= 'Z') a += ('a' - 'A');
         if (b >= 'A' && b <= 'Z') b += ('a' - 'A');
         if (a != b)
            break;
      }
      if (!needle[i])
         return true;
   }
   return false;
}

static int rsx_match_crt_shader_str(const char *s)
{
   if (rsx_str_contains_ci(s, "zfast"))
      return RSX_SHADER_ZFAST_CRT;
   if (rsx_str_contains_ci(s, "gdv") || rsx_str_contains_ci(s, "guest"))
      return RSX_SHADER_CRT_GDV_MINI;
   if (rsx_str_contains_ci(s, "lottes"))
      return RSX_SHADER_FAKELOTTES;
   if (rsx_str_contains_ci(s, "easymode"))
      return RSX_SHADER_CRT_EASYMODE;
   return -1;
}

static bool rsx_set_shader(void* data,
      enum rarch_shader_type type, const char* path)
{
   rsx_t *rsx = (rsx_t*)data;
   if (!rsx)
      return false;
   if (type == RARCH_SHADER_NONE || !path || !*path)
   {
      rsx->crt_shader_id = -1;
      return true;
   }
   if (type == RARCH_SHADER_CG)
   {
      static const char *crt_names[RSX_CRT_SHADER_COUNT] = {
         "crt-easymode", "zfast-crt", "crt-gdv-mini", "fakelottes"
      };
      int id = rsx_match_crt_shader_str(path);
      if (id < 0)
      {
         /* Saved core/game/global presets (e.g. FinalBurn Neo.cgp or retroarch.cgp)
          * reference the underlying shader inside the file body. */
         FILE *f = fopen(path, "rb");
         if (f)
         {
            char buf[2048];
            size_t n = fread(buf, 1, sizeof(buf) - 1, f);
            fclose(f);
            buf[n] = '\0';
            id = rsx_match_crt_shader_str(buf);
         }
      }
      if (id < 0)
         id = RSX_SHADER_CRT_GDV_MINI;
      rsx->crt_shader_id = id;
      RARCH_LOG("[RSX] Active built-in CRT shader: %s (%s)\n", crt_names[id], path);
#if defined(__PSL1GHT__) && RSX_INIT_DIAG_LOG
      if (rsx_diag_trans_budget > 0)
      {
         char buf[160];
         rsx_diag_trans_budget--;
         snprintf(buf, sizeof(buf),
               "[RSX] set_shader id=%d(%s) crt_mode=%u\n",
               id, crt_names[id], rsx->crt_filter_mode);
         rsx_diag_log(buf);
      }
#endif
      return true;
   }
   return false;
}

#ifdef HAVE_GFX_WIDGETS
static bool rsx_widgets_enabled(void *data)          { return true;  }
#endif

static font_renderer_t rsx_font = {
   rsx_font_init,
   rsx_font_free,
   rsx_font_render_msg,
   "rsx",
   rsx_font_get_glyph,
   rsx_font_bind_block,
   rsx_font_flush_block,
   rsx_font_get_message_width,
   rsx_font_get_line_metrics
};

video_driver_t video_gcm =
{
   rsx_init,
   rsx_frame,
   rsx_set_nonblock_state,
   rsx_alive,
   rsx_focus,
   rsx_suppress_screensaver,
   NULL, /* has_windowed */
   rsx_set_shader,
   rsx_free,
   "rsx",
   rsx_set_viewport,
   rsx_set_rotation,
   rsx_viewport_info,
   rsx_read_viewport,
   NULL, /* read_frame_raw */
#ifdef HAVE_OVERLAY
   rsx_get_overlay_interface,
#endif
   rsx_get_poke_interface,
   rsx_wrap_type_to_enum,
   NULL, /* shader_load_begin */
   NULL, /* shader_load_step */
#ifdef HAVE_GFX_WIDGETS
   rsx_widgets_enabled,
#endif
   NULL, /* invalidate_hw_render_cache */
   NULL, /* read_viewport_hdr */
   &rsx_font
};

gfx_display_ctx_driver_t gfx_display_ctx_rsx = {
   gfx_display_rsx_draw,
   NULL,                                        /* draw_pipeline */
   gfx_display_rsx_blend_begin,
   gfx_display_rsx_blend_end,
   gfx_display_rsx_get_default_mvp,
   gfx_display_rsx_get_default_vertices,
   gfx_display_rsx_get_default_tex_coords,
   &rsx_font,
   GFX_VIDEO_DRIVER_RSX,
   "rsx",
   true,
   gfx_display_rsx_scissor_begin,
   gfx_display_rsx_scissor_end
};
