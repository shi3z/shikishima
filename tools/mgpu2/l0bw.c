// Per-GPU, per-direction bandwidth / latency of the Level Zero copy path (pinned host memory, event timestamps, bounded waits).
// Also: both GPUs transferring at the same time (shared chipset / root-port contention).  build: cc -O2 l0bw.c -o l0bw -lze_loader -lpthread
#include <level_zero/ze_api.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <pthread.h>
#define CK(x) do { ze_result_t r_ = (x); if (r_) { fprintf(stderr, "%d %s -> 0x%x\n", __LINE__, #x, r_); exit(2); } } while (0)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec * 1e-3; }
static ze_context_handle_t ctx;
typedef struct { ze_device_handle_t d; ze_command_list_handle_t cl; ze_event_pool_handle_t pool; ze_event_handle_t ev; void *dev, *host; size_t n; int dir, reps; double us; } W;
static void init(W *w, ze_device_handle_t d, size_t n) {
  w->d = d; w->n = n; ze_command_queue_desc_t qd = {ZE_STRUCTURE_TYPE_COMMAND_QUEUE_DESC, 0, 0, 0, 0, ZE_COMMAND_QUEUE_MODE_ASYNCHRONOUS, ZE_COMMAND_QUEUE_PRIORITY_NORMAL};
  CK(zeCommandListCreateImmediate(ctx, d, &qd, &w->cl));
  ze_event_pool_desc_t pd = {ZE_STRUCTURE_TYPE_EVENT_POOL_DESC, 0, ZE_EVENT_POOL_FLAG_HOST_VISIBLE, 1}; CK(zeEventPoolCreate(ctx, &pd, 1, &d, &w->pool));
  ze_event_desc_t ed = {ZE_STRUCTURE_TYPE_EVENT_DESC, 0, 0, ZE_EVENT_SCOPE_FLAG_HOST, ZE_EVENT_SCOPE_FLAG_HOST}; CK(zeEventCreate(w->pool, &ed, &w->ev));
  ze_device_mem_alloc_desc_t dd = {ZE_STRUCTURE_TYPE_DEVICE_MEM_ALLOC_DESC}; CK(zeMemAllocDevice(ctx, &dd, n, 64, d, &w->dev));
  ze_host_mem_alloc_desc_t hd = {ZE_STRUCTURE_TYPE_HOST_MEM_ALLOC_DESC}; CK(zeMemAllocHost(ctx, &hd, n, 64, &w->host));
}
static void *run(void *a) {
  W *w = a; double t0 = now();
  for (int i = 0; i < w->reps; i++) {
    CK(zeEventHostReset(w->ev));
    CK(zeCommandListAppendMemoryCopy(w->cl, w->dir ? w->dev : w->host, w->dir ? w->host : w->dev, w->n, w->ev, 0, NULL));
    if (zeEventHostSynchronize(w->ev, 2000000000ull)) { fprintf(stderr, "timeout\n"); exit(3); }
  }
  w->us = (now() - t0) / w->reps; return NULL;
}
int main(void) {
  CK(zeInit(0)); uint32_t nd = 1; ze_driver_handle_t drv; CK(zeDriverGet(&nd, &drv)); ze_device_handle_t dev[4]; uint32_t n = 4; CK(zeDeviceGet(drv, &n, dev));
  ze_context_desc_t cd = {ZE_STRUCTURE_TYPE_CONTEXT_DESC}; CK(zeContextCreate(drv, &cd, &ctx));
  size_t sz = 32u << 20; W w[2]; for (int g = 0; g < 2; g++) init(&w[g], dev[g], sz);
  for (int g = 0; g < 2; g++) for (int dir = 0; dir < 2; dir++) { w[g].dir = dir; w[g].reps = 20; run(&w[g]); w[g].reps = 50; run(&w[g]);
    printf("sysman-order dev%d %s alone: %.2f GB/s\n", g, dir ? "host->GPU" : "GPU->host", sz / w[g].us * 1e-3); }
  for (int dir = 0; dir < 2; dir++) { pthread_t t[2]; for (int g = 0; g < 2; g++) { w[g].dir = dir; w[g].reps = 50; pthread_create(&t[g], 0, run, &w[g]); }
    for (int g = 0; g < 2; g++) pthread_join(t[g], 0);
    printf("both GPUs at once, %s: dev0 %.2f GB/s, dev1 %.2f GB/s\n", dir ? "host->GPU" : "GPU->host", sz / w[0].us * 1e-3, sz / w[1].us * 1e-3); }
  { pthread_t t[2]; w[0].dir = 0; w[1].dir = 1; for (int g = 0; g < 2; g++) { w[g].reps = 50; pthread_create(&t[g], 0, run, &w[g]); }
    for (int g = 0; g < 2; g++) pthread_join(t[g], 0);
    printf("opposite directions at once (dev0 GPU->host, dev1 host->GPU): %.2f / %.2f GB/s\n", sz / w[0].us * 1e-3, sz / w[1].us * 1e-3); }
  return 0; }
