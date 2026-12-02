// Safe two-GPU transfer measurements with Level Zero copies and events (no GPU polling of host memory, every wait bounded).
// Paths per size: (A) D0->host pinned (copy engine / compute queue), host event sync, then host->D1; (B) direct D0->D1 zeCommandListAppendMemoryCopy
// (if the driver accepts it); (C) GPU0 event signalled by copy -> zeCommandListAppendWaitOnEvents on GPU1 list is NOT used across devices.
// Reported: GPU-side copy time (event timestamps), host wall time of submit+sync, per direction.  build: cc -O2 l0copy.c -o l0copy -lze_loader -lm
#include <level_zero/ze_api.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#define CK(x) do { ze_result_t r_ = (x); if (r_) { fprintf(stderr, "%s:%d %s -> 0x%x\n", __FILE__, __LINE__, #x, r_); exit(2); } } while (0)
#define TMO 2000000000ull  // 2 s bound on every wait (ns)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec * 1e-3; }  // us
typedef struct { ze_device_handle_t dev; ze_command_list_handle_t cl; ze_command_queue_handle_t q; ze_event_pool_handle_t pool; ze_event_handle_t ev; void *buf; double tsres; uint64_t tsmask; } G;
static ze_context_handle_t ctx;
static void setup(G *g, ze_device_handle_t d, int copyq, size_t maxb) {
  g->dev = d;
  uint32_t nq = 0; CK(zeDeviceGetCommandQueueGroupProperties(d, &nq, NULL));
  ze_command_queue_group_properties_t qp[8]; for (uint32_t i = 0; i < nq && i < 8; i++) qp[i].stype = ZE_STRUCTURE_TYPE_COMMAND_QUEUE_GROUP_PROPERTIES, qp[i].pNext = 0;
  if (nq > 8) nq = 8; CK(zeDeviceGetCommandQueueGroupProperties(d, &nq, qp));
  uint32_t ord = 0, found = 0;
  for (uint32_t i = 0; i < nq; i++) {
    int isc = qp[i].flags & ZE_COMMAND_QUEUE_GROUP_PROPERTY_FLAG_COMPUTE, iscp = (qp[i].flags & ZE_COMMAND_QUEUE_GROUP_PROPERTY_FLAG_COPY) && !isc;
    if (copyq ? iscp : isc) { ord = i; found = 1; break; }
  }
  if (!found) { ord = 0; fprintf(stderr, "# no %s queue group, using ordinal 0\n", copyq ? "copy-only" : "compute"); }
  ze_command_queue_desc_t qd = {ZE_STRUCTURE_TYPE_COMMAND_QUEUE_DESC, 0, ord, 0, 0, ZE_COMMAND_QUEUE_MODE_ASYNCHRONOUS, ZE_COMMAND_QUEUE_PRIORITY_NORMAL};
  CK(zeCommandListCreateImmediate(ctx, d, &qd, &g->cl));
  ze_event_pool_desc_t pd = {ZE_STRUCTURE_TYPE_EVENT_POOL_DESC, 0, ZE_EVENT_POOL_FLAG_HOST_VISIBLE | ZE_EVENT_POOL_FLAG_KERNEL_TIMESTAMP, 4};
  CK(zeEventPoolCreate(ctx, &pd, 1, &d, &g->pool));
  ze_event_desc_t ed = {ZE_STRUCTURE_TYPE_EVENT_DESC, 0, 0, ZE_EVENT_SCOPE_FLAG_HOST, ZE_EVENT_SCOPE_FLAG_HOST};
  CK(zeEventCreate(g->pool, &ed, &g->ev));
  ze_device_properties_t p = {ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES}; CK(zeDeviceGetProperties(d, &p));
  g->tsres = p.timerResolution; g->tsmask = p.kernelTimestampValidBits >= 64 ? ~0ull : ((1ull << p.kernelTimestampValidBits) - 1);
  ze_device_mem_alloc_desc_t dd = {ZE_STRUCTURE_TYPE_DEVICE_MEM_ALLOC_DESC}; CK(zeMemAllocDevice(ctx, &dd, maxb, 64, d, &g->buf));
}
// one timed copy on list g: returns host wall us (submit..sync done); *gpu = event-timestamp duration us
static double copy1(G *g, void *dst, const void *src, size_t n, double *gpu) {
  CK(zeEventHostReset(g->ev));
  double t0 = now();
  ze_result_t ra = zeCommandListAppendMemoryCopy(g->cl, dst, src, n, g->ev, 0, NULL);
  if (ra) { *gpu = -1; return -1; }  // e.g. direct cross-device copy rejected by the driver (no P2P): reported as n/a
  ze_result_t r = zeEventHostSynchronize(g->ev, TMO);
  double t1 = now();
  if (r) { fprintf(stderr, "wait failed/timeout 0x%x (n=%zu)\n", r, n); exit(3); }
  ze_kernel_timestamp_result_t ts; CK(zeEventQueryKernelTimestamp(g->ev, &ts));
  uint64_t d = (ts.global.kernelEnd - ts.global.kernelStart) & g->tsmask; *gpu = d * g->tsres * 1e-3;
  return t1 - t0;
}
static int cmpd(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return x < y ? -1 : x > y; }
static double med(double *v, int n) { qsort(v, n, sizeof *v, cmpd); return v[n / 2]; }
int main(int argc, char **argv) {
  int copyq = argc > 1 ? atoi(argv[1]) : 0, reps = argc > 2 ? atoi(argv[2]) : 200;
  CK(zeInit(0)); uint32_t nd = 1; ze_driver_handle_t drv; CK(zeDriverGet(&nd, &drv));
  ze_device_handle_t dev[8]; uint32_t n = 8; CK(zeDeviceGet(drv, &n, dev));
  if (n < 2) { fprintf(stderr, "need 2 devices\n"); return 1; }
  ze_context_desc_t cd = {ZE_STRUCTURE_TYPE_CONTEXT_DESC}; CK(zeContextCreate(drv, &cd, &ctx));
  ze_bool_t acc01 = 0, acc10 = 0; zeDeviceCanAccessPeer(dev[0], dev[1], &acc01); zeDeviceCanAccessPeer(dev[1], dev[0], &acc10);
  printf("# devices %u, canAccessPeer 0->1 %d, 1->0 %d, queue kind: %s\n", n, acc01, acc10, copyq ? "copy-only group" : "compute group");
  size_t sizes[] = {64, 256, 1024, 9216, 65536, 1048576, 2359296, 9437184, 20971520}, maxb = 20971520;
  G g0, g1; setup(&g0, dev[0], copyq, maxb); setup(&g1, dev[1], copyq, maxb);
  void *host; ze_host_mem_alloc_desc_t hd = {ZE_STRUCTURE_TYPE_HOST_MEM_ALLOC_DESC}; CK(zeMemAllocHost(ctx, &hd, maxb, 64, &host));
  memset(host, 1, maxb);
  printf("# size_B | D0->host gpu_us wall_us | host->D1 gpu_us wall_us | relay total wall_us (D0->host->D1, each synced) | direct D0->D1 gpu_us wall_us | sync overhead = wall - gpu\n");
  for (int si = 0; si < 9; si++) {
    size_t sz = sizes[si]; double a_g[2048], a_w[2048], b_g[2048], b_w[2048], t_w[2048], d_g[2048], d_w[2048];
    int dok = 1;
    for (int i = -10; i < reps; i++) {
      double g1_, w1, g2_, w2; double t0 = now();
      w1 = copy1(&g0, host, g0.buf, sz, &g1_); w2 = copy1(&g1, g1.buf, host, sz, &g2_); double t1 = now();
      double dg = 0, dw = 0;
      if (dok) { dw = copy1(&g0, g1.buf, g0.buf, sz, &dg); if (dw < 0) dok = 0; }
      if (i >= 0) { a_g[i] = g1_; a_w[i] = w1; b_g[i] = g2_; b_w[i] = w2; t_w[i] = t1 - t0; d_g[i] = dg; d_w[i] = dw; }
    }
    printf("%7zu | %7.2f %7.2f | %7.2f %7.2f | %8.2f | %8.2f %8.2f | sync %5.2f %5.2f %5.2f\n", sz, med(a_g, reps), med(a_w, reps), med(b_g, reps), med(b_w, reps), med(t_w, reps), dok ? med(d_g, reps) : -1, dok ? med(d_w, reps) : -1,
           med(a_w, reps) - med(a_g, reps), med(b_w, reps) - med(b_g, reps), dok ? med(d_w, reps) - med(d_g, reps) : -1);
    fflush(stdout);
  }
  return 0;
}
