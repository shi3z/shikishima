// Cross-GPU ping-pong through host memory with a CPU relay, ESIMD kernels: payload and flag written with L1/L2-uncached block stores (straight to
// PCIe), the partner's flag polled with an atomic add of 0 (RMW, cannot be served from a cache or hoisted), bounded.  usage: relay2 ROUNDS FLOATS
#include <sycl/sycl.hpp>
#include <sycl/ext/intel/esimd.hpp>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
using namespace sycl; using namespace sycl::ext::intel::esimd;
struct Box { uint32_t *flag; float *data; };
int main(int argc, char **argv) {
  const int rounds = argc > 1 ? atoi(argv[1]) : 200, nf = argc > 2 ? atoi(argv[2]) : 2304;  // nf multiple of 64
  auto devs = sycl::device::get_devices(sycl::info::device_type::gpu);
  queue q0(devs[0], property::queue::in_order{}), q1(devs[1], property::queue::in_order{});
  auto mk = [&](queue &q) { Box b; b.flag = malloc_host<uint32_t>(64, q); b.data = malloc_host<float>((size_t)nf * rounds + 64, q); memset(b.flag, 0, 256); return b; };
  Box out0 = mk(q0), in0 = mk(q0), out1 = mk(q1), in1 = mk(q1);
  uint32_t *err0 = malloc_host<uint32_t>(16, q0), *err1 = malloc_host<uint32_t>(16, q1); err0[0] = err1[0] = 0;
  const uint32_t BUDGET = 400000;
  std::atomic<bool> stop{false};
  std::atomic<long> relayed{0};
  std::thread relay([&]() {
    uint32_t s0 = 0, s1 = 0; auto t0 = std::chrono::steady_clock::now();
    while (!stop.load(std::memory_order_relaxed) && std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 5.0) {
      uint32_t a = *(volatile uint32_t *)out0.flag;
      if (a != s0) { s0 = a; std::atomic_thread_fence(std::memory_order_acquire); memcpy(in1.data + (size_t)(a - 1) * nf, out0.data + (size_t)(a - 1) * nf, nf * 4); std::atomic_thread_fence(std::memory_order_release); *(volatile uint32_t *)in1.flag = a; relayed++; }
      uint32_t b = *(volatile uint32_t *)out1.flag;
      if (b != s1) { s1 = b; std::atomic_thread_fence(std::memory_order_acquire); memcpy(in0.data + (size_t)(b - 1) * nf, out1.data + (size_t)(b - 1) * nf, nf * 4); std::atomic_thread_fence(std::memory_order_release); *(volatile uint32_t *)in0.flag = b; relayed++; }
    }
  });
  auto launch = [&](queue &q, Box out, Box in, uint32_t *err, bool first) {
    return q.parallel_for(nd_range<1>(1, 1), [=](nd_item<1>) SYCL_ESIMD_KERNEL {
      uint32_t left = BUDGET;
      for (int r = 1; r <= rounds; r++) {
        if (!first) {
          while (left && atomic_update<atomic_op::add, uint32_t, 1>(in.flag, simd<uint32_t, 1>(0), simd<uint32_t, 1>(0))[0] < (uint32_t)r) left--;
          if (!left) { err[0] = 1; return; }
        }
        for (int i = 0; i < nf; i += 64) {
          simd<float, 64> v;
          if (first) v = (float)r; else v = block_load<float, 64>(in.data + (size_t)(r - 1) * nf + i, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::uncached>}) + 1.f;
          block_store<float, 64>(out.data + (size_t)(r - 1) * nf + i, v, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::uncached>});
        }
        fence<memory_kind::global, fence_flush_op::none, fence_scope::system>();
        simd<uint32_t, 16> f = (uint32_t)r;
        block_store<uint32_t, 16>(out.flag, f, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::uncached>});
        if (first) {
          while (left && atomic_update<atomic_op::add, uint32_t, 1>(in.flag, simd<uint32_t, 1>(0), simd<uint32_t, 1>(0))[0] < (uint32_t)r) left--;
          if (!left) { err[0] = 1; return; }
        }
      }
    });
  };
  auto t0 = std::chrono::steady_clock::now();
  auto e1 = launch(q1, out1, in1, err1, false);
  auto e0 = launch(q0, out0, in0, err0, true);
  e0.wait(); e1.wait(); stop = true; relay.join();
  double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
  printf("flags out0 %u in1 %u out1 %u in0 %u relayed %ld | %d rounds x %d floats: %.2f us per round trip (incl. launch), errors %u %u, last value %.0f (expect %d)\n",
         *out0.flag, *in1.flag, *out1.flag, *in0.flag, relayed.load(), rounds, nf, us / rounds, err0[0], err1[0], in0.data[(size_t)(rounds - 1) * nf], rounds + 1);
  return 0;
}
