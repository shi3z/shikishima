// Tiled, pipelined GPU0 -> host -> GPU1 (and GPU1 -> host -> GPU0) relay of R rows x 9216 B with Level Zero events: chunk i is copied to the host, the host waits for
// that chunk's event (bounded), then submits the host -> other-GPU copy of the chunk while the next chunk is still in flight.  Reports wall time per tile size.
// build: cc -O2 l0tile.c -o l0tile -lze_loader
#include <level_zero/ze_api.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#define CK(x) do { ze_result_t r_ = (x); if (r_) { fprintf(stderr, "%d %s -> 0x%x\n", __LINE__, #x, r_); exit(2); } } while (0)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec * 1e-3; }
static ze_context_handle_t ctx;
#define MAXC 64
typedef struct { ze_device_handle_t d; ze_command_list_handle_t cl; ze_event_pool_handle_t pool; ze_event_handle_t ev[MAXC]; void *buf; } G;
static void init(G *g, ze_device_handle_t d, size_t n) {
  g->d = d; ze_command_queue_desc_t qd = {ZE_STRUCTURE_TYPE_COMMAND_QUEUE_DESC, 0, 0, 0, 0, ZE_COMMAND_QUEUE_MODE_ASYNCHRONOUS, ZE_COMMAND_QUEUE_PRIORITY_NORMAL};
  CK(zeCommandListCreateImmediate(ctx, d, &qd, &g->cl));
  ze_event_pool_desc_t pd = {ZE_STRUCTURE_TYPE_EVENT_POOL_DESC, 0, ZE_EVENT_POOL_FLAG_HOST_VISIBLE, MAXC}; CK(zeEventPoolCreate(ctx, &pd, 1, &d, &g->pool));
  for (int i = 0; i < MAXC; i++) { ze_event_desc_t ed = {ZE_STRUCTURE_TYPE_EVENT_DESC, 0, (uint32_t)i, ZE_EVENT_SCOPE_FLAG_HOST, ZE_EVENT_SCOPE_FLAG_HOST}; CK(zeEventCreate(g->pool, &ed, &g->ev[i])); }
  ze_device_mem_alloc_desc_t dd = {ZE_STRUCTURE_TYPE_DEVICE_MEM_ALLOC_DESC}; CK(zeMemAllocDevice(ctx, &dd, n, 64, d, &g->buf));
}
static void W(ze_event_handle_t e) { if (zeEventHostSynchronize(e, 2000000000ull)) { fprintf(stderr, "timeout\n"); exit(3); } }
// relay rows [0,R) from src to dst in tiles of `tile` rows; returns wall us
static double relay(G *src, G *dst, void *host, int R, int tile) {
  const size_t RB = 9216; int nt = (R + tile - 1) / tile; if (nt > MAXC) nt = MAXC;
  for (int i = 0; i < nt; i++) { CK(zeEventHostReset(src->ev[i])); CK(zeEventHostReset(dst->ev[i])); }
  double t0 = now();
  for (int i = 0; i < nt; i++) { size_t o = (size_t)i * tile * RB, n = (size_t)(i + 1 == nt ? R - i * tile : tile) * RB; CK(zeCommandListAppendMemoryCopy(src->cl, (char *)host + o, (char *)src->buf + o, n, src->ev[i], 0, NULL)); }
  for (int i = 0; i < nt; i++) { size_t o = (size_t)i * tile * RB, n = (size_t)(i + 1 == nt ? R - i * tile : tile) * RB; W(src->ev[i]); CK(zeCommandListAppendMemoryCopy(dst->cl, (char *)dst->buf + o, (char *)host + o, n, dst->ev[i], 0, NULL)); }
  for (int i = 0; i < nt; i++) W(dst->ev[i]);
  return now() - t0;
}
int main(void) {
  CK(zeInit(0)); uint32_t nd = 1; ze_driver_handle_t drv; CK(zeDriverGet(&nd, &drv)); ze_device_handle_t dev[4]; uint32_t n = 4; CK(zeDeviceGet(drv, &n, dev));
  ze_context_desc_t cd = {ZE_STRUCTURE_TYPE_CONTEXT_DESC}; CK(zeContextCreate(drv, &cd, &ctx));
  size_t mb = 256 * 9216; G g[2]; init(&g[0], dev[0], mb); init(&g[1], dev[1], mb); void *host; ze_host_mem_alloc_desc_t hd = {ZE_STRUCTURE_TYPE_HOST_MEM_ALLOC_DESC}; CK(zeMemAllocHost(ctx, &hd, mb, 64, &host));
  printf("# rows | tile rows | GPU0->GPU1 wall us | GPU1->GPU0 wall us   (rows of 9216 B, median of 100)\n");
  int rows[] = {16, 32, 64, 128}, tiles[] = {1, 2, 4, 8, 16, 32, 64, 128};
  for (int ri = 0; ri < 4; ri++) for (int ti = 0; ti < 8; ti++) {
    int R = rows[ri], tl = tiles[ti]; if (tl > R) continue; if ((R + tl - 1) / tl > MAXC) continue;
    double a[100], b[100]; for (int i = -5; i < 100; i++) { double x = relay(&g[0], &g[1], host, R, tl), y = relay(&g[1], &g[0], host, R, tl); if (i >= 0) { a[i] = x; b[i] = y; } }
    for (int p = 0; p < 100; p++) for (int q = p + 1; q < 100; q++) { if (a[q] < a[p]) { double t = a[p]; a[p] = a[q]; a[q] = t; } if (b[q] < b[p]) { double t = b[p]; b[p] = b[q]; b[q] = t; } }
    printf("%5d | %5d | %8.1f | %8.1f\n", R, tl, a[50], b[50]); fflush(stdout);
  }
  return 0; }
