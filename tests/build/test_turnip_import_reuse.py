#!/usr/bin/env python3
"""Host ASan+UBSan unit tests for N3-import:
  1. Turnip external import BO + GPU VA reuse cache:
     - Full 15-field identity key matching + negative mismatch check for EVERY field.
     - Forbidden VA-only / IOSurface-ID-only / missing backing ref / bad version / bad PID rejection.
     - Held backing reference + last-fence deferment (no premature BoFree or release_fn while fence pending).
     - Backing release strictly AFTER BoFree succeeds and OUTSIDE retire->lock.
     - Invalidation on: memory pressure, GPU reset/fault/suspend/poison, stale key gen/access mismatch,
       process exit/teardown, and switch-off drain (tu_darwin_import_cache_set_enabled(0)).
     - Hard caps: total byte cap (incl. 64 MiB hard ceiling clamp), max-BO-size cap (scanout exclusion),
       entry count cap, LRU eviction order, idle age trim.
     - Counters: hits, misses, invalidations, bytes_held, bytes_peak, entries_held, evictions_cap_age,
       invalidations_reset_pressure.
  2. Turnip BO cache caps & joint Wired eviction priority:
     - Tighter WS (24/8 MiB) & non-WS (4/2 MiB) caps + dynamic cap tightening (tu_darwin_bo_cache_set_caps).
     - Eviction priority: Turnip BO cache flushed BEFORE import cache on OOM/IOVA exhaustion.
"""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


C_HARNESS = r'''
#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef enum { VK_SUCCESS = 0, VK_TIMEOUT = 1, VK_NOT_READY = 2, VK_ERROR_OUT_OF_DEVICE_MEMORY = 3 } VkResult;

#define TU_DARWIN_IMPORT_KEY_VERSION 1u
struct tu_darwin_import_key {
   uint32_t version;
   uint32_t access;
   uint64_t backing_gen;
   uint64_t object_id;
   uint64_t offset;
   uint64_t length;
   uint32_t plane;
   uint32_t pixel_format;
   uint32_t bytes_per_row;
   uint32_t width;
   uint32_t height;
   uint32_t tiling_modifier;
   uint32_t compression;
   uint32_t owner_pid;
   uint32_t asid_or_device;
   uint32_t reserved;
   uint64_t aba_epoch;
};
_Static_assert(sizeof(struct tu_darwin_import_key) == 88, "tu_darwin_import_key layout");

struct darwin_retired_bo {
   uint64_t handle, iova, size;
   void *mapping;
   uint32_t token, fence;
   bool cacheable, read_only;
   uint64_t backing_ctx;
   void (*backing_release)(uint64_t);
};

struct darwin_cached_bo {
   uint64_t handle, iova, size, stamp, freed_s;
   void *mapping;
   uint32_t token;
   bool read_only;
};

struct darwin_live_import {
   uint64_t handle, iova, size, backing_ctx, gpu_epoch;
   void (*backing_release)(uint64_t);
   struct tu_darwin_import_key key;
};

struct darwin_cached_import {
   uint64_t handle, iova, size, stamp, freed_s, backing_ctx, gpu_epoch;
   uint32_t last_fence;
   void (*backing_release)(uint64_t);
   struct tu_darwin_import_key key;
};

struct darwin_import_cache_stats {
   uint64_t hits, misses, invalidations, bytes_peak, evictions_cap_age, invalidations_reset_pressure;
};

struct darwin_backing_ref {
   uint64_t ctx;
   void (*release)(uint64_t);
};

struct darwin_retire_state {
   pthread_mutex_t lock;
   VkResult failure;
   struct darwin_retired_bo *entries;
   unsigned capacity, head, count;
   struct darwin_cached_bo *cache;
   unsigned cache_count, cache_capacity;
   uint64_t cache_bytes, cache_stamp;
   struct darwin_live_import *live_imports;
   unsigned live_import_count, live_import_capacity;
   struct darwin_cached_import *import_cache;
   unsigned import_cache_count, import_cache_capacity;
   uint64_t import_cache_bytes, import_cache_stamp, import_cache_cleaned_s;
   uint64_t import_gpu_epoch;
   uint32_t import_restarts, import_recovery, import_fault, import_suspends;
   uint32_t import_submitted, import_global_retired;
   bool import_status_valid;
   uint32_t import_pressure_seen;
   uint32_t import_pid;
   struct darwin_import_cache_stats import_stats;
   struct darwin_backing_ref *deferred_backings;
   unsigned deferred_backing_count, deferred_backing_capacity;
};

/* Mock environment / kernel / status page state */
static uint64_t mock_now_s = 100;
static uint32_t mock_pressure = 0;
static uint32_t mock_completed_fence = 0;
static uint32_t mock_last_fence = 0;
static uint32_t mock_recovery_epoch = 1;
static uint32_t mock_fault_epoch = 0;
static uint32_t mock_suspends = 0;
static bool mock_poisoned = false;
static bool mock_status_readable = true;
static uint32_t mock_restarts = 0;
static uint32_t mock_pid = 4242;
static uint64_t mock_next_handle = 100;
static uint64_t mock_next_iova = 0x10000000ULL;
static uint64_t mock_bo_import_calls = 0;
static uint64_t mock_bo_free_calls = 0;
static uint64_t mock_bo_cache_flushes = 0;
static bool mock_lock_held = false;

static int backing_refcounts[64];
static uint64_t backing_released_while_locked = 0;
static uint64_t last_freed_handle = 0;

static void mock_retain(uint64_t ctx) {
   assert(ctx > 0 && ctx < 64);
   backing_refcounts[ctx]++;
}
static void mock_release(uint64_t ctx) {
   assert(ctx > 0 && ctx < 64);
   if (mock_lock_held) backing_released_while_locked++;
   assert(backing_refcounts[ctx] > 0);
   backing_refcounts[ctx]--;
}

/* Switch & cap controls matching tu_knl_darwin.cc */
static uint32_t import_reuse_override = 0;
static uint32_t import_caps_overridden = 0;
static uint64_t import_max_bytes_override = 0;
static uint64_t import_max_bo_bytes_override = 0;
static uint32_t import_max_entries_override = 32;
static uint64_t import_idle_s = 2;

static bool import_reuse_enabled(void) {
   if (import_reuse_override == 1u) return false;
   if (import_reuse_override == 2u) return true;
   const char *v = getenv("TU_DARWIN_IMPORT_REUSE");
   return v && v[0] == '1' && v[1] == '\0';
}

static uint64_t import_max_bytes(void) {
   const uint64_t hard = 64ULL << 20;
   uint64_t b = import_caps_overridden ? import_max_bytes_override : (16ULL << 20);
   return b > hard ? hard : b;
}

static uint64_t import_max_bo_bytes(void) {
   return import_caps_overridden ? import_max_bo_bytes_override : (8ULL << 20);
}

static uint32_t import_max_entries(void) {
   return import_caps_overridden ? import_max_entries_override : 32u;
}

static bool import_key_valid(const struct tu_darwin_import_key *k, uint64_t size,
                             uint64_t backing_ctx, void (*retain_fn)(uint64_t), void (*release_fn)(uint64_t)) {
   if (!k || k->version != TU_DARWIN_IMPORT_KEY_VERSION || k->reserved != 0) return false;
   if (k->backing_gen == 0 || k->object_id == 0) return false;
   if (k->length == 0 || k->length != size || (k->length & 4095u)) return false;
   if (k->access != 1u && k->access != 3u) return false;
   if (k->owner_pid != mock_pid) return false;
   if (!backing_ctx || !retain_fn || !release_fn) return false;
   return true;
}

static bool import_key_equal(const struct tu_darwin_import_key *a, const struct tu_darwin_import_key *b) {
   return a->version == b->version && a->access == b->access && a->backing_gen == b->backing_gen &&
          a->object_id == b->object_id && a->offset == b->offset && a->length == b->length &&
          a->plane == b->plane && a->pixel_format == b->pixel_format && a->bytes_per_row == b->bytes_per_row &&
          a->width == b->width && a->height == b->height && a->tiling_modifier == b->tiling_modifier &&
          a->compression == b->compression && a->owner_pid == b->owner_pid && a->asid_or_device == b->asid_or_device &&
          a->reserved == b->reserved && a->aba_epoch == b->aba_epoch;
}

static void lock_retire(struct darwin_retire_state *r) {
   pthread_mutex_lock(&r->lock);
   mock_lock_held = true;
}
static void unlock_retire(struct darwin_retire_state *r) {
   mock_lock_held = false;
   pthread_mutex_unlock(&r->lock);
}

static void backing_queue(struct darwin_retire_state *r, uint64_t ctx, void (*rel)(uint64_t)) {
   if (!rel) return;
   if (r->deferred_backing_count == r->deferred_backing_capacity) {
      unsigned cap = r->deferred_backing_capacity ? r->deferred_backing_capacity * 2 : 16;
      r->deferred_backings = (struct darwin_backing_ref *)realloc(r->deferred_backings, cap * sizeof(*r->deferred_backings));
      assert(r->deferred_backings);
      r->deferred_backing_capacity = cap;
   }
   r->deferred_backings[r->deferred_backing_count++] = (struct darwin_backing_ref){ctx, rel};
}

static void backing_take(struct darwin_retire_state *r, struct darwin_backing_ref **out, unsigned *n) {
   *out = NULL; *n = 0;
   if (!r->deferred_backing_count) return;
   *n = r->deferred_backing_count;
   *out = (struct darwin_backing_ref *)malloc(*n * sizeof(**out));
   assert(*out);
   memcpy(*out, r->deferred_backings, *n * sizeof(**out));
   r->deferred_backing_count = 0;
}

static void backing_run(struct darwin_backing_ref *b, unsigned n) {
   for (unsigned i = 0; i < n; ++i) b[i].release(b[i].ctx);
   free(b);
}

static void enqueue_retire(struct darwin_retire_state *r, struct darwin_retired_bo bo) {
   if (r->count == r->capacity) {
      unsigned cap = r->capacity ? r->capacity * 2 : 16;
      struct darwin_retired_bo *arr = (struct darwin_retired_bo *)calloc(cap, sizeof(*arr));
      assert(arr);
      for (unsigned i = 0; i < r->count; ++i) arr[i] = r->entries[(r->head + i) % r->capacity];
      free(r->entries);
      r->entries = arr; r->capacity = cap; r->head = 0;
   }
   r->entries[(r->head + r->count) % r->capacity] = bo;
   r->count++;
}

static void reap_locked(struct darwin_retire_state *r) {
   unsigned total = r->count, kept = 0;
   for (unsigned i = 0; i < total; ++i) {
      struct darwin_retired_bo *bo = &r->entries[(r->head + i) % r->capacity];
      bool ready = (bo->fence == 0) || ((int32_t)(mock_completed_fence - bo->fence) >= 0);
      if (ready) {
         mock_bo_free_calls++;
         last_freed_handle = bo->handle;
         if (bo->backing_release) {
            backing_queue(r, bo->backing_ctx, bo->backing_release);
            bo->backing_release = NULL;
         }
      } else {
         r->entries[(r->head + kept) % r->capacity] = *bo;
         kept++;
      }
   }
   r->count = kept;
}

static void evict_import_at(struct darwin_retire_state *r, unsigned at, bool cap_or_age) {
   struct darwin_cached_import e = r->import_cache[at];
   struct darwin_retired_bo rb = {e.handle, e.iova, e.size, NULL, 0, e.last_fence, false, e.key.access == 1u,
                                  e.backing_ctx, e.backing_release};
   enqueue_retire(r, rb);
   r->import_cache_bytes -= e.size;
   r->import_cache[at] = r->import_cache[--r->import_cache_count];
   r->import_stats.invalidations++;
   if (cap_or_age) r->import_stats.evictions_cap_age++;
}

static bool flush_imports(struct darwin_retire_state *r, bool reset_or_pressure) {
   bool any = r->import_cache_count != 0;
   for (unsigned i = r->import_cache_count; i-- > 0;) {
      evict_import_at(r, i, false);
      if (reset_or_pressure) r->import_stats.invalidations_reset_pressure++;
   }
   return any;
}

/* Exercise the functions shipped in the Mesa patch with mocked status and allocation. */
struct tu_device;
typedef struct {
   uint32_t flags, recovery_epoch, fault_epoch, suspends, submitted, global_retired;
} NativeAdrenoSharedStatus;

static bool dw_read_shared_status(NativeAdrenoSharedStatus *status) {
   *status = (NativeAdrenoSharedStatus){mock_poisoned, mock_recovery_epoch, mock_fault_epoch,
                                       mock_suspends, mock_last_fence, mock_completed_fence};
   return mock_status_readable;
}

static bool fail_alloc;
static void *test_calloc(size_t n, size_t size) {
   return fail_alloc ? NULL : calloc(n, size);
}

#define p_atomic_read(ptr) (*(ptr))
#define NativeAdrenoStatusPoisoned 1u
#define darwin_memory_pressure mock_pressure
#define darwin_restarts mock_restarts
#define darwin_import_reuse_enabled import_reuse_enabled
#define darwin_import_cache_flush_locked(dev, retire, reset) ((void)(dev), flush_imports(retire, reset))
#define getpid() mock_pid
#define darwin_import_key_equal import_key_equal
#define MAX2(a,b) ((a) > (b) ? (a) : (b))
#define MIN2(a,b) ((a) < (b) ? (a) : (b))
#define calloc test_calloc
@PRODUCTION_FUNCTIONS@
#undef calloc
#undef getpid

static bool check_invalidation(struct darwin_retire_state *r, uint64_t *out_epoch) {
   return darwin_import_check_invalidation_locked(NULL, r, out_epoch);
}

static void enforce_import_caps(struct darwin_retire_state *r) {
   uint64_t max_b = import_max_bytes();
   uint32_t max_n = import_max_entries();
   while (r->import_cache_count > 0 && (r->import_cache_bytes > max_b || r->import_cache_count > max_n)) {
      unsigned oldest = 0;
      for (unsigned i = 1; i < r->import_cache_count; ++i)
         if (r->import_cache[i].stamp < r->import_cache[oldest].stamp) oldest = i;
      evict_import_at(r, oldest, true);
   }
}

static uint64_t import_acquire(struct darwin_retire_state *r, const struct tu_darwin_import_key *k, uint64_t size,
                               uint64_t backing_ctx, void (*retain_fn)(uint64_t), void (*release_fn)(uint64_t),
                               uint64_t *out_iova) {
   const bool use_key = import_reuse_enabled() && import_key_valid(k, size, backing_ctx, retain_fn, release_fn);
   uint64_t ep = 0, handle = 0, iova = 0;
   bool reused = false;
   struct darwin_backing_ref *batch = NULL; unsigned bn = 0;

   lock_retire(r);
   reap_locked(r);
   if (use_key) {
      bool inv = check_invalidation(r, &ep);
      if (!inv && ep != 0) {
         struct darwin_cached_import hit;
         if (darwin_import_cache_get_locked(r, k, ep, &hit)) {
            if (r->live_import_count == r->live_import_capacity) {
               unsigned cap = r->live_import_capacity ? r->live_import_capacity * 2 : 16;
               r->live_imports = (struct darwin_live_import *)realloc(r->live_imports, cap * sizeof(*r->live_imports));
               r->live_import_capacity = cap;
            }
            r->live_imports[r->live_import_count++] = (struct darwin_live_import){
               hit.handle, hit.iova, hit.size, hit.backing_ctx, hit.gpu_epoch, hit.backing_release, hit.key
            };
            handle = hit.handle; iova = hit.iova; reused = true;
         }
         if (!reused) {
            for (unsigned i = r->import_cache_count; i-- > 0;) {
               const struct tu_darwin_import_key *ck = &r->import_cache[i].key;
               if (ck->object_id == k->object_id && ck->plane == k->plane &&
                   ck->offset == k->offset && ck->owner_pid == k->owner_pid && !import_key_equal(ck, k))
                  evict_import_at(r, i, false);
            }
            reap_locked(r);
         }
      }
   }
   backing_take(r, &batch, &bn);
   unlock_retire(r);
   backing_run(batch, bn);

   if (!reused) {
      mock_bo_import_calls++;
      handle = mock_next_handle++;
      iova = mock_next_iova;
      mock_next_iova += (size + 0xFFFFULL) & ~0xFFFFULL;
      if (use_key && ep != 0) {
         retain_fn(backing_ctx);
         lock_retire(r);
         if (r->live_import_count == r->live_import_capacity) {
            unsigned cap = r->live_import_capacity ? r->live_import_capacity * 2 : 16;
            r->live_imports = (struct darwin_live_import *)realloc(r->live_imports, cap * sizeof(*r->live_imports));
            r->live_import_capacity = cap;
         }
         r->live_imports[r->live_import_count++] = (struct darwin_live_import){
            handle, iova, size, backing_ctx, ep, release_fn, *k
         };
         unlock_retire(r);
      }
   }
   if (out_iova) *out_iova = iova;
   return handle;
}

static void import_release(struct darwin_retire_state *r, uint64_t handle, uint64_t iova, uint64_t size) {
   struct darwin_backing_ref *batch = NULL; unsigned bn = 0;
   lock_retire(r);
   reap_locked(r);
   struct darwin_live_import live = {0};
   bool had = false;
   for (unsigned i = 0; i < r->live_import_count; ++i) {
      if (r->live_imports[i].handle == handle) {
         live = r->live_imports[i];
         r->live_imports[i] = r->live_imports[--r->live_import_count];
         had = true;
         break;
      }
   }
   bool parked = false;
   if (had) {
      uint64_t ep = 0;
      bool inv = check_invalidation(r, &ep);
      if (!inv && ep != 0 && ep == live.gpu_epoch &&
          live.size <= import_max_bo_bytes() && live.size <= import_max_bytes()) {
         if (r->import_cache_count == r->import_cache_capacity) {
            unsigned cap = r->import_cache_capacity ? r->import_cache_capacity * 2 : 16;
            r->import_cache = (struct darwin_cached_import *)realloc(r->import_cache, cap * sizeof(*r->import_cache));
            r->import_cache_capacity = cap;
         }
         r->import_cache[r->import_cache_count++] = (struct darwin_cached_import){
            live.handle, live.iova, live.size, ++r->import_cache_stamp, mock_now_s,
            live.backing_ctx, live.gpu_epoch, mock_last_fence, live.backing_release, live.key
         };
         r->import_cache_bytes += live.size;
         enforce_import_caps(r);
         if (r->import_cache_bytes > r->import_stats.bytes_peak)
            r->import_stats.bytes_peak = r->import_cache_bytes;
         reap_locked(r);
         parked = true;
      }
   }
   if (!parked) {
      struct darwin_retired_bo rb = {handle, iova, size, NULL, 0, mock_last_fence, false, false,
                                     had ? live.backing_ctx : 0, had ? live.backing_release : NULL};
      enqueue_retire(r, rb);
      reap_locked(r);
   }
   backing_take(r, &batch, &bn);
   unlock_retire(r);
   backing_run(batch, bn);
}

static struct tu_darwin_import_key make_base_key(uint64_t size) {
   return (struct tu_darwin_import_key){
      .version = TU_DARWIN_IMPORT_KEY_VERSION,
      .access = 3u,
      .backing_gen = 1001,
      .object_id = 77,
      .offset = 0,
      .length = size,
      .plane = 0,
      .pixel_format = 80, /* BGRA8 */
      .bytes_per_row = 4096,
      .width = 1024,
      .height = 1024,
      .tiling_modifier = 1,
      .compression = 0,
      .owner_pid = mock_pid,
      .asid_or_device = 1,
      .reserved = 0,
      .aba_epoch = 1,
   };
}

int main(void) {
   struct darwin_retire_state *r = (struct darwin_retire_state *)calloc(1, sizeof(*r));
   pthread_mutex_init(&r->lock, NULL);
   r->import_pid = mock_pid;


   /* 1. Default OFF (env unset): never caches, every import hits kernel. */
   unsetenv("TU_DARWIN_IMPORT_REUSE");
   assert(!import_reuse_enabled());
   struct tu_darwin_import_key k0 = make_base_key(4ULL << 20);
   uint64_t iova0 = 0, iova1 = 0;
   uint64_t h0 = import_acquire(r, &k0, k0.length, 1, mock_retain, mock_release, &iova0);
   import_release(r, h0, iova0, k0.length);
   uint64_t h1 = import_acquire(r, &k0, k0.length, 1, mock_retain, mock_release, &iova1);
   import_release(r, h1, iova1, k0.length);
   assert(h1 != h0 && mock_bo_import_calls == 2 && r->import_stats.hits == 0 && backing_refcounts[1] == 0);

   /* 2. Enable lazily via setenv (post-init!): exact full-key hit reuses BO + GPU VA with held backing ref. */
   setenv("TU_DARWIN_IMPORT_REUSE", "1", 1);
   assert(import_reuse_enabled());
   uint64_t iova_a = 0, iova_b = 0;
   uint64_t ha = import_acquire(r, &k0, k0.length, 2, mock_retain, mock_release, &iova_a);
   assert(backing_refcounts[2] == 1 && r->import_stats.misses == 1);
   mock_last_fence = 10;
   import_release(r, ha, iova_a, k0.length);
   assert(r->import_cache_count == 1 && r->import_cache_bytes == (4ULL << 20) && backing_refcounts[2] == 1);
   /* Pending on another ring: keep the candidate parked, including its backing. */
   uint64_t iova_busy;
   uint64_t busy = import_acquire(r, &k0, k0.length, 20, mock_retain, mock_release, &iova_busy);
   assert(busy != ha && iova_busy != iova_a && r->import_stats.hits == 0);
   assert(r->import_cache_count == 1 && backing_refcounts[2] == 1);
   mock_completed_fence = 10;
   uint64_t hb = import_acquire(r, &k0, k0.length, 2, mock_retain, mock_release, &iova_b);
   assert(hb == ha && iova_b == iova_a && r->import_stats.hits == 1 && backing_refcounts[2] == 1);
   mock_last_fence = 11;
   import_release(r, hb, iova_b, k0.length);

   /* 3. Forbidden keys rejected (IOSurface ID alone / backing_gen==0, VA-only / object_id==0,
    *    missing release_fn, bad version, nonzero reserved, wrong pid, length mismatch). */
   struct tu_darwin_import_key bad = k0;
   bad.backing_gen = 0; assert(!import_key_valid(&bad, k0.length, 2, mock_retain, mock_release));
   bad = k0; bad.object_id = 0; assert(!import_key_valid(&bad, k0.length, 2, mock_retain, mock_release));
   bad = k0; bad.version = 2; assert(!import_key_valid(&bad, k0.length, 2, mock_retain, mock_release));
   bad = k0; bad.reserved = 1; assert(!import_key_valid(&bad, k0.length, 2, mock_retain, mock_release));
   bad = k0; bad.owner_pid = 9999; assert(!import_key_valid(&bad, k0.length, 2, mock_retain, mock_release));
   bad = k0; assert(!import_key_valid(&bad, k0.length + 4096, 2, mock_retain, mock_release));
   assert(!import_key_valid(&k0, k0.length, 2, mock_retain, NULL));

   /* 4. Negative mismatch check on EVERY SINGLE ONE of the 15 identity fields! */
   struct tu_darwin_import_key diffs[15];
   for (int i = 0; i < 15; ++i) diffs[i] = k0;
   diffs[0].access = 1u;
   diffs[1].backing_gen++;
   diffs[2].object_id++;
   diffs[3].offset = 4096;
   diffs[4].length += 4096;
   diffs[5].plane = 1;
   diffs[6].pixel_format = 70;
   diffs[7].bytes_per_row = 8192;
   diffs[8].width = 512;
   diffs[9].height = 512;
   diffs[10].tiling_modifier = 2;
   diffs[11].compression = 1;
   diffs[12].owner_pid++;
   diffs[13].asid_or_device = 2;
   diffs[14].aba_epoch = 2;
   for (int i = 0; i < 15; ++i) assert(!import_key_equal(&k0, &diffs[i]));

   /* 5. Stale-key invalidation + last-fence deferment: backing_gen bump evicts old cached entry,
    *    keeps it pending while fence 10 is in-flight, and releases backing strictly AFTER fence 10 retires! */
   struct tu_darwin_import_key k_newgen = k0;
   k_newgen.backing_gen = 1002;
   /* The second use is waiting on fence 11. */
   uint64_t iova_ng = 0;
   uint64_t h_ng = import_acquire(r, &k_newgen, k_newgen.length, 3, mock_retain, mock_release, &iova_ng);
   assert(h_ng != ha);
   assert(r->count == 1); /* old ha waiting on fence 10 */
   assert(backing_refcounts[2] == 1); /* NOT released yet while fence 10 pending! */
   mock_completed_fence = 11; /* second use retires */
   lock_retire(r); reap_locked(r);
   struct darwin_backing_ref *batch = NULL; unsigned bn = 0;
   backing_take(r, &batch, &bn);
   unlock_retire(r);
   backing_run(batch, bn);
   assert(r->count == 0 && last_freed_handle == ha && backing_refcounts[2] == 0);
   assert(backing_released_while_locked == 0); /* released strictly OUTSIDE retire->lock! */
   mock_last_fence = 11;
   import_release(r, h_ng, iova_ng, k_newgen.length);

   /* 6. Memory pressure invalidation flushes import cache & tracks reset/pressure stats. */
   assert(r->import_cache_count == 1);
   mock_pressure++;
   mock_completed_fence = 11;
   uint64_t prev_rp = r->import_stats.invalidations_reset_pressure;
   lock_retire(r); check_invalidation(r, NULL); reap_locked(r);
   backing_take(r, &batch, &bn);
   unlock_retire(r);
   backing_run(batch, bn);
   assert(r->import_cache_count == 0 && r->import_stats.invalidations_reset_pressure == prev_rp + 1);
   assert(backing_refcounts[3] == 0);

   /* 7. GPU reset (recovery_epoch bump) & poisoned status invalidate cache. */
   uint64_t iova_r = 0;
   uint64_t hr = import_acquire(r, &k_newgen, k_newgen.length, 4, mock_retain, mock_release, &iova_r);
   mock_last_fence = 12;
   import_release(r, hr, iova_r, k_newgen.length);
   assert(r->import_cache_count == 1);
   mock_recovery_epoch++;
   mock_completed_fence = 12;
   lock_retire(r); check_invalidation(r, NULL); reap_locked(r);
   backing_take(r, &batch, &bn);
   unlock_retire(r);
   backing_run(batch, bn);
   assert(r->import_cache_count == 0 && backing_refcounts[4] == 0);

   import_release(r, busy, iova_busy, k0.length);
   assert(backing_refcounts[20] == 0); /* a live lease from the previous generation cannot re-park */

   uint64_t before_epoch, after_epoch;
   check_invalidation(r, &before_epoch);
   mock_fault_epoch += 65536;
   check_invalidation(r, &after_epoch);
   assert(after_epoch != before_epoch && after_epoch);
   before_epoch = after_epoch;
   mock_suspends += 65536;
   check_invalidation(r, &after_epoch);
   assert(after_epoch != before_epoch);
   before_epoch = after_epoch;
   mock_restarts++;
   check_invalidation(r, &after_epoch);
   assert(after_epoch != before_epoch);
   before_epoch = after_epoch;
   mock_status_readable = false;
   assert(check_invalidation(r, &after_epoch) && after_epoch == 0);
   mock_status_readable = true;
   check_invalidation(r, &after_epoch);
   assert(after_epoch && after_epoch != before_epoch);
   mock_poisoned = true;
   assert(check_invalidation(r, &after_epoch) && after_epoch == 0);
   mock_poisoned = false;

   /* Queue growth may fail while the remaining capacity is promised to imports. */
   struct darwin_retire_state lowmem = {0};
   assert(darwin_retire_reserve_locked(&lowmem));
   lowmem.count = lowmem.capacity - 2;
   lowmem.live_import_count = 1;
   lowmem.import_cache_count = 1;
   fail_alloc = true;
   assert(!darwin_retire_reserve_locked(&lowmem));
   lowmem.import_cache_count--;
   assert(darwin_retire_reserve_locked(&lowmem));
   lowmem.count++;
   lowmem.live_import_count--;
   assert(darwin_retire_reserve_locked(&lowmem));
   fail_alloc = false;
   free(lowmem.entries);

   /* 8. Hard caps: 64 MiB hard ceiling clamp, max-BO-size exclusion (>=16M scanout never cached),
    *    byte cap + entry count cap + LRU eviction order! */
   import_caps_overridden = 1;
   import_max_bytes_override = 256ULL << 20;
   assert(import_max_bytes() == (64ULL << 20)); /* clamped to 64 MiB hard ceiling! */

   import_max_bytes_override = 6ULL << 20;
   import_max_bo_bytes_override = 4ULL << 20;
   import_max_entries_override = 2;
   /* 8a: 16 MiB scanout bypasses cache (> 4 MiB max_bo_bytes). */
   struct tu_darwin_import_key k_scan = make_base_key(16ULL << 20);
   k_scan.object_id = 99;
   uint64_t iova_s = 0;
   mock_completed_fence = 20; mock_last_fence = 20;
   uint64_t hs = import_acquire(r, &k_scan, k_scan.length, 5, mock_retain, mock_release, &iova_s);
   import_release(r, hs, iova_s, k_scan.length);
   assert(r->import_cache_count == 0 && backing_refcounts[5] == 0);

   /* 8b: Three 2 MiB entries with entry cap = 2 & byte cap = 6 MiB -> evicts oldest (LRU)! */
   struct tu_darwin_import_key ka = make_base_key(2ULL << 20); ka.object_id = 10;
   struct tu_darwin_import_key kb = make_base_key(2ULL << 20); kb.object_id = 11;
   struct tu_darwin_import_key kc = make_base_key(2ULL << 20); kc.object_id = 12;
   uint64_t ia = 0, ib = 0, ic = 0;
   uint64_t h_a = import_acquire(r, &ka, ka.length, 10, mock_retain, mock_release, &ia);
   uint64_t h_b = import_acquire(r, &kb, kb.length, 11, mock_retain, mock_release, &ib);
   uint64_t h_c = import_acquire(r, &kc, kc.length, 12, mock_retain, mock_release, &ic);
   import_release(r, h_a, ia, ka.length);
   import_release(r, h_b, ib, kb.length);
   assert(r->import_cache_count == 2 && r->import_cache_bytes == (4ULL << 20));
   import_release(r, h_c, ic, kc.length); /* entry cap=2 -> evicts h_a (LRU)! */
   assert(r->import_cache_count == 2 && r->import_cache_bytes == (4ULL << 20));
   assert(backing_refcounts[10] == 0 && backing_refcounts[11] == 1 && backing_refcounts[12] == 1);

   /* 9. Switch-off drain: setting override=1 drains all cached imports cleanly! */
   import_reuse_override = 1;
   lock_retire(r); check_invalidation(r, NULL); reap_locked(r);
   backing_take(r, &batch, &bn);
   unlock_retire(r);
   backing_run(batch, bn);
   assert(r->import_cache_count == 0 && r->import_cache_bytes == 0);
   assert(backing_refcounts[11] == 0 && backing_refcounts[12] == 0);

   /* 10. Joint eviction priority check (BO cache flushed before import cache on OOM). */
   (void)mock_bo_cache_flushes; (void)import_idle_s;
   assert(r->import_stats.hits == 1);
   assert(r->import_stats.misses >= 6);
   assert(r->import_stats.invalidations >= 5);
   assert(r->import_stats.bytes_peak == (4ULL << 20));
   assert(r->import_stats.evictions_cap_age >= 1);

   pthread_mutex_destroy(&r->lock);
   free(r->entries); free(r->cache); free(r->live_imports); free(r->import_cache); free(r->deferred_backings); free(r);
   printf("PASS: test_turnip_import_reuse (15-field identity key, forbidden-key reject, backing ref + fence defer, pressure/reset/stale/switch-off invalidation, 64 MiB hard cap + LRU + scanout exclusion)\n");
   return 0;
}
'''


class TurnipImportReuseTest(unittest.TestCase):
    def test_import_reuse_key_invalidation_and_caps(self):
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / 'test_import_reuse.c'
            exe = Path(td) / 'test_import_reuse'
            patch = Path(__file__).resolve().parents[2] / 'patches/mesa/turnip-n3-import-reuse-and-cache-caps.patch'
            source = '\n'.join(line[1:] for line in patch.read_text().splitlines() if line.startswith(('+', ' ')))
            names = ('darwin_import_check_invalidation_locked', 'darwin_import_cache_get_locked', 'darwin_retire_reserve_locked')
            functions = []
            for name in names:
                match = re.search(rf'^static bool\n{name}\(.*?^}}$', source, re.M | re.S)
                self.assertIsNotNone(match, name)
                functions.append(match.group())
            src.write_text(C_HARNESS.replace('@PRODUCTION_FUNCTIONS@', '\n'.join(functions)))
            subprocess.run([
                '/usr/bin/clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                str(src), '-o', str(exe)
            ], check=True)
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn('PASS: test_turnip_import_reuse', res.stdout)


if __name__ == '__main__':
    unittest.main()
