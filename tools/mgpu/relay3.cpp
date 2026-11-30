// Cross-GPU ping-pong without CPU: one context over both devices, host USM mailboxes, ESIMD kernels with NT threads (one work-group): thread i moves 64
// floats with L1/L2-uncached loads/stores; thread 0 polls the partner's flag with an atomic add of 0 (bounded) and the group barrier releases the others.
// usage: relay3 ROUNDS FLOATS (multiple of 64, <= 64 * 64)
#include <sycl/sycl.hpp>
#include <sycl/ext/intel/esimd.hpp>
#include <chrono>
#include <cstdio>
#include <cstring>
using namespace sycl; using namespace sycl::ext::intel::esimd;
int main(int argc, char **argv) {
  const int rounds = argc > 1 ? atoi(argv[1]) : 200, nf = argc > 2 ? atoi(argv[2]) : 2304, NT = nf / 64;
  auto devs = sycl::device::get_devices(sycl::info::device_type::gpu);
  context ctx(devs);
  queue q0(ctx, devs[0], property::queue::in_order{}), q1(ctx, devs[1], property::queue::in_order{});
  uint32_t *f01 = malloc_host<uint32_t>(64, ctx), *f10 = malloc_host<uint32_t>(64, ctx), *err = malloc_host<uint32_t>(64, ctx);
  float *d01 = malloc_host<float>((size_t)nf * rounds, ctx), *d10 = malloc_host<float>((size_t)nf * rounds, ctx);
  memset(f01, 0, 256); memset(f10, 0, 256); memset(err, 0, 256);
  const uint32_t BUDGET = 400000;
  auto launch = [&](queue &q, uint32_t *fout, float *dout, uint32_t *fin, float *din, int who, bool first) {
    return q.parallel_for(nd_range<1>(NT, NT), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
      const int t = (int)it.get_local_id(0);
      uint32_t left = BUDGET;
      auto wait_in = [&](uint32_t r) {};
      (void)wait_in;
      for (int r = 1; r <= rounds; r++) {
        if (!first) {
          if (t == 0) { while (left && atomic_update<atomic_op::add, uint32_t, 1>(fin, simd<uint32_t, 1>(0), simd<uint32_t, 1>(0))[0] < (uint32_t)r) left--; if (!left) err[who] = 1; }
          barrier();
          if (err[who]) return;
        }
        simd<float, 64> v;
        if (first) v = (float)r; else v = block_load<float, 64>(din + (size_t)(r - 1) * nf + t * 64, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::uncached>}) + 1.f;
        block_store<float, 64>(dout + (size_t)(r - 1) * nf + t * 64, v, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::uncached>});
        fence<memory_kind::global, fence_flush_op::none, fence_scope::system>();
        barrier();
        if (t == 0) { simd<uint32_t, 16> f = (uint32_t)r; block_store<uint32_t, 16>(fout, f, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::uncached>}); }
        if (first) {
          if (t == 0) { while (left && atomic_update<atomic_op::add, uint32_t, 1>(fin, simd<uint32_t, 1>(0), simd<uint32_t, 1>(0))[0] < (uint32_t)r) left--; if (!left) err[who] = 1; }
          barrier();
          if (err[who]) return;
        }
      }
    });
  };
  auto t0 = std::chrono::steady_clock::now();
  auto e1 = launch(q1, f10, d10, f01, d01, 1, false);
  auto e0 = launch(q0, f01, d01, f10, d10, 0, true);
  e0.wait(); e1.wait();
  double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
  printf("%d rounds x %d floats (%d threads): %.2f us per round trip (incl. launch), errors %u %u, flags %u %u, last %.0f (expect %d)\n", rounds, nf, NT, us / rounds, err[0], err[1], f01[0], f10[0], d10[(size_t)(rounds - 1) * nf], rounds + 1);
  return 0;
}
