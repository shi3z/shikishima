// One-directional visibility tests of host USM between a GPU kernel and the CPU (bounded polls everywhere).
//  1: GPU kernel stores flag=1 (system-scope atomic) and then spins (bounded) until the CPU writes flag=2; CPU waits for 1, writes 2.
#include <sycl/sycl.hpp>
#include <chrono>
#include <cstdio>
#include <thread>
using namespace sycl;
int main(int argc, char **argv) {
  const int dev = argc > 1 ? atoi(argv[1]) : 0;
  auto devs = device::get_devices(info::device_type::gpu);
  queue q(devs[dev], property::queue::in_order{});
  uint32_t *flag = malloc_host<uint32_t>(32, q); uint32_t *res = malloc_host<uint32_t>(4, q);
  flag[0] = 0; res[0] = res[1] = 0;
  const uint32_t BUDGET = 200000;
  auto e = q.single_task([=]() {
    sycl::atomic_ref<uint32_t, memory_order::relaxed, memory_scope::system, access::address_space::global_space> f(flag[0]);
    f.store(1u, memory_order::release);
    uint32_t left = BUDGET, n = 0;
    while (f.fetch_add(0u, memory_order::acq_rel) != 2u && --left) n++;  // RMW: performed at memory, not served from a GPU cache
    res[0] = left ? 1u : 0u; res[1] = n;
  });
  auto t0 = std::chrono::steady_clock::now(); bool seen = false; double t_seen = 0;
  while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 2.0) {
    if (__atomic_load_n(&flag[0], __ATOMIC_ACQUIRE) == 1u) { seen = true; t_seen = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count(); __atomic_store_n(&flag[0], 2u, __ATOMIC_RELEASE); break; }
  }
  e.wait();
  printf("dev %d: CPU saw GPU flag: %s (at %.1f us after submit); GPU saw CPU flag: %s after %u polls\n", dev, seen ? "yes" : "NO", t_seen, res[0] ? "yes" : "NO", res[1]);
  return 0;
}
