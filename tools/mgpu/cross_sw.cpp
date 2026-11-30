// GPU0 kernel writes flag=1 (RMW) after a short delay; GPU1 kernel polls it (RMW, bounded); the CPU also watches. Both kernels launched before the CPU waits.
#include <sycl/sycl.hpp>
#include <chrono>
#include <cstdio>
using namespace sycl;
int main() {
  auto devs = device::get_devices(info::device_type::gpu);
  context ctx(devs);
  queue q0(ctx, devs[1], property::queue::in_order{}), q1(ctx, devs[0], property::queue::in_order{});  // roles swapped
  uint32_t *flag = malloc_host<uint32_t>(64, ctx), *res = malloc_host<uint32_t>(8, ctx);
  for (int i = 0; i < 64; i++) flag[i] = 0; for (int i = 0; i < 8; i++) res[i] = 0;
  const uint32_t BUDGET = 200000;
  auto e1 = q1.single_task([=]() {
    sycl::atomic_ref<uint32_t, memory_order::acq_rel, memory_scope::system, access::address_space::global_space> f(flag[0]);
    sycl::atomic_ref<uint32_t, memory_order::acq_rel, memory_scope::system, access::address_space::global_space> s(flag[16]);
    s.exchange(1u);  // "GPU1 started"
    uint32_t left = BUDGET, n = 0;
    while (f.fetch_add(0u) != 1u && --left) n++;
    res[0] = left ? 1u : 0u; res[1] = n;
  });
  auto e0 = q0.single_task([=]() {
    sycl::atomic_ref<uint32_t, memory_order::acq_rel, memory_scope::system, access::address_space::global_space> f(flag[0]);
    sycl::atomic_ref<uint32_t, memory_order::acq_rel, memory_scope::system, access::address_space::global_space> s(flag[16]);
    uint32_t left = BUDGET, n = 0;
    while (s.fetch_add(0u) != 1u && --left) n++;  // wait until GPU1 runs (bounded)
    res[2] = left ? 1u : 0u; res[3] = n;
    f.exchange(1u);
  });
  e0.wait(); e1.wait();
  printf("GPU0 saw GPU1 running: %s (%u polls); GPU1 saw GPU0 flag: %s (%u polls); host flag %u started %u\n", res[2] ? "yes" : "NO", res[3], res[0] ? "yes" : "NO", res[1], flag[0], flag[16]);
  return 0;
}
