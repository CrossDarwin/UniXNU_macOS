/*
 * Host unit tests for tu_darwin_metal (N4.1):
 * - Whole-CB capability & ABI validation / fallback matrix (zero PM4 on miss)
 * - End-to-end native 2D submit with Method 19 manifest, vk_sync timeline,
 *   GPU reset disable/requalify, and fence-based descriptor ring retirement
 * - Real A740 (0x43050a01) IR3 shader compile + PM4 golden dword checks
 * - Real Freedreno cffdec (libfreedreno_rnn + cffdec.c) PM4 decode check
 *
 * SPDX-License-Identifier: MIT
 */

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <execinfo.h>
#include <signal.h>
#include <unistd.h>

#include "tu_darwin_arbiter.h"
#include "tu_darwin_metal.h"

#include "compiler/glsl_types.h"

#include "tu_clear_blit.h"
#include "tu_cs.h"
#include "tu_device.h"
#include "tu_image.h"
#include "tu_knl.h"
#include "tu_queue.h"
#include "common/freedreno_dev_info.h"
#include "common/freedreno_pm4.h"
#include "ir3/ir3_compiler.h"
#include "vulkan/runtime/vk_sync.h"

extern "C" {
#include "decode/cffdec.h"
#include "decode/buffers.h"
#include "decode/script.h"

/* Minimal no-op script.h stubs so cffdec.c links without liblua. */
int script_load(const char *file) { (void)file; return 0; }
void internal_lua_pkt_handler_load(void) {}
void internal_lua_pkt_handler_init_rnn(struct rnn *rnn) { (void)rnn; }
void script_start_cmdstream(const char *name) { (void)name; }
void script_draw(const char *primtype, uint32_t nindx) { (void)primtype; (void)nindx; }
void script_packet(const uint32_t *d, uint32_t n, struct rnn *r, struct rnndomain *dom)
{ (void)d; (void)n; (void)r; (void)dom; }
const char *internal_packet(const uint32_t *d, uint32_t n, struct rnn *r, struct rnndomain *dom)
{ (void)d; (void)n; (void)r; (void)dom; return NULL; }
bool script_show_descriptor(const uint32_t *d, uint32_t n, int b, int i, const char *t,
                            const char *p, struct rnn *r, struct rnndomain *dom)
{ (void)d; (void)n; (void)b; (void)i; (void)t; (void)p; (void)r; (void)dom; return false; }
void script_end_cmdstream(void) {}
void script_start_submit(void) {}
void script_end_submit(void) {}
void script_finish(void) {}
void internal_lua_pkt_handler_finish(void) {}
}

#define CHECK(cond)                                                            \
   do {                                                                        \
      if (!(cond)) {                                                           \
         fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
         abort();                                                              \
      }                                                                        \
   } while (0)

/* ---- Mock KNL BO allocator & Arbiter Backend ---- */

struct mock_bo_record {
   struct tu_bo bo;
   void *storage;
};

static uint64_t g_next_iova = 0x100000000ull;
static uint64_t g_next_handle = 0x100u;
static std::vector<mock_bo_record *> g_live_bos;

static VkResult
mock_bo_init(struct tu_device *dev, struct vk_object_base *base,
             struct tu_bo **out_bo, uint64_t size, uint64_t client_iova,
             VkMemoryPropertyFlags mem_property, enum tu_bo_alloc_flags flags,
             struct tu_sparse_vma *lazy_vma, const char *name)
{
   (void)dev; (void)base; (void)client_iova; (void)mem_property; (void)flags; (void)lazy_vma;
   mock_bo_record *rec = (mock_bo_record *)calloc(1, sizeof(*rec));
   CHECK(rec != NULL);
   const size_t alloc_sz = (size_t)align64(size, 4096u);
   void *mem = NULL;
   CHECK(posix_memalign(&mem, 4096u, alloc_sz) == 0 && mem != NULL);
   memset(mem, 0, alloc_sz);
   rec->storage = mem;
   rec->bo.size = alloc_sz;
   rec->bo.iova = g_next_iova;
   g_next_iova += align64(alloc_sz + 0x10000u, 0x10000u);
   rec->bo.darwin_handle = g_next_handle++;
   rec->bo.gem_handle = (uint32_t)rec->bo.darwin_handle;
   rec->bo.map = mem;
   rec->bo.refcnt = 1;
   rec->bo.name = name;
   g_live_bos.push_back(rec);
   *out_bo = &rec->bo;
   return VK_SUCCESS;
}

static VkResult
mock_bo_map(struct tu_device *dev, struct tu_bo *bo, void *placed_addr)
{
   (void)dev; (void)placed_addr;
   return bo && bo->map ? VK_SUCCESS : VK_ERROR_MEMORY_MAP_FAILED;
}

static void
mock_bo_finish(struct tu_device *dev, struct tu_bo *bo)
{
   (void)dev;
   for (auto it = g_live_bos.begin(); it != g_live_bos.end(); ++it) {
      if (&(*it)->bo == bo) {
         free((*it)->storage);
         free(*it);
         g_live_bos.erase(it);
         return;
      }
   }
}

static void *
mock_lookup_bo_cpu(uint64_t iova, uint64_t *out_size)
{
   for (auto *rec : g_live_bos) {
      if (iova >= rec->bo.iova && iova < rec->bo.iova + rec->bo.size) {
         if (out_size)
            *out_size = rec->bo.size - (iova - rec->bo.iova);
         return (uint8_t *)rec->storage + (iova - rec->bo.iova);
      }
   }
   return NULL;
}

struct mock_backend_state {
   uint32_t next_fence = 10;
   uint32_t retired_fence = 0;
   bool waits_complete = true;
   uint32_t submit_calls = 0;
   uint32_t signal_calls = 0;
   uint32_t last_signal_fence = 0;
   bool fail_next_submit = false;
   bool auto_retire_on_wait = true;

   std::vector<uint32_t> last_ib_words;
   uint64_t last_ib_iova = 0;
   std::vector<struct tu_darwin_arbiter_access> last_accesses;
   bool last_manifest_complete = false;
   uint64_t last_manifest_seq = 0;
};

static mock_backend_state g_be;

static int32_t
mock_submit_ib(struct tu_queue *queue,
               const struct tu_darwin_arbiter_ib *ibs,
               uint32_t ib_count,
               const struct tu_darwin_arbiter_access *accesses,
               uint32_t access_count,
               bool manifest_complete,
               uint64_t manifest_seq,
               uint64_t /*reset_epoch*/,
               uint32_t *out_fence)
{
   (void)queue;
   if (g_be.fail_next_submit) {
      g_be.fail_next_submit = false;
      return -1;
   }
   CHECK(ib_count == 1);
   CHECK(ibs[0].bytes > 0 && (ibs[0].bytes % 4u) == 0u);
   uint64_t avail = 0;
   void *cpu = mock_lookup_bo_cpu(ibs[0].iova, &avail);
   CHECK(cpu != NULL && avail >= ibs[0].bytes);

   g_be.last_ib_iova = ibs[0].iova;
   g_be.last_ib_words.assign((const uint32_t *)cpu,
                             (const uint32_t *)cpu + (ibs[0].bytes / 4u));
   g_be.last_accesses.assign(accesses, accesses + access_count);
   g_be.last_manifest_complete = manifest_complete;
   g_be.last_manifest_seq = manifest_seq;
   g_be.submit_calls++;

   uint32_t fence = g_be.next_fence++;
   if (out_fence)
      *out_fence = fence;
   return 0;
}

static bool
mock_query_retired_fence(struct tu_device *dev, uint32_t *out_retired_fence)
{
   (void)dev;
   *out_retired_fence = g_be.retired_fence;
   return true;
}

static int32_t
mock_wait_fence(struct tu_device *dev, uint32_t fence, uint64_t timeout_ns)
{
   (void)dev; (void)timeout_ns;
   if (g_be.auto_retire_on_wait &&
       !tu_darwin_fence_reached(g_be.retired_fence, fence)) {
      g_be.retired_fence = fence;
   }
   return 0;
}

static bool
mock_check_waits_complete(struct tu_device *dev,
                           const struct vk_sync_wait *waits,
                           uint32_t wait_count)
{
   (void)dev; (void)waits; (void)wait_count;
   return g_be.waits_complete;
}

static bool
mock_can_publish_signals(const struct vk_sync_signal *signals, uint32_t count)
{
   for (uint32_t i = 0; i < count; ++i) {
      if (!signals[i].sync || signals[i].signal_value)
         return false;
   }
   return true;
}

static void
mock_publish_signals(struct tu_device *dev,
                     const struct vk_sync_signal *signals,
                     uint32_t signal_count,
                     uint32_t fence)
{
   (void)dev; (void)signals; (void)signal_count;
   g_be.signal_calls++;
   g_be.last_signal_fence = fence;
}

static const struct tu_darwin_arbiter_backend_ops g_mock_backend = {
   .submit_ib = mock_submit_ib,
   .query_retired_fence = mock_query_retired_fence,
   .wait_fence = mock_wait_fence,
   .check_waits_complete = mock_check_waits_complete,
   .can_publish_signals = mock_can_publish_signals,
   .publish_signals = mock_publish_signals,
};

/* ---- Helper: Build fake A740 tu_image backed by a real fdl6_layout + BO ---- */

static void
init_test_image(struct tu_device *dev, struct tu_image *img,
                struct tu_device_memory *mem, VkFormat format,
                uint32_t w, uint32_t h, VkSampleCountFlagBits samples,
                bool ubwc)
{
   memset(img, 0, sizeof(*img));
   memset(mem, 0, sizeof(*mem));
   img->vk.base.type = VK_OBJECT_TYPE_IMAGE;
   img->vk.image_type = VK_IMAGE_TYPE_2D;
   img->vk.format = format;
   img->vk.extent = { w, h, 1 };
   img->vk.mip_levels = 1;
   img->vk.array_layers = 1;
   img->vk.samples = samples;

   struct fdl_layout *layout = &img->layout[0];
   layout->tile_mode = ubwc ? TILE6_3 : TILE6_LINEAR;
   layout->ubwc = ubwc;
   struct fdl_image_params params = {};
   params.format = vk_format_to_pipe_format(format);
   params.nr_samples = samples;
   params.width0 = w;
   params.height0 = h;
   params.depth0 = 1;
   params.mip_levels = 1;
   params.array_size = 1;
   struct fdl_explicit_layout explicit_layout = {};
   explicit_layout.offset = 0;
   explicit_layout.pitch = align(w * 4u, 256u);
   CHECK(fdl6_layout_image(layout, dev->physical_device->info, &params,
                           ubwc ? NULL : &explicit_layout));

   const uint64_t size = MAX2(4096ull, align64(layout->size, 4096u));
   CHECK(mock_bo_init(dev, NULL, &mem->bo, size, 0, 0,
                      TU_BO_ALLOC_NO_FLAGS, NULL, "test-img") == VK_SUCCESS);
   img->mem = mem;
   img->mem_offset = 0;
   img->iova = mem->bo->iova;
   img->total_size = size;
}

/* ---- PM4 Packet Walker & Golden Dword Validator ---- */

struct pm4_audit {
   uint32_t pkt4_count = 0;
   uint32_t pkt7_count = 0;
   uint32_t draw_count = 0;
   std::vector<uint32_t> thread_controls;
   std::vector<uint32_t> event_writes;
   bool saw_disable_draw_states = false;
   bool saw_direct_render_marker = false;
   bool saw_sysmem_rb_cntl = false;
   bool saw_sysmem_rb_buffer_cntl = false;
   bool saw_mrt_base = false;
   uint64_t mrt_base_lo = 0, mrt_base_hi = 0;
   bool saw_opaque_blend = false;
   bool saw_premult_blend = false;
   bool saw_sp_blend_en = false;
   bool saw_rb_blend_reads_dest = false;
   bool saw_empty_scissor = false;
   uint32_t load_state6_geom = 0;
   uint32_t load_state6_frag = 0;
};

static void
audit_a7xx_pm4(const std::vector<uint32_t> &words, uint64_t expected_dst_iova,
               pm4_audit *out)
{
   size_t i = 0;
   const size_t n = words.size();
   CHECK(n > 0);

   while (i < n) {
      const uint32_t hdr = words[i];
      if (pkt_is_type4(hdr)) {
         const uint32_t cnt = type4_pkt_size(hdr);
         const uint32_t reg = type4_pkt_offset(hdr);
         /* Verify exact odd-parity encoding. */
         CHECK(hdr == pm4_pkt4_hdr(reg, cnt));
         CHECK(i + 1 + cnt <= n);
         out->pkt4_count++;

         for (uint32_t k = 0; k < cnt; ++k) {
            const uint32_t r = reg + k;
            const uint32_t v = words[i + 1 + k];
            if (r == RB_CNTL(A7XX).reg) {
               if ((v & A6XX_RB_CNTL_BUFFERS_LOCATION__MASK) ==
                   A6XX_RB_CNTL_BUFFERS_LOCATION(BUFFERS_IN_SYSMEM))
                  out->saw_sysmem_rb_cntl = true;
            } else if (r == RB_BUFFER_CNTL(A7XX).reg) {
               if (v & A7XX_RB_BUFFER_CNTL_RT0_SYSMEM)
                  out->saw_sysmem_rb_buffer_cntl = true;
            } else if (r == REG_A6XX_RB_MRT_BASE(0)) {
               out->mrt_base_lo = v;
               out->saw_mrt_base = true;
            } else if (r == REG_A6XX_RB_MRT_BASE(0) + 1) {
               out->mrt_base_hi = v;
            } else if (r == REG_A6XX_RB_MRT_CONTROL(0)) {
               if ((v & (A6XX_RB_MRT_CONTROL_COLOR_BLEND_EN |
                         A6XX_RB_MRT_CONTROL_ALPHA_BLEND_EN)) == 0u)
                  out->saw_opaque_blend = true;
               if ((v & (A6XX_RB_MRT_CONTROL_COLOR_BLEND_EN |
                         A6XX_RB_MRT_CONTROL_ALPHA_BLEND_EN)) ==
                   (A6XX_RB_MRT_CONTROL_COLOR_BLEND_EN |
                    A6XX_RB_MRT_CONTROL_ALPHA_BLEND_EN))
                  out->saw_premult_blend = true;
            } else if (r == REG_A6XX_RB_MRT_BLEND_CONTROL(0) && v != 0u) {
               const uint32_t expected_premult =
                  A6XX_RB_MRT_BLEND_CONTROL_RGB_SRC_FACTOR(FACTOR_ONE) |
                  A6XX_RB_MRT_BLEND_CONTROL_RGB_BLEND_OPCODE(BLEND_DST_PLUS_SRC) |
                  A6XX_RB_MRT_BLEND_CONTROL_RGB_DEST_FACTOR(FACTOR_ONE_MINUS_SRC_ALPHA) |
                  A6XX_RB_MRT_BLEND_CONTROL_ALPHA_SRC_FACTOR(FACTOR_ONE) |
                  A6XX_RB_MRT_BLEND_CONTROL_ALPHA_BLEND_OPCODE(BLEND_DST_PLUS_SRC) |
                  A6XX_RB_MRT_BLEND_CONTROL_ALPHA_DEST_FACTOR(FACTOR_ONE_MINUS_SRC_ALPHA);
               CHECK(v == expected_premult);
            } else if (r == SP_BLEND_CNTL(A7XX).reg) {
               if (v & A6XX_SP_BLEND_CNTL_ENABLE_BLEND(0x1))
                  out->saw_sp_blend_en = true;
            } else if (r == REG_A6XX_RB_BLEND_CNTL) {
               if (v & A6XX_RB_BLEND_CNTL_BLEND_READS_DEST(0x1))
                  out->saw_rb_blend_reads_dest = true;
            } else if (r == GRAS_SC_SCREEN_SCISSOR_TL(A7XX, 0).reg && k + 1 < cnt) {
               const uint32_t br = words[i + 1 + k + 1];
               const uint32_t tl_x = v & 0x7fffu;
               const uint32_t tl_y = (v >> 16) & 0x7fffu;
               const uint32_t br_x = br & 0x7fffu;
               const uint32_t br_y = (br >> 16) & 0x7fffu;
               if (tl_x == 1u && tl_y == 1u && br_x == 0u && br_y == 0u)
                  out->saw_empty_scissor = true;
            }
         }
         i += 1 + cnt;
      } else if (pkt_is_type7(hdr)) {
         const uint32_t cnt = type7_pkt_size(hdr);
         const uint32_t op = cp_type7_opcode(hdr);
         CHECK(hdr == pm4_pkt7_hdr(op, cnt));
         CHECK(i + 1 + cnt <= n);
         out->pkt7_count++;

         if (op == CP_THREAD_CONTROL && cnt == 1) {
            out->thread_controls.push_back(words[i + 1]);
         } else if (op == CP_EVENT_WRITE7 && cnt >= 1) {
            out->event_writes.push_back(words[i + 1] & 0xffu);
         } else if (op == CP_SET_DRAW_STATE && cnt == 3) {
            if (words[i + 1] & CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS)
               out->saw_disable_draw_states = true;
         } else if (op == CP_SET_MARKER && cnt == 1) {
            if ((words[i + 1] & A6XX_CP_SET_MARKER_0_MODE__MASK) ==
                A6XX_CP_SET_MARKER_0_MODE(RM6_DIRECT_RENDER))
               out->saw_direct_render_marker = true;
         } else if (op == CP_LOAD_STATE6_GEOM && cnt == 3) {
            out->load_state6_geom++;
            uint64_t addr = (uint64_t)words[i + 2] | ((uint64_t)words[i + 3] << 32);
            CHECK((addr & 0xFull) == 0ull);
            CHECK(mock_lookup_bo_cpu(addr, NULL) != NULL);
         } else if (op == CP_LOAD_STATE6_FRAG && cnt == 3) {
            out->load_state6_frag++;
            uint64_t addr = (uint64_t)words[i + 2] | ((uint64_t)words[i + 3] << 32);
            CHECK((addr & 0xFull) == 0ull);
            CHECK(mock_lookup_bo_cpu(addr, NULL) != NULL);
         } else if (op == CP_DRAW_INDX_OFFSET && cnt == 3) {
            const uint32_t expected_draw0 =
               CP_DRAW_INDX_OFFSET_0_PRIM_TYPE(DI_PT_RECTLIST) |
               CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(DI_SRC_SEL_AUTO_INDEX) |
               CP_DRAW_INDX_OFFSET_0_VIS_CULL(IGNORE_VISIBILITY);
            CHECK(words[i + 1] == expected_draw0);
            CHECK(words[i + 2] == 1u);
            CHECK(words[i + 3] == 2u);
            out->draw_count++;
         }
         i += 1 + cnt;
      } else {
         fprintf(stderr, "FAIL: invalid PM4 packet header 0x%08x at dword %zu\n", hdr, i);
         abort();
      }
   }

   CHECK(i == n);
   CHECK(out->saw_mrt_base);
   CHECK(((out->mrt_base_hi << 32) | out->mrt_base_lo) == expected_dst_iova);
}

/* ---- Real Freedreno cffdec A740 Decode Check ---- */

static void
verify_with_freedreno_cffdec(const std::vector<uint32_t> &ib_words,
                             const struct fd_dev_id *dev_id,
                             const struct fd_dev_info *info,
                             const char *rnn_path)
{
   setenv("RNN_PATH", rnn_path, 1);

   struct cffdec_options opts = {};
   opts.dev_id = *dev_id;
   opts.info = info;
   opts.unit_test = 1;
   opts.color = 0;

   cffdec_init(&opts);

   /* Register all live BOs so cffdec can resolve indirect state/descriptors too. */
   reset_buffers();
   for (auto *rec : g_live_bos)
      add_buffer(rec->bo.iova, (unsigned int)rec->bo.size, rec->storage);

   /* Capture cffdec stdout into a temp file for inspection. */
   FILE *tmp = tmpfile();
   CHECK(tmp != NULL);
   fflush(stdout);
   int saved_stdout = dup(STDOUT_FILENO);
   CHECK(saved_stdout >= 0);
   CHECK(dup2(fileno(tmp), STDOUT_FILENO) >= 0);

   dump_commands((uint32_t *)ib_words.data(), (uint32_t)ib_words.size(), 0);

   fflush(stdout);
   CHECK(dup2(saved_stdout, STDOUT_FILENO) >= 0);
   close(saved_stdout);

   rewind(tmp);
   std::string decoded;
   char buf[4096];
   size_t r;
   while ((r = fread(buf, 1, sizeof(buf), tmp)) > 0)
      decoded.append(buf, r);
   fclose(tmp);

   CHECK(!decoded.empty());
   CHECK(decoded.find("bad parity") == std::string::npos);
   CHECK(decoded.find("unknown packet") == std::string::npos);
   CHECK(decoded.find("CP_THREAD_CONTROL") != std::string::npos);
   CHECK(decoded.find("CP_SET_MARKER") != std::string::npos);
   CHECK(decoded.find("CP_DRAW_INDX_OFFSET") != std::string::npos);
   CHECK(decoded.find("CP_EVENT_WRITE7") != std::string::npos);
   CHECK(decoded.find("RB_MRT[0].BLEND_CONTROL") != std::string::npos);
   CHECK(decoded.find("GRAS_SC_SCREEN_SCISSOR[0].TL") != std::string::npos);
   CHECK(decoded.find("RM6_DIRECT_RENDER") != std::string::npos);
   CHECK(decoded.find("DI_PT_RECTLIST") != std::string::npos);

   printf("PASS: freedreno cffdec A740 decode (%zu dwords -> %zu bytes decoded, 0 bad/unknown pkts)\n",
          ib_words.size(), decoded.size());
}

static void
crash_handler(int sig)
{
   void *frames[32];
   int n = backtrace(frames, 32);
   fprintf(stderr, "CRASH signal=%d:\n", sig);
   backtrace_symbols_fd(frames, n, STDERR_FILENO);
   _exit(128 + sig);
}

int
main(int argc, char **argv)
{
   signal(SIGSEGV, crash_handler);
   signal(SIGABRT, crash_handler);
   setvbuf(stdout, NULL, _IONBF, 0);
   setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
   glsl_type_singleton_init_or_ref();
   const char *rnn_path = (argc > 1) ? argv[1] : "src/freedreno/registers";

   /* ---- Build real Adreno 740 (SM8550, 0x43050a01) Turnip device fixture ---- */
   struct tu_knl mock_knl = {};
   mock_knl.name = "mock-darwin";
   mock_knl.bo_init = mock_bo_init;
   mock_knl.bo_map = mock_bo_map;
   mock_knl.bo_finish = mock_bo_finish;

   struct tu_instance instance = {};
   instance.knl = &mock_knl;
   list_inithead(&instance.vk.debug_utils.callbacks);
   mtx_init(&instance.vk.debug_utils.callbacks_mutex, mtx_plain);

   struct fd_dev_id dev_id = {};
   dev_id.chip_id = 0x43050a01u; /* Adreno 740 (sheng) */
   const struct fd_dev_info info = fd_dev_info(&dev_id);
   CHECK(info.chip == 7);

   struct tu_physical_device phys = {};
   phys.vk.instance = &instance.vk;
   phys.instance = &instance;
   phys.dev_id = dev_id;
   phys.dev_info = info;
   phys.info = &phys.dev_info;
   phys.gmem_size = 12u * 1024u * 1024u;
   phys.config_sysmem.color_ccu_offset = 0x0;
   phys.config_sysmem.depth_ccu_offset = 0x10000;

   struct tu_device *dev = (struct tu_device *)calloc(1, sizeof(*dev));
   CHECK(dev != NULL);
   dev->vk.base.type = VK_OBJECT_TYPE_DEVICE;
   dev->vk.base.device = &dev->vk;
   dev->vk.physical = &phys.vk;
   dev->instance = &instance;
   dev->physical_device = &phys;

   struct ir3_compiler_options ir3_opts = {};
   ir3_opts.disable_cache = true;
   dev->compiler = ir3_compiler_create(NULL, &dev_id, &phys.dev_info, &ir3_opts);
   CHECK(dev->compiler != NULL);

   CHECK(mock_bo_init(dev, NULL, &dev->global_bo, sizeof(struct tu6_global) + 4096,
                      0, 0, TU_BO_ALLOC_NO_FLAGS, NULL, "global") == VK_SUCCESS);
   dev->global_bo_map = (struct tu6_global *)dev->global_bo->map;

   /* Compile Turnip's real builtin clear/blit IR3 shaders for A740! */
   tu_init_clear_blit_shaders(dev);
   CHECK(dev->global_shader_variants[GLOBAL_SH_VS_BLIT] != NULL);
   CHECK(dev->global_shader_variants[GLOBAL_SH_FS_BLIT] != NULL);
   CHECK(dev->global_shader_variants[GLOBAL_SH_VS_CLEAR] != NULL);
   CHECK(dev->global_shader_variants[GLOBAL_SH_FS_CLEAR0 + 1] != NULL);

   struct tu_queue queue = {};
   queue.vk.base.type = VK_OBJECT_TYPE_QUEUE;
   queue.device = dev;
   queue.msm_queue_id = 0;

   VkDevice vk_dev = tu_device_to_handle(dev);
   VkQueue vk_q = tu_queue_to_handle(&queue);

   tu_darwin_arbiter_register_backend(dev, &g_mock_backend);

   /* Create BGRA8 linear dst, BGRA8 UBWC src, and an unsupported RGBA8 src. */
   struct tu_image dst_img, src_img_a, src_img_b, bad_fmt_img, msaa_img;
   struct tu_device_memory dst_mem, src_mem_a, src_mem_b, bad_fmt_mem, msaa_mem;
   init_test_image(dev, &dst_img, &dst_mem, VK_FORMAT_B8G8R8A8_UNORM, 1920, 1080, VK_SAMPLE_COUNT_1_BIT, false);
   init_test_image(dev, &src_img_a, &src_mem_a, VK_FORMAT_B8G8R8A8_UNORM, 512, 512, VK_SAMPLE_COUNT_1_BIT, true);
   init_test_image(dev, &src_img_b, &src_mem_b, VK_FORMAT_B8G8R8A8_SRGB, 256, 256, VK_SAMPLE_COUNT_1_BIT, false);
   init_test_image(dev, &bad_fmt_img, &bad_fmt_mem, VK_FORMAT_R8G8B8A8_UNORM, 256, 256, VK_SAMPLE_COUNT_1_BIT, false);
   init_test_image(dev, &msaa_img, &msaa_mem, VK_FORMAT_B8G8R8A8_UNORM, 256, 256, VK_SAMPLE_COUNT_4_BIT, false);

   const uint64_t h_dst = (uint64_t)(uintptr_t)tu_image_to_handle(&dst_img);
   const uint64_t h_src_a = (uint64_t)(uintptr_t)tu_image_to_handle(&src_img_a);
   const uint64_t h_src_b = (uint64_t)(uintptr_t)tu_image_to_handle(&src_img_b);
   const uint64_t h_bad_fmt = (uint64_t)(uintptr_t)tu_image_to_handle(&bad_fmt_img);
   const uint64_t h_msaa = (uint64_t)(uintptr_t)tu_image_to_handle(&msaa_img);

   struct tu_darwin_metal_quad valid_quads[4] = {};
   /* Quad 0: opaque textured quad (UBWC src, linear filter). */
   valid_quads[0].src_image = h_src_a;
   valid_quads[0].blend_mode = TU_DARWIN_METAL_BLEND_OPAQUE;
   valid_quads[0].filter = TU_DARWIN_METAL_FILTER_LINEAR;
   valid_quads[0].src_rect = { 0.0f, 0.0f, 512.0f, 512.0f };
   valid_quads[0].dst_rect = { 10.0f, 20.0f, 512.0f, 512.0f };
   /* Quad 1: premultiplied src-over blended textured quad (nearest filter). */
   valid_quads[1].src_image = h_src_b;
   valid_quads[1].blend_mode = TU_DARWIN_METAL_BLEND_SRC_OVER_PREMULT;
   valid_quads[1].filter = TU_DARWIN_METAL_FILTER_NEAREST;
   valid_quads[1].src_rect = { 0.0f, 0.0f, 256.0f, 256.0f };
   valid_quads[1].dst_rect = { 100.0f, 100.0f, 256.0f, 256.0f };
   /* Quad 2: tinted textured quad (HAS_COLOR -> lazy IR3 tinted FS). */
   valid_quads[2].src_image = h_src_a;
   valid_quads[2].blend_mode = TU_DARWIN_METAL_BLEND_SRC_OVER_PREMULT;
   valid_quads[2].filter = TU_DARWIN_METAL_FILTER_LINEAR;
   valid_quads[2].flags = TU_DARWIN_METAL_QUAD_FLAG_HAS_COLOR;
   valid_quads[2].src_rect = { 0.0f, 0.0f, 256.0f, 256.0f };
   valid_quads[2].dst_rect = { 300.0f, 200.0f, 200.0f, 200.0f };
   valid_quads[2].color[0] = 0.5f;
   valid_quads[2].color[1] = 0.75f;
   valid_quads[2].color[2] = 1.0f;
   valid_quads[2].color[3] = 0.5f;
   /* Quad 3: solid color quad with empty per-quad scissor. */
   valid_quads[3].src_image = 0;
   valid_quads[3].blend_mode = TU_DARWIN_METAL_BLEND_SRC_OVER_PREMULT;
   valid_quads[3].flags = TU_DARWIN_METAL_QUAD_FLAG_SOLID_COLOR |
                          TU_DARWIN_METAL_QUAD_FLAG_HAS_SCISSOR;
   valid_quads[3].dst_rect = { 0.0f, 0.0f, 100.0f, 100.0f };
   valid_quads[3].scissor = { 50, 50, 0, 0 }; /* empty scissor */
   valid_quads[3].color[0] = 1.0f;
   valid_quads[3].color[1] = 0.25f;
   valid_quads[3].color[2] = 0.1f;
   valid_quads[3].color[3] = 0.8f;

   struct tu_darwin_metal_quad_batch batch = {};
   batch.version = TU_DARWIN_METAL_QUAD_BATCH_VERSION;
   batch.flags = TU_DARWIN_METAL_BATCH_FLAG_HAS_VIEWPORT |
                 TU_DARWIN_METAL_BATCH_FLAG_HAS_SCISSOR |
                 TU_DARWIN_METAL_BATCH_FLAG_DPU_HANDOFF;
   batch.dst_image = h_dst;
   batch.load_op = TU_DARWIN_METAL_LOAD_OP_CLEAR;
   batch.store_op = TU_DARWIN_METAL_STORE_OP_STORE;
   batch.quad_count = 4;
   batch.clear_color[0] = 0.1f;
   batch.clear_color[1] = 0.2f;
   batch.clear_color[2] = 0.3f;
   batch.clear_color[3] = 1.0f;
   batch.viewport = { 0.0f, 0.0f, 1920.0f, 1080.0f };
   batch.scissor = { 0, 0, 1920, 1080 };
   batch.quads = valid_quads;
   batch.dst_cpu_tag = 0x8000000100000042ull; /* DPU_HANDOFF must force 0 in manifest */

   /* ---- 1. Unreachable when TU_DARWIN_NATIVE_2D is unset ---- */
   unsetenv("TU_DARWIN_NATIVE_2D");
   int32_t reason = 0;
   CHECK(!tu_darwin_metal_native2d_supported(vk_dev, &batch, &reason));
   CHECK(reason == TU_DARWIN_METAL_FALLBACK_DISABLED);
   CHECK(tu_darwin_metal_native2d_submit(vk_q, &batch, NULL) == TU_DARWIN_METAL_FALLBACK_DISABLED);
   CHECK(g_be.submit_calls == 0);

   /* ---- 2. Enable switch & test whole-CB fallback matrix (zero PM4 emitted) ---- */
   setenv("TU_DARWIN_NATIVE_2D", "1", 1);
   CHECK(tu_darwin_metal_native2d_supported(vk_dev, &batch, &reason));
   CHECK(reason == TU_DARWIN_METAL_OK);

   /* Bad version -> FALLBACK_UNSUPPORTED_ABI */
   auto bad_batch = batch;
   bad_batch.version = 99;
   CHECK(tu_darwin_metal_native2d_submit(vk_q, &bad_batch, NULL) ==
         TU_DARWIN_METAL_FALLBACK_UNSUPPORTED_ABI);

   /* Unsupported format -> FALLBACK_UNSUPPORTED_CAP */
   bad_batch = batch;
   bad_batch.dst_image = h_bad_fmt;
   CHECK(tu_darwin_metal_native2d_submit(vk_q, &bad_batch, NULL) ==
         TU_DARWIN_METAL_FALLBACK_UNSUPPORTED_CAP);

   /* MSAA 4x -> FALLBACK_UNSUPPORTED_CAP */
   bad_batch = batch;
   bad_batch.dst_image = h_msaa;
   CHECK(tu_darwin_metal_native2d_submit(vk_q, &bad_batch, NULL) ==
         TU_DARWIN_METAL_FALLBACK_UNSUPPORTED_CAP);

   /* Feedback loop (src == dst) -> FALLBACK_UNSUPPORTED_CAP */
   struct tu_darwin_metal_quad fb_quad = valid_quads[0];
   fb_quad.src_image = h_dst;
   bad_batch = batch;
   bad_batch.quad_count = 1;
   bad_batch.quads = &fb_quad;
   CHECK(tu_darwin_metal_native2d_submit(vk_q, &bad_batch, NULL) ==
         TU_DARWIN_METAL_FALLBACK_UNSUPPORTED_CAP);

   /* Incomplete producer wait -> FALLBACK_UNSYNCED_WAIT */
   struct vk_sync dummy_sync_a = {}, dummy_sync_b = {};
   struct vk_sync_wait w_entry = { .sync = &dummy_sync_a };
   struct vk_sync_signal s_entry = { .sync = &dummy_sync_b };
   struct tu_darwin_metal_sync_info sync_info = {};
   sync_info.version = TU_DARWIN_METAL_SYNC_INFO_VERSION;
   sync_info.wait_count = 1;
   sync_info.signal_count = 1;
   sync_info.waits = &w_entry;
   sync_info.signals = &s_entry;

   const uint32_t submits_before_bad_signal = g_be.submit_calls;
   sync_info.wait_count = 0;
   s_entry.signal_value = 1;
   CHECK(tu_darwin_metal_native2d_submit(vk_q, &batch, &sync_info) ==
         TU_DARWIN_METAL_FALLBACK_UNSUPPORTED_ABI);
   CHECK(g_be.submit_calls == submits_before_bad_signal);
   s_entry.signal_value = 0;
   sync_info.wait_count = 1;
   g_be.waits_complete = false;
   CHECK(tu_darwin_metal_native2d_submit(vk_q, &batch, &sync_info) ==
         TU_DARWIN_METAL_FALLBACK_UNSYNCED_WAIT);
   g_be.waits_complete = true;

   /* Cyclic wait (same sync in waits and signals) -> FALLBACK_UNSYNCED_WAIT */
   struct vk_sync_signal cyclic_sig = { .sync = &dummy_sync_a };
   sync_info.signals = &cyclic_sig;
   CHECK(tu_darwin_metal_native2d_submit(vk_q, &batch, &sync_info) ==
         TU_DARWIN_METAL_FALLBACK_UNSYNCED_WAIT);
   sync_info.signals = &s_entry;

   /* Zero submits should have occurred across all fallback cases! */
   CHECK(g_be.submit_calls == 0);
   printf("PASS: whole-CB fallback matrix (0 submits across all misses)\n");

   /* ---- 3. Real end-to-end native 2D submit + PM4 golden audit + cffdec ---- */
   uint32_t out_fence = 0;
   uint64_t out_ticket = 0;
   sync_info.out_fence = &out_fence;
   sync_info.out_ticket = &out_ticket;

   CHECK(tu_darwin_metal_native2d_submit(vk_q, &batch, &sync_info) == TU_DARWIN_METAL_OK);
   CHECK(g_be.submit_calls == 1);
   CHECK(out_fence == 10 && out_ticket == 1);
   CHECK(g_be.signal_calls == 1 && g_be.last_signal_fence == 10);
   CHECK(g_be.last_manifest_complete);
   CHECK(g_be.last_accesses.size() == 3); /* src_a, src_b, dst */

   /* Verify explicit DPU/IOSurface manifest maintenance on dst (WRITE|READ, cpu_tag==0). */
   bool found_dst_acc = false;
   for (const auto &a : g_be.last_accesses) {
      if (a.handle == dst_mem.bo->darwin_handle) {
         found_dst_acc = true;
         CHECK((a.flags & TU_DARWIN_ARBITER_ACCESS_WRITE) != 0);
         CHECK((a.flags & TU_DARWIN_ARBITER_ACCESS_READ) != 0);
         CHECK(a.cpu_tag == 0u); /* DPU_HANDOFF forces unconditional maintenance */
      }
   }
   CHECK(found_dst_acc);

   /* Golden A7XX PM4 dword audit. */
   pm4_audit audit;
   audit_a7xx_pm4(g_be.last_ib_words, dst_img.iova, &audit);
   CHECK(audit.pkt4_count > 20);
   CHECK(audit.pkt7_count > 15);
   CHECK(audit.draw_count == 5); /* 1 clear + 4 quads */
   CHECK(audit.thread_controls.size() == 3);
   CHECK(audit.thread_controls[0] == CP_THREAD_CONTROL_0_THREAD(CP_SET_THREAD_BOTH));
   CHECK(audit.thread_controls[1] == (CP_THREAD_CONTROL_0_THREAD(CP_SET_THREAD_BR) |
                                      CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE));
   CHECK(audit.thread_controls[2] == CP_THREAD_CONTROL_0_THREAD(CP_SET_THREAD_BOTH));
   CHECK(audit.saw_disable_draw_states);
   CHECK(audit.saw_direct_render_marker);
   CHECK(audit.saw_sysmem_rb_cntl);
   CHECK(audit.saw_sysmem_rb_buffer_cntl);
   CHECK(audit.saw_opaque_blend);
   CHECK(audit.saw_premult_blend);
   CHECK(audit.saw_sp_blend_en);
   CHECK(audit.saw_rb_blend_reads_dest);
   CHECK(audit.saw_empty_scissor);
   CHECK(audit.load_state6_geom >= 5);
   CHECK(audit.load_state6_frag >= 6);
   /* Verify epilogue store flush emitted CCU_CLEAN_COLOR + CACHE_CLEAN. */
   CHECK(audit.event_writes.size() >= 6);
   CHECK(audit.event_writes[audit.event_writes.size() - 2] == CCU_CLEAN_COLOR);
   CHECK(audit.event_writes[audit.event_writes.size() - 1] == CACHE_CLEAN);
   printf("PASS: A740 PM4 golden dword audit (%u pkt4, %u pkt7, %u draws)\n",
          audit.pkt4_count, audit.pkt7_count, audit.draw_count);

   /* Real Freedreno cffdec A740 decode! */
   verify_with_freedreno_cffdec(g_be.last_ib_words, &dev_id, &phys.dev_info, rnn_path);

   /* ---- 4. Fence-based descriptor ring retirement (> 8 slots) ---- */
   for (int iter = 0; iter < 11; ++iter) {
      CHECK(tu_darwin_metal_native2d_submit(vk_q, &batch, &sync_info) == TU_DARWIN_METAL_OK);
   }
   struct tu_darwin_metal_stats mstats = {};
   tu_darwin_metal_get_stats(vk_q, &mstats);
   CHECK(mstats.native_submits == 12);
   CHECK(mstats.ring_waits >= 4);
   CHECK(mstats.ring_reclaims >= 4);
   printf("PASS: fence-based descriptor ring retirement (submits=%llu waits=%llu reclaims=%llu)\n",
          (unsigned long long)mstats.native_submits,
          (unsigned long long)mstats.ring_waits,
          (unsigned long long)mstats.ring_reclaims);

   /* ---- 5. GPU reset disables native 2D until explicit requalification ---- */
   tu_darwin_arbiter_device_notify_reset(dev, 99);
   CHECK(!tu_darwin_metal_native2d_supported(vk_dev, &batch, &reason));
   CHECK(reason == TU_DARWIN_METAL_FALLBACK_GPU_RESET);
   CHECK(tu_darwin_metal_native2d_submit(vk_q, &batch, &sync_info) ==
         TU_DARWIN_METAL_FALLBACK_GPU_RESET);
   CHECK(!tu_darwin_metal_requalify_after_reset(vk_q, 98));
   CHECK(tu_darwin_metal_requalify_after_reset(vk_q, 99));
   CHECK(tu_darwin_metal_native2d_submit(vk_q, &batch, &sync_info) == TU_DARWIN_METAL_OK);
   printf("PASS: GPU reset disable & ABA-safe requalification\n");

   /* ---- Clean teardown ---- */
   tu_darwin_metal_device_finish(dev);
   tu_darwin_arbiter_device_finish(dev);
   tu_destroy_clear_blit_shaders(dev);
   ir3_compiler_destroy(dev->compiler);
   mock_bo_finish(dev, dst_mem.bo);
   mock_bo_finish(dev, src_mem_a.bo);
   mock_bo_finish(dev, src_mem_b.bo);
   mock_bo_finish(dev, bad_fmt_mem.bo);
   mock_bo_finish(dev, msaa_mem.bo);
   mock_bo_finish(dev, dev->global_bo);
   free(dev);
   CHECK(g_live_bos.empty());
   glsl_type_singleton_decref();

   printf("ALL NATIVE 2D PM4 + CFFDEC TESTS PASSED\n");
   return 0;
}
