/*
 * Host unit tests for tu_darwin_arbiter (N4.1) and MetalPipelineLayout v1 (N0 §3.2).
 * SPDX-License-Identifier: MIT
 */

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <unistd.h>
#include <vector>

#include "tu_darwin_arbiter.h"
#include "tu_darwin_metal.h"

#define CHECK(cond)                                                            \
   do {                                                                        \
      if (!(cond)) {                                                           \
         fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
         abort();                                                              \
      }                                                                        \
   } while (0)

/* ---- Test 1: Lazy env switch (default off, late setenv, toggle off) ---- */
static void
test_env_switch_lazy(void)
{
   unsetenv("TU_DARWIN_NATIVE_2D");
   CHECK(!tu_darwin_arbiter_env_enabled());

   struct tu_darwin_arbiter arb;
   CHECK(tu_darwin_arbiter_init(&arb) == TU_DARWIN_ARBITER_OK);
   CHECK(!tu_darwin_arbiter_is_native_allowed(&arb));

   uint64_t ticket = 999;
   CHECK(tu_darwin_arbiter_acquire(&arb, TU_DARWIN_ARBITER_PATH_NATIVE, &ticket) ==
         TU_DARWIN_ARBITER_ERR_DISABLED);
   CHECK(ticket == 999); /* No ticket burned */

   struct tu_darwin_arbiter_stats st;
   tu_darwin_arbiter_get_stats(&arb, &st);
   CHECK(st.tickets_issued == 0);

   setenv("TU_DARWIN_NATIVE_2D", "0", 1);
   CHECK(!tu_darwin_arbiter_env_enabled());
   setenv("TU_DARWIN_NATIVE_2D", "true", 1);
   CHECK(!tu_darwin_arbiter_env_enabled());
   setenv("TU_DARWIN_NATIVE_2D", "10", 1);
   CHECK(!tu_darwin_arbiter_env_enabled());

   /* Late setenv (simulating deviceForPort after load) takes effect immediately. */
   setenv("TU_DARWIN_NATIVE_2D", "1", 1);
   CHECK(tu_darwin_arbiter_env_enabled());
   CHECK(tu_darwin_arbiter_is_native_allowed(&arb));

   CHECK(tu_darwin_arbiter_acquire(&arb, TU_DARWIN_ARBITER_PATH_NATIVE, &ticket) ==
         TU_DARWIN_ARBITER_OK);
   CHECK(ticket == 1);
   tu_darwin_arbiter_release(&arb, ticket, 7);

   tu_darwin_arbiter_get_stats(&arb, &st);
   CHECK(st.tickets_issued == 1);
   CHECK(st.native_submits == 1);
   CHECK(st.last_submitted_fence == 7);

   /* Toggling off immediately disables native path. */
   setenv("TU_DARWIN_NATIVE_2D", "0", 1);
   CHECK(!tu_darwin_arbiter_is_native_allowed(&arb));
   CHECK(tu_darwin_arbiter_acquire(&arb, TU_DARWIN_ARBITER_PATH_NATIVE, &ticket) ==
         TU_DARWIN_ARBITER_ERR_DISABLED);

   /* M2V path always works regardless of TU_DARWIN_NATIVE_2D. */
   CHECK(tu_darwin_arbiter_acquire(&arb, TU_DARWIN_ARBITER_PATH_M2V, &ticket) ==
         TU_DARWIN_ARBITER_OK);
   CHECK(ticket == 2);
   tu_darwin_arbiter_release(&arb, ticket, 8);

   tu_darwin_arbiter_fini(&arb);
   printf("PASS: test_env_switch_lazy\n");
}

/* ---- Test 2: Multi-threaded same-queue ticket & Method 19 linearization ---- */
struct mt_ctx {
   struct tu_darwin_arbiter *arb;
   std::atomic<int> in_method19{0};
   std::atomic<uint64_t> last_ticket_entered{0};
   std::atomic<uint32_t> next_fence{100};
   std::atomic<uint32_t> observer_reads{0};
   std::atomic<bool> stop_observer{false};
   int iters_per_thread;
};

struct mt_worker_arg {
   mt_ctx *ctx;
   uint32_t path;
   int tid;
};

static void *
mt_worker_fn(void *arg)
{
   mt_worker_arg *w = (mt_worker_arg *)arg;
   mt_ctx *c = w->ctx;
   for (int i = 0; i < c->iters_per_thread; ++i) {
      uint64_t ticket = 0;
      int rc = tu_darwin_arbiter_acquire(c->arb, w->path, &ticket);
      CHECK(rc == TU_DARWIN_ARBITER_OK);

      /* Verify strict mutual exclusion in Method 19 WITHOUT holding arb->lock. */
      int active = c->in_method19.fetch_add(1, std::memory_order_acq_rel) + 1;
      CHECK(active == 1);

      /* Verify exact monotonic ticket order (no inversions or gaps). */
      uint64_t prev = c->last_ticket_entered.exchange(ticket, std::memory_order_acq_rel);
      CHECK(ticket == prev + 1);

      /* Verify arb->lock is NOT held during Method 19: another call to get_stats
       * on this same thread would deadlock if arb->lock were held! */
      struct tu_darwin_arbiter_stats snap;
      tu_darwin_arbiter_get_stats(c->arb, &snap);
      CHECK(snap.completed_ticket == ticket - 1);

      /* Simulate Method 19 latency. */
      if ((i + w->tid) % 17 == 0)
         usleep(50);

      uint32_t fence = c->next_fence.fetch_add(1, std::memory_order_acq_rel);
      int after = c->in_method19.fetch_sub(1, std::memory_order_acq_rel) - 1;
      CHECK(after == 0);

      tu_darwin_arbiter_release(c->arb, ticket, fence);
   }
   return NULL;
}

static void *
mt_observer_fn(void *arg)
{
   mt_ctx *c = (mt_ctx *)arg;
   while (!c->stop_observer.load(std::memory_order_acquire)) {
      struct tu_darwin_arbiter_stats st;
      tu_darwin_arbiter_get_stats(c->arb, &st);
      if (st.last_submitted_fence > 100)
         tu_darwin_arbiter_observe_retired_fence(c->arb, st.last_submitted_fence - 1);
      c->observer_reads.fetch_add(1, std::memory_order_relaxed);
      usleep(20);
   }
   return NULL;
}

static void
test_multithread_same_queue_order(void)
{
   setenv("TU_DARWIN_NATIVE_2D", "1", 1);

   struct tu_darwin_arbiter arb;
   CHECK(tu_darwin_arbiter_init(&arb) == TU_DARWIN_ARBITER_OK);

   mt_ctx ctx;
   ctx.arb = &arb;
   ctx.iters_per_thread = 150;

   constexpr int NUM_THREADS = 8;
   pthread_t threads[NUM_THREADS];
   mt_worker_arg args[NUM_THREADS];
   pthread_t obs_thread;
   CHECK(pthread_create(&obs_thread, NULL, mt_observer_fn, &ctx) == 0);

   for (int t = 0; t < NUM_THREADS; ++t) {
      args[t].ctx = &ctx;
      args[t].path = (t % 2 == 0) ? TU_DARWIN_ARBITER_PATH_M2V
                                  : TU_DARWIN_ARBITER_PATH_NATIVE;
      args[t].tid = t;
      CHECK(pthread_create(&threads[t], NULL, mt_worker_fn, &args[t]) == 0);
   }

   for (int t = 0; t < NUM_THREADS; ++t)
      pthread_join(threads[t], NULL);

   ctx.stop_observer.store(true, std::memory_order_release);
   pthread_join(obs_thread, NULL);

   const uint64_t expected_total = (uint64_t)NUM_THREADS * ctx.iters_per_thread;
   struct tu_darwin_arbiter_stats st;
   tu_darwin_arbiter_get_stats(&arb, &st);
   CHECK(st.tickets_issued == expected_total);
   CHECK(st.completed_ticket == expected_total);
   CHECK(st.m2v_submits == expected_total / 2);
   CHECK(st.native_submits == expected_total / 2);
   CHECK(st.cancelled_tickets == 0);
   CHECK(st.last_submitted_fence == 100u + expected_total - 1u);
   CHECK(ctx.observer_reads.load() > 0);

   tu_darwin_arbiter_fini(&arb);
   printf("PASS: test_multithread_same_queue_order (%llu linearized submits)\n",
          (unsigned long long)expected_total);
}

/* ---- Test 3: Cancelled & timed-out tickets advance watermark without starvation ---- */
struct waiter_arg {
   struct tu_darwin_arbiter *arb;
   uint64_t ticket;
   uint32_t path;
   int rc;
};

static void *
waiter_thread_fn(void *p)
{
   waiter_arg *w = (waiter_arg *)p;
   w->rc = tu_darwin_arbiter_wait_turn(w->arb, w->ticket, w->path, UINT64_MAX);
   if (w->rc == TU_DARWIN_ARBITER_OK)
      tu_darwin_arbiter_release(w->arb, w->ticket, (uint32_t)(500 + w->ticket));
   return NULL;
}

static void
test_cancelled_and_failed_tickets(void)
{
   setenv("TU_DARWIN_NATIVE_2D", "1", 1);

   struct tu_darwin_arbiter arb;
   CHECK(tu_darwin_arbiter_init(&arb) == TU_DARWIN_ARBITER_OK);

   uint64_t t1 = 0, t2 = 0, t3 = 0, t4 = 0, t5 = 0;
   CHECK(tu_darwin_arbiter_acquire(&arb, TU_DARWIN_ARBITER_PATH_M2V, &t1) == TU_DARWIN_ARBITER_OK);
   CHECK(t1 == 1);
   CHECK(tu_darwin_arbiter_reserve(&arb, TU_DARWIN_ARBITER_PATH_NATIVE, &t2) == TU_DARWIN_ARBITER_OK);
   CHECK(tu_darwin_arbiter_reserve(&arb, TU_DARWIN_ARBITER_PATH_NATIVE, &t3) == TU_DARWIN_ARBITER_OK);
   CHECK(tu_darwin_arbiter_reserve(&arb, TU_DARWIN_ARBITER_PATH_M2V, &t4) == TU_DARWIN_ARBITER_OK);
   CHECK(tu_darwin_arbiter_reserve(&arb, TU_DARWIN_ARBITER_PATH_NATIVE, &t5) == TU_DARWIN_ARBITER_OK);
   CHECK(t2 == 2 && t3 == 3 && t4 == 4 && t5 == 5);

   /* Ticket 3 cancels out-of-order BEFORE its turn. */
   tu_darwin_arbiter_cancel(&arb, t3, TU_DARWIN_ARBITER_CANCEL_PRE_SUBMIT);

   /* Ticket 4 times out in wait_turn -> must auto-cancel and not block t5. */
   CHECK(tu_darwin_arbiter_wait_turn(&arb, t4, TU_DARWIN_ARBITER_PATH_M2V, 2000000ull) ==
         TU_DARWIN_ARBITER_ERR_TIMEOUT);

   /* Start waiter threads for t2 and t5. */
   waiter_arg w2 = { &arb, t2, TU_DARWIN_ARBITER_PATH_NATIVE, -99 };
   waiter_arg w5 = { &arb, t5, TU_DARWIN_ARBITER_PATH_NATIVE, -99 };
   pthread_t th2, th5;
   CHECK(pthread_create(&th2, NULL, waiter_thread_fn, &w2) == 0);
   CHECK(pthread_create(&th5, NULL, waiter_thread_fn, &w5) == 0);
   usleep(2000);

   /* Ticket 1 fails Method 19 and cancels in-flight! */
   tu_darwin_arbiter_cancel(&arb, t1, TU_DARWIN_ARBITER_CANCEL_SUBMIT_ERR);

   pthread_join(th2, NULL);
   pthread_join(th5, NULL);
   CHECK(w2.rc == TU_DARWIN_ARBITER_OK);
   CHECK(w5.rc == TU_DARWIN_ARBITER_OK);

   struct tu_darwin_arbiter_stats st;
   tu_darwin_arbiter_get_stats(&arb, &st);
   CHECK(st.completed_ticket == 5);
   CHECK(st.native_submits == 2);
   CHECK(st.cancelled_tickets == 3); /* t1, t3, t4 */
   CHECK(st.last_submitted_fence == 505);

   tu_darwin_arbiter_fini(&arb);
   printf("PASS: test_cancelled_and_failed_tickets\n");
}

/* ---- Test 4: GPU reset disable, in-flight race, ABA-safe requalify ---- */
static void
test_gpu_reset_and_requalify(void)
{
   setenv("TU_DARWIN_NATIVE_2D", "1", 1);

   struct tu_darwin_arbiter arb;
   CHECK(tu_darwin_arbiter_init(&arb) == TU_DARWIN_ARBITER_OK);

   uint64_t t1 = 0, t2 = 0, t3 = 0;
   CHECK(tu_darwin_arbiter_acquire(&arb, TU_DARWIN_ARBITER_PATH_M2V, &t1) == TU_DARWIN_ARBITER_OK);
   CHECK(tu_darwin_arbiter_reserve(&arb, TU_DARWIN_ARBITER_PATH_NATIVE, &t2) == TU_DARWIN_ARBITER_OK);
   CHECK(tu_darwin_arbiter_reserve(&arb, TU_DARWIN_ARBITER_PATH_M2V, &t3) == TU_DARWIN_ARBITER_OK);

   /* Launch waiters for t2 (NATIVE) and t3 (M2V) while t1 is in flight. */
   waiter_arg w2 = { &arb, t2, TU_DARWIN_ARBITER_PATH_NATIVE, -99 };
   waiter_arg w3 = { &arb, t3, TU_DARWIN_ARBITER_PATH_M2V, -99 };
   pthread_t th2, th3;
   CHECK(pthread_create(&th2, NULL, waiter_thread_fn, &w2) == 0);
   CHECK(pthread_create(&th3, NULL, waiter_thread_fn, &w3) == 0);
   usleep(2000);

   CHECK(tu_darwin_arbiter_epoch_matches(&arb, 0));
   /* GPU reset occurs while t1 is in flight! */
   tu_darwin_arbiter_notify_gpu_reset(&arb, 42);
   CHECK(!tu_darwin_arbiter_epoch_matches(&arb, 0));
   CHECK(!tu_darwin_arbiter_is_native_allowed(&arb));

   /* Release t1 -> t2 MUST reject with ERR_GPU_RESET and NOT starve t3 (M2V)! */
   tu_darwin_arbiter_release(&arb, t1, 100);
   pthread_join(th2, NULL);
   pthread_join(th3, NULL);
   CHECK(w2.rc == TU_DARWIN_ARBITER_ERR_GPU_RESET);
   CHECK(w3.rc == TU_DARWIN_ARBITER_OK);

   /* New native acquire stays disabled until explicit requalification. */
   uint64_t t4 = 0;
   CHECK(tu_darwin_arbiter_acquire(&arb, TU_DARWIN_ARBITER_PATH_NATIVE, &t4) ==
         TU_DARWIN_ARBITER_ERR_GPU_RESET);

   /* Wrong epoch fails (ABA protection). */
   CHECK(!tu_darwin_arbiter_requalify(&arb, 41));
   CHECK(!tu_darwin_arbiter_is_native_allowed(&arb));

   /* Exact epoch succeeds. */
   CHECK(tu_darwin_arbiter_requalify(&arb, 42));
   CHECK(tu_darwin_arbiter_is_native_allowed(&arb));
   CHECK(tu_darwin_arbiter_acquire(&arb, TU_DARWIN_ARBITER_PATH_NATIVE, &t4) ==
         TU_DARWIN_ARBITER_OK);
   CHECK(!tu_darwin_arbiter_epoch_matches(&arb, 0));
   CHECK(tu_darwin_arbiter_epoch_matches(&arb, 42));
   tu_darwin_arbiter_release(&arb, t4, 600);
   CHECK(!tu_darwin_arbiter_epoch_matches(&arb, 42));

   tu_darwin_arbiter_fini(&arb);
   printf("PASS: test_gpu_reset_and_requalify\n");
}

/* ---- Test 5: Registry per-kernel-queue & device-wide reset latch ---- */
static void
test_registry_and_fence_wrap(void)
{
   setenv("TU_DARWIN_NATIVE_2D", "1", 1);

   struct tu_device *fake_dev = (struct tu_device *)(uintptr_t)0x12340000u;
   struct tu_darwin_arbiter *a0 = tu_darwin_arbiter_for_device_queue(fake_dev, 0);
   struct tu_darwin_arbiter *a0_dup = tu_darwin_arbiter_for_device_queue(fake_dev, 0);
   struct tu_darwin_arbiter *a1 = tu_darwin_arbiter_for_device_queue(fake_dev, 1);
   CHECK(a0 != NULL && a0 == a0_dup);
   CHECK(a1 != NULL && a1 != a0);

   /* Device-wide reset disables existing queues AND latches for future queues. */
   tu_darwin_arbiter_device_notify_reset(fake_dev, 7);
   CHECK(!tu_darwin_arbiter_is_native_allowed(a0));
   CHECK(!tu_darwin_arbiter_is_native_allowed(a1));

   struct tu_darwin_arbiter *a2 = tu_darwin_arbiter_for_device_queue(fake_dev, 2);
   CHECK(a2 != NULL && !tu_darwin_arbiter_is_native_allowed(a2));

   CHECK(!tu_darwin_arbiter_device_requalify(fake_dev, 0, 6));
   CHECK(tu_darwin_arbiter_device_requalify(fake_dev, 0, 7));
   CHECK(tu_darwin_arbiter_is_native_allowed(a0));

   tu_darwin_arbiter_device_finish(fake_dev);

   /* Wrap-safe 32-bit fence comparison checks. */
   CHECK(tu_darwin_fence_reached(0, 0));
   CHECK(!tu_darwin_fence_reached(0, 1));
   CHECK(tu_darwin_fence_reached(5, 5));
   CHECK(tu_darwin_fence_reached(6, 5));
   CHECK(!tu_darwin_fence_reached(4, 5));
   CHECK(tu_darwin_fence_reached(0x00000002u, 0xFFFFFFFEu));
   CHECK(!tu_darwin_fence_reached(0xFFFFFFFEu, 0x00000002u));

   printf("PASS: test_registry_and_fence_wrap\n");
}

/* ---- Test 6: MetalPipelineLayout v1 ABI & validation (N0 §3.2) ---- */
static void
test_metal_pipeline_layout_v1(void)
{
   /* Pack/unpack round-trip and no 0xFF sentinel collision. */
   uint16_t max_valid = tu_darwin_metal_binding_pack(
      TU_DARWIN_METAL_BINDING_MAX_SET, TU_DARWIN_METAL_BINDING_MAX_INDEX,
      TU_DARWIN_METAL_KIND_UBO, true);
   CHECK(max_valid != TU_DARWIN_METAL_BINDING_UNBOUND);
   CHECK(tu_darwin_metal_binding_set(max_valid) == 15);
   CHECK(tu_darwin_metal_binding_index(max_valid) == 254);
   CHECK(tu_darwin_metal_binding_kind(max_valid) == TU_DARWIN_METAL_KIND_UBO);
   CHECK(tu_darwin_metal_binding_has_dynamic_offset(max_valid));

   /* Out-of-range binding=255 or set=16 or kind=5 returns UNBOUND. */
   CHECK(tu_darwin_metal_binding_pack(0, 255, TU_DARWIN_METAL_KIND_UBO, false) ==
         TU_DARWIN_METAL_BINDING_UNBOUND);
   CHECK(tu_darwin_metal_binding_pack(16, 0, TU_DARWIN_METAL_KIND_UBO, false) ==
         TU_DARWIN_METAL_BINDING_UNBOUND);
   CHECK(tu_darwin_metal_binding_pack(0, 0, 5, false) ==
         TU_DARWIN_METAL_BINDING_UNBOUND);

   const uint64_t ABI = 0xA7402026CAFEBABEull;
   MetalPipelineLayout layout = {};
   layout.version = TU_DARWIN_METAL_PIPELINE_LAYOUT_VERSION;
   layout.flags = TU_DARWIN_METAL_LAYOUT_FLAG_Y_FLIP | TU_DARWIN_METAL_LAYOUT_FLAG_DEPTH_0_1;
   layout.translator_abi = ABI;
   layout.push_constant_bytes = 64;
   layout.push_constant_stages = TU_DARWIN_METAL_PUSH_STAGE_VS | TU_DARWIN_METAL_PUSH_STAGE_FS;
   for (uint32_t i = 0; i < TU_DARWIN_METAL_VS_BUFFER_SLOTS; ++i)
      layout.vs_buffer[i] = TU_DARWIN_METAL_BINDING_UNBOUND;
   for (uint32_t i = 0; i < TU_DARWIN_METAL_FS_BUFFER_SLOTS; ++i)
      layout.fs_buffer[i] = TU_DARWIN_METAL_BINDING_UNBOUND;
   for (uint32_t i = 0; i < TU_DARWIN_METAL_FS_TEXTURE_SLOTS; ++i)
      layout.fs_texture[i] = TU_DARWIN_METAL_BINDING_UNBOUND;
   for (uint32_t i = 0; i < TU_DARWIN_METAL_FS_SAMPLER_SLOTS; ++i)
      layout.fs_sampler[i] = TU_DARWIN_METAL_BINDING_UNBOUND;

   layout.vs_buffer[0] = tu_darwin_metal_binding_pack(0, 0, TU_DARWIN_METAL_KIND_UBO, true);
   layout.fs_buffer[1] = tu_darwin_metal_binding_pack(1, 3, TU_DARWIN_METAL_KIND_SSBO, false);
   layout.fs_texture[0] = tu_darwin_metal_binding_pack(0, 1, TU_DARWIN_METAL_KIND_SAMPLED_IMG, false);
   layout.fs_sampler[0] = tu_darwin_metal_binding_pack(0, 2, TU_DARWIN_METAL_KIND_SAMPLER, false);

   CHECK(tu_darwin_metal_validate_pipeline_layout(&layout, ABI));

   /* Reject version mismatch. */
   MetalPipelineLayout bad = layout;
   bad.version = 2;
   CHECK(!tu_darwin_metal_validate_pipeline_layout(&bad, ABI));

   /* Reject translator ABI mismatch. */
   CHECK(!tu_darwin_metal_validate_pipeline_layout(&layout, ABI ^ 1ull));

   /* Reject unknown flags / non-zero reserved / pad_tail. */
   bad = layout;
   bad.flags = (1u << 7);
   CHECK(!tu_darwin_metal_validate_pipeline_layout(&bad, ABI));
   bad = layout;
   bad.reserved = 1;
   CHECK(!tu_darwin_metal_validate_pipeline_layout(&bad, ABI));
   bad = layout;
   bad.pad_tail = 1;
   CHECK(!tu_darwin_metal_validate_pipeline_layout(&bad, ABI));

   /* Reject wrong resource kind in slot (sampler in texture slot). */
   bad = layout;
   bad.fs_texture[0] = tu_darwin_metal_binding_pack(0, 1, TU_DARWIN_METAL_KIND_SAMPLER, false);
   CHECK(!tu_darwin_metal_validate_pipeline_layout(&bad, ABI));

   /* Reject dynamic offset on sampler. */
   bad = layout;
   bad.fs_sampler[0] = tu_darwin_metal_binding_pack(0, 2, TU_DARWIN_METAL_KIND_SAMPLER, true);
   CHECK(!tu_darwin_metal_validate_pipeline_layout(&bad, ABI));

   /* Reject raw 0xFF binding index (reserved). */
   bad = layout;
   bad.vs_buffer[0] = 0x00FFu;
   CHECK(!tu_darwin_metal_validate_pipeline_layout(&bad, ABI));

   printf("PASS: test_metal_pipeline_layout_v1\n");
}

int
main(void)
{
   test_env_switch_lazy();
   test_multithread_same_queue_order();
   test_cancelled_and_failed_tickets();
   test_gpu_reset_and_requalify();
   test_registry_and_fence_wrap();
   test_metal_pipeline_layout_v1();
   printf("ALL ARBITER & ABI TESTS PASSED\n");
   return 0;
}
