// Cross-GPU signalling through host memory (the two B60 cannot do peer-to-peer DMA): GPU A writes a payload + sequence number into host USM,
// GPU B polls (bounded), copies the payload back with seq + 1, A polls (bounded).  Both kernels run concurrently on their own device.
// Every poll loop has a hard iteration budget; a timeout is reported, never waited out.  usage: pingpong ROUNDS PAYLOAD_FLOATS
#include <sycl/sycl.hpp>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
using namespace sycl;
int main(int argc, char **argv) {
  const int rounds = argc > 1 ? atoi(argv[1]) : 200, nf = argc > 2 ? atoi(argv[2]) : 2304;
  auto devs = device::get_devices(info::device_type::gpu);
  if (devs.size() < 2) { printf("need 2 GPUs\n"); return 1; }
  context ctx(devs);  // one context over both devices: host USM visible to both
  queue qa(ctx, devs[0], property::queue::in_order{}), qb(ctx, devs[1], property::queue::in_order{});
  // host USM: seq flags + payload buffers (A->B and B->A)
  volatile uint32_t *flag = malloc_host<uint32_t>(64, ctx);
  float *ab = malloc_host<float>((size_t)nf * rounds, ctx), *ba = malloc_host<float>((size_t)nf * rounds, ctx);  // a fresh slot per round: no stale cached lines
  uint32_t *err = malloc_host<uint32_t>(4, ctx);
  for (int i = 0; i < 64; i++) flag[i] = 0; err[0] = err[1] = 0;
  float *srcA = malloc_device<float>(nf, qa), *dstA = malloc_device<float>(nf, qa);
  qa.fill(srcA, 1.0f, nf).wait();
  const uint32_t BUDGET = 200000;  // polls per kernel in total: a host-memory poll takes ~1-2 us, so < 0.4 s (well below the 5 s job timeout)
  auto t0 = std::chrono::steady_clock::now();
  // B: for r in rounds: wait flag[0] == 2r+1, copy ab -> ba, set flag[16] = 2r+2
  auto eb = qb.parallel_for(nd_range<1>(256, 256), [=](nd_item<1> it) {
    auto fa = sycl::atomic_ref<uint32_t, memory_order::acq_rel, memory_scope::system, access::address_space::global_space>(*(uint32_t *)&flag[0]);
    auto fb = sycl::atomic_ref<uint32_t, memory_order::acq_rel, memory_scope::system, access::address_space::global_space>(*(uint32_t *)&flag[16]);
    uint32_t left = BUDGET; const int l = it.get_local_id(0);
    for (int r = 0; r < rounds; r++) {
      if (l == 0) { while (fa.fetch_add(0u, memory_order::acq_rel) < (uint32_t)(2 * r + 1) && --left) {} if (!left) err[1] = 1; }
      group_barrier(it.get_group());
      if (err[1]) return;
      for (int i = l; i < nf; i += 256) ba[(size_t)r * nf + i] = ab[(size_t)r * nf + i] + 1.0f;
      sycl::atomic_fence(memory_order::release, memory_scope::system);
      group_barrier(it.get_group());
      if (l == 0) fb.exchange((uint32_t)(2 * r + 2), memory_order::acq_rel);
    }
  });
  auto ea = qa.parallel_for(nd_range<1>(256, 256), [=](nd_item<1> it) {
    auto fa = sycl::atomic_ref<uint32_t, memory_order::acq_rel, memory_scope::system, access::address_space::global_space>(*(uint32_t *)&flag[0]);
    auto fb = sycl::atomic_ref<uint32_t, memory_order::acq_rel, memory_scope::system, access::address_space::global_space>(*(uint32_t *)&flag[16]);
    uint32_t left = BUDGET; const int l = it.get_local_id(0);
    for (int r = 0; r < rounds; r++) {
      for (int i = l; i < nf; i += 256) ab[(size_t)r * nf + i] = srcA[i] + r;
      sycl::atomic_fence(memory_order::release, memory_scope::system);
      group_barrier(it.get_group());
      if (l == 0) fa.exchange((uint32_t)(2 * r + 1), memory_order::acq_rel);
      if (l == 0) { while (fb.fetch_add(0u, memory_order::acq_rel) < (uint32_t)(2 * r + 2) && --left) {} if (!left) err[0] = 1; }
      group_barrier(it.get_group());
      if (err[0]) return;
      for (int i = l; i < nf; i += 256) dstA[i] = ba[(size_t)r * nf + i];
    }
  });
  ea.wait(); eb.wait();
  double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
  float h[4]; qa.memcpy(h, dstA, 16).wait();
  printf("payload %d floats, %d round trips: %.2f us per round trip (incl. launch), errors A %u B %u, check %.1f (expect %d)\n", nf, rounds, us / rounds, err[0], err[1], h[0], rounds);
  return 0;
}
