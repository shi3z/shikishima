// Cross-GPU ping-pong with a CPU relay: each GPU has its own single-device context and host USM mailbox. A GPU kernel writes (seq, payload) into its
// out-box; a CPU thread copies it into the other GPU's in-box; the GPU polls its in-box with RMW atomics (bounded).  usage: relay ROUNDS FLOATS
#include <sycl/sycl.hpp>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
using namespace sycl;
struct Box { uint32_t *flag; float *data; };
int main(int argc, char **argv) {
  const int rounds = argc > 1 ? atoi(argv[1]) : 200, nf = argc > 2 ? atoi(argv[2]) : 2304;
  auto devs = device::get_devices(info::device_type::gpu);
  queue q0(devs[0], property::queue::in_order{}), q1(devs[1], property::queue::in_order{});
  auto mk = [&](queue &q) { Box b; b.flag = malloc_host<uint32_t>(32, q); b.data = malloc_host<float>((size_t)nf * rounds, q); memset(b.flag, 0, 128); return b; };
  Box out0 = mk(q0), in0 = mk(q0), out1 = mk(q1), in1 = mk(q1);
  uint32_t *err = malloc_host<uint32_t>(4, q0); err[0] = err[1] = 0;
  const uint32_t BUDGET = 400000;
  std::atomic<bool> stop{false};
  // CPU relay: out0 -> in1, out1 -> in0
  std::thread relay([&]() {
    uint32_t s0 = 0, s1 = 0; auto t0 = std::chrono::steady_clock::now();
    while (!stop.load() && std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 5.0) {
      uint32_t a = __atomic_load_n(out0.flag, __ATOMIC_ACQUIRE);
      if (a != s0) { s0 = a; memcpy(in1.data + (size_t)(a - 1) * nf, out0.data + (size_t)(a - 1) * nf, nf * 4); __atomic_store_n(in1.flag, a, __ATOMIC_RELEASE); }
      uint32_t b = __atomic_load_n(out1.flag, __ATOMIC_ACQUIRE);
      if (b != s1) { s1 = b; memcpy(in0.data + (size_t)(b - 1) * nf, out1.data + (size_t)(b - 1) * nf, nf * 4); __atomic_store_n(in0.flag, b, __ATOMIC_RELEASE); }
    }
  });
  auto body = [=](Box out, Box in, int who, bool first) {
    return [=](nd_item<1> it) {
      sycl::atomic_ref<uint32_t, memory_order::acq_rel, memory_scope::system, access::address_space::global_space> fi(*in.flag), fo(*out.flag);
      uint32_t left = BUDGET; const int l = it.get_local_id(0);
      for (int r = 1; r <= rounds; r++) {
        if (!first) {  // responder: wait for message r
          if (l == 0) { while (fi.fetch_add(0u) < (uint32_t)r && --left) {} if (!left) err[who] = 1; }
          group_barrier(it.get_group()); if (err[who]) return;
        }
        for (int i = l; i < nf; i += 256) out.data[(size_t)(r - 1) * nf + i] = first ? (float)r : in.data[(size_t)(r - 1) * nf + i] + 1.f;
        sycl::atomic_fence(memory_order::release, memory_scope::system);
        group_barrier(it.get_group());
        if (l == 0) fo.store((uint32_t)r, memory_order::release);  // plain release store: visible to the CPU while the kernel runs (an RMW stays in the GPU until the end)
        if (first) {  // initiator: wait for reply r
          if (l == 0) { while (fi.fetch_add(0u) < (uint32_t)r && --left) {} if (!left) err[who] = 1; }
          group_barrier(it.get_group()); if (err[who]) return;
        }
      }
    };
  };
  auto t0 = std::chrono::steady_clock::now();
  auto e1 = q1.parallel_for(nd_range<1>(256, 256), body(out1, in1, 1, false));
  auto e0 = q0.parallel_for(nd_range<1>(256, 256), body(out0, in0, 0, true));
  e0.wait(); e1.wait(); stop = true; relay.join();
  double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
  printf("flags: out0 %u in1 %u out1 %u in0 %u\n", *out0.flag, *in1.flag, *out1.flag, *in0.flag);
  printf("relay ping-pong: %d rounds x %d floats: %.2f us per round trip (incl. launch), errors %u %u, last value %.0f\n", rounds, nf, us / rounds, err[0], err[1], out1.data[(size_t)(rounds - 1) * nf]);
  return 0;
}
