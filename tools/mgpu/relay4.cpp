// CPU-relay exchange with the engine's payload: every round each GPU writes ROWS x 2304 floats into its own host out-box (36 threads, L1/L2-uncached
// stores) and a flag; a CPU thread copies out-box -> partner in-box and sets the partner's in-flag; each GPU polls ONLY its own in-flag (atomic add 0,
// budget 20000 polls per kernel = tens of ms at most) and reads the rows.  GPUs never touch memory written by the other GPU.  Separate single-device
// contexts.  Any timeout ends the run.  usage: relay4 ROUNDS ROWS
#include <sycl/sycl.hpp>
#include <sycl/ext/intel/esimd.hpp>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
using namespace sycl; using namespace sycl::ext::intel::esimd;
constexpr int D = 2304, NT = D / 64;
struct Box { uint32_t *flag; float *data; };
int main(int argc, char **argv) {
  const int rounds = argc > 1 ? atoi(argv[1]) : 200, rows = argc > 2 ? atoi(argv[2]) : 4;
  auto devs = sycl::device::get_devices(sycl::info::device_type::gpu);
  queue q0(devs[0], property::queue::in_order{}), q1(devs[1], property::queue::in_order{});
  auto mk = [&](queue &q) { Box b; b.flag = malloc_host<uint32_t>(64, q); b.data = malloc_host<float>((size_t)2 * rows * D + 64, q); memset(b.flag, 0, 256); return b; };
  Box out0 = mk(q0), in0 = mk(q0), out1 = mk(q1), in1 = mk(q1);
  uint32_t *to0 = malloc_host<uint32_t>(16, q0), *to1 = malloc_host<uint32_t>(16, q1); to0[0] = to1[0] = 0;
  std::atomic<bool> stop{false};
  std::thread relay([&]() {
    uint32_t s0 = 0, s1 = 0; auto t0 = std::chrono::steady_clock::now();
    while (!stop.load(std::memory_order_relaxed) && std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 10.0) {
      uint32_t a = *(volatile uint32_t *)out0.flag;
      if (a != s0) { s0 = a; std::atomic_thread_fence(std::memory_order_acquire); const int par = a & 1; memcpy(in1.data + (size_t)par * rows * D, out0.data + (size_t)par * rows * D, (size_t)rows * D * 4); std::atomic_thread_fence(std::memory_order_release); *(volatile uint32_t *)in1.flag = a; }
      uint32_t b = *(volatile uint32_t *)out1.flag;
      if (b != s1) { s1 = b; std::atomic_thread_fence(std::memory_order_acquire); const int par = b & 1; memcpy(in0.data + (size_t)par * rows * D, out1.data + (size_t)par * rows * D, (size_t)rows * D * 4); std::atomic_thread_fence(std::memory_order_release); *(volatile uint32_t *)in0.flag = b; }
    }
  });
  float *y0 = malloc_device<float>((size_t)rows * D, q0), *y1 = malloc_device<float>((size_t)rows * D, q1);
  q0.fill(y0, 1.f, (size_t)rows * D).wait(); q1.fill(y1, 2.f, (size_t)rows * D).wait();
  auto launch = [&](queue &q, Box out, Box in, float *y, uint32_t *to, int rounds) {
    return q.parallel_for(nd_range<1>(NT, NT), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
      const int t = (int)it.get_local_id(0);
      for (int r = 1; r <= rounds; r++) {
        const int par = r & 1;
        for (int k = 0; k < rows; k++) {
          simd<float, 64> v = block_load<float, 64>(y + (size_t)k * D + t * 64);
          block_store<float, 64>(out.data + ((size_t)par * rows + k) * D + t * 64, v, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::uncached>});
        }
        fence<memory_kind::global, fence_flush_op::none, fence_scope::system>();
        barrier();
        if (t == 0) {
          simd<uint32_t, 16> f = (uint32_t)r;
          block_store<uint32_t, 16>(out.flag, f, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::uncached>});
          uint32_t left = 200000;  // <= ~0.4 s per kernel (job timeout 5 s)
          while (left && atomic_update<atomic_op::add, uint32_t, 1>(in.flag, simd<uint32_t, 1>(0), simd<uint32_t, 1>(0))[0] < (uint32_t)r) left--;
          if (!left) to[0] = 1;
        }
        barrier();
        if (to[0]) return;  // stop at the first timeout
        for (int k = 0; k < rows; k++) {
          simd<float, 64> v = block_load<float, 64>(in.data + ((size_t)par * rows + k) * D + t * 64, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::uncached>});
          v.copy_to(y + (size_t)k * D + t * 64);
        }
      }
    });
  };
  launch(q1, out1, in1, y1, to1, 0).wait(); launch(q0, out0, in0, y0, to0, 0).wait();  // JIT both kernels first (no rounds: no waiting)
  auto t0 = std::chrono::steady_clock::now();
  auto e1 = launch(q1, out1, in1, y1, to1, rounds);
  auto e0 = launch(q0, out0, in0, y0, to0, rounds);
  e0.wait(); e1.wait(); stop = true; relay.join();
  double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
  float h0 = 0, h1 = 0; q0.memcpy(&h0, y0, 4).wait(); q1.memcpy(&h1, y1, 4).wait();
  printf("%d rounds x %d rows each way: %.2f us per exchange (incl. launch), timeouts %u %u, values %.0f %.0f (expect %.0f %.0f)\n", rounds, rows, us / rounds, to0[0], to1[0], h0, h1, rounds % 2 ? 2.f : 1.f, rounds % 2 ? 1.f : 2.f);
  return 0;
}
