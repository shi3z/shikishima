// xik.cpp — XeInkling: Inkling-2-Mini inference kernels for the Intel Arc Pro B60.
//
// Semantics follow the validated pure-torch reference (ref/reference.py):
// every place where the reference rounds to bf16 is rounded here too, so the
// engine can be compared against it layer by layer.
//
// All activations are fp32 buffers; "bf16-valued" means the value was rounded
// to bf16 precision (rbf) exactly where the reference casts to bfloat16.
#include <sycl/sycl.hpp>
#include <sycl/ext/oneapi/experimental/prefetch.hpp>
#include <sycl/ext/intel/esimd.hpp>
#include <sycl/ext/intel/experimental/esimd/math.hpp>
#include <sycl/ext/oneapi/backend/level_zero.hpp>
#include <level_zero/ze_api.h>
#include <cstdio>
#include <functional>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <typeinfo>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <array>
#include <atomic>
#include <variant>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <random>
#include <sycl/ext/intel/math.hpp>
#include "xik.h"

using namespace sycl;
namespace es = sycl::ext::intel::esimd;

namespace {

// ---- two-GPU mode (XIK_MGPU=1): both B60 in one SYCL context (host USM mailboxes visible to both); the second device is driven by a worker thread
// (tl_dev = 1), so every thread_local buffer exists once per device.
inline thread_local int tl_dev = 0;
static bool mgpu_on() { static const bool v = getenv("XIK_MGPU") && atoi(getenv("XIK_MGPU")) != 0; return v; }
static std::vector<sycl::device> &mg_devs() {
  static std::vector<sycl::device> d = [] { std::vector<sycl::device> r; for (auto &x : sycl::device::get_devices(sycl::info::device_type::gpu)) if (x.get_backend() == sycl::backend::ext_oneapi_level_zero) r.push_back(x); return r; }();
  return d;
}
static sycl::context &mg_ctx() { static sycl::context c(mg_devs()); return c; }
// XIK_DEVINFO=1: count every SYCL queue the library creates (main QW queues and the XIK_AWPF side queues) and every submission to a
// side queue; reported with the device / context / queue native handles by devinfo_report() (after finalize and at exit).
static std::atomic<int> g_nq_main{0}, g_nq_side{0};
static std::atomic<long> g_nsub_side{0};
static sycl::queue qw_make() {
  g_nq_main++;
  sycl::property_list pl = getenv("XIK_PROFILE") ? sycl::property_list{sycl::property::queue::in_order{}, sycl::property::queue::enable_profiling{}} : sycl::property_list{sycl::property::queue::in_order{}};
  if (!mgpu_on()) return sycl::queue{sycl::gpu_selector_v, pl};
  if (mg_devs().size() < 2) throw std::runtime_error("XIK_MGPU=1 needs two Level Zero GPUs (ONEAPI_DEVICE_SELECTOR=level_zero:*)");
  return sycl::queue{mg_ctx(), mg_devs()[tl_dev], pl};
}
// In-order queue wrapper: optionally keeps every kernel's event (GPU timestamps) under a phase tag.
struct QW {
  queue q = qw_make();
  bool rec = false;
  int tag = 0;
  std::vector<std::pair<int, event>> evs;
  std::vector<const char *> names;  // kernel lambda type name of each recorded event (encodes the launching function), for the timeline dump
  operator queue &() { return q; }
  template <class... A> static const char *last_name(A &&...a) { const char *n = ""; ((n = typeid(a).name()), ...); return n; }
  template <class... A> event parallel_for(A &&...a) { const char *n = rec ? last_name(a...) : ""; event e = q.parallel_for(std::forward<A>(a)...); if (rec) { evs.push_back({tag, e}); names.push_back(n); } return e; }
  template <class... A> event submit(A &&...a) { const char *n = rec ? last_name(a...) : ""; event e = q.submit(std::forward<A>(a)...); if (rec) { evs.push_back({tag, e}); names.push_back(n); } return e; }
  template <class... A> event single_task(A &&...a) { event e = q.single_task(std::forward<A>(a)...); if (rec) { evs.push_back({tag, e}); names.push_back("single_task"); } return e; }
  template <class... A> event memcpy(A &&...a) { event e = q.memcpy(std::forward<A>(a)...); if (rec) { evs.push_back({tag, e}); names.push_back("memcpy"); } return e; }
  template <class... A> event memset(A &&...a) { event e = q.memset(std::forward<A>(a)...); if (rec) { evs.push_back({tag, e}); names.push_back("memset"); } return e; }
  void wait() { q.wait(); }
  device get_device() { return q.get_device(); }
};

// ---------------------------------------------------------------- constants
constexpr int D = 2304, NLAYER = 24, NH = 24, NKV = 8, HD = 128, DREL = 16;
constexpr int EXT = 1024, WIN = 1024, KC = 4, NE = 128, TOPK = 8, FI = 1152;
constexpr int VOCAB = 201024, VOCAB_U = 200058;
constexpr int QD = NH * HD, KVD = NKV * HD, RD = NH * DREL;
constexpr int CORE0 = 6, CORE1 = 18, NCORE = 12, NPASS = 3, BLK = 6, RANK = 64;
constexpr int NSLOT = NLAYER + (NPASS - 1) * NCORE;  // 48
constexpr int RING = 2048;                           // local KV ring (>= WIN + max_tokens)
constexpr int CAPR = 1024;  // drafter hidden-state ring (>= pending backlog + widest verify; was 256)
constexpr int KSMAX = 8, KS_FP4 = 2, DFF_ = 9216;
constexpr float EPS = 1e-6f, QK_CLIP = 22.627416997969522f, REL_CLIP = 8.0f;
constexpr float GATE_CAP = 4.0f, UP_CAP = 25.0f, FINAL_CAP = 30.0f, ROUTE_SCALE = 8.0f;

thread_local std::string g_err;
size_t g_alloc_total = 0;
bool is_local(int l) { return !(l == 5 || l == 11 || l == 17 || l == 23); }
bool is_mxfp8(int l) { return l >= 20; }
int slot_of(int layer, int pass) { return pass == 0 ? layer : NLAYER + (pass - 1) * NCORE + (layer - CORE0); }

// ------------------------------------------------------------ device helpers
inline float bf2f(uint16_t b) { return sycl::bit_cast<float>((uint32_t)b << 16); }
inline float rbf(float x) {  // round-to-nearest-even to bf16 precision, kept as float
  uint32_t u = sycl::bit_cast<uint32_t>(x);
  u += 0x7FFFu + ((u >> 16) & 1u);
  return sycl::bit_cast<float>(u & 0xFFFF0000u);
}
inline float e4m3(uint32_t b) {  // fp8 e4m3fn -> float
  uint32_t s = (b >> 7) & 1, e = (b >> 3) & 0xF, m = b & 7;
  float v = e ? sycl::bit_cast<float>(((e + 120u) << 23) | (m << 20)) : (float)m * (1.0f / 512.0f);
  return s ? -v : v;
}
inline float e2m1(uint32_t n) {  // fp4 e2m1 -> float
  uint32_t s = (n >> 3) & 1, e = (n >> 1) & 3, m = n & 1;
  float v = e ? sycl::bit_cast<float>(((e + 126u) << 23) | (m << 22)) : (float)m * 0.5f;
  return s ? -v : v;
}
inline float softcap(float x, float c) { return sycl::tanh(x / c) * c; }
inline float sigmoidf(float x) { return 1.0f / (1.0f + sycl::exp(-x)); }

struct Buf {
  void *base = nullptr;  // allocation start when p was shifted (XIK_WOFF), else null
  void *p = nullptr;
  size_t bytes = 0;
  int dtype = 0;
};

struct LayerW {
  const uint16_t *wq, *wk, *wv, *wr, *sink, *gate_attn, *wo, *q_clip, *rel_clip, *rel_proj;
  const uint16_t *k_conv, *v_conv;                // local: [C,1,4]
  const uint16_t *k_static, *k_dynw, *v_static, *v_dynw;  // global
  const uint16_t *attn_conv, *mlp_conv;
  const uint16_t *attn_norm, *q_norm, *k_norm, *v_norm, *mlp_norm;
  const uint16_t *router;
  const float *router_bias;
  const uint16_t *ctl_down[4], *ctl_gain[4], *ctl_forget[4];  // attn,k,v,mlp
  const uint8_t *w13, *w13_s, *w2, *w2_s;
  const float *w13_amax, *w2_amax, *w13_den, *w2_den;
  bool w3_13 = false, w3_2 = false;  // experts stored as W3A16 (XIK_W3)
  bool w3p = false;                  // ... in the planar layout, consumed by native u2 x s8 DPAS (XIK_W3P)
};

}  // namespace

struct MgBox { uint32_t *flag; float *data; };  // host USM: flag[role * 16] = sequence number, flag[48 + role] = timeouts; data[((parity * 2 + role) * TOPK + pair) * D]
struct xik_ctx {
  QW q;
  xik_ctx *peer = nullptr;  // two-GPU mode: the mirror context on the second device (driven by the worker thread)
  int mg_role = -1;          // 0 / 1 in two-GPU mode
  MgBox *mg = nullptr;  // shared host-memory mailboxes
  uint32_t mg_seq = 0;
  int max_ctx = 0, max_tokens = 0;
  std::map<std::string, Buf> tensors;
  LayerW L[NLAYER];
  const uint16_t *embed = nullptr, *embed_norm = nullptr, *unembed = nullptr, *final_norm = nullptr;
  uint32_t *head_w4 = nullptr; uint16_t *head_s4 = nullptr;  // int4 output head (XIK_HEAD_W4): packed nibbles + fp16 group scales (see w4_gemv)
  const float *attnres_q[NLAYER - 1], *attnres_mlp[NLAYER], *attnres_out = nullptr, *xpass_q = nullptr, *xpass_kvq = nullptr;
  // state
  float *kcache[NSLOT], *vcache[NSLOT];
  bool kbf16 = false;  // K cache stored as bf16 bits (2 B) instead of fp32; lossless because every K value is already rounded to bf16 (rbf) before it is stored
  float *convst[NSLOT][2];  // ping-pong; each [3][KVD] k, [3][KVD] v, [3][D] attn, [3][D] mlp
  int cpar[NSLOT] = {0};
  bool defer = false;
  std::vector<int> seg_tag;
  float *sv_k[NSLOT], *sv_v[NSLOT], *sv_a[NSLOT], *sv_m[NSLOT];
  float *cap = nullptr;
  int cap_pos = 0, ing_pos = 0;  // hidden-state ring: rows written / rows already fed to the drafter
  int32_t *ecnt = nullptr, *elist = nullptr, *act_e = nullptr, *nact = nullptr, *desc = nullptr;
  int8_t *ahi = nullptr; uint8_t *alo = nullptr; float *asx = nullptr;  // INT8 path: activation planes + per-row scales
  int moe_cfg = -1;
  // ---- DSpark drafter
  bool has_dr = false;
  struct DL { const uint16_t *inln, *postln, *dfl, *qp, *kp, *vp, *kpc, *vpc, *op, *qn, *kn, *knc, *gp, *up, *dp; } dl[3];
  const uint16_t *d_fuse = nullptr, *d_norm = nullptr, *d_mask = nullptr, *mk_dfl = nullptr, *mk_hw = nullptr, *mk_hb = nullptr,
                 *mk_w1 = nullptr, *mk_rw = nullptr, *mk_rb = nullptr;
  uint16_t *foldW = nullptr, *foldB = nullptr;
  int8_t *foldW8 = nullptr; float *foldS = nullptr; float *argv_ = nullptr; int32_t *argi_ = nullptr; float *dconf = nullptr;  // XIK_MKQ: int8 copy of the draft-head fold weights (row scale), parallel argmax scratch
  float *d_alpha = nullptr;  // [4][4]
  float *dkc[3], *dvc[3];
  int dpos = 0;
  float *dx, *dres, *dsum, *dnorm, *dq, *dk, *dv, *dat, *dtmp, *dg, *du, *dact, *dctxn, *dkctx, *dvctx, *dbase, *dxf,
      *dmkin, *dmkctx, *dmkst, *dmkraw, *dmklat, *dlg, *dfrnn;
  int32_t *dtok;
  int pend_T = 0;
  float *pool[10];
  float *pairb3[3], *hid3[3], *cg3[3], *cf3[3];
  int pos = 0;
  // workspace (all [max_tokens, ...])
  float *stream, *mix[3], *msg[4], *in[3], *tmp0, *tmp1;
  float *qb, *kb, *vb, *rb, *sinkb, *gateb, *dynk, *dynv, *attn_o, *ao2, *hid, *pairb;
  float *gu, *act, *ypair, *gu_part, *yp_part; sycl::half *x16_in, *x16_act; int nks = 1; float *rep_dummy, *rwt, *logits, *moe_o, *convout, *scr;
  int32_t *ridx, *ids_d, *am_d, *dparams = nullptr;
  std::map<std::array<int, 4>, std::shared_ptr<sycl::ext::oneapi::experimental::command_graph<sycl::ext::oneapi::experimental::graph_state::executable>>> graphs;
  bool graph_failed = false;
  float *trace_dev = nullptr, *trace_host = nullptr;
  bool prof = false;
  double prof_us[16] = {0};
  std::chrono::steady_clock::time_point tprev;
};

// diagnostics: experts chosen per (layer, pass, position), filled only with XIK_DIAG_ROUTE
static thread_local std::map<std::array<int, 3>, std::array<int32_t, TOPK>> g_diag_route;
static thread_local float *g_top2 = nullptr;  // [max_tokens][2] top-1 / top-2 logits (XIK_TOP2)
// Execution mode of the pass being enqueued (set by do_forward):
//   Decode  - T == 1 plain step: the reference arithmetic (fused controller / router, fp16-expansion int4 GEMV)
//   Verify  - speculative verification (xik_verify, deferred commit), any T: EXACT mode, every token sees the Decode arithmetic bit for bit
//             (T > 1 controller k_ctl_fusedT, router_logits_T, fp16-expansion int4 projections; no activation quantisation, whatever T is)
//   Prefill - prompt passes: FAST mode by default (native u4 x s8 DPAS with int8 activations for T > 16, unfused controller / router);
//             XIK_PREFILL_EXACT=1 runs prefill in the exact mode too (to measure the precision difference of the fast prefill)
enum class XMode { Decode, Verify, Prefill };
static thread_local XMode g_mode = XMode::Decode;
static bool prefill_exact() { static const bool v = getenv("XIK_PREFILL_EXACT") && atoi(getenv("XIK_PREFILL_EXACT")) != 0; return v; }
static bool exact_mode() { return g_mode != XMode::Prefill || prefill_exact(); }

namespace {

#define SUBGROUP16 [[sycl::reqd_sub_group_size(16)]]

template <class T>
T *dalloc(xik_ctx *c, size_t n) {
  T *p = malloc_device<T>(n, c->q);
  if (!p) throw std::runtime_error("device alloc failed");
  g_alloc_total += n * sizeof(T);
  c->q.memset(p, 0, n * sizeof(T));
  return p;
}

void phase(xik_ctx *c, int id) {
  if (!c->prof) return;
  c->q.wait();
  auto now = std::chrono::steady_clock::now();
  c->prof_us[id] += std::chrono::duration<double, std::micro>(now - c->tprev).count();
  c->tprev = now;
}

static bool lat_on() { static const bool v = getenv("XIK_LAT") && atoi(getenv("XIK_LAT")); return v; }
// --------------------------------------------------------------- GEMV (bf16)
// Y[t][row] = sum_k W[row][k] * X[t][k]; one sub-group (16 lanes) handles R rows
// and TB tokens, so every x element is loaded once per R rows.
template <int R, int TB>
void gemv_bf16_t(queue &q, const uint16_t *W, const float *X, int ldx, float *Y, int ldy, int rows, int K,
                 int T, bool round_out) {
  int nsg = rows / R;
  int wg = 128;
  int nwg = (nsg * 16 + wg - 1) / wg;
  const bool lat = lat_on();
  q.parallel_for(nd_range<1>(nwg * wg, wg), [=](nd_item<1> it) SUBGROUP16 {
    auto sg = it.get_sub_group();
    int lane = sg.get_local_linear_id();
    int row0 = (int)(it.get_global_linear_id() / 16) * R;
    if (row0 >= rows) return;
    float acc[R][TB];
    for (int r = 0; r < R; r++)
      for (int t = 0; t < TB; t++) acc[r][t] = 0.f;
    if (lat && TB == 1 && R == 4) {
      // same per-lane accumulation order as the plain loop below; U iterations' loads are issued together
      constexpr int U = 3;
      for (int kb = lane; kb < K / 8; kb += 16 * U) {
        vec<float, 4> xa[U], xb[U];
        vec<uint32_t, 4> wv[U][R];
#pragma unroll
        for (int j = 0; j < U; j++) {
          int k8 = kb + 16 * j;
          if (k8 < K / 8) {
            xa[j] = *reinterpret_cast<const vec<float, 4> *>(X + k8 * 8);
            xb[j] = *reinterpret_cast<const vec<float, 4> *>(X + k8 * 8 + 4);
#pragma unroll
            for (int r = 0; r < R; r++) wv[j][r] = *reinterpret_cast<const vec<uint32_t, 4> *>(W + (size_t)(row0 + r) * K + k8 * 8);
          }
        }
#pragma unroll
        for (int j = 0; j < U; j++) {
          int k8 = kb + 16 * j;
          if (k8 < K / 8) {
            float xv0[8];
            for (int i = 0; i < 4; i++) { xv0[i] = xa[j][i]; xv0[4 + i] = xb[j][i]; }
#pragma unroll
            for (int r = 0; r < R; r++) {
              float wf[8];
              for (int i = 0; i < 4; i++) {
                wf[2 * i] = sycl::bit_cast<float>(wv[j][r][i] << 16);
                wf[2 * i + 1] = sycl::bit_cast<float>(wv[j][r][i] & 0xFFFF0000u);
              }
              for (int i = 0; i < 8; i++) acc[r][0] += wf[i] * xv0[i];
            }
          }
        }
      }
    }
    else
    for (int k8 = lane; k8 < K / 8; k8 += 16) {
      float xv[TB][8];
      for (int t = 0; t < TB; t++) {
        if (t < T) {
          vec<float, 4> a = *reinterpret_cast<const vec<float, 4> *>(X + (size_t)t * ldx + k8 * 8);
          vec<float, 4> b = *reinterpret_cast<const vec<float, 4> *>(X + (size_t)t * ldx + k8 * 8 + 4);
          for (int i = 0; i < 4; i++) { xv[t][i] = a[i]; xv[t][4 + i] = b[i]; }
        } else {
          for (int i = 0; i < 8; i++) xv[t][i] = 0.f;
        }
      }
      for (int r = 0; r < R; r++) {
        vec<uint32_t, 4> w = *reinterpret_cast<const vec<uint32_t, 4> *>(W + (size_t)(row0 + r) * K + k8 * 8);
        float wf[8];
        for (int i = 0; i < 4; i++) {
          wf[2 * i] = sycl::bit_cast<float>(w[i] << 16);
          wf[2 * i + 1] = sycl::bit_cast<float>(w[i] & 0xFFFF0000u);
        }
        for (int t = 0; t < TB; t++)
          for (int i = 0; i < 8; i++) acc[r][t] += wf[i] * xv[t][i];
      }
    }
    for (int r = 0; r < R; r++)
      for (int t = 0; t < TB; t++) {
        float s = reduce_over_group(sg, acc[r][t], plus<float>());
        if (lane == 0 && t < T) Y[(size_t)t * ldy + row0 + r] = round_out ? rbf(s) : s;
      }
  });
}

// Timing-only ablation (WRONG NUMBERS, benchmark only): XIK_ABL bitmask removes whole kernel groups so the remaining step time bounds what any
// fusion of that group could save.  1 loop controllers, 2 attention-residual mixes, 4 norms, 8 short convs, 16 MoE glue (cvt/act/combine; k_group stays so
// the expert descriptors are valid), 32 router gemv, 64 q/r clip + kv store, 128 synthetic routing (use it in EVERY ablation run so the expert access pattern is identical).
static int abl_mask() { static const int v = getenv("XIK_ABL") ? atoi(getenv("XIK_ABL")) : 0; return v; }
static int expert_lws() { static const int v = getenv("XIK_LWS") ? atoi(getenv("XIK_LWS")) : 16; return v; }  // work-group size of the expert kernels (16 = default); smaller groups spread 1152 threads more evenly over the Xe cores
// One sub-group per (row, token): the same per-lane accumulation order and the same sub-group reduction as gemv_bf16_t (bit-identical results for every T),
// but rows * T sub-groups instead of rows / 4 (the 512-thread launch used 32 hardware threads: 57 us at T = 8).  XIK_RGV=0 restores the old launch.
static void gemv_bf16_rs(xik_ctx *c, const uint16_t *W, const float *X, int ldx, float *Y, int ldy, int rows, int K, int T, bool round_out) {
  const int nsg = rows * T, wg = 128, nwg = (nsg * 16 + wg - 1) / wg;
  c->q.parallel_for(nd_range<1>((size_t)nwg * wg, wg), [=](nd_item<1> it) SUBGROUP16 {
    auto sg = it.get_sub_group();
    const int lane = sg.get_local_linear_id();
    const int g = (int)(it.get_global_linear_id() / 16);
    if (g >= nsg) return;
    const int t = g / rows, row = g % rows;
    float acc = 0.f;
    for (int k8 = lane; k8 < K / 8; k8 += 16) {
      vec<float, 4> a = *reinterpret_cast<const vec<float, 4> *>(X + (size_t)t * ldx + k8 * 8);
      vec<float, 4> b = *reinterpret_cast<const vec<float, 4> *>(X + (size_t)t * ldx + k8 * 8 + 4);
      vec<uint32_t, 4> w = *reinterpret_cast<const vec<uint32_t, 4> *>(W + (size_t)row * K + k8 * 8);
      float xv[8], wf[8];
      for (int i = 0; i < 4; i++) { xv[i] = a[i]; xv[4 + i] = b[i]; wf[2 * i] = sycl::bit_cast<float>(w[i] << 16); wf[2 * i + 1] = sycl::bit_cast<float>(w[i] & 0xFFFF0000u); }
      for (int i = 0; i < 8; i++) acc += wf[i] * xv[i];
    }
    float r = reduce_over_group(sg, acc, plus<float>());
    if (lane == 0) Y[(size_t)t * ldy + row] = round_out ? rbf(r) : r;
  });
}
void gemv_bf16_old(xik_ctx *c, const uint16_t *W, const float *X, int ldx, float *Y, int ldy, int rows, int K, int T,
               bool round_out) {
  if (abl_mask() & 32) return;
  static const bool rgv = !getenv("XIK_RGV") || atoi(getenv("XIK_RGV")) != 0;
  if (rgv) return gemv_bf16_rs(c, W, X, ldx, Y, ldy, rows, K, T, round_out);
  for (int t0 = 0; t0 < T; t0 += 8) {
    int n = std::min(8, T - t0);
    const float *x = X + (size_t)t0 * ldx;
    float *y = Y + (size_t)t0 * ldy;
    if (n == 1) gemv_bf16_t<4, 1>(c->q, W, x, ldx, y, ldy, rows, K, n, round_out);
    else if (n == 2) gemv_bf16_t<4, 2>(c->q, W, x, ldx, y, ldy, rows, K, n, round_out);
    else if (n <= 4) gemv_bf16_t<4, 4>(c->q, W, x, ldx, y, ldy, rows, K, n, round_out);
    else gemv_bf16_t<4, 8>(c->q, W, x, ldx, y, ldy, rows, K, n, round_out);
  }
}

// ================================================================ dense bf16 DPAS path
// Dense weights are repacked once into DPAS B-operand tiles:  Wt[rb16][kt16][r=8][n=16] dwords,
// dword (r, n) = bf16 pair (row rb*16+n, k = kt*16 + 2r, 2r+1).  One DPAS (repeat R) multiplies one tile
// with R tokens, so all tokens of a pass share a single read of the weights.
constexpr int KSD_DEFAULT = 16;  // K-split threads per work-group (reduced through SLM); per call site, see DArgs::ksd

void k_repack_bf16(xik_ctx *c, const uint16_t *raw, uint32_t *dst, int rows, int rows_pad, int K) {
  int nkt = K / 16;
  size_t items = (size_t)rows_pad * K / 2;
  c->q.parallel_for(range<1>(items), [=](id<1> id) {
    size_t i = id[0];
    int row = (int)(i / (K / 2)), kp = (int)(i % (K / 2));
    int kt = kp / 8, r = kp % 8, rb = row / 16, n = row % 16;
    uint32_t v = row < rows ? *reinterpret_cast<const uint32_t *>(raw + (size_t)row * K + 2 * kp) : 0u;
    dst[(((size_t)rb * nkt + kt) * 8 + r) * 16 + n] = v;
  });
}

inline uint32_t f2e4m3(float v) {  // round to nearest even, saturating at 448
  uint32_t sgn = v < 0.f ? 0x80u : 0u;
  float x = sycl::fabs(v);
  if (x >= 448.f) return sgn | 0x7Eu;
  if (x < 0.015625f) {  // subnormal range: m * 2^-9
    float m = sycl::rint(x * 512.f);
    return sgn | (uint32_t)m;  // m == 8 is exactly the smallest normal (e=1, m=0)
  }
  uint32_t bits = sycl::bit_cast<uint32_t>(x);
  int e = (int)((bits >> 23) & 0xFF) - 127;
  float mant = x * sycl::bit_cast<float>((uint32_t)(127 - e) << 23);  // x / 2^e in [1, 2)
  int m = (int)sycl::rint((mant - 1.0f) * 8.0f);
  if (m == 8) { m = 0; e++; }
  int e4 = e + 7;
  if (e4 > 15 || (e4 == 15 && m > 6)) return sgn | 0x7Eu;
  return sgn | ((uint32_t)e4 << 3) | (uint32_t)m;
}
// per-row scale = max|w| / 448, then FP8 tiles: dst[(rb*nkt + kt)*4 + q][n]
void k_quant_fp8(xik_ctx *c, const uint16_t *raw, uint32_t *dst, float *scale, int rows, int rows_pad, int K) {
  c->q.parallel_for(nd_range<1>((size_t)rows_pad * 256, 256), [=](nd_item<1> it) {
    int row = it.get_group(0), l = it.get_local_id(0);
    float mx = 0.f;
    if (row < rows)
      for (int k = l; k < K; k += 256) mx = sycl::fmax(mx, sycl::fabs(bf2f(raw[(size_t)row * K + k])));
    mx = reduce_over_group(it.get_group(), mx, maximum<float>());
    if (l == 0) scale[row] = mx > 0.f ? mx / 448.0f : 1.0f;
  });
  int nkt = K / 16;
  c->q.parallel_for(range<1>((size_t)rows_pad * nkt * 4), [=](id<1> id) {
    size_t i = id[0];
    int q = (int)(i % 4);
    size_t t = i / 4;
    int kt = (int)(t % nkt), row = (int)(t / nkt);
    int rb = row / 16, n = row % 16;
    float inv = 1.0f / scale[row];
    uint32_t w = 0;
    if (row < rows) {
      const uint16_t *src = raw + (size_t)row * K + kt * 16 + 4 * q;
      uint32_t b0 = f2e4m3(bf2f(src[0]) * inv), b1 = f2e4m3(bf2f(src[1]) * inv), b2 = f2e4m3(bf2f(src[2]) * inv), b3 = f2e4m3(bf2f(src[3]) * inv);
      w = b0 | (b2 << 8) | (b1 << 16) | (b3 << 24);  // bytes: [k0, k2, k1, k3]
    }
    dst[(((size_t)rb * nkt + kt) * 4 + q) * 16 + n] = w;
  });
}

static thread_local std::map<const void *, const float *> g_fp8_scale;  // weight tile pointer -> per-row scales (FP8 mode)
// int4 (W4A16) copies of attention matrices (XIK_AW4): FP8 weight pointer -> {packed nibble tiles, per (16 rows, 64 K) group dword per lane: fp16 scale | fp16 (1024 + zero point) << 16}.
// Used for T <= 16 (decode, verify); prefill keeps the FP8 copy.
struct W4Alt { const uint32_t *w; const uint32_t *sz; size_t wb = 0, sb = 0; };
static thread_local std::map<const void *, W4Alt> g_w4alt;
// ---- cross-kernel L2 prefetch of routing-independent weights (XIK_PFX): the next kernel launched by a participating function takes (pointer, bytes) from
// g_pf and every work-item issues L2 prefetches of its share (fire-and-forget).  A kernel does not end before its prefetches arrive, so each kernel only gets
// what fits into its own duration.  Per layer the int4 attention weights are relocated into one contiguous block in use order (projections, then wo).
struct PfSlot { const uint8_t *p = nullptr; size_t n = 0; };
static thread_local PfSlot g_pf;
static inline PfSlot take_pf() { PfSlot r = g_pf; g_pf = PfSlot{}; return r; }
#define PF_ISSUE(PF, GID, NWI) { for (size_t o_ = (size_t)(GID) * 64; o_ < (PF).n; o_ += (size_t)(NWI) * 64) sycl::ext::oneapi::experimental::prefetch((void *)((PF).p + o_), sycl::ext::oneapi::experimental::properties{sycl::ext::oneapi::experimental::prefetch_hint_L2}); }
struct AttnBlk { const uint8_t *base = nullptr; size_t bytes = 0, wo_off = 0; };
static thread_local AttnBlk g_ablk[24];
static thread_local bool g_ablk_built = false;
struct W4Seg { const uint32_t *W, *SZ; const float *X; float *Y; int rows, K, ldx, ldy, rnd, wg0; };
// int8 activations of the native path (separate from W4Seg: the fp16-expansion decode kernels do not carry these 24 bytes per segment in their arguments)
struct W4Aux { const int32_t *aq = nullptr; const float *as = nullptr; const int32_t *asum = nullptr; };
struct W4AuxArr { W4Aux v[8]; };
struct W4Args {
  W4Seg s[8]; int n = 0, total_wg = 0;
  void add(const W4Alt &w, const float *X, int ldx, float *Y, int ldy, int rows, int K, bool rnd) { s[n] = W4Seg{w.w, w.sz, X, Y, rows, K, ldx, ldy, (int)rnd, total_wg}; total_wg += (rows + 15) / 16; n++; }
};
static void w4z_run(xik_ctx *c, const W4Args &a, int T);
static bool w4n_on();
static bool w4n_use(int T);
struct DSeg {
  const uint32_t *Wt;
  const float *X;
  float *Y;
  int rows, K, ldx, ldy, round, wg0;  // (no stored row-block count: kernel arguments of 512 B and more launch measurably slower)
  const float *scale;  // non-null: FP8 e4m3 tiles with this per-row scale
};
struct DArgs {
  DSeg s[8];
  int n = 0, total_wg = 0;
  int ksd = KSD_DEFAULT;
  int cls = 0;  // use class for the per-use cache policy: 0 attention q/k/v/r/gate/sink, 1 loop controller, 2 attention O, 3 head
  void add(const uint16_t *W, const float *X, int ldx, float *Y, int ldy, int rows, int K, bool round) {
    int nrb = (rows + 15) / 16;
    auto it = g_fp8_scale.find(W);
    s[n] = DSeg{reinterpret_cast<const uint32_t *>(W), X, Y, rows, K, ldx, ldy, (int)round, total_wg, it == g_fp8_scale.end() ? nullptr : it->second};
    total_wg += nrb;
    n++;
  }
};
// LSC cache-control variants of a block load (diagnostic; P = 0 keeps the default encoding).
// 1: L1 uncached/L2 cached  2: L1 streaming/L2 cached  3: L1 cached/L2 cached  4: L1 uncached/L2 uncached  5: L1 streaming/L2 uncached
// 6: L1 cached/L2 uncached  7: L1 read_invalidate/L2 cached  8: same as 7 (legal L1/L2 pairs on this API: {uc,ca,st}x{uc,ca}, ri+ca)
template <int P, int N>
ESIMD_INLINE es::simd<uint32_t, N> ldp(const uint32_t *p) {
  using namespace es;
  if constexpr (P == 0) return block_load<uint32_t, N>(p);
  else if constexpr (P == 1) return block_load<uint32_t, N>(p, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::cached>, alignment<16>});
  else if constexpr (P == 2) return block_load<uint32_t, N>(p, properties{cache_hint_L1<cache_hint::streaming>, cache_hint_L2<cache_hint::cached>, alignment<16>});
  else if constexpr (P == 3) return block_load<uint32_t, N>(p, properties{cache_hint_L1<cache_hint::cached>, cache_hint_L2<cache_hint::cached>, alignment<16>});
  else if constexpr (P == 4) return block_load<uint32_t, N>(p, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::uncached>, alignment<16>});
  else if constexpr (P == 5) return block_load<uint32_t, N>(p, properties{cache_hint_L1<cache_hint::streaming>, cache_hint_L2<cache_hint::uncached>, alignment<16>});
  else if constexpr (P == 6) return block_load<uint32_t, N>(p, properties{cache_hint_L1<cache_hint::cached>, cache_hint_L2<cache_hint::uncached>, alignment<16>});
  else if constexpr (P == 7) return block_load<uint32_t, N>(p, properties{cache_hint_L1<cache_hint::read_invalidate>, cache_hint_L2<cache_hint::cached>, alignment<16>});
  else return block_load<uint32_t, N>(p, properties{cache_hint_L1<cache_hint::read_invalidate>, cache_hint_L2<cache_hint::cached>, alignment<16>});
}
template <int R, int KSD, int AV, int PD = 0>
void dgemm_t(queue &q, const DArgs &a, int t0, int nt) {
  q.parallel_for(nd_range<1>((size_t)a.total_wg * KSD, KSD), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    slm_init<KSD * 16 * R * 4>();
    int wg = it.get_group(0), tid = it.get_local_id(0);
    DSeg sd = a.s[0];  // constant indices (see w4z_r)
#pragma unroll
    for (int i_ = 1; i_ < 8; i_++) if (i_ < a.n && wg >= a.s[i_].wg0) sd = a.s[i_];
    int rb = wg - sd.wg0;
    int nkt = sd.K / 16;
    int per = (nkt + KSD - 1) / KSD;
    int k0 = tid * per, k1 = k0 + per < nkt ? k0 + per : nkt;
    simd<float, 16 * R> acc = 0.f;
    const bool fp8 = sd.scale != nullptr;
    const uint32_t *wp = sd.Wt + (size_t)rb * nkt * (fp8 ? 64 : 128);
    const float *xr[R];
#pragma unroll
    for (int r = 0; r < R; r++) xr[r] = sd.X + (size_t)(t0 + (r < nt ? r : 0)) * sd.ldx;
    if (k0 < k1 && fp8 && AV == 3) {
      // synthetic ceiling: identical weight loads (one 256 B tile per step), no unpack, no DPAS, no x; a running sum keeps the loads alive
      const uint32_t *p = wp + (size_t)k0 * 64;
      simd<uint32_t, 64> sum = 0;
      for (int kt = k0; kt < k1; kt++, p += 64) {
        simd<uint32_t, 64> v;
        v.copy_from(p);
        sum ^= v;
      }
      simd<uint32_t, 16> g = sum.template select<16, 1>(0) ^ sum.template select<16, 1>(16) ^ sum.template select<16, 1>(32) ^ sum.template select<16, 1>(48);
      simd<float, 16> f = g.template bit_cast_view<float>();
      for (int r = 0; r < R; r++) acc.template select<16, 1>(16 * r) = f;
    } else if (k0 < k1 && fp8 && (AV == 4 || AV == 5)) {
      // synthetic, same bytes as AV==3 but 4 tiles (1 KB) per step: AV==4 one 2D block load (64 B wide x 16 rows),
      // AV==5 one 1D block load of 1 KB (control for the bytes in flight); tail tiles by 1D loads
      const uint32_t *base = sd.Wt;
      simd<uint32_t, 256> sum = 0;
      simd<uint32_t, 64> sum1 = 0;
      size_t t_first = (size_t)rb * nkt + k0;      // first tile (256 B) of this thread in the whole weight array
      int kt = k0;
      for (; kt + 4 <= k1; kt += 4) {
        simd<uint32_t, 256> v;
        if (AV == 4) {
          // surface: all weights as rows of 64 B; row y = 4 consecutive dwords-of-16 -> tile t covers rows 4t..4t+3
          v = sycl::ext::intel::experimental::esimd::lsc_load_2d<uint32_t, 16, 16, 1, false, false>(
              base, 63u, (unsigned)(((sd.rows + 15) / 16) * nkt * 4 - 1), 63u, 0, (int)((t_first + (kt - k0)) * 4));
        } else {
          v.copy_from(base + (t_first + (kt - k0)) * 64);
        }
        sum ^= v;
      }
      for (; kt < k1; kt++) {
        simd<uint32_t, 64> v;
        v.copy_from(base + (t_first + (kt - k0)) * 64);
        sum1 ^= v;
      }
      // every lane of every loaded block must feed the result, else the compiler narrows the loads
      simd<uint32_t, 16> f16 = sum1.template select<16, 1>(0) ^ sum1.template select<16, 1>(16) ^ sum1.template select<16, 1>(32) ^ sum1.template select<16, 1>(48);
#pragma unroll
      for (int i = 0; i < 16; i++) f16 ^= sum.template select<16, 1>(16 * i);
      simd<float, 16> f = f16.template bit_cast_view<float>();
      for (int r = 0; r < R; r++) acc.template select<16, 1>(16 * r) = f;
    } else if (k0 < k1 && fp8 && AV == 6) {
      // real kernel, U tiles loaded per step (one 1 KB block load = 4 x 256 B sends issued back to back), the next group is
      // issued before the current group is unpacked.  DPAS order and accumulator are unchanged (k ascending), so results are identical.
      constexpr int U = 4;
      const uint32_t *p = wp + (size_t)k0 * 64;
      const float *xp[R];
#pragma unroll
      for (int r = 0; r < R; r++) xp[r] = xr[r] + k0 * 16;
      simd<uint32_t, 64 * U> bq, bqn;
      int kt = k0;
      int nfull = (k1 - k0) / U * U;
      if (nfull > 0) bq.copy_from(p);
      for (; kt < k0 + nfull; kt += U) {
        if (kt + 2 * U <= k0 + nfull) bqn.copy_from(p + (size_t)(kt + U - k0) * 64);
#pragma unroll
        for (int u = 0; u < U; u++) {
          simd<int32_t, 8 * R> av;
#pragma unroll
          for (int r = 0; r < R; r++) {
            simd<float, 16> xv;
            xv.copy_from(xp[r] + (kt + u) * 16 - k0 * 16);
            simd<sycl::half, 16> xh = xv;
            av.template select<8, 1>(8 * r) = xh.template bit_cast_view<int32_t>();
          }
          simd<uint32_t, 128> B;
#pragma unroll
          for (int q = 0; q < 4; q++) {
            simd<uint32_t, 16> xq = bq.template select<16, 1>(64 * u + 16 * q);
            simd<uint32_t, 16> m0 = xq & 0x00FF00FFu, m1 = (xq >> 8) & 0x00FF00FFu;
            B.template select<16, 1>(16 * (2 * q)) = ((m0 & 0x007F007Fu) << 7) | ((m0 & 0x00800080u) << 8);
            B.template select<16, 1>(16 * (2 * q + 1)) = ((m1 & 0x007F007Fu) << 7) | ((m1 & 0x00800080u) << 8);
          }
          simd<int32_t, 128> bi = B.template bit_cast_view<int32_t>();
          acc = xmx::dpas<8, R, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16,
                          xmx::dpas_argument_type::fp16>(acc, bi, av);
        }
        bq = bqn;
      }
      for (; kt < k1; kt++) {  // tail tiles (fewer than U), one at a time
        simd<uint32_t, 64> bt;
        bt.copy_from(wp + (size_t)kt * 64);
        simd<int32_t, 8 * R> av;
#pragma unroll
        for (int r = 0; r < R; r++) {
          simd<float, 16> xv;
          xv.copy_from(xr[r] + kt * 16);
          simd<sycl::half, 16> xh = xv;
          av.template select<8, 1>(8 * r) = xh.template bit_cast_view<int32_t>();
        }
        simd<uint32_t, 128> B;
#pragma unroll
        for (int q = 0; q < 4; q++) {
          simd<uint32_t, 16> xq = bt.template select<16, 1>(16 * q);
          simd<uint32_t, 16> m0 = xq & 0x00FF00FFu, m1 = (xq >> 8) & 0x00FF00FFu;
          B.template select<16, 1>(16 * (2 * q)) = ((m0 & 0x007F007Fu) << 7) | ((m0 & 0x00800080u) << 8);
          B.template select<16, 1>(16 * (2 * q + 1)) = ((m1 & 0x007F007Fu) << 7) | ((m1 & 0x00800080u) << 8);
        }
        simd<int32_t, 128> bi = B.template bit_cast_view<int32_t>();
        acc = xmx::dpas<8, R, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16,
                        xmx::dpas_argument_type::fp16>(acc, bi, av);
      }
    } else if (k0 < k1 && fp8 && AV >= 1) {
      // B / C: base addresses fixed before the loop, the loop only adds constants
      const uint32_t *p = wp + (size_t)k0 * 64;
      const float *xp[R];
#pragma unroll
      for (int r = 0; r < R; r++) xp[r] = xr[r] + k0 * 16;
      simd<uint32_t, 64> bq, bqn;
      bq.copy_from(p);
      for (int kt = k0; kt < k1; kt++) {
        p += 64;
        if (kt + 1 < k1) bqn.copy_from(p);
        simd<int32_t, 8 * R> av;
#pragma unroll
        for (int r = 0; r < R; r++) {
          simd<float, 16> xv;
          xv.copy_from(xp[r]);
          if (AV == 2) xp[r] += 16; else xp[r] = xr[r] + (kt + 1) * 16;
          simd<sycl::half, 16> xh = xv;
          av.template select<8, 1>(8 * r) = xh.template bit_cast_view<int32_t>();
        }
        simd<uint32_t, 128> B;
#pragma unroll
        for (int q = 0; q < 4; q++) {
          simd<uint32_t, 16> xq = bq.template select<16, 1>(16 * q);
          simd<uint32_t, 16> m0 = xq & 0x00FF00FFu, m1 = (xq >> 8) & 0x00FF00FFu;
          B.template select<16, 1>(16 * (2 * q)) = ((m0 & 0x007F007Fu) << 7) | ((m0 & 0x00800080u) << 8);
          B.template select<16, 1>(16 * (2 * q + 1)) = ((m1 & 0x007F007Fu) << 7) | ((m1 & 0x00800080u) << 8);
        }
        simd<int32_t, 128> bi = B.template bit_cast_view<int32_t>();
        acc = xmx::dpas<8, R, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16,
                        xmx::dpas_argument_type::fp16>(acc, bi, av);
        bq = bqn;
      }
    } else if (k0 < k1 && fp8) {
      // FP8 e4m3 weights: 256 B per 16x16 tile; bytes of dword (q, n) = elements [4q, 4q+2, 4q+1, 4q+3] of row n.
      // (b & 0x7f) << 7 | (b & 0x80) << 8 is the fp16 bit pattern of value * 2^-8 (exact, also for subnormals).
      simd<uint32_t, 64> bq, bqn;
      bq = ldp<PD, 64>(wp + (size_t)k0 * 64);
      for (int kt = k0; kt < k1; kt++) {
        if (kt + 1 < k1) bqn = ldp<PD, 64>(wp + (size_t)(kt + 1) * 64);
        simd<int32_t, 8 * R> av;
#pragma unroll
        for (int r = 0; r < R; r++) {
          simd<float, 16> xv;
          xv.copy_from(xr[r] + kt * 16);
          simd<sycl::half, 16> xh = xv;
          av.template select<8, 1>(8 * r) = xh.template bit_cast_view<int32_t>();
        }
        simd<uint32_t, 128> B;
#pragma unroll
        for (int q = 0; q < 4; q++) {
          simd<uint32_t, 16> xq = bq.template select<16, 1>(16 * q);
          simd<uint32_t, 16> m0 = xq & 0x00FF00FFu, m1 = (xq >> 8) & 0x00FF00FFu;
          B.template select<16, 1>(16 * (2 * q)) = ((m0 & 0x007F007Fu) << 7) | ((m0 & 0x00800080u) << 8);
          B.template select<16, 1>(16 * (2 * q + 1)) = ((m1 & 0x007F007Fu) << 7) | ((m1 & 0x00800080u) << 8);
        }
        simd<int32_t, 128> bi = B.template bit_cast_view<int32_t>();
        acc = xmx::dpas<8, R, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16,
                        xmx::dpas_argument_type::fp16>(acc, bi, av);
        bq = bqn;
      }
    } else if (k0 < k1 && fp8) {
      // FP8 e4m3 weights: 256 B per 16x16 tile; bytes of dword (q, n) = elements [4q, 4q+2, 4q+1, 4q+3] of row n.
      // (b & 0x7f) << 7 | (b & 0x80) << 8 is the fp16 bit pattern of value * 2^-8 (exact, also for subnormals).
      simd<uint32_t, 64> bq, bqn;
      bq = ldp<PD, 64>(wp + (size_t)k0 * 64);
      for (int kt = k0; kt < k1; kt++) {
        if (kt + 1 < k1) bqn = ldp<PD, 64>(wp + (size_t)(kt + 1) * 64);
        simd<int32_t, 8 * R> av;
#pragma unroll
        for (int r = 0; r < R; r++) {
          simd<float, 16> xv;
          xv.copy_from(xr[r] + kt * 16);
          simd<sycl::half, 16> xh = xv;
          av.template select<8, 1>(8 * r) = xh.template bit_cast_view<int32_t>();
        }
        simd<uint32_t, 128> B;
#pragma unroll
        for (int q = 0; q < 4; q++) {
          simd<uint32_t, 16> xq = bq.template select<16, 1>(16 * q);
          simd<uint32_t, 16> m0 = xq & 0x00FF00FFu, m1 = (xq >> 8) & 0x00FF00FFu;
          B.template select<16, 1>(16 * (2 * q)) = ((m0 & 0x007F007Fu) << 7) | ((m0 & 0x00800080u) << 8);
          B.template select<16, 1>(16 * (2 * q + 1)) = ((m1 & 0x007F007Fu) << 7) | ((m1 & 0x00800080u) << 8);
        }
        simd<int32_t, 128> bi = B.template bit_cast_view<int32_t>();
        acc = xmx::dpas<8, R, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16,
                        xmx::dpas_argument_type::fp16>(acc, bi, av);
        bq = bqn;
      }
    } else if (k0 < k1) {
      simd<uint32_t, 128> bcur, bnext;
      {
        simd<uint32_t, 64> t0v, t1v;
        t0v.copy_from(wp + (size_t)k0 * 128);
        t1v.copy_from(wp + (size_t)k0 * 128 + 64);
        bcur.template select<64, 1>(0) = t0v;
        bcur.template select<64, 1>(64) = t1v;
      }
      for (int kt = k0; kt < k1; kt++) {
        if (kt + 1 < k1) {
          simd<uint32_t, 64> t0v, t1v;
          t0v.copy_from(wp + (size_t)(kt + 1) * 128);
          t1v.copy_from(wp + (size_t)(kt + 1) * 128 + 64);
          bnext.template select<64, 1>(0) = t0v;
          bnext.template select<64, 1>(64) = t1v;
        }
        simd<int32_t, 8 * R> av;
#pragma unroll
        for (int r = 0; r < R; r++) {
          simd<float, 16> xv;
          xv.copy_from(xr[r] + kt * 16);
          simd<uint32_t, 16> xb = xv.template bit_cast_view<uint32_t>();
          simd<uint32_t, 8> ev = xb.template select<8, 2>(0), od = xb.template select<8, 2>(1);
          simd<uint32_t, 8> pk = (ev >> 16) | (od & 0xFFFF0000u);
          av.template select<8, 1>(8 * r) = pk.template bit_cast_view<int32_t>();
        }
        simd<int32_t, 128> bi = bcur.template bit_cast_view<int32_t>();
        acc = xmx::dpas<8, R, float, float, int32_t, int32_t, xmx::dpas_argument_type::bf16,
                        xmx::dpas_argument_type::bf16>(acc, bi, av);
        bcur = bnext;
      }
    }
    slm_block_store<float, 16 * R>(tid * 16 * R * 4, acc);
    barrier();
    if (tid == 0) {
      simd<float, 16 * R> sum = slm_block_load<float, 16 * R>(0);
#pragma unroll
      for (int j = 1; j < KSD; j++) sum += slm_block_load<float, 16 * R>(j * 16 * R * 4);
      if (fp8) {
        simd<float, 16> sv;
        sv.copy_from(sd.scale + rb * 16);
        sv *= 256.0f;
#pragma unroll
        for (int r = 0; r < R; r++) sum.template select<16, 1>(16 * r) *= sv;
      }
      if (sd.round) {
        simd<uint32_t, 16 * R> u = sum.template bit_cast_view<uint32_t>();
        u += 0x7FFFu + ((u >> 16) & 1u);
        u &= 0xFFFF0000u;
        sum = u.template bit_cast_view<float>();
      }
#pragma unroll
      for (int r = 0; r < R; r++) {
        if (r < nt) {
          float *yp = sd.Y + (size_t)(t0 + r) * sd.ldy + rb * 16;
          simd<float, 16> o = sum.template select<16, 1>(16 * r);
          if (rb * 16 + 16 <= sd.rows) o.copy_to(yp);
          else
            for (int n = 0; n < 16; n++)
              if (rb * 16 + n < sd.rows) yp[n] = o[n];
        }
      }
    }
  });
}
static int dg_addr() { static const int v = getenv("XIK_ADDR") ? atoi(getenv("XIK_ADDR")) : 0; return v; }
template <int KSD, int AV, int PD = 0>
static void dgemm_k(xik_ctx *c, const DArgs &a, int T) {
  for (int t0 = 0; t0 < T; t0 += 8) {
    int n = std::min(8, T - t0);
    if (n == 1) dgemm_t<1, KSD, AV, PD>(c->q, a, t0, n);
    else if (n == 2) dgemm_t<2, KSD, AV, PD>(c->q, a, t0, n);
    else if (n <= 4) dgemm_t<4, KSD, AV, PD>(c->q, a, t0, n);
    else dgemm_t<8, KSD, AV, PD>(c->q, a, t0, n);
  }
}
template <int AV, int PD = 0>
static void dgemm_av(xik_ctx *c, const DArgs &a, int T) {
  if (a.ksd == 8) dgemm_k<8, AV, PD>(c, a, T);
  else if (a.ksd == 32) dgemm_k<32, AV, PD>(c, a, T);
  else dgemm_k<16, AV, PD>(c, a, T);
}
static int dg_pol(int cls) {
  // default: attention q/k/v/r/gate/sink, attention O and head use L1-streaming + L2-uncached weight loads (policy 5), the loop
  // controller keeps the default encoding; XIK_DENSE_POL=n sets every class, XIK_POL_ATT/CTL/O/HEAD one class
  static const bool have_all = getenv("XIK_DENSE_POL") != nullptr;
  static const int all = have_all ? atoi(getenv("XIK_DENSE_POL")) : 0;
  auto pick = [&](const char *name, int dflt) { return getenv(name) ? atoi(getenv(name)) : (have_all ? all : dflt); };
  static const int v[4] = {pick("XIK_POL_ATT", 5), pick("XIK_POL_CTL", 0), pick("XIK_POL_O", 5), pick("XIK_POL_HEAD", 5)};
  return v[cls & 3];
}
void dgemm(xik_ctx *c, const DArgs &a, int T) {
  switch (dg_addr()) {
    case 1: return dgemm_av<1>(c, a, T);
    case 2: return dgemm_av<2>(c, a, T);
    case 3: return dgemm_av<3>(c, a, T);
    case 4: return dgemm_av<4>(c, a, T);
    case 5: return dgemm_av<5>(c, a, T);
    case 6: return dgemm_av<6>(c, a, T);
    default:
      switch (dg_pol(a.cls)) {  // cache-control variants of the weight loads (FP8 path only; see ldp)
        case 1: return dgemm_av<0, 1>(c, a, T);
        case 2: return dgemm_av<0, 2>(c, a, T);
        case 3: return dgemm_av<0, 3>(c, a, T);
        case 5: return dgemm_av<0, 5>(c, a, T);
        case 6: return dgemm_av<0, 6>(c, a, T);
        default: return dgemm_av<0>(c, a, T);
      }
  }
}

// ------------------------------------------------- multi-matrix GEMV (one launch)
struct GSeg {
  const uint16_t *W;
  const float *X;
  float *Y;
  int rows, K, ldx, ldy, sg0, round, ldw;
};
struct GArgs {
  GSeg s[8];
  int n = 0, total_sg = 0;
  int cls = 0;  // per-use cache-policy class, see DArgs::cls
  void add(const uint16_t *W, const float *X, int ldx, float *Y, int ldy, int rows, int K, bool round, int ldw = 0) {
    s[n] = GSeg{W, X, Y, rows, K, ldx, ldy, total_sg, (int)round, ldw ? ldw : K};
    total_sg += rows / 4;
    n++;
  }
};
template <int TB>
void gemv_multi_t(queue &q, const GArgs &a, int t0, int nt) {
  int wg = 128;
  int nwg = (a.total_sg * 16 + wg - 1) / wg;
  q.parallel_for(nd_range<1>(nwg * wg, wg), [=](nd_item<1> it) SUBGROUP16 {
    auto sg = it.get_sub_group();
    int lane = sg.get_local_linear_id();
    int gsg = (int)(it.get_global_linear_id() / 16);
    if (gsg >= a.total_sg) return;
    int si = 0;
    while (si + 1 < a.n && gsg >= a.s[si + 1].sg0) si++;
    const GSeg &sd = a.s[si];
    int row0 = (gsg - sd.sg0) * 4;
    int K = sd.K;
    float acc[4][TB];
    for (int r = 0; r < 4; r++)
      for (int t = 0; t < TB; t++) acc[r][t] = 0.f;
    for (int k8 = lane; k8 < K / 8; k8 += 16) {
      float xv[TB][8];
      for (int t = 0; t < TB; t++) {
        if (t < nt) {
          const float *xp = sd.X + (size_t)(t0 + t) * sd.ldx + k8 * 8;
          vec<float, 4> x0 = *reinterpret_cast<const vec<float, 4> *>(xp);
          vec<float, 4> x1 = *reinterpret_cast<const vec<float, 4> *>(xp + 4);
          for (int i = 0; i < 4; i++) { xv[t][i] = x0[i]; xv[t][4 + i] = x1[i]; }
        } else {
          for (int i = 0; i < 8; i++) xv[t][i] = 0.f;
        }
      }
      for (int r = 0; r < 4; r++) {
        vec<uint32_t, 4> w = *reinterpret_cast<const vec<uint32_t, 4> *>(sd.W + (size_t)(row0 + r) * sd.ldw + k8 * 8);
        float wf[8];
        for (int i = 0; i < 4; i++) {
          wf[2 * i] = sycl::bit_cast<float>(w[i] << 16);
          wf[2 * i + 1] = sycl::bit_cast<float>(w[i] & 0xFFFF0000u);
        }
        for (int t = 0; t < TB; t++)
          for (int i = 0; i < 8; i++) acc[r][t] += wf[i] * xv[t][i];
      }
    }
    for (int r = 0; r < 4; r++)
      for (int t = 0; t < TB; t++) {
        float s = reduce_over_group(sg, acc[r][t], plus<float>());
        if (lane == 0 && t < nt) sd.Y[(size_t)(t0 + t) * sd.ldy + row0 + r] = sd.round ? rbf(s) : s;
      }
  });
}
void gemv_multi_old(xik_ctx *c, const GArgs &a, int T) {
  for (int t0 = 0; t0 < T; t0 += 8) {
    int n = std::min(8, T - t0);
    if (n == 1) gemv_multi_t<1>(c->q, a, t0, n);
    else if (n == 2) gemv_multi_t<2>(c->q, a, t0, n);
    else if (n <= 4) gemv_multi_t<4>(c->q, a, t0, n);
    else gemv_multi_t<8>(c->q, a, t0, n);
  }
}

void gemv_multi(xik_ctx *c, const GArgs &a, int T) {
  bool old = false;
  for (int i = 0; i < a.n; i++) old |= a.s[i].ldw != a.s[i].K;
  if (old) return gemv_multi_old(c, a, T);
  DArgs d;
  static const int ksd_proj = getenv("XIK_KSD_PROJ") ? atoi(getenv("XIK_KSD_PROJ")) : KSD_DEFAULT;
  d.ksd = ksd_proj;
  d.cls = a.cls;
  W4Args wa;
  for (int i = 0; i < a.n; i++) {
    auto alt = (T <= (w4n_on() ? 1024 : 16) && !g_w4alt.empty()) ? g_w4alt.find(a.s[i].W) : g_w4alt.end();
    if (alt != g_w4alt.end()) wa.add(alt->second, a.s[i].X, a.s[i].ldx, a.s[i].Y, a.s[i].ldy, a.s[i].rows, a.s[i].K, a.s[i].round);
    else d.add(a.s[i].W, a.s[i].X, a.s[i].ldx, a.s[i].Y, a.s[i].ldy, a.s[i].rows, a.s[i].K, a.s[i].round);
  }
  if (d.n) dgemm(c, d, T);
  if (wa.n) w4z_run(c, wa, T);
}
void gemv_bf16(xik_ctx *c, const uint16_t *W, const float *X, int ldx, float *Y, int ldy, int rows, int K, int T,
               bool round_out, int ksd = KSD_DEFAULT, int cls = 0) {
  if (T <= (w4n_on() ? 1024 : 16) && !g_w4alt.empty()) {
    auto alt = g_w4alt.find(W);
    if (alt != g_w4alt.end()) {
      W4Args wa; wa.add(alt->second, X, ldx, Y, ldy, rows, K, round_out);
      return w4z_run(c, wa, T);
    }
  }
  DArgs d;
  d.ksd = ksd;
  d.cls = cls;
  d.add(W, X, ldx, Y, ldy, rows, K, round_out);
  dgemm(c, d, T);
}


// ----------------------------------------------------------- expert GEMV
// pairs p = t*8+k.  w13: x row = p/8; w2: x row = p.  Output row p.
// FP4 (NVFP4): 16-element blocks, e4m3 scales, per-expert amax/den.
template <bool W13>
void expert_fp4(xik_ctx *c, const LayerW &lw, const float *X, int ldx, float *Y, int ldy, const int32_t *ridx,
                int npairs, int rows, int K) {
  constexpr int R = 4;
  const uint8_t *Wd = W13 ? lw.w13 : lw.w2;
  const uint8_t *Sc = W13 ? lw.w13_s : lw.w2_s;
  const float *amax = W13 ? lw.w13_amax : lw.w2_amax;
  const float *den = W13 ? lw.w13_den : lw.w2_den;
  int sgs_per_pair = rows / R;
  size_t total_sg = (size_t)npairs * sgs_per_pair;
  int wg = 128;
  size_t nwg = (total_sg * 16 + wg - 1) / wg;
  c->q.parallel_for(nd_range<1>(nwg * wg, wg), [=](nd_item<1> it) SUBGROUP16 {
    auto sg = it.get_sub_group();
    int lane = sg.get_local_linear_id();
    size_t gsg = it.get_global_linear_id() / 16;
    if (gsg >= total_sg) return;
    int p = (int)(gsg / sgs_per_pair);
    int row0 = (int)(gsg % sgs_per_pair) * R;
    int e = ridx[p];
    const float *x = X + (size_t)(W13 ? p / TOPK : p) * ldx;
    size_t wrow = (size_t)K / 2, srow = (size_t)K / 16;
    const uint8_t *wb = Wd + (size_t)e * rows * wrow;
    const uint8_t *sb = Sc + (size_t)e * rows * srow;
    float acc[R] = {0, 0, 0, 0};
    for (int ch = lane; ch < K / 32; ch += 16) {  // chunk = 32 elements = 16 bytes + 2 scales
      float xv[32];
      for (int i = 0; i < 8; i++) {
        vec<float, 4> a = *reinterpret_cast<const vec<float, 4> *>(x + ch * 32 + i * 4);
        for (int j = 0; j < 4; j++) xv[i * 4 + j] = a[j];
      }
      for (int r = 0; r < R; r++) {
        vec<uint32_t, 4> w = *reinterpret_cast<const vec<uint32_t, 4> *>(wb + (size_t)(row0 + r) * wrow + ch * 16);
        uint16_t s2 = *reinterpret_cast<const uint16_t *>(sb + (size_t)(row0 + r) * srow + ch * 2);
        float s0 = e4m3(s2 & 0xFF), s1 = e4m3(s2 >> 8);
        float a0 = 0.f, a1 = 0.f;
        for (int wi = 0; wi < 4; wi++) {
          uint32_t u = w[wi];
          for (int b = 0; b < 4; b++) {
            uint32_t byte = (u >> (8 * b)) & 0xFF;
            int el = wi * 8 + b * 2;
            float v = e2m1(byte & 0xF) * xv[el] + e2m1(byte >> 4) * xv[el + 1];
            if (wi < 2) a0 += v; else a1 += v;
          }
        }
        acc[r] += a0 * s0 + a1 * s1;
      }
    }
    float g = amax[e] / den[0];
    for (int r = 0; r < R; r++) {
      float s = reduce_over_group(sg, acc[r], plus<float>());
      if (lane == 0) {
        float o = s * g;
        Y[(size_t)p * ldy + row0 + r] = W13 ? o : rbf(o);
      }
    }
  });
}

// MXFP8: e4m3 elements, ue8m0 scale per 32.
template <bool W13>
void expert_fp8(xik_ctx *c, const LayerW &lw, const float *X, int ldx, float *Y, int ldy, const int32_t *ridx,
                int npairs, int rows, int K) {
  constexpr int R = 4;
  const uint8_t *Wd = W13 ? lw.w13 : lw.w2;
  const uint8_t *Sc = W13 ? lw.w13_s : lw.w2_s;
  int sgs_per_pair = rows / R;
  size_t total_sg = (size_t)npairs * sgs_per_pair;
  int wg = 128;
  size_t nwg = (total_sg * 16 + wg - 1) / wg;
  c->q.parallel_for(nd_range<1>(nwg * wg, wg), [=](nd_item<1> it) SUBGROUP16 {
    auto sg = it.get_sub_group();
    int lane = sg.get_local_linear_id();
    size_t gsg = it.get_global_linear_id() / 16;
    if (gsg >= total_sg) return;
    int p = (int)(gsg / sgs_per_pair);
    int row0 = (int)(gsg % sgs_per_pair) * R;
    int e = ridx[p];
    const float *x = X + (size_t)(W13 ? p / TOPK : p) * ldx;
    size_t wrow = (size_t)K, srow = (size_t)K / 32;
    const uint8_t *wb = Wd + (size_t)e * rows * wrow;
    const uint8_t *sb = Sc + (size_t)e * rows * srow;
    float acc[R] = {0, 0, 0, 0};
    for (int ch = lane; ch < K / 32; ch += 16) {  // 32 bytes + 1 scale
      float xv[32];
      for (int i = 0; i < 8; i++) {
        vec<float, 4> a = *reinterpret_cast<const vec<float, 4> *>(x + ch * 32 + i * 4);
        for (int j = 0; j < 4; j++) xv[i * 4 + j] = a[j];
      }
      for (int r = 0; r < R; r++) {
        const uint8_t *wp = wb + (size_t)(row0 + r) * wrow + ch * 32;
        vec<uint32_t, 4> w0 = *reinterpret_cast<const vec<uint32_t, 4> *>(wp);
        vec<uint32_t, 4> w1 = *reinterpret_cast<const vec<uint32_t, 4> *>(wp + 16);
        uint32_t sb8 = sb[(size_t)(row0 + r) * srow + ch];
        float sc = sycl::bit_cast<float>(sb8 << 23);
        float a = 0.f;
        for (int wi = 0; wi < 4; wi++)
          for (int b = 0; b < 4; b++) {
            a += e4m3((w0[wi] >> (8 * b)) & 0xFF) * xv[wi * 4 + b];
            a += e4m3((w1[wi] >> (8 * b)) & 0xFF) * xv[16 + wi * 4 + b];
          }
        acc[r] += a * sc;
      }
    }
    for (int r = 0; r < R; r++) {
      float s = reduce_over_group(sg, acc[r], plus<float>());
      if (lane == 0) Y[(size_t)p * ldy + row0 + r] = W13 ? s : rbf(s);
    }
  });
}

// ================================================================ NVFP4 DPAS path
// Weights are repacked once at load into the order the kernel consumes:
//   Wp[e][rb16][st64][j=8][lane=16] dwords: lane n = row rb*16+n, j = 2*b + h = 8 nibbles
//   (K = st*64 + 16*b + 8*h ..), nibble pairs rearranged so that R >> (4*j) exposes
//   (even element, odd element) in the low nibbles of the two 16-bit halves.
//   Sp[e][rb][st][b=4][lane=16] bytes: the e4m3 block scales.
// A fp16 DPAS then multiplies  e2m1 * 2^-14  (payload bits 11:9, sign bit 15; exact,
// subnormal for e=0) with fp16 activations; the block scale is applied per 16 rows.
// Expert quality simulation (XIK_E3SIM): requantise an NVFP4 expert tensor (e2m1 x e4m3 group-16 scale) to INT3 / INT2 with group G (multiple of 16), writing the result back
// in NVFP4 form so the production kernels run it unchanged.  Integer levels -qmax-1..qmax (qmax = 3 for 3 bit, 1 for 2 bit) are all exact e2m1 values (0,1,2,3,4 -> codes 0,2,4,5,6), the
// group scale is rounded to e4m3 and replicated over the G/16 sub-groups.  Scale candidates: amax/qmax * (1 - 0.05 c), c = 0..NC-1 (squared-error search).  err[2*(e*rows+row)] = sum (w-q)^2, [+1] = sum w^2.
inline float e4m3_dec(uint32_t b) { uint32_t e = (b >> 3) & 15, m = b & 7; return e == 0 ? (float)m * (1.f / 512.f) : (1.f + (float)m * 0.125f) * sycl::ldexp(1.f, (int)e - 7); }
static void k_e3sim(xik_ctx *c, uint8_t *w, uint8_t *sc, int rows, int K, int G, int bits, int NC, float *err) {
  c->q.parallel_for(range<1>((size_t)NE * rows), [=](id<1> id) {
    const size_t row = id[0];
    uint8_t *wr = w + row * (K / 2); uint8_t *sr = sc + row * (K / 16);
    const float qm = bits == 3 ? 3.f : 1.f;
    static const float lv[8] = {0.f, 0.5f, 1.f, 1.5f, 2.f, 3.f, 4.f, 6.f};
    float eacc = 0.f, wacc = 0.f; float v[128];
    for (int g0 = 0; g0 < K; g0 += G) {
      float amax = 0.f;
      for (int i = 0; i < G; i++) {
        uint32_t byte = wr[(g0 + i) / 2]; uint32_t nib = (i & 1) ? (byte >> 4) : (byte & 15);
        float x = lv[nib & 7] * ((nib & 8) ? -1.f : 1.f) * e4m3_dec(sr[(g0 + i) / 16] & 0x7F);
        v[i] = x; amax = sycl::fmax(amax, sycl::fabs(x));
      }
      float best = 1e30f, bs = 0.f;
      for (int cd = 0; cd < NC; cd++) {
        float s = amax * (1.f - 0.05f * cd) / qm; if (s <= 0.f) break;
        uint32_t cb = 1; float bd = 1e30f;   // nearest e4m3 code (positive, 1..126)
        for (uint32_t k = 1; k < 127; k++) { float d = sycl::fabs(e4m3_dec(k) - s); if (d < bd) { bd = d; cb = k; } }
        float sq = e4m3_dec(cb), e2 = 0.f;
        for (int i = 0; i < G; i++) { float q = sycl::fmin(qm, sycl::fmax(-qm - 1.f, sycl::rint(v[i] / sq))); float d = v[i] - q * sq; e2 += d * d; }
        if (e2 < best) { best = e2; bs = sq; }
      }
      uint32_t sb = 0; if (bs > 0.f) { float bd = 1e30f; for (uint32_t k = 1; k < 127; k++) { float d = sycl::fabs(e4m3_dec(k) - bs); if (d < bd) { bd = d; sb = k; } } }
      for (int i = 0; i < G / 16; i++) sr[g0 / 16 + i] = (uint8_t)sb;
      for (int i = 0; i < G; i += 2) {
        uint32_t nb2[2];
        for (int j = 0; j < 2; j++) {
          float q = bs > 0.f ? sycl::fmin(qm, sycl::fmax(-qm - 1.f, sycl::rint(v[i + j] / bs))) : 0.f;
          float d = v[i + j] - q * bs; eacc += d * d; wacc += v[i + j] * v[i + j];
          int m = (int)sycl::fabs(q); uint32_t code = m == 0 ? 0u : m == 1 ? 2u : m == 2 ? 4u : m == 3 ? 5u : 6u;
          nb2[j] = code | (q < 0.f ? 8u : 0u);
        }
        wr[(g0 + i) / 2] = (uint8_t)(nb2[0] | (nb2[1] << 4));
      }
    }
    err[2 * row] = eacc; err[2 * row + 1] = wacc;
  });
}

void k_repack_fp4(xik_ctx *c, const uint8_t *raw, uint8_t *dst, const uint8_t *sraw, uint8_t *sdst, int rows, int K) {
  int nrb = rows / 16, nst = K / 64;
  size_t items = (size_t)NE * nrb * nst * 16;
  c->q.parallel_for(range<1>(items), [=](id<1> id) {
    size_t i = id[0];
    int n = (int)(i % 16);
    size_t t = i / 16;
    int st = (int)(t % nst);
    t /= nst;
    int rb = (int)(t % nrb);
    int e = (int)(t / nrb);
    size_t row = (size_t)e * rows + rb * 16 + n;
    uint32_t *wd = reinterpret_cast<uint32_t *>(dst) + (((size_t)e * nrb + rb) * nst + st) * 128;
    for (int j = 0; j < 8; j++) {
      int b = j / 2, h = j % 2;
      size_t kb = (size_t)st * 64 + b * 16 + h * 8;  // element index
      uint32_t w = *reinterpret_cast<const uint32_t *>(raw + row * (K / 2) + kb / 2);
      uint32_t R = 0;
      for (int q = 0; q < 4; q++) {
        uint32_t a = (w >> (8 * q)) & 0xF, bb = (w >> (8 * q + 4)) & 0xF;  // elements 2q, 2q+1
        R |= (a << (4 * q)) | (bb << (16 + 4 * q));
      }
      wd[j * 16 + n] = R;
    }
    uint8_t *sd = sdst + (((size_t)e * nrb + rb) * nst + st) * 64;
    for (int b = 0; b < 4; b++) sd[b * 16 + n] = sraw[row * (K / 16) + st * 4 + b];
  });
}

inline es::simd<uint32_t, 16> fp4_pair(es::simd<uint32_t, 16> y) {
  return ((y << 9) & 0x0E000E00u) | ((y << 12) & 0x80008000u);
}

// pairs p = t*8+k; W13: x row = p/8 (K = 2304), else x row = p (K = 1152).
// Each thread: (pair, 16-row block, K slice); partial sums go to Y[ks].
template <int KS>
void moe_fp4(xik_ctx *c, const uint8_t *Wp, const uint8_t *Sp, const sycl::half *X16, int ldx, bool w13,
             const float *amax, const float *den, const int32_t *ridx, int npairs, int rows, int K, float *Y,
             size_t ystride, int ldy) {
  int nrb = rows / 16, nst = K / 64, per = nst / KS;
  size_t nthreads = (size_t)npairs * nrb * KS;
  c->q.parallel_for(nd_range<1>(nthreads, 16), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    size_t gid = it.get_global_id(0);
    int ks = (int)(gid % KS);
    size_t r1 = gid / KS;
    int rb = (int)(r1 % nrb);
    int p = (int)(r1 / nrb);
    int e = ridx[p];
    const uint32_t *wp = reinterpret_cast<const uint32_t *>(Wp) + (((size_t)e * nrb + rb) * nst + ks * per) * 128;
    const uint8_t *sp = Sp + (((size_t)e * nrb + rb) * nst + ks * per) * 64;
    const sycl::half *xp = X16 + (size_t)(w13 ? p / TOPK : p) * ldx + (size_t)ks * per * 64;
    simd<float, 16> acc = 0.f;
    simd<uint32_t, 128> wcur, wnext;
    simd<uint8_t, 64> scur, snext;
    {
      simd<uint32_t, 64> t0, t1;
      t0.copy_from(wp);
      t1.copy_from(wp + 64);
      wcur.template select<64, 1>(0) = t0;
      wcur.template select<64, 1>(64) = t1;
    }
    scur.copy_from(sp);
    for (int s = 0; s < per; s++) {
      if (s + 1 < per) {
        simd<uint32_t, 64> t0, t1;
        t0.copy_from(wp + (s + 1) * 128);
        t1.copy_from(wp + (s + 1) * 128 + 64);
        wnext.template select<64, 1>(0) = t0;
        wnext.template select<64, 1>(64) = t1;
        snext.copy_from(sp + (s + 1) * 64);
      }
#pragma unroll
      for (int b = 0; b < 4; b++) {
        simd<uint32_t, 16> R0 = wcur.template select<16, 1>(32 * b), R1 = wcur.template select<16, 1>(32 * b + 16);
        simd<uint32_t, 128> B;
#pragma unroll
        for (int r = 0; r < 4; r++) {
          B.template select<16, 1>(16 * r) = fp4_pair(R0 >> (4 * r));
          B.template select<16, 1>(16 * (r + 4)) = fp4_pair(R1 >> (4 * r));
        }
        simd<int32_t, 8> a;
        a.copy_from(reinterpret_cast<const int32_t *>(xp + (size_t)s * 64 + b * 16));
        simd<float, 16> z = 0.f;
        simd<int32_t, 128> Bi = B.template bit_cast_view<int32_t>();
        simd<float, 16> res = xmx::dpas<8, 1, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16,
                                        xmx::dpas_argument_type::fp16>(z, Bi, a);
        simd<uint8_t, 16> s8 = scur.template select<16, 1>(16 * b);
        simd<uint32_t, 16> sb = convert<uint32_t>(s8);
        simd<uint32_t, 16> sbits = (sb & 0x7Fu) << 20;
        simd<float, 16> sc = sbits.template bit_cast_view<float>() * 1.329227995784916e36f;  // 2^120
        acc += res * sc;
      }
      wcur = wnext;
      scur = snext;
    }
    float g = amax[e] / den[0] * 16384.0f;  // undo the 2^-14 fp16 weight scale
    acc *= g;
    acc.copy_to(Y + (size_t)ks * ystride + (size_t)p * ldy + rb * 16);
  });
}

// group the (token, k) pairs by expert: ecnt[e], elist[e][..] = pair ids, act_e = compact list of active experts
void k_group(xik_ctx *c, int np, int maxper) {
  const int32_t *ridx = c->ridx;
  int32_t *ecnt = c->ecnt, *elist = c->elist, *act = c->act_e, *nact = c->nact, *desc = c->desc;
  int maxslots = std::min(NE, np);
  c->q.parallel_for(nd_range<1>(NE, NE), [=](nd_item<1> it) {
    int e = it.get_local_id(0);
    auto g = it.get_group();
    int cnt = 0;
    for (int p = 0; p < np; p++)
      if (ridx[p] == e) elist[(size_t)e * maxper + cnt++] = p;
    ecnt[e] = cnt;
    int flag = cnt > 0 ? 1 : 0;
    int pos = exclusive_scan_over_group(g, flag, plus<int>());
    if (flag) {
      act[pos] = e;
      int32_t *d = desc + pos * 16;
      d[0] = e;
      d[1] = cnt;
      for (int i = 0; i < 8; i++) d[2 + i] = elist[(size_t)e * maxper + (i < cnt ? i : 0)];
    }
    int tot = reduce_over_group(g, flag, plus<int>());
    if (e == 0) nact[0] = tot;
    for (int j = tot + e; j < maxslots; j += NE) desc[j * 16 + 1] = 0;
  });
}

// Expert-grouped NVFP4 GEMM: each thread streams one expert's 16-row block once and applies it to all
// tokens routed to that expert (DPAS repeat count R = number of tokens, <= 8 per pass).
// ---- v2: single descriptor load, aligned block loads for scales and x, NB-deep software pipeline.
//   per supertile (64 K x 16 rows): W 512 B (2 x 256 B), scales 64 B, x 128 B per token row.
template <int KS, int R, int NB, int PW = 0, int PS = 0, bool LEAN = false>
ESIMD_INLINE void moe_fp4_body(const uint32_t *wp, const uint32_t *sp, const sycl::half *X16, int ldx, bool w13,
                               const int32_t *ids, int cnt, int per, float g, float *Y, size_t ystride, int ldy, int rb,
                               int ks, int stage_in, uint64_t *tsq_in = nullptr) {
  using namespace es;
  // LEAN: production path with the benchmark-only stage switch and progress timestamps compiled out (identical arithmetic)
  const int stage = LEAN ? 4 : stage_in;
  uint64_t *const tsq = LEAN ? nullptr : tsq_in;
  simd<float, 16 * R> acc = 0.f;
  simd<uint32_t, 16> fold = 0;  // stage 1-3 (benchmark only): every loaded / unpacked lane feeds this
  const uint32_t *xr[R];
#pragma unroll
  for (int r = 0; r < R; r++) {
    int p = ids[r < cnt ? r : 0];
    xr[r] = reinterpret_cast<const uint32_t *>(X16 + (size_t)(w13 ? p / TOPK : p) * ldx + (size_t)ks * per * 64);
  }
  simd<uint32_t, 128> wb[NB];
  simd<uint32_t, 16> sb[NB];
  simd<uint32_t, 32 * R> xb[NB];
  auto load = [&](int u, int s) {
    simd<uint32_t, 64> t0 = ldp<PW, 64>(wp + (size_t)s * 128);
    simd<uint32_t, 64> t1 = ldp<PW, 64>(wp + (size_t)s * 128 + 64);
    wb[u].template select<64, 1>(0) = t0;
    wb[u].template select<64, 1>(64) = t1;
    sb[u] = ldp<PS, 16>(sp + (size_t)s * 16);
#pragma unroll
    for (int r = 0; r < R; r++) xb[u].template select<32, 1>(32 * r) = block_load<uint32_t, 32>(xr[r] + (size_t)s * 32);
  };
#pragma unroll
  for (int u = 0; u < NB; u++)
    if (u < per) load(u, u);
  for (int s0 = 0; s0 < per; s0 += NB) {
#pragma unroll
    for (int u = 0; u < NB; u++) {
      int s = s0 + u;
      if (s < per && stage == 1) {
        // load only: fold every dword that arrived
#pragma unroll
        for (int i = 0; i < 8; i++) fold ^= wb[u].template select<16, 1>(16 * i);
        fold ^= sb[u];
#pragma unroll
        for (int i = 0; i < 2 * R; i++) fold ^= xb[u].template select<16, 1>(16 * i);
        if (s + NB < per) load(u, s + NB);
      } else if (s < per) {
        simd<uint8_t, 64> s8 = sb[u].template bit_cast_view<uint8_t>();
#pragma unroll
        for (int b = 0; b < 4; b++) {
          simd<uint32_t, 16> R0 = wb[u].template select<16, 1>(32 * b), R1 = wb[u].template select<16, 1>(32 * b + 16);
          simd<uint32_t, 128> B;
#pragma unroll
          for (int r = 0; r < 4; r++) {
            B.template select<16, 1>(16 * r) = fp4_pair(R0 >> (4 * r));
            B.template select<16, 1>(16 * (r + 4)) = fp4_pair(R1 >> (4 * r));
          }
          if (stage == 2 || stage == 3) {
#pragma unroll
            for (int i = 0; i < 8; i++) fold ^= B.template select<16, 1>(16 * i);
            if (stage == 3) {
              simd<uint8_t, 16> sc8 = s8.template select<16, 1>(16 * b);
              simd<uint32_t, 16> sw = convert<uint32_t>(sc8);
              simd<uint32_t, 16> sbits = (sw & 0x7Fu) << 20;
              simd<float, 16> sc = sbits.template bit_cast_view<float>() * 1.329227995784916e36f;
              fold ^= sc.template bit_cast_view<uint32_t>();
            }
            continue;
          }
          simd<int32_t, 8 * R> a;
#pragma unroll
          for (int r = 0; r < R; r++) a.template select<8, 1>(8 * r) = xb[u].template select<8, 1>(32 * r + 8 * b).template bit_cast_view<int32_t>();
          simd<float, 16 * R> z = 0.f;
          simd<int32_t, 128> Bi = B.template bit_cast_view<int32_t>();
          simd<float, 16 * R> res = xmx::dpas<8, R, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16,
                                              xmx::dpas_argument_type::fp16>(z, Bi, a);
          simd<uint8_t, 16> sc8 = s8.template select<16, 1>(16 * b);
          simd<uint32_t, 16> sw = convert<uint32_t>(sc8);
          simd<uint32_t, 16> sbits = (sw & 0x7Fu) << 20;
          simd<float, 16> sc = sbits.template bit_cast_view<float>() * 1.329227995784916e36f;  // 2^120
#pragma unroll
          for (int r = 0; r < R; r++) acc.template select<16, 1>(16 * r) += res.template select<16, 1>(16 * r) * sc;
        }
        if (tsq && (s == 0 || s == per / 4 || s == per / 2 || s == (3 * per) / 4) &&
            sycl::bit_cast<uint32_t>((float)acc[0]) != 0x7fc12345u) {  // diagnostic: progress timestamps, ordered after tile s's data
          simd<uint64_t, 1> tv = es::rdtsc();
          tv.copy_to(tsq + (s == 0 ? 0 : s == per / 4 ? 1 : s == per / 2 ? 2 : 3));
        }
        if (s + NB < per) load(u, s + NB);
      }
    }
  }
  if (stage != 4) {
#pragma unroll
    for (int r = 0; r < R; r++) acc.template select<16, 1>(16 * r) = fold.template bit_cast_view<float>();
  }
#pragma unroll
  for (int r = 0; r < R; r++) {
    if (r < cnt) {
      simd<float, 16> o = acc.template select<16, 1>(16 * r) * g;
      o.copy_to(Y + (size_t)ks * ystride + (size_t)ids[r] * ldy + rb * 16);
    }
  }
}

uint64_t *g_ts = nullptr;  // diagnostic: per-thread start/end rdtsc of moe_fp4g (null = off)
template <int KS, int NB, int PW = 0, int PS = 0, bool LEAN = false, bool R1 = false>
void moe_fp4g_t(xik_ctx *c, const uint8_t *Wp, const uint8_t *Sp, const sycl::half *X16, int ldx, bool w13,
                const float *amax, const float *den, int maxper, int maxslots, int rows, int K, float *Y,
                size_t ystride, int ldy) {
  int nrb = rows / 16, nst = K / 64, per = nst / KS;
  const int32_t *desc = c->desc, *elist = c->elist;
  size_t nthreads = (size_t)maxslots * nrb * KS;
  static const int stage_s = getenv("XIK_FP4_STAGE") ? atoi(getenv("XIK_FP4_STAGE")) : 4;
  const int stage = LEAN ? 4 : stage_s;
  static const bool fastdiv_s = !getenv("XIK_NO_FASTDIV");
  const bool fastdiv = fastdiv_s;
  uint64_t *const ts = LEAN ? nullptr : g_ts;
  static const unsigned perm_m = getenv("XIK_PERM") ? (unsigned)atoi(getenv("XIK_PERM")) : 1;  // diagnostic: gid -> task bijection
  const unsigned pm = LEAN ? 1u : perm_m;
  c->q.parallel_for(nd_range<1>(nthreads, expert_lws()), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    size_t hw_gid = it.get_global_id(0);
    size_t gid = pm == 1 ? hw_gid : (hw_gid * pm) % (it.get_global_range(0));
    uint64_t t_start = ts ? es::rdtsc() : 0;
    uint64_t *const tsq = ts ? ts + 8 * hw_gid + 2 : nullptr;
    int ks = (int)(gid % KS);
    int rb, j;
    if (nrb == 144 && fastdiv) {  // constant divisor: multiply-shift instead of the emulated 64-bit division subroutine call
      uint32_t r1 = (uint32_t)gid / KS;
      rb = (int)(r1 % 144u);
      j = (int)(r1 / 144u);
    } else {
      size_t r1 = gid / KS;
      rb = (int)(r1 % nrb);
      j = (int)(r1 / nrb);
    }
    simd<int32_t, 16> d = block_load<int32_t, 16>(desc + j * 16);
    int cnt = d[1];
    if (tsq && cnt != 0x7fc12345) { simd<uint64_t, 1> tv = es::rdtsc(); tv.copy_to(tsq + 4); }  // diagnostic: descriptor arrived
    if (cnt <= 0) return;
    int e = d[0];
    const uint32_t *wp = reinterpret_cast<const uint32_t *>(Wp) + (((size_t)e * nrb + rb) * nst + ks * per) * 128;
    const uint32_t *sp = reinterpret_cast<const uint32_t *>(Sp) + (((size_t)e * nrb + rb) * nst + ks * per) * 16;
    float g = amax[e] / den[0] * 16384.0f;
    if (tsq && sycl::bit_cast<uint32_t>(g) != 0x7fc12345u) { simd<uint64_t, 1> tv = es::rdtsc(); tv.copy_to(tsq + 5); }  // diagnostic: amax/den arrived
    for (int g0 = 0; g0 < cnt; g0 += 8) {
      int n = cnt - g0 < 8 ? cnt - g0 : 8;
      int32_t ids[8];
      if (g0 == 0) {
#pragma unroll
        for (int r = 0; r < 8; r++) ids[r] = d[2 + r];
      } else {
        for (int r = 0; r < 8; r++) ids[r] = elist[(size_t)e * maxper + g0 + (r < n ? r : 0)];
      }
      if constexpr (R1) {  // T=1: every expert serves exactly one pair; the R=2/4/8 bodies are not instantiated (register pressure, code size)
        moe_fp4_body<KS, 1, NB, PW, PS, LEAN>(wp, sp, X16, ldx, w13, ids, n, per, g, Y, ystride, ldy, rb, ks, stage, tsq);
      } else {
        if (n <= 1) moe_fp4_body<KS, 1, NB, PW, PS, LEAN>(wp, sp, X16, ldx, w13, ids, n, per, g, Y, ystride, ldy, rb, ks, stage, tsq);
      else if (n <= 2) moe_fp4_body<KS, 2, NB, PW, PS, LEAN>(wp, sp, X16, ldx, w13, ids, n, per, g, Y, ystride, ldy, rb, ks, stage, tsq);
      else if (n <= 4) moe_fp4_body<KS, 4, NB, PW, PS, LEAN>(wp, sp, X16, ldx, w13, ids, n, per, g, Y, ystride, ldy, rb, ks, stage, tsq);
      else moe_fp4_body<KS, 8, (NB > 2 ? 2 : NB), PW, PS, LEAN>(wp, sp, X16, ldx, w13, ids, n, per, g, Y, ystride, ldy, rb, ks, stage, tsq);
      }
    }
    if (ts) {
      simd<uint64_t, 2> v;
      v[0] = t_start;
      v[1] = es::rdtsc();
      v.copy_to(ts + 8 * hw_gid);
    }
  });
}

// Dynamic-scheduling variant (XIK_DYN=P threads, default off): persistent threads pull (slot, row-block, K-chunk) tasks
// from an atomic counter, so a thread that runs slowly simply takes fewer tasks (the static kernel finishes at its
// slowest thread: per-thread end times spread 46..71 us for a 52 us ideal).  Numerics of each task are those of the
// static kernel with the same KS (fixed K-split, independent of which thread runs it).
uint32_t *g_dyn_cnt = nullptr;
template <int KS, int NB>
void moe_fp4g_dyn(xik_ctx *c, int P, const uint8_t *Wp, const uint8_t *Sp, const sycl::half *X16, int ldx, bool w13,
                  const float *amax, const float *den, int maxper, int maxslots, int rows, int K, float *Y,
                  size_t ystride, int ldy) {
  int nrb = rows / 16, nst = K / 64, per = nst / KS;
  const int32_t *desc = c->desc, *elist = c->elist;
  const uint32_t ntasks = (uint32_t)((size_t)maxslots * nrb * KS);
  if (!g_dyn_cnt) { g_dyn_cnt = sycl::malloc_device<uint32_t>(16, c->q.q); c->q.memset(g_dyn_cnt, 0, 64).wait(); }
  uint32_t *const cnt_p = g_dyn_cnt;
  const uint32_t nthr = (uint32_t)P;
  c->q.parallel_for(nd_range<1>(nthr, 16), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
#define XIK_FETCH() (atomic_update<atomic_op::inc, uint32_t, 1>(cnt_p, simd<uint32_t, 1>(0))[0])
    uint32_t next = XIK_FETCH();
    while (true) {
      uint32_t tk = next;
      if (tk >= ntasks) {
        if (tk == ntasks + nthr - 1) {  // last failing fetch of the last thread: reset for the next launch
          simd<uint32_t, 1> off = 0, z = 0;
          atomic_update<atomic_op::store, uint32_t, 1>(cnt_p, off, z);
        }
        break;
      }
      next = XIK_FETCH();
      int ks = (int)(tk % KS);
      size_t r1 = tk / KS;
      int rb = (int)(r1 % nrb);
      int j = (int)(r1 / nrb);
      simd<int32_t, 16> d = block_load<int32_t, 16>(desc + j * 16);
      int cnt = d[1];
      if (cnt <= 0) continue;
      int e = d[0];
      const uint32_t *wp = reinterpret_cast<const uint32_t *>(Wp) + (((size_t)e * nrb + rb) * nst + ks * per) * 128;
      const uint32_t *sp = reinterpret_cast<const uint32_t *>(Sp) + (((size_t)e * nrb + rb) * nst + ks * per) * 16;
      float g = amax[e] / den[0] * 16384.0f;
      for (int g0 = 0; g0 < cnt; g0 += 8) {
        int n = cnt - g0 < 8 ? cnt - g0 : 8;
        int32_t ids[8];
        if (g0 == 0) {
#pragma unroll
          for (int r = 0; r < 8; r++) ids[r] = d[2 + r];
        } else {
          for (int r = 0; r < 8; r++) ids[r] = elist[(size_t)e * maxper + g0 + (r < n ? r : 0)];
        }
        if (n <= 1) moe_fp4_body<KS, 1, NB>(wp, sp, X16, ldx, w13, ids, n, per, g, Y, ystride, ldy, rb, ks, 4);
        else if (n <= 2) moe_fp4_body<KS, 2, NB>(wp, sp, X16, ldx, w13, ids, n, per, g, Y, ystride, ldy, rb, ks, 4);
        else if (n <= 4) moe_fp4_body<KS, 4, NB>(wp, sp, X16, ldx, w13, ids, n, per, g, Y, ystride, ldy, rb, ks, 4);
        else moe_fp4_body<KS, 8, (NB > 2 ? 2 : NB)>(wp, sp, X16, ldx, w13, ids, n, per, g, Y, ystride, ldy, rb, ks, 4);
      }
    }
  });
}
int dyn_threads() { static const int v = getenv("XIK_DYN") ? atoi(getenv("XIK_DYN")) : 0; return v; }

// configurations: index -> (K split, pipeline depth). nks = K split (partial-sum buffers).
struct MoeCfg { int ks, nb; };
constexpr MoeCfg MOE_CFGS[] = {{2, 2}, {1, 2}, {4, 2}, {8, 2}, {2, 3}, {2, 4}, {4, 3}, {4, 4}};
constexpr int NMOE_CFG = 8;
// ---------------------------------------------------------------------------------------------------------------------------------
// W3A16 experts (XIK_W3=1): 3-bit codes (q - 4) with fp16 group-64 scales, pre-permuted DPAS layout (see w3_gemv / "FMT 3"): per 16-row block and 128 K one 768 B super-tile = 12 dwords x 16 lanes
// (3 x 256 B), 2 x 32 B... scales [e][rb][K/64][16] fp16.  The outer NVFP4 scale (amax / den) is folded into the fp16 scales, so outputs are natural dot products.
namespace w3m {
using namespace es;
ESIMD_INLINE simd<uint32_t, 16> pair_reg(int rho, const simd<uint32_t, 16> &a, const simd<uint32_t, 16> &b, const simd<uint32_t, 16> &c) {
  const uint32_t M = 0x64006400u;
  if (rho < 15) { const int i = rho / 5, j = rho % 5; const simd<uint32_t, 16> &d = i == 0 ? a : i == 1 ? b : c; return ((j == 0 ? d : (d >> (3 * j))) & 0x00070007u) | M; }
  return (((a >> 15) & 0x00010001u) | ((b >> 14) & 0x00020002u) | ((c >> 13) & 0x00040004u)) | M;
}
}  // namespace w3m
template <int R, int PW, int NB = 2, bool XP = (R <= 2)>
ESIMD_INLINE es::simd<float, 16 * R> moe_w3_body(const uint32_t *wp, const uint32_t *sp, const sycl::half *X16, int ldx, bool w13, const int32_t *ids, int cnt, int per, int kofs, size_t wst, size_t sst) {
  using namespace es;
  simd<float, 16 * R> acc = 0.f;
  const uint32_t *xr[R];
#pragma unroll
  for (int r = 0; r < R; r++) { int pp = ids[r < cnt ? r : 0]; xr[r] = reinterpret_cast<const uint32_t *>(X16 + (size_t)(w13 ? pp / TOPK : pp) * ldx + (size_t)kofs * 128); }
  constexpr bool XPRE = XP;  // default R <= 2; R >= 4: activations are loaded per 32-K group (register pressure: the T > 1 kernel holds all R bodies)
  simd<uint32_t, 192> wb[NB]; simd<uint32_t, 16> sb[NB]; simd<uint32_t, (XPRE ? 64 * R : 16)> xb[NB];
  auto load = [&](int u, int t) {
    simd<uint32_t, 64> t0 = ldp<PW, 64>(wp + (size_t)t * wst), t1 = ldp<PW, 64>(wp + (size_t)t * wst + 64), t2 = ldp<PW, 64>(wp + (size_t)t * wst + 128);
    wb[u].template select<64, 1>(0) = t0; wb[u].template select<64, 1>(64) = t1; wb[u].template select<64, 1>(128) = t2;
    sb[u] = ldp<0, 16>(sp + (size_t)t * sst);
    if constexpr (XPRE) {
#pragma unroll
      for (int r = 0; r < R; r++) xb[u].template select<64, 1>(64 * r) = block_load<uint32_t, 64>(xr[r] + (size_t)t * 64);
    }
  };
  // loads are issued at the START of the tile that precedes their use by NB - 1 tiles (early issue: the unpack ALU work of tiles t .. t+NB-2 runs under the SENDs in flight)
#pragma unroll
  for (int u = 0; u < NB - 1; u++) if (u < per) load(u, u);
  for (int t0 = 0; t0 < per; t0 += NB) {
#pragma unroll
    for (int u = 0; u < NB; u++) {
      const int t = t0 + u;
      if (t + NB - 1 < per) load((u + NB - 1) % NB, t + NB - 1);
      if (t < per) {
        simd<float, 16 * R> ag = 0.f;
#pragma unroll
        for (int g = 0; g < 4; g++) {
          simd<uint32_t, 16> a = wb[u].template select<16, 1>(48 * g), b = wb[u].template select<16, 1>(48 * g + 16), cc = wb[u].template select<16, 1>(48 * g + 32);
          simd<uint32_t, 256> B;
#pragma unroll
          for (int rho = 0; rho < 16; rho++) B.template select<16, 1>(16 * rho) = w3m::pair_reg(rho, a, b, cc);
          simd<sycl::half, 512> bh = B.template bit_cast_view<sycl::half>();
          bh -= (sycl::half)1028.0f;
          simd<int32_t, 256> bi = bh.template bit_cast_view<int32_t>();
#pragma unroll
          for (int s2 = 0; s2 < 2; s2++) {
            simd<int32_t, 8 * R> av;
            if constexpr (XPRE) {
#pragma unroll
              for (int r = 0; r < R; r++) av.template select<8, 1>(8 * r) = xb[u].template select<8, 1>(64 * r + 16 * g + 8 * s2).template bit_cast_view<int32_t>();
            } else {
#pragma unroll
              for (int r = 0; r < R; r++) av.template select<8, 1>(8 * r) = block_load<int32_t, 8>(reinterpret_cast<const int32_t *>(xr[r]) + (size_t)t * 64 + 16 * g + 8 * s2);
            }
            simd<float, 16 * R> z = 0.f;
            simd<int32_t, 128> bs = bi.template select<128, 1>(128 * s2);
            ag = xmx::dpas<8, R, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(((g & 1) == 0 && s2 == 0) ? z : ag, bs, av);
          }
          if (g & 1) {
            simd<sycl::half, 16> sh = sb[u].template select<8, 1>(8 * (g >> 1)).template bit_cast_view<sycl::half>();
            simd<float, 16> sf = sh;
#pragma unroll
            for (int r = 0; r < R; r++) acc.template select<16, 1>(16 * r) += ag.template select<16, 1>(16 * r) * sf;
          }
        }
      }
    }
  }
  return acc;
}
// reduce the KSD partial accumulators of a work-group (fixed order, thread 0 writes)
template <int R, int KSD>
ESIMD_INLINE void moe_w3_store(es::simd<float, 16 * R> acc, int tid, const int32_t *ids, int cnt, float *Y, size_t ystride, int ldy, int rb) {
  using namespace es;
  if constexpr (KSD > 1) {
    slm_block_store<float, 16 * R>(tid * 16 * R * 4, acc);
    barrier();
    if (tid != 0) { barrier(); return; }
    acc = slm_block_load<float, 16 * R>(0);
    for (int j = 1; j < KSD; j++) acc += slm_block_load<float, 16 * R>(j * 16 * R * 4);
    barrier();
  }
#pragma unroll
  for (int r = 0; r < R; r++)
    if (r < cnt) { simd<float, 16> o = acc.template select<16, 1>(16 * r); o.copy_to(Y + (size_t)ids[r] * ldy + rb * 16); }
}
// one work-group of KSD threads per (slot, 16-row block); each thread streams K/128/KSD tiles; K = 1 partial for the downstream kernels
template <bool R1, int KSD, int NB = 2, int RC = -1, bool XP8 = false, bool SB = false>
void moe_w3g_t(xik_ctx *c, const uint32_t *Wp, const uint32_t *Sp, const sycl::half *X16, int ldx, bool w13, int maxper, int maxslots, int rows, int K, float *Y, size_t ystride, int ldy) {
  const int nrb = rows / 16, ntile = K / 128, per = ntile / KSD;
  const bool tm = !getenv("XIK_W3TM") || atoi(getenv("XIK_W3TM")) != 0;  // tile-major weight layout: [expert][tile][row block]
  const int32_t *desc = c->desc, *elist = c->elist;
  const size_t nthreads = (size_t)maxslots * nrb * KSD;
  c->q.parallel_for(nd_range<1>(nthreads, KSD == 1 ? expert_lws() : KSD), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    if constexpr (KSD > 1) slm_init<KSD * 16 * 8 * 4>();
    const size_t gid = it.get_global_id(0);
    const int tid = (int)(gid % KSD); const size_t wg = gid / KSD;
    const int rb = (int)(wg % nrb), j = (int)(wg / nrb);
    simd<int32_t, 16> d = block_load<int32_t, 16>(desc + j * 16);
    const int cnt = d[1];
    if (cnt <= 0) return;
    if (SB && cnt > 8) return;  // experts with more than 8 tokens are handled by the grouped kernel
    const int e = d[0];
    const size_t wst = tm ? (size_t)nrb * 192 : 192, sst = tm ? (size_t)nrb * 16 : 16;
    const uint32_t *wp = tm ? Wp + (((size_t)e * ntile + (size_t)tid * per) * nrb + rb) * 192 : Wp + (((size_t)e * nrb + rb) * ntile + (size_t)tid * per) * 192;
    const uint32_t *sp = tm ? Sp + (((size_t)e * ntile + (size_t)tid * per) * nrb + rb) * 16 : Sp + (((size_t)e * nrb + rb) * ntile + (size_t)tid * per) * 16;
    const int kofs = tid * per;
    for (int g0 = 0; g0 < cnt; g0 += 8) {
      const int n = cnt - g0 < 8 ? cnt - g0 : 8;
      int32_t ids[8];
      if (g0 == 0) {
#pragma unroll
        for (int r = 0; r < 8; r++) ids[r] = d[2 + r];
      } else {
        for (int r = 0; r < 8; r++) ids[r] = elist[(size_t)e * maxper + g0 + (r < n ? r : 0)];
      }
      if constexpr (R1) moe_w3_store<1, KSD>(moe_w3_body<1, 5, NB>(wp, sp, X16, ldx, w13, ids, n, per, kofs, wst, sst), tid, ids, n, Y, ystride, ldy, rb);
      else {
        // RC >= 0: this launch only handles the chunks of its size class (0: n <= 2, 1: n 3-4, 2: n 5-8), so the kernel holds a single body (no spill)
        if constexpr (RC < 0 || RC == 0) {
          if (n <= 1) { moe_w3_store<1, KSD>(moe_w3_body<1, 5, NB>(wp, sp, X16, ldx, w13, ids, n, per, kofs, wst, sst), tid, ids, n, Y, ystride, ldy, rb); continue; }
          if (n <= 2) { moe_w3_store<2, KSD>(moe_w3_body<2, 5>(wp, sp, X16, ldx, w13, ids, n, per, kofs, wst, sst), tid, ids, n, Y, ystride, ldy, rb); continue; }
        }
        if constexpr (RC < 0 || RC == 1) {
          if (n > 2 && n <= 4) { moe_w3_store<4, KSD>(moe_w3_body<4, 5, 2, (RC == 1)>(wp, sp, X16, ldx, w13, ids, n, per, kofs, wst, sst), tid, ids, n, Y, ystride, ldy, rb); continue; }
        }
        if constexpr (RC < 0 || RC == 2) {
          if (n > 4) moe_w3_store<8, KSD>(moe_w3_body<8, 5, 2, (RC == 2 && XP8)>(wp, sp, X16, ldx, w13, ids, n, per, kofs, wst, sst), tid, ids, n, Y, ystride, ldy, rb);
        }
      }
    }
  });
}
ESIMD_INLINE void w3_ld_tile(const uint32_t *wp, const uint32_t *sp, size_t wst, size_t sst, int t, es::simd<uint32_t, 192> &wbuf, es::simd<uint32_t, 16> &sbuf) {
  using namespace es;
  simd<uint32_t, 64> t0 = ldp<5, 64>(wp + (size_t)t * wst), t1 = ldp<5, 64>(wp + (size_t)t * wst + 64), t2 = ldp<5, 64>(wp + (size_t)t * wst + 128);
  wbuf.template select<64, 1>(0) = t0; wbuf.template select<64, 1>(64) = t1; wbuf.template select<64, 1>(128) = t2;
  sbuf = ldp<0, 16>(sp + (size_t)t * sst);
}
// Grouped GEMM for experts with more than 8 tokens: the INT3 expansion of every weight tile is done once and applied to up to 8 * NP tokens (NP independent DPAS accumulators of 8 tokens each),
// instead of once per chunk of 8 tokens.  Only the tile-major layout (XIK_W3TM, default) is supported.
template <int NP, int ABL = 0, bool SF = false>
void moe_w3g_grp(xik_ctx *c, const uint32_t *Wp, const uint32_t *Sp, const sycl::half *X16, int ldx, bool w13, int maxper, int maxslots, int rows, int K, float *Y, size_t ystride, int ldy) {
  const int nrb = rows / 16, ntile = K / 128;
  const int32_t *desc = c->desc, *elist = c->elist;
  const size_t nthreads = (size_t)maxslots * nrb;
  c->q.parallel_for(nd_range<1>(nthreads, expert_lws()), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    const size_t gid = it.get_global_id(0);
    const int rb = (int)(gid % nrb), j = (int)(gid / nrb);
    simd<int32_t, 16> d = block_load<int32_t, 16>(desc + j * 16);
    const int cnt = d[1];
    if (cnt <= 8) return;
    const int e = d[0];
    const size_t wst = (size_t)nrb * 192, sst = (size_t)nrb * 16;
    const uint32_t *wp = Wp + (((size_t)e * ntile) * nrb + rb) * 192;
    const uint32_t *sp = Sp + (((size_t)e * ntile) * nrb + rb) * 16;
    for (int g0 = 0; g0 < cnt; g0 += 8 * NP) {
      const int n = cnt - g0 < 8 * NP ? cnt - g0 : 8 * NP;
      int32_t ids[8 * NP];
      const uint32_t *xr[8 * NP];
#pragma unroll
      for (int r = 0; r < 8 * NP; r++) {
        const int rr = r < n ? r : 0;
        ids[r] = (g0 + rr < 8) ? d[2 + g0 + rr] : elist[(size_t)e * maxper + g0 + rr];
        xr[r] = reinterpret_cast<const uint32_t *>(X16 + (size_t)(w13 ? ids[r] / TOPK : ids[r]) * ldx);
      }
      simd<float, 128> acc[NP];
#pragma unroll
      for (int p = 0; p < NP; p++) acc[p] = 0.f;
      simd<uint32_t, 192> wb[2]; simd<uint32_t, 16> sb[2];
      w3_ld_tile(wp, sp, wst, sst, 0, wb[0], sb[0]);
      for (int t0 = 0; t0 < ntile; t0 += 2) {
#pragma unroll
        for (int u = 0; u < 2; u++) {
          const int t = t0 + u;
          if (t + 1 < ntile) w3_ld_tile(wp, sp, wst, sst, t + 1, wb[(u + 1) % 2], sb[(u + 1) % 2]);
          if (t < ntile) {
            simd<float, 128> ag[NP];
#pragma unroll
            for (int g = 0; g < 4; g++) {
              simd<uint32_t, 16> a = wb[u].template select<16, 1>(48 * g), b = wb[u].template select<16, 1>(48 * g + 16), cc = wb[u].template select<16, 1>(48 * g + 32);
              simd<uint32_t, 256> B;
              if constexpr (ABL & 1) {  // ablation (timing only, wrong numbers): no INT3 expansion, the loaded dwords feed the DPAS directly
#pragma unroll
                for (int rho = 0; rho < 16; rho++) B.template select<16, 1>(16 * rho) = (rho & 1) ? a : ((rho & 2) ? b : cc);
              } else {
#pragma unroll
                for (int rho = 0; rho < 16; rho++) B.template select<16, 1>(16 * rho) = w3m::pair_reg(rho, a, b, cc);
              }
              simd<sycl::half, 512> bh = B.template bit_cast_view<sycl::half>();
              if constexpr (!(ABL & 1)) bh -= (sycl::half)1028.0f;
              if constexpr (SF) {  // APPROXIMATE (fp16 rounding of code x scale, 5e-4 relative): the 64-K group scale is folded into B, DPAS accumulates straight into acc
                simd<sycl::half, 16> sh0 = sb[u].template select<8, 1>(8 * (g >> 1)).template bit_cast_view<sycl::half>();
                simd<sycl::half, 32> srep;
                srep.template select<16, 2>(0) = sh0; srep.template select<16, 2>(1) = sh0;
#pragma unroll
                for (int rho = 0; rho < 16; rho++) bh.template select<32, 1>(32 * rho) *= srep;
              }
              simd<int32_t, 256> bi = bh.template bit_cast_view<int32_t>();
#pragma unroll
              for (int p = 0; p < NP; p++) {
                if (p * 8 < n) {
                  // activations of this 32-K group for the 8 tokens of pass p (one 64 B load per row); only one pass worth of registers is live at a time
                  simd<int32_t, 128> xa;
#pragma unroll
                  for (int r = 0; r < 8; r++) xa.template select<16, 1>(16 * r) = block_load<int32_t, 16>(reinterpret_cast<const int32_t *>(xr[p * 8 + r]) + (size_t)t * 64 + 16 * g);
                  simd<float, 128> z = 0.f;
#pragma unroll
                  for (int s2 = 0; s2 < 2; s2++) {
                    simd<int32_t, 128> bs = bi.template select<128, 1>(128 * s2);
                    simd<int32_t, 64> av;
#pragma unroll
                    for (int r = 0; r < 8; r++) av.template select<8, 1>(8 * r) = xa.template select<8, 1>(16 * r + 8 * s2);
                    if constexpr (ABL & 2) { simd<float, 128> tt = bs.template bit_cast_view<float>(); tt.template select<64, 1>(0) += av.template bit_cast_view<float>(); ag[p] = (((g & 1) == 0 && s2 == 0) ? z : ag[p]) + tt; }  // ablation: no DPAS
                    else if constexpr (SF) acc[p] = xmx::dpas<8, 8, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(acc[p], bs, av);
                    else ag[p] = xmx::dpas<8, 8, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(((g & 1) == 0 && s2 == 0) ? z : ag[p], bs, av);
                  }
                }
              }
              if (!SF && (g & 1)) {
                simd<sycl::half, 16> sh = sb[u].template select<8, 1>(8 * (g >> 1)).template bit_cast_view<sycl::half>();
                simd<float, 16> sf = sh;
#pragma unroll
                for (int p = 0; p < NP; p++)
                  if (p * 8 < n)
#pragma unroll
                    for (int r = 0; r < 8; r++) acc[p].template select<16, 1>(16 * r) += ag[p].template select<16, 1>(16 * r) * sf;
              }
            }
          }
        }
      }
#pragma unroll
      for (int p = 0; p < NP; p++)
#pragma unroll
        for (int r = 0; r < 8; r++)
          if (p * 8 + r < n) { simd<float, 16> o = acc[p].template select<16, 1>(16 * r); o.copy_to(Y + (size_t)ids[p * 8 + r] * ldy + rb * 16); }
    }
  });
}
// ---- planar INT3 experts (XIK_W3P): u2 plane pair + bit plane per 32-K chunk consumed by native u2 x s8 DPAS, no weight expansion.
// code = plane12 + 4 * plane3 (0..7), weight = (code - 4) * scale(64-K group); activations int8 per token and 64-K group (scale = amax / 127, sum of the int8 values):
//   out = scale_w * scale_a * (sum a * code - 4 * sum a).  Same quantised weights and scales as the W3 pre-permuted format; only the physical layout (and the int8 activations) differ.
struct P3Bufs { int32_t *aq1 = nullptr, *aq2 = nullptr, *sm1 = nullptr, *sm2 = nullptr; float *as1 = nullptr, *as2 = nullptr; };
static P3Bufs &p3_bufs(xik_ctx *c) {
  thread_local P3Bufs b; thread_local bool init = false;
  if (!init) {
    const size_t mt = (size_t)std::max(64, c->max_tokens);
    b.aq1 = sycl::malloc_device<int32_t>(mt * (D / 64) * 32 + 1024, c->q.q);  // + slack: the hand-written expert ISA reads the records up to two tiles ahead b.as1 = sycl::malloc_device<float>(mt * (D / 64), c->q.q); b.sm1 = sycl::malloc_device<int32_t>(mt * (D / 64), c->q.q);
    b.aq2 = sycl::malloc_device<int32_t>(mt * TOPK * (FI / 64) * 32 + 1024, c->q.q); b.as2 = sycl::malloc_device<float>(mt * TOPK * (FI / 64), c->q.q); b.sm2 = sycl::malloc_device<int32_t>(mt * TOPK * (FI / 64), c->q.q);
    init = true;
  }
  return b;
}
// k_act + int8 record quantisation in one launch (nks = 1): one sub-group per (pair, 64-hidden-unit group); same activation arithmetic as k_act
void k_act_q(xik_ctx *c, int npairs, int32_t *rec) {
  const float *gu = c->gu_part;
  constexpr int NGF = FI / 64;
  const PfSlot pf = take_pf();
  c->q.parallel_for(nd_range<1>((size_t)npairs * NGF * 16, 16), [=](nd_item<1> it) SUBGROUP16 {
    auto sg = it.get_sub_group();
    const int lane = sg.get_local_linear_id(), gidx = (int)it.get_group(0);
    const int pr = gidx / NGF, gr = gidx % NGF;
    float v[4], amax = 0.f;
    for (int e4 = 0; e4 < 4; e4++) {
      const int j = gr * 64 + lane * 4 + e4;
      const float g = gu[(size_t)pr * 2 * FI + 2 * j], u = gu[(size_t)pr * 2 * FI + 2 * j + 1];
      v[e4] = rbf(softcap(g, GATE_CAP) * sigmoidf(g) * softcap(u, UP_CAP));
      amax = sycl::fmax(amax, sycl::fabs(v[e4]));
    }
    // 32-element chunks = 8 lanes: segmented maximum / sum with xor shuffles
    for (int m = 1; m < 8; m <<= 1) amax = sycl::fmax(amax, sycl::permute_group_by_xor(sg, amax, m));
    const float inv = amax > 0.f ? 127.f / amax : 0.f;
    int sum = 0; uint32_t w = 0;
    for (int e4 = 0; e4 < 4; e4++) { int q = (int)sycl::fmax(-127.f, sycl::fmin(127.f, sycl::rint(v[e4] * inv))); sum += q; w |= (uint32_t)(uint8_t)(int8_t)q << (8 * e4); }
    for (int m = 1; m < 8; m <<= 1) sum += sycl::permute_group_by_xor(sg, sum, m);
    int32_t *r = rec + (((size_t)pr * NGF + gr) * 2 + lane / 8) * 16;
    r[lane % 8] = (int32_t)w;
    if (lane % 8 == 0) { r[8] = sycl::bit_cast<int32_t>(amax / 127.f); r[9] = sum; }
    if (pf.n) PF_ISSUE(pf, it.get_global_linear_id(), it.get_global_range(0));
  });
}
template <int RC, int NP>
void moe_p3_t(xik_ctx *c, const uint32_t *Wp, const uint32_t *Sp, const int32_t *AQ, const float *AS, const int32_t *SM, bool w13, int maxper, int maxslots, int rows, int K, float *Y, size_t ystride, int ldy) {
  const int nrb = rows / 16, ntile = K / 128, ngk = K / 64;
  const int32_t *desc = c->desc, *elist = c->elist;
  const size_t nthreads = (size_t)maxslots * nrb;
  constexpr int TPC = RC * NP;  // tokens per chunk
  c->q.parallel_for(nd_range<1>(nthreads, expert_lws()), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    const size_t gid = it.get_global_id(0);
    const int rb = (int)(gid % nrb), j = (int)(gid / nrb);
    simd<int32_t, 16> d = block_load<int32_t, 16>(desc + j * 16);
    const int cnt = d[1];
    if (cnt <= 0) return;
    const int e = d[0];
    const size_t wst = (size_t)nrb * 192, sst = (size_t)nrb * 16;
    const uint32_t *wp = Wp + (((size_t)e * ntile) * nrb + rb) * 192;
    const uint32_t *sp = Sp + (((size_t)e * ntile) * nrb + rb) * 16;
    for (int g0 = 0; g0 < cnt; g0 += TPC) {
      const int n = cnt - g0 < TPC ? cnt - g0 : TPC;
      int32_t ids[TPC]; int trow[TPC];
#pragma unroll
      for (int r = 0; r < TPC; r++) {
        const int rr = r < n ? r : 0;
        ids[r] = (g0 + rr < 8) ? d[2 + g0 + rr] : elist[(size_t)e * maxper + g0 + rr];
        trow[r] = w13 ? ids[r] / TOPK : ids[r];
      }
      simd<float, 16 * RC> acc[NP];
#pragma unroll
      for (int p = 0; p < NP; p++) acc[p] = 0.f;
      simd<uint32_t, 192> wb[2]; simd<uint32_t, 16> sb[2];
      w3_ld_tile(wp, sp, wst, sst, 0, wb[0], sb[0]);
      for (int t0 = 0; t0 < ntile; t0 += 2) {
#pragma unroll
        for (int u = 0; u < 2; u++) {
          const int t = t0 + u;
          if (t + 1 < ntile) w3_ld_tile(wp, sp, wst, sst, t + 1, wb[(u + 1) % 2], sb[(u + 1) % 2]);
          if (t < ntile) {
#pragma unroll
            for (int gi = 0; gi < 2; gi++) {
              const int gg = 2 * t + gi;  // 64-K group index
              simd<int32_t, 32> p0 = wb[u].template select<32, 1>(96 * gi).template bit_cast_view<int32_t>().read();
              simd<int32_t, 16> z0 = wb[u].template select<16, 1>(96 * gi + 32).template bit_cast_view<int32_t>().read();
              simd<int32_t, 32> p1 = wb[u].template select<32, 1>(96 * gi + 48).template bit_cast_view<int32_t>().read();
              simd<int32_t, 16> z1 = wb[u].template select<16, 1>(96 * gi + 80).template bit_cast_view<int32_t>().read();
              simd<int32_t, 32> q0, q1;
              q0.template select<16, 1>(0) = z0 & 0x55555555; q0.template select<16, 1>(16) = (z0 >> 1) & 0x55555555;
              q1.template select<16, 1>(0) = z1 & 0x55555555; q1.template select<16, 1>(16) = (z1 >> 1) & 0x55555555;
              simd<sycl::half, 16> sh = sb[u].template select<8, 1>(8 * gi).template bit_cast_view<sycl::half>();
              simd<float, 16> ws = sh;
#pragma unroll
              for (int p = 0; p < NP; p++) {
                if (p * RC < n) {
                  simd<int32_t, 8 * RC> a0, a1; float as0[RC], as1[RC], sm0[RC], sm1[RC];
#pragma unroll
                  for (int r = 0; r < RC; r++) {
                    simd<int32_t, 32> a32 = block_load<int32_t, 32>(AQ + ((size_t)trow[p * RC + r] * ngk * 2 + (size_t)gg * 2) * 16);  // records of the two 32-K chunks of this group
                    a0.template select<8, 1>(8 * r) = a32.template select<8, 1>(0); a1.template select<8, 1>(8 * r) = a32.template select<8, 1>(16);
                    as0[r] = sycl::bit_cast<float>((int32_t)a32[8]); sm0[r] = (float)(int32_t)a32[9];
                    as1[r] = sycl::bit_cast<float>((int32_t)a32[24]); sm1[r] = (float)(int32_t)a32[25];
                  }
                  simd<int32_t, 16 * RC> i12a = 0, i3a = 0, i12b = 0, i3b = 0;
                  i12a = xmx::dpas<8, RC, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i12a, p0, a0);
                  i3a = xmx::dpas<8, RC, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i3a, q0, a0);
                  i12b = xmx::dpas<8, RC, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i12b, p1, a1);
                  i3b = xmx::dpas<8, RC, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i3b, q1, a1);
                  simd<float, 16 * RC> fa = convert<float>(i12a + (i3a << 2)), fb = convert<float>(i12b + (i3b << 2));
#pragma unroll
                  for (int r = 0; r < RC; r++)
                    acc[p].template select<16, 1>(16 * r) += ((fa.template select<16, 1>(16 * r) - 4.f * sm0[r]) * as0[r] + (fb.template select<16, 1>(16 * r) - 4.f * sm1[r]) * as1[r]) * ws;
                }
              }
            }
          }
        }
      }
#pragma unroll
      for (int p = 0; p < NP; p++)
#pragma unroll
        for (int r = 0; r < RC; r++)
          if (p * RC + r < n) { simd<float, 16> o = acc[p].template select<16, 1>(16 * r); o.copy_to(Y + (size_t)ids[p * RC + r] * ldy + rb * 16); }
    }
  });
}
// T = 1 planar expert kernel (one token per expert slot): tile loop fully unrolled (NT = K / 128 is a constant), weight tiles PD ahead and activation records PD ahead in static
// register rings; wait placement is left to the compiler in front of the first use.  XIK_P3PD = prefetch distance in tiles (0 = old kernel).
template <int NT, int PD, int GRF>
void moe_p3_t1(xik_ctx *c, const uint32_t *Wp, const uint32_t *Sp, const int32_t *AQ, bool w13, int maxslots, int rows, float *Y, int ldy) {
  const int nrb = rows / 16, ngk = NT * 2;
  const int32_t *desc = c->desc;
  const size_t nthreads = (size_t)maxslots * nrb;
  sycl::ext::oneapi::experimental::properties pr{sycl::ext::intel::experimental::grf_size<GRF>};
  c->q.parallel_for(nd_range<1>(nthreads, expert_lws()), pr, [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    const size_t gid = it.get_global_id(0);
    const int rb = (int)(gid % nrb), j = (int)(gid / nrb);
    simd<int32_t, 16> d = block_load<int32_t, 16>(desc + j * 16);
    if (d[1] <= 0) return;
    const int e = d[0], id0 = d[2], trow = w13 ? id0 / TOPK : id0;
    const size_t wst = (size_t)nrb * 192, sst = (size_t)nrb * 16;
    const uint32_t *wp = Wp + (((size_t)e * NT) * nrb + rb) * 192;
    const uint32_t *sp = Sp + (((size_t)e * NT) * nrb + rb) * 16;
    const int32_t *ap = AQ + (size_t)trow * ngk * 32;
    simd<uint32_t, 192> wb[NT]; simd<uint32_t, 16> sb[NT]; simd<int32_t, 32> ab[NT * 2];
#define XP3_LD(t) { w3_ld_tile(wp, sp, wst, sst, (t), wb[t], sb[t]); ab[2 * (t)] = block_load<int32_t, 32>(ap + (size_t)(2 * (t)) * 32); ab[2 * (t) + 1] = block_load<int32_t, 32>(ap + (size_t)(2 * (t) + 1) * 32); }
#pragma unroll
    for (int t = 0; t < PD && t < NT; t++) XP3_LD(t);
    simd<float, 16> acc = 0.f;
#pragma unroll
    for (int t = 0; t < NT; t++) {
      if (t + PD < NT) XP3_LD(t + PD);
#pragma unroll
      for (int gi = 0; gi < 2; gi++) {
        simd<int32_t, 32> p0 = wb[t].template select<32, 1>(96 * gi).template bit_cast_view<int32_t>().read();
        simd<int32_t, 16> z0 = wb[t].template select<16, 1>(96 * gi + 32).template bit_cast_view<int32_t>().read();
        simd<int32_t, 32> p1 = wb[t].template select<32, 1>(96 * gi + 48).template bit_cast_view<int32_t>().read();
        simd<int32_t, 16> z1 = wb[t].template select<16, 1>(96 * gi + 80).template bit_cast_view<int32_t>().read();
        simd<int32_t, 32> q0, q1;
        q0.template select<16, 1>(0) = z0 & 0x55555555; q0.template select<16, 1>(16) = (z0 >> 1) & 0x55555555;
        q1.template select<16, 1>(0) = z1 & 0x55555555; q1.template select<16, 1>(16) = (z1 >> 1) & 0x55555555;
        simd<sycl::half, 16> sh = sb[t].template select<8, 1>(8 * gi).template bit_cast_view<sycl::half>();
        simd<float, 16> ws = sh;
        simd<int32_t, 32> a32 = ab[2 * t + gi];
        simd<int32_t, 8> a0 = a32.template select<8, 1>(0), a1 = a32.template select<8, 1>(16);
        const float as0 = sycl::bit_cast<float>((int32_t)a32[8]), sm0 = (float)(int32_t)a32[9], as1 = sycl::bit_cast<float>((int32_t)a32[24]), sm1 = (float)(int32_t)a32[25];
        simd<int32_t, 16> i12a = 0, i3a = 0, i12b = 0, i3b = 0;
        i12a = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i12a, p0, a0);
        i3a = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i3a, q0, a0);
        i12b = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i12b, p1, a1);
        i3b = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i3b, q1, a1);
        simd<float, 16> fa = convert<float>(i12a + (i3a << 2)), fb = convert<float>(i12b + (i3b << 2));
        acc += ((fa - 4.f * sm0) * as0 + (fb - 4.f * sm1) * as1) * ws;
      }
    }
#undef XP3_LD
    acc.copy_to(Y + (size_t)id0 * ldy + rb * 16);
  });
}
template <int NT>
static void moe_p3_t1_pd(xik_ctx *c, int pd, const uint32_t *W, const uint32_t *S, const int32_t *AQ, bool w13, int maxslots, int rows, float *Y, int ldy) {
  static const int grf = getenv("XIK_P3GRF") ? atoi(getenv("XIK_P3GRF")) : 128;
  if (grf == 256) {
    switch (pd) { case 2: moe_p3_t1<NT, 2, 256>(c, W, S, AQ, w13, maxslots, rows, Y, ldy); break; case 3: moe_p3_t1<NT, 3, 256>(c, W, S, AQ, w13, maxslots, rows, Y, ldy); break;
      case 4: moe_p3_t1<NT, 4, 256>(c, W, S, AQ, w13, maxslots, rows, Y, ldy); break; case 6: moe_p3_t1<NT, 6, 256>(c, W, S, AQ, w13, maxslots, rows, Y, ldy); break;
      default: moe_p3_t1<NT, 8, 256>(c, W, S, AQ, w13, maxslots, rows, Y, ldy); break; }
  } else {
    switch (pd) { case 1: moe_p3_t1<NT, 1, 128>(c, W, S, AQ, w13, maxslots, rows, Y, ldy); break; case 2: moe_p3_t1<NT, 2, 128>(c, W, S, AQ, w13, maxslots, rows, Y, ldy); break;
      case 3: moe_p3_t1<NT, 3, 128>(c, W, S, AQ, w13, maxslots, rows, Y, ldy); break; case 4: moe_p3_t1<NT, 4, 128>(c, W, S, AQ, w13, maxslots, rows, Y, ldy); break;
      default: moe_p3_t1<NT, 6, 128>(c, W, S, AQ, w13, maxslots, rows, Y, ldy); break; }
  }
}
// T = 1 planar expert kernel with Split-K: KS threads (one work-group) share one (slot, 16-row block); thread k streams tiles [k NT / KS, (k+1) NT / KS) with the one-tile-ahead ring
// of the standard kernel; partial sums are reduced in SLM by thread 0 (no extra launch).  XIK_P3KS = KS (0 = standard kernel).
template <int KS>
void moe_p3_t1s(xik_ctx *c, const uint32_t *Wp, const uint32_t *Sp, const int32_t *AQ, bool w13, int maxslots, int rows, int K, float *Y, int ldy) {
  const int nrb = rows / 16, ntile = K / 128, ngk = K / 64;
  const int32_t *desc = c->desc;
  const size_t nwg = (size_t)maxslots * nrb;
  c->q.parallel_for(nd_range<1>(nwg * KS, KS), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    slm_init<KS * 16 * 4>();
    const size_t wgi = it.get_group(0); const int tid = (int)it.get_local_id(0);
    const int rb = (int)(wgi % nrb), j = (int)(wgi / nrb);
    simd<int32_t, 16> d = block_load<int32_t, 16>(desc + j * 16);
    if (d[1] <= 0) return;
    const int e = d[0], id0 = d[2], trow = w13 ? id0 / TOPK : id0;
    const size_t wst = (size_t)nrb * 192, sst = (size_t)nrb * 16;
    const uint32_t *wp = Wp + (((size_t)e * ntile) * nrb + rb) * 192;
    const uint32_t *sp = Sp + (((size_t)e * ntile) * nrb + rb) * 16;
    const int tb = tid * ntile / KS, te = (tid + 1) * ntile / KS;
    simd<float, 16> acc = 0.f;
    if (tb < te) {
      simd<uint32_t, 192> wb[2]; simd<uint32_t, 16> sb[2];
      w3_ld_tile(wp, sp, wst, sst, tb, wb[0], sb[0]);
      for (int t0 = tb; t0 < te; t0 += 2) {
#pragma unroll
        for (int u = 0; u < 2; u++) {
          const int t = t0 + u;
          if (t + 1 < te) w3_ld_tile(wp, sp, wst, sst, t + 1, wb[(u + 1) % 2], sb[(u + 1) % 2]);
          if (t < te) {
#pragma unroll
            for (int gi = 0; gi < 2; gi++) {
              const int gg = 2 * t + gi;
              simd<int32_t, 32> p0 = wb[u].template select<32, 1>(96 * gi).template bit_cast_view<int32_t>().read();
              simd<int32_t, 16> z0 = wb[u].template select<16, 1>(96 * gi + 32).template bit_cast_view<int32_t>().read();
              simd<int32_t, 32> p1 = wb[u].template select<32, 1>(96 * gi + 48).template bit_cast_view<int32_t>().read();
              simd<int32_t, 16> z1 = wb[u].template select<16, 1>(96 * gi + 80).template bit_cast_view<int32_t>().read();
              simd<int32_t, 32> q0, q1;
              q0.template select<16, 1>(0) = z0 & 0x55555555; q0.template select<16, 1>(16) = (z0 >> 1) & 0x55555555;
              q1.template select<16, 1>(0) = z1 & 0x55555555; q1.template select<16, 1>(16) = (z1 >> 1) & 0x55555555;
              simd<sycl::half, 16> sh = sb[u].template select<8, 1>(8 * gi).template bit_cast_view<sycl::half>();
              simd<float, 16> ws = sh;
              simd<int32_t, 32> a32 = block_load<int32_t, 32>(AQ + ((size_t)trow * ngk * 2 + (size_t)gg * 2) * 16);
              simd<int32_t, 8> a0 = a32.template select<8, 1>(0), a1 = a32.template select<8, 1>(16);
              const float as0 = sycl::bit_cast<float>((int32_t)a32[8]), sm0 = (float)(int32_t)a32[9], as1 = sycl::bit_cast<float>((int32_t)a32[24]), sm1 = (float)(int32_t)a32[25];
              simd<int32_t, 16> i12a = 0, i3a = 0, i12b = 0, i3b = 0;
              i12a = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i12a, p0, a0);
              i3a = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i3a, q0, a0);
              i12b = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i12b, p1, a1);
              i3b = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i3b, q1, a1);
              simd<float, 16> fa = convert<float>(i12a + (i3a << 2)), fb = convert<float>(i12b + (i3b << 2));
              acc += ((fa - 4.f * sm0) * as0 + (fb - 4.f * sm1) * as1) * ws;
            }
          }
        }
      }
    }
    if constexpr (KS == 1) { acc.copy_to(Y + (size_t)id0 * ldy + rb * 16); }
    else {
      slm_block_store<float, 16>(tid * 64, acc);
      barrier();
      if (tid == 0) {
        simd<float, 16> sum = slm_block_load<float, 16>(0);
#pragma unroll
        for (int k = 1; k < KS; k++) sum += slm_block_load<float, 16>(k * 64);
        sum.copy_to(Y + (size_t)id0 * ldy + rb * 16);
      }
    }
  });
}
// T = 1 planar expert kernel with two 16-row blocks per thread (XIK_P3RB2: 1 = w2 only, 2 = w13 and w2): half the threads, each streaming two row blocks
// with the one-tile-ahead ring of moe_p3_t<1, 1>; per row block the arithmetic and its order are unchanged (identical results).
void moe_p3_t1rb2(xik_ctx *c, const uint32_t *Wp, const uint32_t *Sp, const int32_t *AQ, bool w13, int maxslots, int rows, int K, float *Y, int ldy) {
  const int nrb = rows / 16, ntile = K / 128, ngk = K / 64, nrb2 = nrb / 2;
  const int32_t *desc = c->desc;
  const size_t nthreads = (size_t)maxslots * nrb2;
  c->q.parallel_for(nd_range<1>(nthreads, expert_lws()), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    const size_t gid = it.get_global_id(0);
    const int rp = (int)(gid % nrb2), j = (int)(gid / nrb2), rb0 = 2 * rp;
    simd<int32_t, 16> d = block_load<int32_t, 16>(desc + j * 16);
    if (d[1] <= 0) return;
    const int e = d[0], id0 = d[2], trow = w13 ? id0 / TOPK : id0;
    const size_t wst = (size_t)nrb * 192, sst = (size_t)nrb * 16;
    const uint32_t *wpa = Wp + (((size_t)e * ntile) * nrb + rb0) * 192, *wpb = wpa + 192;
    const uint32_t *spa = Sp + (((size_t)e * ntile) * nrb + rb0) * 16, *spb = spa + 16;
    simd<float, 16> acca = 0.f, accb = 0.f;
    simd<uint32_t, 192> wa[2], wb2[2]; simd<uint32_t, 16> sa[2], sb2[2];
    w3_ld_tile(wpa, spa, wst, sst, 0, wa[0], sa[0]);
    w3_ld_tile(wpb, spb, wst, sst, 0, wb2[0], sb2[0]);
    for (int t0 = 0; t0 < ntile; t0 += 2) {
#pragma unroll
      for (int u = 0; u < 2; u++) {
        const int t = t0 + u;
        if (t + 1 < ntile) { w3_ld_tile(wpa, spa, wst, sst, t + 1, wa[(u + 1) % 2], sa[(u + 1) % 2]); w3_ld_tile(wpb, spb, wst, sst, t + 1, wb2[(u + 1) % 2], sb2[(u + 1) % 2]); }
        if (t < ntile) {
#pragma unroll
          for (int gi = 0; gi < 2; gi++) {
            const int gg = 2 * t + gi;
            simd<int32_t, 32> a32 = block_load<int32_t, 32>(AQ + ((size_t)trow * ngk * 2 + (size_t)gg * 2) * 16);
            simd<int32_t, 8> a0 = a32.template select<8, 1>(0), a1 = a32.template select<8, 1>(16);
            const float as0 = sycl::bit_cast<float>((int32_t)a32[8]), sm0 = (float)(int32_t)a32[9], as1 = sycl::bit_cast<float>((int32_t)a32[24]), sm1 = (float)(int32_t)a32[25];
#pragma unroll
            for (int hb = 0; hb < 2; hb++) {
              simd<uint32_t, 192> &wv = hb ? wb2[u] : wa[u]; simd<uint32_t, 16> &sv = hb ? sb2[u] : sa[u];
              simd<int32_t, 32> p0 = wv.template select<32, 1>(96 * gi).template bit_cast_view<int32_t>().read();
              simd<int32_t, 16> z0 = wv.template select<16, 1>(96 * gi + 32).template bit_cast_view<int32_t>().read();
              simd<int32_t, 32> p1 = wv.template select<32, 1>(96 * gi + 48).template bit_cast_view<int32_t>().read();
              simd<int32_t, 16> z1 = wv.template select<16, 1>(96 * gi + 80).template bit_cast_view<int32_t>().read();
              simd<int32_t, 32> q0, q1;
              q0.template select<16, 1>(0) = z0 & 0x55555555; q0.template select<16, 1>(16) = (z0 >> 1) & 0x55555555;
              q1.template select<16, 1>(0) = z1 & 0x55555555; q1.template select<16, 1>(16) = (z1 >> 1) & 0x55555555;
              simd<sycl::half, 16> sh = sv.template select<8, 1>(8 * gi).template bit_cast_view<sycl::half>();
              simd<float, 16> ws = sh;
              simd<int32_t, 16> i12a = 0, i3a = 0, i12b = 0, i3b = 0;
              i12a = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i12a, p0, a0);
              i3a = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i3a, q0, a0);
              i12b = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i12b, p1, a1);
              i3b = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i3b, q1, a1);
              simd<float, 16> fa = convert<float>(i12a + (i3a << 2)), fb = convert<float>(i12b + (i3b << 2));
              simd<float, 16> upd = ((fa - 4.f * sm0) * as0 + (fb - 4.f * sm1) * as1) * ws;
              if (hb) accb += upd; else acca += upd;
            }
          }
        }
      }
    }
    acca.copy_to(Y + (size_t)id0 * ldy + rb0 * 16);
    accb.copy_to(Y + (size_t)id0 * ldy + (rb0 + 1) * 16);
  });
}
// ---- persistent per-slot MoE chain for T = 1 planar layers (XIK_MOECHAIN=1, TIMING PROTOTYPE: the activation uses ESIMD exp/tanh, NOT identical to k_act_q).
// One launch replaces w13 -> k_act_q -> w2.  576 threads (half the resident capacity): thread = (expert slot j, pair of 16-row blocks).  Per slot: phase A w13 rows,
// store + fence + atomic count; phase B (36 threads of the slot, after the slot's 72 w13 threads) activation + int8 records; phase C w2 rows after the slot's 36
// records.  Only per-slot waiting, never global; every wait polls with an L1-uncached load and has a hard total budget per thread (error counter, then the thread
// stops waiting and continues: wrong numbers, guaranteed termination).
struct ChainArgs {
  const uint32_t *W13, *S13, *W2, *S2; const int32_t *AQ1; int32_t *AQ2; float *GU, *YP; const int32_t *desc;
  uint32_t *cnt; uint32_t *err; uint32_t epoch;
};
ESIMD_INLINE void chain_pre(const uint32_t *Wp, const uint32_t *Sp, int e, int rb0, int ntile, int nrb, es::simd<uint32_t, 192> (&wa)[2], es::simd<uint32_t, 192> (&wb2)[2], es::simd<uint32_t, 16> (&sa)[2], es::simd<uint32_t, 16> (&sb2)[2]) {
  const size_t wst = (size_t)nrb * 192, sst = (size_t)nrb * 16;
  const uint32_t *wpa = Wp + (((size_t)e * ntile) * nrb + rb0) * 192, *wpb = wpa + 192;
  const uint32_t *spa = Sp + (((size_t)e * ntile) * nrb + rb0) * 16, *spb = spa + 16;
  w3_ld_tile(wpa, spa, wst, sst, 0, wa[0], sa[0]);
  w3_ld_tile(wpb, spb, wst, sst, 0, wb2[0], sb2[0]);
}
// tile 0 of both row blocks must already be in wa[0] / wb2[0] / sa[0] / sb2[0] (chain_pre), so that it can be requested before a wait
ESIMD_INLINE void chain_rows(const uint32_t *Wp, const uint32_t *Sp, const int32_t *AQ, int e, int trow, int rb0, int ntile, int nrb, es::simd<float, 16> &acca, es::simd<float, 16> &accb, bool l1uc,
                             es::simd<uint32_t, 192> (&wa)[2], es::simd<uint32_t, 192> (&wb2)[2], es::simd<uint32_t, 16> (&sa)[2], es::simd<uint32_t, 16> (&sb2)[2]) {
  using namespace es;
  const int ngk = ntile * 2;
  const size_t wst = (size_t)nrb * 192, sst = (size_t)nrb * 16;
  const uint32_t *wpa = Wp + (((size_t)e * ntile) * nrb + rb0) * 192, *wpb = wpa + 192;
  const uint32_t *spa = Sp + (((size_t)e * ntile) * nrb + rb0) * 16, *spb = spa + 16;
  acca = 0.f; accb = 0.f;
  for (int t0 = 0; t0 < ntile; t0 += 2) {
#pragma unroll
    for (int u = 0; u < 2; u++) {
      const int t = t0 + u;
      if (t + 1 < ntile) { w3_ld_tile(wpa, spa, wst, sst, t + 1, wa[(u + 1) % 2], sa[(u + 1) % 2]); w3_ld_tile(wpb, spb, wst, sst, t + 1, wb2[(u + 1) % 2], sb2[(u + 1) % 2]); }
      if (t < ntile) {
#pragma unroll
        for (int gi = 0; gi < 2; gi++) {
          const int gg = 2 * t + gi;
          simd<int32_t, 32> a32;
          if (l1uc) a32 = block_load<int32_t, 32>(AQ + ((size_t)trow * ngk * 2 + (size_t)gg * 2) * 16, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::cached>, alignment<16>});
          else a32 = block_load<int32_t, 32>(AQ + ((size_t)trow * ngk * 2 + (size_t)gg * 2) * 16);
          simd<int32_t, 8> a0 = a32.template select<8, 1>(0), a1 = a32.template select<8, 1>(16);
          const float as0 = sycl::bit_cast<float>((int32_t)a32[8]), sm0 = (float)(int32_t)a32[9], as1 = sycl::bit_cast<float>((int32_t)a32[24]), sm1 = (float)(int32_t)a32[25];
#pragma unroll
          for (int hb = 0; hb < 2; hb++) {
            simd<uint32_t, 192> &wv = hb ? wb2[u] : wa[u]; simd<uint32_t, 16> &sv = hb ? sb2[u] : sa[u];
            simd<int32_t, 32> p0 = wv.template select<32, 1>(96 * gi).template bit_cast_view<int32_t>().read();
            simd<int32_t, 16> z0 = wv.template select<16, 1>(96 * gi + 32).template bit_cast_view<int32_t>().read();
            simd<int32_t, 32> p1 = wv.template select<32, 1>(96 * gi + 48).template bit_cast_view<int32_t>().read();
            simd<int32_t, 16> z1 = wv.template select<16, 1>(96 * gi + 80).template bit_cast_view<int32_t>().read();
            simd<int32_t, 32> q0, q1;
            q0.template select<16, 1>(0) = z0 & 0x55555555; q0.template select<16, 1>(16) = (z0 >> 1) & 0x55555555;
            q1.template select<16, 1>(0) = z1 & 0x55555555; q1.template select<16, 1>(16) = (z1 >> 1) & 0x55555555;
            simd<sycl::half, 16> sh = sv.template select<8, 1>(8 * gi).template bit_cast_view<sycl::half>();
            simd<float, 16> ws = sh;
            simd<int32_t, 16> i12a = 0, i3a = 0, i12b = 0, i3b = 0;
            i12a = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i12a, p0, a0);
            i3a = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i3a, q0, a0);
            i12b = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i12b, p1, a1);
            i3b = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i3b, q1, a1);
            simd<float, 16> fa = convert<float>(i12a + (i3a << 2)), fb = convert<float>(i12b + (i3b << 2));
            simd<float, 16> upd = ((fa - 4.f * sm0) * as0 + (fb - 4.f * sm1) * as1) * ws;
            if (hb) accb += upd; else acca += upd;
          }
        }
      }
    }
  }
}
// bounded wait: poll *p (L1 uncached) until >= target; total budget per thread; returns false (and counts an error) when the budget is spent
ESIMD_INLINE bool chain_wait(const uint32_t *p, uint32_t target, uint32_t &budget, uint32_t *err) {
  using namespace es;
  while (budget > 0) {
    // atomic load: cannot be hoisted out of the loop (a plain block_load was, and the loop then spun on a register)
    simd<uint32_t, 1> v = atomic_update<atomic_op::load, uint32_t, 1>(const_cast<uint32_t *>(p), simd<uint32_t, 1>(0));
    if (v[0] >= target) { fence<memory_kind::global, fence_flush_op::none, fence_scope::gpu>(); return true; }
    budget--;
  }
  atomic_update<atomic_op::inc, uint32_t, 1>(err, simd<uint32_t, 1>(0));
  return false;
}
static void moe_chain(xik_ctx *c, const LayerW &lw, int np) {
  thread_local uint32_t *cnt = nullptr, *err = nullptr; thread_local uint32_t epoch = 0;
  if (!cnt) { cnt = sycl::malloc_device<uint32_t>(8 * 32 + 16, c->q.q); err = cnt + 8 * 32; c->q.memset(cnt, 0, (8 * 32 + 16) * 4).wait(); }
  epoch++;
  P3Bufs &pb = p3_bufs(c);
  ChainArgs a{(const uint32_t *)lw.w13, (const uint32_t *)lw.w13_s, (const uint32_t *)lw.w2, (const uint32_t *)lw.w2_s, pb.aq1, pb.aq2, c->gu_part, c->yp_part, c->desc, cnt, err, epoch};
  constexpr int NRB = 144, NPAIR = NRB / 2, NTH = 8 * NPAIR;  // 576 threads
  c->q.parallel_for(nd_range<1>(NTH, 8), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {  // 8 threads per work-group: 9 work-groups per slot, one poller each
    using namespace es;
    const int gid = (int)it.get_global_id(0), j = gid / NPAIR, rp = gid % NPAIR, rb0 = 2 * rp, ltid = (int)it.get_local_id(0);
    simd<int32_t, 16> d = block_load<int32_t, 16>(a.desc + j * 16);
    if (d[1] <= 0) return;
    const int e = d[0], id0 = d[2];
    uint32_t budget = 400000;
    uint32_t *c13 = a.cnt + j * 32, *cac = a.cnt + j * 32 + 16;
    // phase A: w13 rows rb0, rb0 + 1 of slot j
    simd<uint32_t, 192> wa[2], wb2[2]; simd<uint32_t, 16> sa[2], sb2[2];
    simd<float, 16> ga, gb;
    chain_pre(a.W13, a.S13, e, rb0, D / 128, NRB, wa, wb2, sa, sb2);
    chain_rows(a.W13, a.S13, a.AQ1, e, id0 / TOPK, rb0, D / 128, NRB, ga, gb, false, wa, wb2, sa, sb2);
    ga.copy_to(a.GU + (size_t)id0 * 2 * FI + rb0 * 16); gb.copy_to(a.GU + (size_t)id0 * 2 * FI + (rb0 + 1) * 16);
    fence<memory_kind::global, fence_flush_op::none, fence_scope::gpu>();
    atomic_update<atomic_op::inc, uint32_t, 1>(c13, simd<uint32_t, 1>(0));
    // phase B: activation + records of chunk rp (36 chunks of 32 values), after all 72 w13 threads of the slot
    if (ltid == 0) chain_wait(c13, a.epoch * NPAIR, budget, a.err);
    barrier();
    fence<memory_kind::global, fence_flush_op::none, fence_scope::gpu>();
    if (rp < FI / 32) {
      simd<float, 64> gu = block_load<float, 64>(a.GU + (size_t)id0 * 2 * FI + rp * 64, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::cached>, alignment<16>});
      simd<float, 32> g = gu.template select<32, 2>(0), u = gu.template select<32, 2>(1);
      // approximate activation (timing only)
      simd<float, 32> tg = 1.f - 2.f / (exp(g * (2.f / GATE_CAP)) + 1.f), tu = 1.f - 2.f / (exp(u * (2.f / UP_CAP)) + 1.f);
      simd<float, 32> sg = 1.f / (1.f + exp(-g));
      simd<float, 32> v = (tg * GATE_CAP) * sg * (tu * UP_CAP);
      simd<float, 32> av = abs(v);
      float amax = hmax<float>(av);
      const float inv = amax > 0.f ? 127.f / amax : 0.f;
      simd<float, 32> qf = v * inv; qf = rnde<float, 32>(qf); qf = max(simd<float, 32>(-127.f), min(simd<float, 32>(127.f), qf));
      simd<int32_t, 32> qi = convert<int32_t>(qf);
      const int sum = reduce<int32_t>(qi, std::plus<>());
      simd<uint32_t, 32> qb = qi.template bit_cast_view<uint32_t>() & 0xFFu;
      simd<int32_t, 16> rec = 0;
#pragma unroll
      for (int w = 0; w < 8; w++) rec[w] = (int32_t)(qb[4 * w] | (qb[4 * w + 1] << 8) | (qb[4 * w + 2] << 16) | (qb[4 * w + 3] << 24));
      rec[8] = sycl::bit_cast<int32_t>(amax / 127.f); rec[9] = sum;
      rec.copy_to(a.AQ2 + ((size_t)id0 * (FI / 32) + rp) * 16);
      fence<memory_kind::global, fence_flush_op::none, fence_scope::gpu>();
      atomic_update<atomic_op::inc, uint32_t, 1>(cac, simd<uint32_t, 1>(0));
    }
    // phase C: w2 rows rb0, rb0 + 1 after the slot's 36 records
    chain_pre(a.W2, a.S2, e, rb0, FI / 128, NRB, wa, wb2, sa, sb2);  // w2 tile 0 requested before the wait (independent of the records)
    if (ltid == 0) chain_wait(cac, a.epoch * (FI / 32), budget, a.err);
    barrier();
    fence<memory_kind::global, fence_flush_op::none, fence_scope::gpu>();
    simd<float, 16> ya, yb;
    chain_rows(a.W2, a.S2, a.AQ2, e, id0, rb0, FI / 128, NRB, ya, yb, true, wa, wb2, sa, sb2);
    ya.copy_to(a.YP + (size_t)id0 * D + rb0 * 16); yb.copy_to(a.YP + (size_t)id0 * D + (rb0 + 1) * 16);
  });
  thread_local int dbg = 0;
  if (getenv("XIK_MOECHAIN_DBG") && dbg < 4) { dbg++; std::vector<uint32_t> h(8 * 32 + 16); c->q.q.memcpy(h.data(), cnt, h.size() * 4).wait();
    fprintf(stderr, "moe_chain call %u: c13 %u %u .. cac %u %u .. err %u\n", epoch, h[0], h[32], h[16], h[48], h[8 * 32]); }
  thread_local int chk = 0;
  if (getenv("XIK_MOECHAIN_ERR") && ++chk % 500 == 0) { uint32_t h = 0; c->q.q.memcpy(&h, err, 4).wait(); fprintf(stderr, "moe_chain: exhausted waits so far %u\n", h); }
}
// ---- carrier kernel for hand-written ISA of the T = 1 planar expert GEMM (XIK_P3ISA): same arithmetic as moe_p3_t<1, 1> for one token per slot, but a single
// struct argument (stable argument layout for an externally assembled replacement, XIK_ISA_P3=<zebin>).
struct P3IArgs { const uint32_t *W, *S; const int32_t *AQ, *desc; float *Y; int nrb, ntile, ldy, w13; int jbase = 0; };
static bool isa_p3(xik_ctx *c, const P3IArgs &a, int maxslots);
static void moe_p3_isa(xik_ctx *c, const P3IArgs a, int maxslots) {
  c->q.parallel_for(nd_range<1>((size_t)maxslots * a.nrb, expert_lws()), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    const int gid = (int)it.get_global_id(0), rb = gid % a.nrb, j = a.jbase + gid / a.nrb;
    simd<int32_t, 16> d = block_load<int32_t, 16>(a.desc + j * 16);
    if (d[1] <= 0) return;
    const int e = d[0], id0 = d[2], trow = a.w13 ? id0 / TOPK : id0, ntile = a.ntile, ngk = 2 * ntile;
    const size_t wst = (size_t)a.nrb * 192, sst = (size_t)a.nrb * 16;
    const uint32_t *wp = a.W + (((size_t)e * ntile) * a.nrb + rb) * 192;
    const uint32_t *sp = a.S + (((size_t)e * ntile) * a.nrb + rb) * 16;
    simd<float, 16> acc = 0.f;
    simd<uint32_t, 192> wb[2]; simd<uint32_t, 16> sb[2];
    w3_ld_tile(wp, sp, wst, sst, 0, wb[0], sb[0]);
    for (int t0 = 0; t0 < ntile; t0 += 2) {
#pragma unroll
      for (int u = 0; u < 2; u++) {
        const int t = t0 + u;
        if (t + 1 < ntile) w3_ld_tile(wp, sp, wst, sst, t + 1, wb[(u + 1) % 2], sb[(u + 1) % 2]);
        if (t < ntile) {
#pragma unroll
          for (int gi = 0; gi < 2; gi++) {
            const int gg = 2 * t + gi;
            simd<int32_t, 32> p0 = wb[u].template select<32, 1>(96 * gi).template bit_cast_view<int32_t>().read();
            simd<int32_t, 16> z0 = wb[u].template select<16, 1>(96 * gi + 32).template bit_cast_view<int32_t>().read();
            simd<int32_t, 32> p1 = wb[u].template select<32, 1>(96 * gi + 48).template bit_cast_view<int32_t>().read();
            simd<int32_t, 16> z1 = wb[u].template select<16, 1>(96 * gi + 80).template bit_cast_view<int32_t>().read();
            simd<int32_t, 32> q0, q1;
            q0.template select<16, 1>(0) = z0 & 0x55555555; q0.template select<16, 1>(16) = (z0 >> 1) & 0x55555555;
            q1.template select<16, 1>(0) = z1 & 0x55555555; q1.template select<16, 1>(16) = (z1 >> 1) & 0x55555555;
            simd<sycl::half, 16> sh = sb[u].template select<8, 1>(8 * gi).template bit_cast_view<sycl::half>();
            simd<float, 16> ws = sh;
            simd<int32_t, 32> a32 = block_load<int32_t, 32>(a.AQ + ((size_t)trow * ngk * 2 + (size_t)gg * 2) * 16);
            simd<int32_t, 8> a0 = a32.template select<8, 1>(0), a1 = a32.template select<8, 1>(16);
            const float as0 = sycl::bit_cast<float>((int32_t)a32[8]), sm0 = (float)(int32_t)a32[9], as1 = sycl::bit_cast<float>((int32_t)a32[24]), sm1 = (float)(int32_t)a32[25];
            simd<int32_t, 16> i12a = 0, i3a = 0, i12b = 0, i3b = 0;
            i12a = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i12a, p0, a0);
            i3a = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i3a, q0, a0);
            i12b = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i12b, p1, a1);
            i3b = xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i3b, q1, a1);
            simd<float, 16> fa = convert<float>(i12a + (i3a << 2)), fb = convert<float>(i12b + (i3b << 2));
            acc += ((fa - 4.f * sm0) * as0 + (fb - 4.f * sm1) * as1) * ws;
          }
        }
      }
    }
    acc.copy_to(a.Y + (size_t)id0 * a.ldy + rb * 16);
  });
}
// T > 1 planar experts with up to RC tokens per expert slot in one DPAS row block (XIK_P3T, single struct argument like moe_p3_isa): per 32-K chunk the
// tokens' activation records are gathered into the A operand (rows >= cnt repeat token 0 and are not stored), same per-token arithmetic as moe_p3_t.
template <int RC, int NP = 1>
static void moe_p3_isaT(xik_ctx *c, const P3IArgs a, int maxslots, const int32_t *elist = nullptr, int maxper = 0) {
  c->q.parallel_for(nd_range<1>((size_t)maxslots * a.nrb, expert_lws()), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    const int gid = (int)it.get_global_id(0), rb = gid % a.nrb, j = a.jbase + gid / a.nrb;
    simd<int32_t, 16> d = block_load<int32_t, 16>(a.desc + j * 16);
    const int cnt = d[1];
    if (cnt <= 0) return;
    const int e = d[0], ntile = a.ntile, ngk = 2 * ntile;
    constexpr int TPC = RC * NP;
    int ids[TPC], trow[TPC];
#pragma unroll
    for (int r = 0; r < TPC; r++) { const int rr = r < cnt ? r : 0; ids[r] = rr < 8 ? d[2 + rr] : elist[(size_t)e * maxper + rr]; trow[r] = a.w13 ? ids[r] / TOPK : ids[r]; }
    const size_t wst = (size_t)a.nrb * 192, sst = (size_t)a.nrb * 16;
    const uint32_t *wp = a.W + (((size_t)e * ntile) * a.nrb + rb) * 192;
    const uint32_t *sp = a.S + (((size_t)e * ntile) * a.nrb + rb) * 16;
    simd<float, 16 * RC> acc[NP];
#pragma unroll
    for (int p = 0; p < NP; p++) acc[p] = 0.f;
    simd<uint32_t, 192> wb[2]; simd<uint32_t, 16> sb[2];
    w3_ld_tile(wp, sp, wst, sst, 0, wb[0], sb[0]);
    for (int t0 = 0; t0 < ntile; t0 += 2) {
#pragma unroll
      for (int u = 0; u < 2; u++) {
        const int t = t0 + u;
        if (t + 1 < ntile) w3_ld_tile(wp, sp, wst, sst, t + 1, wb[(u + 1) % 2], sb[(u + 1) % 2]);
        if (t < ntile) {
#pragma unroll
          for (int gi = 0; gi < 2; gi++) {
            const int gg = 2 * t + gi;
            simd<int32_t, 32> p0 = wb[u].template select<32, 1>(96 * gi).template bit_cast_view<int32_t>().read();
            simd<int32_t, 16> z0 = wb[u].template select<16, 1>(96 * gi + 32).template bit_cast_view<int32_t>().read();
            simd<int32_t, 32> p1 = wb[u].template select<32, 1>(96 * gi + 48).template bit_cast_view<int32_t>().read();
            simd<int32_t, 16> z1 = wb[u].template select<16, 1>(96 * gi + 80).template bit_cast_view<int32_t>().read();
            simd<int32_t, 32> q0, q1;
            q0.template select<16, 1>(0) = z0 & 0x55555555; q0.template select<16, 1>(16) = (z0 >> 1) & 0x55555555;
            q1.template select<16, 1>(0) = z1 & 0x55555555; q1.template select<16, 1>(16) = (z1 >> 1) & 0x55555555;
            simd<sycl::half, 16> sh = sb[u].template select<8, 1>(8 * gi).template bit_cast_view<sycl::half>();
            simd<float, 16> ws = sh;
#pragma unroll
            for (int p = 0; p < NP; p++) {
            if (p * RC >= cnt) break;
            simd<int32_t, 8 * RC> a0, a1; float as0[RC], as1[RC], sm0[RC], sm1[RC];
#pragma unroll
            for (int r = 0; r < RC; r++) {
              simd<int32_t, 32> a32 = block_load<int32_t, 32>(a.AQ + ((size_t)trow[p * RC + r] * ngk * 2 + (size_t)gg * 2) * 16);
              a0.template select<8, 1>(8 * r) = a32.template select<8, 1>(0); a1.template select<8, 1>(8 * r) = a32.template select<8, 1>(16);
              as0[r] = sycl::bit_cast<float>((int32_t)a32[8]); sm0[r] = (float)(int32_t)a32[9]; as1[r] = sycl::bit_cast<float>((int32_t)a32[24]); sm1[r] = (float)(int32_t)a32[25];
            }
            simd<int32_t, 16 * RC> i12a = 0, i3a = 0, i12b = 0, i3b = 0;
            i12a = xmx::dpas<8, RC, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i12a, p0, a0);
            i3a = xmx::dpas<8, RC, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i3a, q0, a0);
            i12b = xmx::dpas<8, RC, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i12b, p1, a1);
            i3b = xmx::dpas<8, RC, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u2, xmx::dpas_argument_type::s8>(i3b, q1, a1);
            simd<float, 16 * RC> fa = convert<float>(i12a + (i3a << 2)), fb = convert<float>(i12b + (i3b << 2));
#pragma unroll
            for (int r = 0; r < RC; r++)
              acc[p].template select<16, 1>(16 * r) += ((fa.template select<16, 1>(16 * r) - 4.f * sm0[r]) * as0[r] + (fb.template select<16, 1>(16 * r) - 4.f * sm1[r]) * as1[r]) * ws;
            }
          }
        }
      }
    }
#pragma unroll
    for (int p = 0; p < NP; p++)
#pragma unroll
      for (int r = 0; r < RC; r++)
        if (p * RC + r < cnt) { simd<float, 16> o = acc[p].template select<16, 1>(16 * r); o.copy_to(a.Y + (size_t)ids[p * RC + r] * a.ldy + rb * 16); }
  });
}
void moe_p3g(xik_ctx *c, const uint8_t *Wp, const uint8_t *Sp, const int32_t *AQ, const float *AS, const int32_t *SM, bool w13, int maxper, int maxslots, int rows, int K, float *Y, size_t ystride, int ldy, int jbase = 0) {
  const uint32_t *W = (const uint32_t *)Wp, *S = (const uint32_t *)Sp;
  static const int p3t = getenv("XIK_P3T") ? atoi(getenv("XIK_P3T")) : 2;  // default 2 (up to 16 tokens per slot): identical output, T=8 pass -6 %, T=16 -13 %  // T > 1: single-struct kernel with up to 8 tokens of a slot per DPAS (expert slots with <= 8 tokens)
  if (p3t && maxper > 1 && maxper <= (p3t >= 2 ? 16 : 8)) {
    P3IArgs pa{W, S, AQ, c->desc, Y, rows / 16, K / 128, ldy, w13 ? 1 : 0, jbase};
    if (maxper <= 2) moe_p3_isaT<2>(c, pa, maxslots); else if (maxper <= 4) moe_p3_isaT<4>(c, pa, maxslots); else if (maxper <= 8) moe_p3_isaT<8>(c, pa, maxslots);
    else moe_p3_isaT<8, 2>(c, pa, maxslots, c->elist, maxper);
    return;
  }
  static const int p3isa = getenv("XIK_P3ISA") ? atoi(getenv("XIK_P3ISA")) : 1;  // default 1: the single-struct T = 1 kernel is ~4 us faster per call than moe_p3_t<1, 1> (identical results)  // 1 = carrier ESIMD kernel (same arithmetic), 2 = its hand-written ISA (XIK_ISA_P3)
  if (maxper <= 1 && p3isa > 0) {
    P3IArgs pa{W, S, AQ, c->desc, Y, rows / 16, K / 128, ldy, w13 ? 1 : 0, jbase};
    if (p3isa == 2 && isa_p3(c, pa, maxslots)) return;
    moe_p3_isa(c, pa, maxslots); return;
  }
  static const int p3rb2 = getenv("XIK_P3RB2") ? atoi(getenv("XIK_P3RB2")) : 0;
  if (maxper <= 1 && p3rb2 > 0 && (p3rb2 == 2 || !w13) && ((rows / 16) % 2 == 0)) { moe_p3_t1rb2(c, W, S, AQ, w13, maxslots, rows, K, Y, ldy); return; }
  static const int p3ks = getenv("XIK_P3KS") ? atoi(getenv("XIK_P3KS")) : 0;
  if (maxper <= 1 && p3ks > 0) {
    switch (p3ks) { case 1: moe_p3_t1s<1>(c, W, S, AQ, w13, maxslots, rows, K, Y, ldy); break; case 2: moe_p3_t1s<2>(c, W, S, AQ, w13, maxslots, rows, K, Y, ldy); break;
      case 3: moe_p3_t1s<3>(c, W, S, AQ, w13, maxslots, rows, K, Y, ldy); break; case 4: moe_p3_t1s<4>(c, W, S, AQ, w13, maxslots, rows, K, Y, ldy); break;
      case 6: moe_p3_t1s<6>(c, W, S, AQ, w13, maxslots, rows, K, Y, ldy); break; case 8: moe_p3_t1s<8>(c, W, S, AQ, w13, maxslots, rows, K, Y, ldy); break;
      default: moe_p3_t1s<16>(c, W, S, AQ, w13, maxslots, rows, K, Y, ldy); break; }
    return;
  }
  static const int p3pd = getenv("XIK_P3PD") ? atoi(getenv("XIK_P3PD")) : 0;
  if (maxper <= 1 && p3pd > 0 && (K == 2304 || K == 1152)) { if (K == 2304) moe_p3_t1_pd<18>(c, p3pd, W, S, AQ, w13, maxslots, rows, Y, ldy); else moe_p3_t1_pd<9>(c, p3pd, W, S, AQ, w13, maxslots, rows, Y, ldy); }
  else if (maxper <= 1) moe_p3_t<1, 1>(c, W, S, AQ, AS, SM, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
  else {
    static const int cls_env = getenv("XIK_P3CLS") ? atoi(getenv("XIK_P3CLS")) : -1;  // -1: by pass width; 0: 8 x 2, 1: 4 x 2, 2: 4 x 4, 3: 4 x 1, 4: 2 x 4
    const int cls = cls_env >= 0 ? cls_env : (maxper <= 8 ? 4 : 2);
    if (cls == 1) moe_p3_t<4, 2>(c, W, S, AQ, AS, SM, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
    else if (cls == 2) moe_p3_t<4, 4>(c, W, S, AQ, AS, SM, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
    else if (cls == 3) moe_p3_t<4, 1>(c, W, S, AQ, AS, SM, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
    else if (cls == 4) moe_p3_t<2, 4>(c, W, S, AQ, AS, SM, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
    else moe_p3_t<8, 2>(c, W, S, AQ, AS, SM, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
  }
}
void moe_w3g(xik_ctx *c, const uint8_t *Wp, const uint8_t *Sp, const sycl::half *X16, int ldx, bool w13, int maxper, int maxslots, int rows, int K, float *Y, size_t ystride, int ldy) {
  static const int ksd_env = getenv("XIK_W3KSD") ? atoi(getenv("XIK_W3KSD")) : 1;  // threads per (slot, row block): 1, 3 or 9 (must divide K/128: 18 or 9)
  const uint32_t *W = (const uint32_t *)Wp, *S = (const uint32_t *)Sp;
  const int ntile = K / 128; const int ksd = (ntile % ksd_env == 0) ? ksd_env : 1;
  static const int nb_env = getenv("XIK_W3NB") ? atoi(getenv("XIK_W3NB")) : 2;
  static const bool w3split = getenv("XIK_W3SPLIT") && atoi(getenv("XIK_W3SPLIT"));
  static const int grp_np = getenv("XIK_W3GRP") ? atoi(getenv("XIK_W3GRP")) : 2;  // 0 = off, 2 / 3 / 4 = passes of 8 tokens sharing the expanded weights
  static const int grp_min = getenv("XIK_W3GMIN") ? atoi(getenv("XIK_W3GMIN")) : 40;  // widest pass below which the standard kernel is used (the extra launch costs more than it saves)
  static const bool grp_sf = getenv("XIK_W3GSF") && atoi(getenv("XIK_W3GSF"));  // fold the group scale into the fp16 operand (approximate)
  static const bool tm_on = !getenv("XIK_W3TM") || atoi(getenv("XIK_W3TM")) != 0;
  if (grp_np > 0 && tm_on && maxper >= grp_min && ksd == 1 && nb_env == 2) {
    moe_w3g_t<false, 1, 2, -1, false, true>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
    static const int gabl = getenv("XIK_W3GABL") ? atoi(getenv("XIK_W3GABL")) : 0;  // timing-only ablation of the grouped kernel: 1 no expansion, 2 no DPAS
    if (gabl == 1) moe_w3g_grp<2, 1>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
    else if (gabl == 2) moe_w3g_grp<2, 2>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
    else if (gabl == 3) moe_w3g_grp<2, 3>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
    else if (grp_sf && grp_np == 4) moe_w3g_grp<4, 0, true>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
    else if (grp_sf && grp_np == 3) moe_w3g_grp<3, 0, true>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
    else if (grp_sf && grp_np == 2) moe_w3g_grp<2, 0, true>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
    else if (grp_np == 4) moe_w3g_grp<4>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
    else if (grp_np == 3) moe_w3g_grp<3>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
    else moe_w3g_grp<2>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy);
    return;
  }
#define W3G(KS) if (ksd == KS) { if (maxper <= 1) { if (nb_env == 3) return moe_w3g_t<true, KS, 3>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy); if (nb_env == 6) return moe_w3g_t<true, KS, 6>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy); if (nb_env == 8) return moe_w3g_t<true, KS, 8>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy); if (nb_env == 4) return moe_w3g_t<true, KS, 4>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy); return moe_w3g_t<true, KS, 2>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy); } if (w3split) { moe_w3g_t<false, KS, 2, 0>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy); if (maxper > 2) moe_w3g_t<false, KS, 2, 1>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy); if (maxper > 4) moe_w3g_t<false, KS, 2, 2, false>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy); return; } return moe_w3g_t<false, KS, 2>(c, W, S, X16, ldx, w13, maxper, maxslots, rows, K, Y, ystride, ldy); }
  W3G(3) W3G(9) W3G(1)
#undef W3G
}

// Quantise one NVFP4 expert tensor into the W3 layout (group 64, symmetric codes q = round(w / s) + 4 in 0..7, fp16 scale from a squared-error clipping search).
// raw nibbles [e][row][K/2], raw e4m3 scales [e][row][K/16], outer scale amax[e] / den[0] (natural weight = e2m1 * e4m3 * amax / den).
static void k_w3pack(xik_ctx *c, const uint8_t *raw, const uint8_t *sraw, const float *amax, const float *den, int rows, int K, uint32_t *W, uint16_t *S, int NC) {
  const bool tm = !getenv("XIK_W3TM") || atoi(getenv("XIK_W3TM")) != 0;
  const bool pl = !getenv("XIK_W3P") || atoi(getenv("XIK_W3P")) != 0;  // planar layout (u2 plane pair + bit plane per 32-K chunk), same codes and scales
  const int nrb = rows / 16, ntile = K / 128;
  c->q.parallel_for(range<1>((size_t)NE * nrb * ntile * 16), [=](id<1> id) {
    size_t i = id[0];
    const int n = (int)(i % 16); size_t t = i / 16;
    const int tt = (int)(t % ntile); t /= ntile;
    const int rb = (int)(t % nrb); const int e = (int)(t / nrb);
    const size_t row = (size_t)e * rows + rb * 16 + n;
    const float outer = amax[e] / den[0];
    static const float lv[8] = {0.f, 0.5f, 1.f, 1.5f, 2.f, 3.f, 4.f, 6.f};
    uint32_t d[12] = {0};
    for (int gi = 0; gi < 2; gi++) {
      float v[64]; float amx = 0.f;
      for (int k = 0; k < 64; k++) {
        const int kk = tt * 128 + gi * 64 + k;
        uint32_t byte = raw[row * (K / 2) + kk / 2]; uint32_t nib = (kk & 1) ? (byte >> 4) : (byte & 15);
        float x = lv[nib & 7] * ((nib & 8) ? -1.f : 1.f) * e4m3_dec(sraw[row * (K / 16) + kk / 16] & 0x7F) * outer;
        v[k] = x; amx = sycl::fmax(amx, sycl::fabs(x));
      }
      float best = 1e30f, bs = amx / 3.f;
      for (int cd = 0; cd < NC; cd++) {
        float s2 = (float)(sycl::half)(amx * (1.f - 0.05f * cd) / 3.f); if (s2 <= 0.f) break;
        float e2 = 0.f;
        for (int k = 0; k < 64; k++) { float q = sycl::fmin(3.f, sycl::fmax(-4.f, sycl::rint(v[k] / s2))); float dd = v[k] - q * s2; e2 += dd * dd; }
        if (e2 < best) { best = e2; bs = s2; }
      }
      S[(tm ? ((((size_t)e * ntile + tt) * nrb + rb) * 2 + gi) : ((size_t)(e * nrb + rb) * (K / 64) + tt * 2 + gi)) * 16 + n] = sycl::bit_cast<uint16_t>((sycl::half)bs);
      for (int h2 = 0; h2 < 2; h2++) {
        uint32_t *w = d + 3 * (gi * 2 + h2);
        if (pl) {
          for (int kk2 = 0; kk2 < 32; kk2++) {
            const int k = h2 * 32 + kk2;
            const uint32_t qv = bs > 0.f ? (uint32_t)(sycl::fmin(3.f, sycl::fmax(-4.f, sycl::rint(v[k] / bs))) + 4.f) : 4u;
            w[kk2 / 16] |= (qv & 3u) << (2 * (kk2 % 16));
            w[2] |= ((qv >> 2) & 1u) << (2 * (kk2 % 16) + (kk2 >= 16 ? 1 : 0));
          }
          continue;
        }
        for (int rho = 0; rho < 16; rho++)
          for (int h = 0; h < 2; h++) {
            const int k = h2 * 32 + 2 * rho + h;
            uint32_t qv = bs > 0.f ? (uint32_t)(sycl::fmin(3.f, sycl::fmax(-4.f, sycl::rint(v[k] / bs))) + 4.f) : 4u;
            if (rho < 15) w[rho / 5] |= qv << (3 * (rho % 5) + 16 * h);
            else for (int b = 0; b < 3; b++) w[b] |= ((qv >> b) & 1u) << (15 + 16 * h);
          }
      }
    }
    for (int dd = 0; dd < 12; dd++) W[(tm ? (((size_t)e * ntile + tt) * nrb + rb) : (((size_t)e * nrb + rb) * ntile + tt)) * 192 + dd * 16 + n] = d[dd];
  });
}

void moe_fp4g(xik_ctx *c, int cfg, const uint8_t *Wp, const uint8_t *Sp, const sycl::half *X16, int ldx, bool w13,
              const float *amax, const float *den, int maxper, int maxslots, int rows, int K, float *Y, size_t ystride,
              int ldy) {
  {
    static const int pol_all = [] { const char *e = getenv("XIK_LSC_POL"); if (!e) return 5 * 16 + 0; /* default: weights L1-streaming + L2-uncached */ int w = 0, sc = 0; sscanf(e, "%d,%d", &w, &sc); return w * 16 + sc; }();
    static const int pol13 = [] { const char *e = getenv("XIK_LSC_POL13"); if (!e) return -1; int w = 0, sc = 0; sscanf(e, "%d,%d", &w, &sc); return w * 16 + sc; }();
    static const int pol2 = [] { const char *e = getenv("XIK_LSC_POL2"); if (!e) return -1; int w = 0, sc = 0; sscanf(e, "%d,%d", &w, &sc); return w * 16 + sc; }();
    const int pol = (w13 ? pol13 : pol2) >= 0 ? (w13 ? pol13 : pol2) : pol_all;
    static const bool lean_on = !getenv("XIK_FP4_LEAN") || atoi(getenv("XIK_FP4_LEAN")) != 0;  // XIK_FP4_LEAN=0: diagnostic-capable kernel
    static const bool diag_env = getenv("XIK_FP4_STAGE") || getenv("XIK_PERM");  // diagnostic switches need the full kernel
    if (lean_on && !diag_env && !g_ts && cfg == 1 && !dyn_threads()) {
      if (maxper <= 1) {  // T=1: an expert serves at most one pair, so only the R=1 body is needed
        if (pol == 5 * 16) return moe_fp4g_t<1, 2, 5, 0, true, true>(c, Wp, Sp, X16, ldx, w13, amax, den, maxper, maxslots, rows, K, Y, ystride, ldy);
        if (pol == 0) return moe_fp4g_t<1, 2, 0, 0, true, true>(c, Wp, Sp, X16, ldx, w13, amax, den, maxper, maxslots, rows, K, Y, ystride, ldy);
      }
      if (pol == 5 * 16) return moe_fp4g_t<1, 2, 5, 0, true>(c, Wp, Sp, X16, ldx, w13, amax, den, maxper, maxslots, rows, K, Y, ystride, ldy);
      if (pol == 0) return moe_fp4g_t<1, 2, 0, 0, true>(c, Wp, Sp, X16, ldx, w13, amax, den, maxper, maxslots, rows, K, Y, ystride, ldy);
    }
    if (pol != 0 && cfg == 1) {
#define PC(W, S) case (W) * 16 + (S): return moe_fp4g_t<1, 2, W, S>(c, Wp, Sp, X16, ldx, w13, amax, den, maxper, maxslots, rows, K, Y, ystride, ldy);
      switch (pol) {
        PC(1, 0) PC(2, 0) PC(3, 0) PC(4, 0) PC(5, 0) PC(0, 1) PC(0, 2) PC(0, 3) PC(1, 1) PC(2, 2) PC(2, 3) PC(1, 3) PC(4, 4) PC(5, 1) PC(5, 2) PC(5, 3) PC(5, 5) PC(1, 5) PC(1, 2) PC(0, 5) PC(6, 0) PC(7, 0) PC(8, 0) PC(6, 1) PC(7, 1) PC(7, 2) PC(5, 6) PC(2, 1)
        default: break;
      }
#undef PC
    }
  }
  if (dyn_threads() > 0) {
    if (cfg == 1) return moe_fp4g_dyn<1, 2>(c, dyn_threads(), Wp, Sp, X16, ldx, w13, amax, den, maxper, maxslots, rows, K, Y, ystride, ldy);
    if (cfg == 0) return moe_fp4g_dyn<2, 2>(c, dyn_threads(), Wp, Sp, X16, ldx, w13, amax, den, maxper, maxslots, rows, K, Y, ystride, ldy);
    if (cfg == 2) return moe_fp4g_dyn<4, 2>(c, dyn_threads(), Wp, Sp, X16, ldx, w13, amax, den, maxper, maxslots, rows, K, Y, ystride, ldy);
    if (cfg == 3) return moe_fp4g_dyn<8, 2>(c, dyn_threads(), Wp, Sp, X16, ldx, w13, amax, den, maxper, maxslots, rows, K, Y, ystride, ldy);
  }
#define MC(I, KS, NB) if (cfg == I) return moe_fp4g_t<KS, NB>(c, Wp, Sp, X16, ldx, w13, amax, den, maxper, maxslots, rows, K, Y, ystride, ldy);
  MC(0, 2, 2) MC(1, 1, 2) MC(2, 4, 2) MC(3, 8, 2) MC(4, 2, 3) MC(5, 2, 4) MC(6, 4, 3) MC(7, 4, 4)
#undef MC
  throw std::runtime_error("bad moe cfg");
}

// ================================================================ MXFP8 DPAS path (layers 20-23)
// Raw: W[e][row][K] e4m3 bytes, scale S[e][row][K/32] ue8m0.  Repacked once into DPAS tiles:
//   Wt[e][rb16][st64][t=4][q=4][lane=16] dwords: bytes [k0,k2,k1,k3] of elements 4q..4q+3 of tile t (K = st*64 + 16*t)
//   St[e][rb][st][blk=2][lane=16] bytes: scale of K block 32*blk.
// A 32-element block spans two 16-wide tiles: both DPAS accumulate into the same register, then the block scale
// 2^(s-127) (times 2^8, undoing the fp16 bit trick) is applied once.
void k_repack_mxfp8(xik_ctx *c, const uint8_t *raw, uint32_t *dst, const uint8_t *sraw, uint8_t *sdst, int rows, int K) {
  int nrb = rows / 16, nst = K / 64;
  const bool tm = !getenv("XIK_F8TM") || atoi(getenv("XIK_F8TM")) != 0;
  size_t items = (size_t)NE * nrb * nst * 16;
  c->q.parallel_for(range<1>(items), [=](id<1> id) {
    size_t i = id[0];
    int n = (int)(i % 16);
    size_t t = i / 16;
    int st = (int)(t % nst);
    t /= nst;
    int rb = (int)(t % nrb);
    int e = (int)(t / nrb);
    size_t row = (size_t)e * rows + rb * 16 + n;
    uint32_t *wd = dst + (tm ? (((size_t)e * nst + st) * nrb + rb) : (((size_t)e * nrb + rb) * nst + st)) * 256;
    for (int tl = 0; tl < 4; tl++)
      for (int q = 0; q < 4; q++) {
        uint32_t w = *reinterpret_cast<const uint32_t *>(raw + row * K + (size_t)st * 64 + tl * 16 + 4 * q);
        uint32_t e0 = w & 0xFF, e1 = (w >> 8) & 0xFF, e2 = (w >> 16) & 0xFF, e3 = w >> 24;
        wd[(tl * 4 + q) * 16 + n] = e0 | (e2 << 8) | (e1 << 16) | (e3 << 24);
      }
    uint8_t *sd = sdst + (tm ? (((size_t)e * nst + st) * nrb + rb) : (((size_t)e * nrb + rb) * nst + st)) * 32;
    for (int b = 0; b < 2; b++) sd[b * 16 + n] = sraw[row * (K / 32) + st * 2 + b];
  });
}

inline es::simd<uint32_t, 16> fp8_pair(es::simd<uint32_t, 16> m) {
  return ((m & 0x007F007Fu) << 7) | ((m & 0x00800080u) << 8);
}

// ABL (timing-only ablations of the MXFP8 expert kernel, wrong numbers): 1 load only, 2 load + scale, 3 load + expand, 4 load + expand + DPAS (no
// scale), 5 GRF-resident expand + DPAS (weights loaded once, no further weight loads); every loaded / computed value is folded into the output (no DCE)
template <int R, int NB, int PF, int PW = 0, int PS = 0, int ABL = 0>
ESIMD_INLINE void moe_fp8_body(const uint32_t *wp, const uint32_t *sp, const sycl::half *X16, int ldx, bool w13,
                               const int32_t *ids, int cnt, int nst, float *Y, int ldy, int rb, size_t wst = 256, size_t sst = 8) {
  using namespace es;
  simd<float, 16 * R> acc = 0.f;
  const uint32_t *xr[R];
#pragma unroll
  for (int r = 0; r < R; r++) {
    int p = ids[r < cnt ? r : 0];
    xr[r] = reinterpret_cast<const uint32_t *>(X16 + (size_t)(w13 ? p / TOPK : p) * ldx);
  }
  simd<uint32_t, 256> wb[NB];
  simd<uint32_t, 8> sb[NB];
  simd<uint32_t, 32 * R> xb[NB];
  simd<uint32_t, 16> chk = 0;
  auto load = [&](int u, int s) {
    if constexpr (ABL == 5) { if (s >= NB) return; }
#pragma unroll
    for (int h = 0; h < 4; h++) {
      simd<uint32_t, 64> t0 = ldp<PW, 64>(wp + (size_t)s * wst + h * 64);
      wb[u].template select<64, 1>(64 * h) = t0;
    }
    sb[u] = ldp<PS, 8>(sp + (size_t)s * sst);
#pragma unroll
    for (int r = 0; r < R; r++) xb[u].template select<32, 1>(32 * r) = block_load<uint32_t, 32>(xr[r] + (size_t)s * 32);
  };
#pragma unroll
  for (int u = 0; u < NB; u++)
    if (u < nst) load(u, u);
  if constexpr (PF > 0) {
#pragma unroll
    for (int d = 0; d < PF; d++)
      if (d < nst) {
        for (int h = 0; h < 4; h++) prefetch<uint32_t, 64>(wp + (size_t)(d + NB) * wst + h * 64, sycl::ext::oneapi::experimental::properties{es::cache_hint_L1<es::cache_hint::cached>, es::cache_hint_L2<es::cache_hint::cached>});
      }
  }
  for (int s0 = 0; s0 < nst; s0 += NB) {
#pragma unroll
    for (int u = 0; u < NB; u++) {
      int s = s0 + u;
      if (s < nst) {
        if constexpr (ABL == 1 || ABL == 2 || ABL == 3) {
          simd<uint32_t, 16> f = wb[u].template select<16, 1>(0);
#pragma unroll
          for (int i = 1; i < 16; i++) f ^= wb[u].template select<16, 1>(16 * i);
#pragma unroll
          for (int r = 0; r < R; r++) f ^= xb[u].template select<16, 1>(32 * r) ^ xb[u].template select<16, 1>(32 * r + 16);
          f.template select<8, 1>(0) ^= sb[u];
          chk ^= f;
          if constexpr (ABL == 2) {
            simd<uint8_t, 32> s8b = sb[u].template bit_cast_view<uint8_t>();
#pragma unroll
            for (int blk = 0; blk < 2; blk++) {
              simd<uint32_t, 16> sw = convert<uint32_t>(simd<uint8_t, 16>(s8b.template select<16, 1>(16 * blk)));
              simd<uint32_t, 16> sbits = (sw + 8u) << 23;
              simd<float, 16> sc = sbits.template bit_cast_view<float>();
#pragma unroll
              for (int r = 0; r < R; r++) acc.template select<16, 1>(16 * r) += sc;
            }
          }
          if constexpr (ABL == 3) {
#pragma unroll
            for (int t = 0; t < 4; t++)
#pragma unroll
              for (int q = 0; q < 4; q++) {
                simd<uint32_t, 16> xq = wb[u].template select<16, 1>(64 * t + 16 * q);
                simd<uint32_t, 16> v0 = (xq << 7) & 0x7F807F80u, v1 = (xq >> 1) & 0x7F807F80u;
                chk += (v0 + (v0 & 0x40004000u)) ^ (v1 + (v1 & 0x40004000u));
              }
          }
        } else {
        simd<uint8_t, 32> s8 = sb[u].template bit_cast_view<uint8_t>();
#pragma unroll
        for (int blk = 0; blk < 2; blk++) {
          simd<float, 16 * R> res = 0.f;
#pragma unroll
          for (int th = 0; th < 2; th++) {
            int t = blk * 2 + th;
            simd<uint32_t, 128> B;
#pragma unroll
            for (int q = 0; q < 4; q++) {
              simd<uint32_t, 16> xq = wb[u].template select<16, 1>(64 * t + 16 * q);
              // e4m3 -> fp16 bits (value * 2^-8) for bytes 0 / 2 and 1 / 3: the 8 bits are moved to bits 7..14 of each half with one shift and one mask,
              // then the sign (now bit 14) is carried into bit 15 by adding the masked bit to itself (bit 15 is zero): 4 instructions per pair instead of 6
              simd<uint32_t, 16> v0 = (xq << 7) & 0x7F807F80u, v1 = (xq >> 1) & 0x7F807F80u;
              B.template select<16, 1>(16 * (2 * q)) = v0 + (v0 & 0x40004000u);
              B.template select<16, 1>(16 * (2 * q + 1)) = v1 + (v1 & 0x40004000u);
            }
            simd<int32_t, 8 * R> a;
#pragma unroll
            for (int r = 0; r < R; r++) a.template select<8, 1>(8 * r) = xb[u].template select<8, 1>(32 * r + 8 * t).template bit_cast_view<int32_t>();
            simd<int32_t, 128> Bi = B.template bit_cast_view<int32_t>();
            res = xmx::dpas<8, R, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16,
                            xmx::dpas_argument_type::fp16>(res, Bi, a);
          }
          simd<uint8_t, 16> sc8 = s8.template select<16, 1>(16 * blk);
          simd<uint32_t, 16> sw = convert<uint32_t>(sc8);
          simd<uint32_t, 16> sbits = (sw + 8u) << 23;  // 2^(s - 127) * 2^8
          simd<float, 16> sc = sbits.template bit_cast_view<float>();
          if constexpr (ABL == 4 || ABL == 5) {
#pragma unroll
            for (int r = 0; r < R; r++) acc.template select<16, 1>(16 * r) += res.template select<16, 1>(16 * r);
          } else {
#pragma unroll
          for (int r = 0; r < R; r++) acc.template select<16, 1>(16 * r) += res.template select<16, 1>(16 * r) * sc;
          }
        }
        }
        if constexpr (PF > 0) {
          if (s + NB + PF < nst) {
#pragma unroll
            for (int h = 0; h < 4; h++) prefetch<uint32_t, 64>(wp + (size_t)(s + NB + PF) * wst + h * 64, sycl::ext::oneapi::experimental::properties{es::cache_hint_L1<es::cache_hint::cached>, es::cache_hint_L2<es::cache_hint::cached>});
          }
        }
        if (s + NB < nst) load(u, s + NB);
      }
    }
  }
  if constexpr (ABL >= 1 && ABL <= 3) acc.template select<16, 1>(0) += chk.template bit_cast_view<float>();
#pragma unroll
  for (int r = 0; r < R; r++)
    if (r < cnt) {
      simd<float, 16> o = acc.template select<16, 1>(16 * r);
      o.copy_to(Y + (size_t)ids[r] * ldy + rb * 16);
    }
}


// Split variant: the 1 KB supertile is loaded as two 512 B halves (tiles 0-1 = scale block 0, tiles 2-3 = block 1).
// Block 0 is unpacked and multiplied while block 1 is still arriving; no extra register buffer (same 1 KB as NB=1).
template <int R>
ESIMD_INLINE void moe_fp8_body_split(const uint32_t *wp, const uint32_t *sp, const sycl::half *X16, int ldx, bool w13,
                                     const int32_t *ids, int cnt, int nst, float *Y, int ldy, int rb, size_t wst = 256, size_t sst = 8) {
  using namespace es;
  simd<float, 16 * R> acc = 0.f;
  const uint32_t *xr[R];
#pragma unroll
  for (int r = 0; r < R; r++) {
    int p = ids[r < cnt ? r : 0];
    xr[r] = reinterpret_cast<const uint32_t *>(X16 + (size_t)(w13 ? p / TOPK : p) * ldx);
  }
  simd<uint32_t, 128> wh[2];       // wh[blk]: the two tiles of scale block blk
  simd<uint32_t, 8> sbuf;
  simd<uint32_t, 32 * R> xb;
  auto load_half = [&](int blk, int s) {
    wh[blk].template select<64, 1>(0) = block_load<uint32_t, 64>(wp + (size_t)s * wst + blk * 128);
    wh[blk].template select<64, 1>(64) = block_load<uint32_t, 64>(wp + (size_t)s * wst + blk * 128 + 64);
  };
  auto consume = [&](int blk) {
    simd<uint8_t, 32> s8 = sbuf.template bit_cast_view<uint8_t>();
    simd<float, 16 * R> res = 0.f;
#pragma unroll
    for (int th = 0; th < 2; th++) {
      simd<uint32_t, 128> B;
#pragma unroll
      for (int q = 0; q < 4; q++) {
        simd<uint32_t, 16> xq = wh[blk].template select<16, 1>(64 * th + 16 * q);
        simd<uint32_t, 16> m0 = xq & 0x00FF00FFu, m1 = (xq >> 8) & 0x00FF00FFu;
        B.template select<16, 1>(16 * (2 * q)) = fp8_pair(m0);
        B.template select<16, 1>(16 * (2 * q + 1)) = fp8_pair(m1);
      }
      simd<int32_t, 8 * R> a;
#pragma unroll
      for (int r = 0; r < R; r++) a.template select<8, 1>(8 * r) = xb.template select<8, 1>(32 * r + 8 * (blk * 2 + th)).template bit_cast_view<int32_t>();
      simd<int32_t, 128> Bi = B.template bit_cast_view<int32_t>();
      res = xmx::dpas<8, R, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(res, Bi, a);
    }
    simd<uint8_t, 16> sc8 = s8.template select<16, 1>(16 * blk);
    simd<uint32_t, 16> sw = convert<uint32_t>(sc8);
    simd<uint32_t, 16> sbits = (sw + 8u) << 23;
    simd<float, 16> sc = sbits.template bit_cast_view<float>();
#pragma unroll
    for (int r = 0; r < R; r++) acc.template select<16, 1>(16 * r) += res.template select<16, 1>(16 * r) * sc;
  };
  for (int s = 0; s < nst; s++) {
    load_half(0, s);
    sbuf = block_load<uint32_t, 8>(sp + (size_t)s * sst);
#pragma unroll
    for (int r = 0; r < R; r++) xb.template select<32, 1>(32 * r) = block_load<uint32_t, 32>(xr[r] + (size_t)s * 32);
    load_half(1, s);   // issued before block 0 is consumed: its latency overlaps the unpack + DPAS of block 0
    consume(0);
    consume(1);
  }
#pragma unroll
  for (int r = 0; r < R; r++)
    if (r < cnt) {
      simd<float, 16> o = acc.template select<16, 1>(16 * r);
      o.copy_to(Y + (size_t)ids[r] * ldy + rb * 16);
    }
}

// K split of the MXFP8 expert kernel: one value for every T (results are batch-invariant). Valid: 1,2,3,6 (18 and 36 supertiles).
static int fp8_ks() { static const int v = getenv("XIK_FP8_KS") ? atoi(getenv("XIK_FP8_KS")) : 1; return v; }  // default 1 (was 2): identical output, T=1 +1 %, T=8 pass -2.3 %
// Kernel variants that differ only in register/pipeline structure (identical arithmetic order => bit-identical results):
//   0: 128 GRF, NB=2   1: 128 GRF, NB=1   2: 256 GRF, NB=2   3: 256 GRF, NB=1
static int fp8_pf() { static const int v = getenv("XIK_FP8_PF") ? atoi(getenv("XIK_FP8_PF")) : 0; return v; }
static int fp8_cfg() { static const int v = getenv("XIK_FP8_CFG") ? atoi(getenv("XIK_FP8_CFG")) : 1; return v; }

template <int NB, bool G256, int PF = 0, int PW = 0, int PS = 0, int ABL = 0>
void moe_fp8g_t(xik_ctx *c, const uint8_t *Wp, const uint8_t *Sp, const sycl::half *X16, int ldx, bool w13, int maxper,
                int maxslots, int rows, int K, float *Y, int ldy, size_t ystride) {
  const int KSV = fp8_ks();
  int nrb = rows / 16, nst = K / 64, per = nst / KSV;
  const bool tm = !getenv("XIK_F8TM") || atoi(getenv("XIK_F8TM")) != 0;  // tile-major layout [expert][supertile][row block]
  const int32_t *desc = c->desc, *elist = c->elist;
  size_t nthreads = (size_t)maxslots * nrb * KSV;
  auto kernel = [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    size_t gid = it.get_global_id(0);
    int ks = (int)(gid % KSV);
    size_t r1 = gid / KSV;
    int rb = (int)(r1 % nrb);
    int j = (int)(r1 / nrb);
    simd<int32_t, 16> d = block_load<int32_t, 16>(desc + j * 16);
    int cnt = d[1];
    if (cnt <= 0) return;
    int e = d[0];
    const size_t wst = tm ? (size_t)nrb * 256 : 256, sst = tm ? (size_t)nrb * 8 : 8;
    const uint32_t *wp = reinterpret_cast<const uint32_t *>(Wp) + (tm ? (((size_t)e * nst + ks * per) * nrb + rb) : (((size_t)e * nrb + rb) * nst + ks * per)) * 256;
    const uint32_t *sp = reinterpret_cast<const uint32_t *>(Sp) + (tm ? (((size_t)e * nst + ks * per) * nrb + rb) : (((size_t)e * nrb + rb) * nst + ks * per)) * 8;
    const sycl::half *xs = X16 + (size_t)ks * per * 64;
    float *Yk = Y + (size_t)ks * ystride;
    for (int g0 = 0; g0 < cnt; g0 += 8) {
      int n = cnt - g0 < 8 ? cnt - g0 : 8;
      int32_t ids[8];
      if (g0 == 0) {
#pragma unroll
        for (int r = 0; r < 8; r++) ids[r] = d[2 + r];
      } else {
        for (int r = 0; r < 8; r++) ids[r] = elist[(size_t)e * maxper + g0 + (r < n ? r : 0)];
      }
      if constexpr (NB == 0) {
        if (n <= 1) moe_fp8_body_split<1>(wp, sp, xs, ldx, w13, ids, n, per, Yk, ldy, rb, wst, sst);
        else if (n <= 2) moe_fp8_body_split<2>(wp, sp, xs, ldx, w13, ids, n, per, Yk, ldy, rb, wst, sst);
        else if (n <= 4) moe_fp8_body_split<4>(wp, sp, xs, ldx, w13, ids, n, per, Yk, ldy, rb, wst, sst);
        else moe_fp8_body_split<8>(wp, sp, xs, ldx, w13, ids, n, per, Yk, ldy, rb, wst, sst);
      } else {
        if (n <= 1) moe_fp8_body<1, NB, PF, PW, PS, ABL>(wp, sp, xs, ldx, w13, ids, n, per, Yk, ldy, rb, wst, sst);
        else if (n <= 2) moe_fp8_body<2, NB, PF, PW, PS, ABL>(wp, sp, xs, ldx, w13, ids, n, per, Yk, ldy, rb, wst, sst);
        else if (n <= 4) moe_fp8_body<4, NB, PF, PW, PS, ABL>(wp, sp, xs, ldx, w13, ids, n, per, Yk, ldy, rb, wst, sst);
        else moe_fp8_body<8, NB, PF, PW, PS, ABL>(wp, sp, xs, ldx, w13, ids, n, per, Yk, ldy, rb, wst, sst);
      }
    }
  };
  if constexpr (G256) {
    sycl::ext::oneapi::experimental::properties props{sycl::ext::intel::experimental::grf_size<256>};
    c->q.parallel_for(nd_range<1>(nthreads, expert_lws()), props, kernel);
  } else {
    c->q.parallel_for(nd_range<1>(nthreads, expert_lws()), kernel);
  }
}
// T = 1 MXFP8 experts with one struct argument and only the one-token body instantiated (XIK_F8T1, default 0 until measured); same body
// function (moe_fp8_body<1, 1>) as the generic kernel, so the arithmetic is identical.
struct F8T1Args { const uint8_t *Wp, *Sp; const sycl::half *X16; const int32_t *desc; float *Y; int ldx, w13, nrb, nst, per, ksv, ldy; size_t ystride; };
static void moe_fp8_t1(xik_ctx *c, const F8T1Args a, int maxslots) {
  c->q.parallel_for(nd_range<1>((size_t)maxslots * a.nrb * a.ksv, expert_lws()), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    const size_t gid = it.get_global_id(0);
    const int ks = (int)(gid % a.ksv); const size_t r1 = gid / a.ksv; const int rb = (int)(r1 % a.nrb), j = (int)(r1 / a.nrb);
    simd<int32_t, 16> d = block_load<int32_t, 16>(a.desc + j * 16);
    if (d[1] <= 0) return;
    const int e = d[0];
    const size_t wst = (size_t)a.nrb * 256, sst = (size_t)a.nrb * 8;
    const uint32_t *wp = reinterpret_cast<const uint32_t *>(a.Wp) + (((size_t)e * a.nst + ks * a.per) * a.nrb + rb) * 256;
    const uint32_t *sp = reinterpret_cast<const uint32_t *>(a.Sp) + (((size_t)e * a.nst + ks * a.per) * a.nrb + rb) * 8;
    const sycl::half *xs = a.X16 + (size_t)ks * a.per * 64;
    float *Yk = a.Y + (size_t)ks * a.ystride;
    int32_t ids[8];
#pragma unroll
    for (int r = 0; r < 8; r++) ids[r] = d[2 + r];
    moe_fp8_body<1, 1, 0, 0, 0>(wp, sp, xs, a.ldx, a.w13 != 0, ids, 1, a.per, Yk, a.ldy, rb, wst, sst);
  });
}
// T > 1: same, with up to N tokens of a slot handled by moe_fp8_body<N, 1> (slots with <= 8 tokens)
template <int N>
static void moe_fp8_tN(xik_ctx *c, const F8T1Args a, int maxslots) {
  c->q.parallel_for(nd_range<1>((size_t)maxslots * a.nrb * a.ksv, expert_lws()), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    const size_t gid = it.get_global_id(0);
    const int ks = (int)(gid % a.ksv); const size_t r1 = gid / a.ksv; const int rb = (int)(r1 % a.nrb), j = (int)(r1 / a.nrb);
    simd<int32_t, 16> d = block_load<int32_t, 16>(a.desc + j * 16);
    const int cnt = d[1];
    if (cnt <= 0) return;
    const int e = d[0];
    const size_t wst = (size_t)a.nrb * 256, sst = (size_t)a.nrb * 8;
    const uint32_t *wp = reinterpret_cast<const uint32_t *>(a.Wp) + (((size_t)e * a.nst + ks * a.per) * a.nrb + rb) * 256;
    const uint32_t *sp = reinterpret_cast<const uint32_t *>(a.Sp) + (((size_t)e * a.nst + ks * a.per) * a.nrb + rb) * 8;
    const sycl::half *xs = a.X16 + (size_t)ks * a.per * 64;
    float *Yk = a.Y + (size_t)ks * a.ystride;
    int32_t ids[8];
#pragma unroll
    for (int r = 0; r < 8; r++) ids[r] = d[2 + r];
    moe_fp8_body<N, 1, 0, 0, 0>(wp, sp, xs, a.ldx, a.w13 != 0, ids, cnt, a.per, Yk, a.ldy, rb, wst, sst);
  });
}
void moe_fp8g(xik_ctx *c, const uint8_t *Wp, const uint8_t *Sp, const sycl::half *X16, int ldx, bool w13, int maxper,
              int maxslots, int rows, int K, float *Y, int ldy, size_t ystride) {
  static const int f8tn = getenv("XIK_F8TN") ? atoi(getenv("XIK_F8TN")) : 0;  // T > 1, slots with <= 8 tokens: single-struct kernel per token-count class
  if (f8tn && maxper > 1 && maxper <= 8 && fp8_cfg() == 1 && fp8_pf() == 0 && (!getenv("XIK_F8TM") || atoi(getenv("XIK_F8TM")) != 0) && !getenv("XIK_FP8E_POL")) {
    const int ksv = fp8_ks(), nst = K / 64;
    F8T1Args fa{Wp, Sp, X16, c->desc, Y, ldx, w13 ? 1 : 0, rows / 16, nst, nst / ksv, ksv, ldy, ystride};
    if (maxper <= 2) moe_fp8_tN<2>(c, fa, maxslots); else if (maxper <= 4) moe_fp8_tN<4>(c, fa, maxslots); else moe_fp8_tN<8>(c, fa, maxslots);
    return;
  }
  static const int f8t1 = getenv("XIK_F8T1") ? atoi(getenv("XIK_F8T1")) : 0;
  if (f8t1 && maxper <= 1 && fp8_cfg() == 1 && fp8_pf() == 0 && (!getenv("XIK_F8TM") || atoi(getenv("XIK_F8TM")) != 0) && !getenv("XIK_FP8E_POL")) {
    const int ksv = fp8_ks(), nst = K / 64;
    F8T1Args fa{Wp, Sp, X16, c->desc, Y, ldx, w13 ? 1 : 0, rows / 16, nst, nst / ksv, ksv, ldy, ystride};
    moe_fp8_t1(c, fa, maxslots); return;
  }
  {
    static const int fpol = [] { const char *e = getenv("XIK_FP8E_POL"); if (!e) return 0; int w = 0, sc = 0; sscanf(e, "%d,%d", &w, &sc); return w * 16 + sc; }();
    if (fpol != 0 && fp8_cfg() == 1 && fp8_pf() == 0) {
#define FC(W, S) case (W) * 16 + (S): return moe_fp8g_t<1, false, 0, W, S>(c, Wp, Sp, X16, ldx, w13, maxper, maxslots, rows, K, Y, ldy, ystride);
      switch (fpol) { FC(1, 0) FC(2, 0) FC(3, 0) FC(5, 0) FC(6, 0) FC(0, 1) FC(0, 2) FC(1, 1) FC(5, 1) FC(2, 2) default: break; }
#undef FC
    }
  }
  static const int f8abl = getenv("XIK_F8ABL") ? atoi(getenv("XIK_F8ABL")) : 0;  // timing-only ablations (wrong numbers)
  if (f8abl) {
    switch (f8abl) {
      case 1: return moe_fp8g_t<1, false, 0, 0, 0, 1>(c, Wp, Sp, X16, ldx, w13, maxper, maxslots, rows, K, Y, ldy, ystride);
      case 2: return moe_fp8g_t<1, false, 0, 0, 0, 2>(c, Wp, Sp, X16, ldx, w13, maxper, maxslots, rows, K, Y, ldy, ystride);
      case 3: return moe_fp8g_t<1, false, 0, 0, 0, 3>(c, Wp, Sp, X16, ldx, w13, maxper, maxslots, rows, K, Y, ldy, ystride);
      case 4: return moe_fp8g_t<1, false, 0, 0, 0, 4>(c, Wp, Sp, X16, ldx, w13, maxper, maxslots, rows, K, Y, ldy, ystride);
      default: return moe_fp8g_t<1, false, 0, 0, 0, 5>(c, Wp, Sp, X16, ldx, w13, maxper, maxslots, rows, K, Y, ldy, ystride);
    }
  }
  if (fp8_cfg() == 1 && fp8_pf() == 1) return moe_fp8g_t<1, false, 1>(c, Wp, Sp, X16, ldx, w13, maxper, maxslots, rows, K, Y, ldy, ystride);
  if (fp8_cfg() == 1 && fp8_pf() == 2) return moe_fp8g_t<1, false, 2>(c, Wp, Sp, X16, ldx, w13, maxper, maxslots, rows, K, Y, ldy, ystride);
  switch (fp8_cfg()) {
    case 1: return moe_fp8g_t<1, false>(c, Wp, Sp, X16, ldx, w13, maxper, maxslots, rows, K, Y, ldy, ystride);
    case 2: return moe_fp8g_t<2, true>(c, Wp, Sp, X16, ldx, w13, maxper, maxslots, rows, K, Y, ldy, ystride);
    case 3: return moe_fp8g_t<1, true>(c, Wp, Sp, X16, ldx, w13, maxper, maxslots, rows, K, Y, ldy, ystride);
    case 4: return moe_fp8g_t<0, false>(c, Wp, Sp, X16, ldx, w13, maxper, maxslots, rows, K, Y, ldy, ystride);  // split halves
    default: return moe_fp8g_t<2, false>(c, Wp, Sp, X16, ldx, w13, maxper, maxslots, rows, K, Y, ldy, ystride);
  }
}

// ================================================================ INT8 DPAS path for MXFP8 layers (XIK_INT8=1, lossy)
// The MXFP8 weights are re-quantised once at load into signed 8-bit integers with one bf16 scale per (row, 32-element
// block):  q = clamp(rint(w / s), -127, 127),  s = bf16(max|w| / 127)  (measured error ~0.55% RMS, about 1/7 of the e4m3
// rounding itself).  The integers are DPAS B operands as they are (no unpacking at run time).
// Activations are quantised per token to int16 (scale max|x| / 32767) and split in a signed high and an unsigned low
// byte plane; both planes go through s8/u8 DPAS and  acc = hi * 256 + lo.
//   Wi[e][rb16][kb32][r=8][n=16] dwords: dword (r, n) = bytes q[n][32*kb + 4r .. 4r+3]
//   Si[e][rb16][kb32][n=16]      bf16 scales
void k_requant_int8(xik_ctx *c, const uint8_t *raw, const uint8_t *sraw, uint32_t *dst, uint16_t *sdst, int rows, int K) {
  int nrb = rows / 16, nkb = K / 32;
  size_t items = (size_t)NE * nrb * nkb * 16;
  c->q.parallel_for(range<1>(items), [=](id<1> id) {
    size_t i = id[0];
    int n = (int)(i % 16);
    size_t t = i / 16;
    int kb = (int)(t % nkb);
    t /= nkb;
    int rb = (int)(t % nrb);
    int e = (int)(t / nrb);
    size_t row = (size_t)e * rows + rb * 16 + n;
    float scl = sycl::bit_cast<float>((uint32_t)sraw[row * nkb + kb] << 23);  // 2^(s-127)
    float w[32], mx = 0.f;
    for (int k = 0; k < 32; k++) {
      uint32_t b = raw[row * K + (size_t)kb * 32 + k];
      w[k] = e4m3(b) * scl;
      mx = sycl::fmax(mx, sycl::fabs(w[k]));
    }
    float sc = rbf(mx / 127.0f);
    if (sc == 0.f) sc = 1.0f;
    float inv = 1.0f / sc;
    uint32_t *wd = dst + (((size_t)e * nrb + rb) * nkb + kb) * 128;
    for (int r = 0; r < 8; r++) {
      uint32_t word = 0;
      for (int j = 0; j < 4; j++) {
        int q = (int)sycl::rint(w[4 * r + j] * inv);
        q = sycl::clamp(q, -127, 127);
        word |= (uint32_t)(q & 0xFF) << (8 * j);
      }
      wd[r * 16 + n] = word;
    }
    sdst[(((size_t)e * nrb + rb) * nkb + kb) * 16 + n] = (uint16_t)(sycl::bit_cast<uint32_t>(sc) >> 16);
  });
}

// per token: int16 quantisation of x (bf16-valued fp32): hi (s8) and lo (u8) byte planes, scale sx = max|x| / 32767
void k_quant_act16(xik_ctx *c, const float *x, int ldx, int K, int rows, int8_t *hi, uint8_t *lo, float *sx) {
  c->q.parallel_for(nd_range<1>((size_t)rows * 256, 256), [=](nd_item<1> it) {
    int r = it.get_group(0), l = it.get_local_id(0);
    float mx = 0.f;
    for (int k = l; k < K; k += 256) mx = sycl::fmax(mx, sycl::fabs(x[(size_t)r * ldx + k]));
    mx = reduce_over_group(it.get_group(), mx, maximum<float>());
    float s = mx > 0.f ? mx / 32767.0f : 1.0f;
    float inv = 1.0f / s;
    if (l == 0) sx[r] = s;
    for (int k = l; k < K; k += 256) {
      int q = (int)sycl::rint(x[(size_t)r * ldx + k] * inv);
      q = sycl::clamp(q, -32767, 32767);
      hi[(size_t)r * K + k] = (int8_t)(q >> 8);  // arithmetic shift: floor(q / 256)
      lo[(size_t)r * K + k] = (uint8_t)(q & 0xFF);
    }
  });
}

template <int R>
ESIMD_INLINE void moe_i8_body(const uint32_t *wp, const uint16_t *sp, const int8_t *xhi, const uint8_t *xlo, const float *sxp,
                              int Kx, bool w13, const int32_t *ids, int cnt, int nkb, float *Y, int ldy, int rb) {
  using namespace es;
  simd<float, 16 * R> acc = 0.f;
  const uint32_t *hr[R], *lr[R];
  float sx[R];
#pragma unroll
  for (int r = 0; r < R; r++) {
    int p = ids[r < cnt ? r : 0];
    int row = w13 ? p / TOPK : p;
    hr[r] = reinterpret_cast<const uint32_t *>(xhi + (size_t)row * Kx);
    lr[r] = reinterpret_cast<const uint32_t *>(xlo + (size_t)row * Kx);
    sx[r] = sxp[row];
  }
  for (int kb = 0; kb < nkb; kb++) {
    simd<uint32_t, 128> B = block_load<uint32_t, 128>(wp + (size_t)kb * 128);
    simd<uint16_t, 16> sb16 = block_load<uint16_t, 16>(sp + (size_t)kb * 16);
    simd<uint32_t, 16> sbits = convert<uint32_t>(sb16) << 16;
    simd<float, 16> sc = sbits.template bit_cast_view<float>();
    simd<int32_t, 8 * R> ah, al;
#pragma unroll
    for (int r = 0; r < R; r++) {
      simd<uint32_t, 8> h8 = block_load<uint32_t, 8>(hr[r] + (size_t)kb * 8);
      simd<uint32_t, 8> l8 = block_load<uint32_t, 8>(lr[r] + (size_t)kb * 8);
      ah.template select<8, 1>(8 * r) = h8.template bit_cast_view<int32_t>();
      al.template select<8, 1>(8 * r) = l8.template bit_cast_view<int32_t>();
    }
    simd<int32_t, 128> Bi = B.template bit_cast_view<int32_t>();
    simd<int32_t, 16 * R> z = 0;
    simd<int32_t, 16 * R> rh = xmx::dpas<8, R, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::s8, xmx::dpas_argument_type::s8>(z, Bi, ah);
    simd<int32_t, 16 * R> rl = xmx::dpas<8, R, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::s8, xmx::dpas_argument_type::u8>(z, Bi, al);
    simd<float, 16 * R> f = convert<float>(rh) * 256.0f + convert<float>(rl);
#pragma unroll
    for (int r = 0; r < R; r++) acc.template select<16, 1>(16 * r) += f.template select<16, 1>(16 * r) * sc;
  }
#pragma unroll
  for (int r = 0; r < R; r++)
    if (r < cnt) {
      simd<float, 16> o = acc.template select<16, 1>(16 * r) * sx[r];
      o.copy_to(Y + (size_t)ids[r] * ldy + rb * 16);
    }
}

void moe_i8g(xik_ctx *c, const uint8_t *Wi, const uint8_t *Si, const int8_t *xhi, const uint8_t *xlo, const float *sx, int Kx,
             bool w13, int maxper, int maxslots, int rows, int K, float *Y, int ldy) {
  int nrb = rows / 16, nkb = K / 32;
  const int32_t *desc = c->desc, *elist = c->elist;
  size_t nthreads = (size_t)maxslots * nrb;
  c->q.parallel_for(nd_range<1>(nthreads, 16), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    size_t gid = it.get_global_id(0);
    int rb = (int)(gid % nrb);
    int j = (int)(gid / nrb);
    simd<int32_t, 16> d = block_load<int32_t, 16>(desc + j * 16);
    int cnt = d[1];
    if (cnt <= 0) return;
    int e = d[0];
    const uint32_t *wp = reinterpret_cast<const uint32_t *>(Wi) + ((size_t)e * nrb + rb) * nkb * 128;
    const uint16_t *sp = reinterpret_cast<const uint16_t *>(Si) + ((size_t)e * nrb + rb) * nkb * 16;
    for (int g0 = 0; g0 < cnt; g0 += 8) {
      int n = cnt - g0 < 8 ? cnt - g0 : 8;
      int32_t ids[8];
      if (g0 == 0) {
#pragma unroll
        for (int r = 0; r < 8; r++) ids[r] = d[2 + r];
      } else {
        for (int r = 0; r < 8; r++) ids[r] = elist[(size_t)e * maxper + g0 + (r < n ? r : 0)];
      }
      if (n <= 1) moe_i8_body<1>(wp, sp, xhi, xlo, sx, Kx, w13, ids, n, nkb, Y, ldy, rb);
      else if (n <= 2) moe_i8_body<2>(wp, sp, xhi, xlo, sx, Kx, w13, ids, n, nkb, Y, ldy, rb);
      else if (n <= 4) moe_i8_body<4>(wp, sp, xhi, xlo, sx, Kx, w13, ids, n, nkb, Y, ldy, rb);
      else moe_i8_body<8>(wp, sp, xhi, xlo, sx, Kx, w13, ids, n, nkb, Y, ldy, rb);
    }
  });
}
static bool use_int8() { static const bool v = getenv("XIK_INT8") != nullptr; return v; }

void k_cvt_f16(xik_ctx *c, const float *x, sycl::half *y, size_t n) {
  if (abl_mask() & 16) return;
  c->q.parallel_for(range<1>(n), [=](id<1> i) { y[i[0]] = (sycl::half)x[i[0]]; });
}

// ------------------------------------------------------------ elementwise
void k_embed(xik_ctx *c, int T) {
  const int32_t *ids = c->ids_d;
  const uint16_t *emb = c->embed, *nw = c->embed_norm;
  float *out = c->stream;
  c->q.parallel_for(nd_range<1>((size_t)T * 256, 256), [=](nd_item<1> it) {
    int t = it.get_group(0), l = it.get_local_id(0);
    const uint16_t *row = emb + (size_t)ids[t] * D;
    float v[9], ss = 0.f;
    for (int i = 0; i < 9; i++) { v[i] = bf2f(row[l + i * 256]); ss += v[i] * v[i]; }
    ss = reduce_over_group(it.get_group(), ss, plus<float>());
    float inv = sycl::rsqrt(ss / D + EPS);
    for (int i = 0; i < 9; i++) out[(size_t)t * D + l + i * 256] = v[i] * inv * bf2f(nw[l + i * 256]);
  });
}

struct MixArgs {
  const float *st[5];
  int ns;
  const float *qry[4];
  int nq;
  float *out[4];
};

// attention-residual mix: normalise each state, softmax over states of <query, state>.
// One work-group per token; all dot products are reduced together (one barrier).
template <int NS, int NQ>
void k_mix_t(xik_ctx *c, const MixArgs &a, int T) {
  const float qscale = 1.0f / sycl::sqrt((float)D);
  c->q.submit([&](handler &h) {
    local_accessor<float, 1> red(range<1>(16 * 32), h);
    h.parallel_for(nd_range<1>((size_t)T * 256, 256), [=](nd_item<1> it) SUBGROUP16 {
      int t = it.get_group(0), l = it.get_local_id(0);
      auto sg = it.get_sub_group();
      int sgid = l / 16, lane = l % 16;
      float xv[5][9];
      float qv[4][9];
      float part[25];
      for (int j = 0; j < NQ; j++)
        for (int i = 0; i < 9; i++) qv[j][i] = a.qry[j][l + i * 256] * qscale;
      for (int b = 0; b < NS; b++) {
        float ss = 0.f;
        for (int i = 0; i < 9; i++) { xv[b][i] = a.st[b][(size_t)t * D + l + i * 256]; ss += xv[b][i] * xv[b][i]; }
        part[b] = ss;
        for (int j = 0; j < NQ; j++) {
          float s = 0.f;
          for (int i = 0; i < 9; i++) s += qv[j][i] * xv[b][i];
          part[5 + b * NQ + j] = s;
        }
      }
      int nv = 5 + NS * NQ;
      for (int v = 0; v < nv; v++) {
        float r = reduce_over_group(sg, part[v], plus<float>());
        if (lane == 0) red[sgid * 32 + v] = r;
      }
      group_barrier(it.get_group());
      float tot[25];
      for (int v = 0; v < nv; v++) {
        float s = 0.f;
        for (int g = 0; g < 16; g++) s += red[g * 32 + v];
        tot[v] = s;
      }
      float inv[5];
      for (int b = 0; b < NS; b++) inv[b] = sycl::rsqrt(tot[b] / D + EPS);
      for (int j = 0; j < NQ; j++) {
        float sc[5], mx = -3.0e38f;
        for (int b = 0; b < NS; b++) { sc[b] = tot[5 + b * NQ + j] * inv[b]; mx = sycl::fmax(mx, sc[b]); }
        float den = 0.f;
        for (int b = 0; b < NS; b++) { sc[b] = sycl::exp(sc[b] - mx); den += sc[b]; }
        for (int b = 0; b < NS; b++) sc[b] = sc[b] / den * inv[b];
        for (int i = 0; i < 9; i++) {
          float o = 0.f;
          for (int b = 0; b < NS; b++) o += sc[b] * xv[b][i];
          a.out[j][(size_t)t * D + l + i * 256] = o;
        }
      }
    });
  });
}

void k_mix(xik_ctx *c, const MixArgs &a, int T) {
  if (abl_mask() & 2) return;
  if (abl_mask() & 2048) {  // ablation: same launch, trivial work (copy of the newest block to every output) -> separates launch/boundary cost from the mix work
    const float *src = a.st[a.ns - 1]; float *o0 = a.out[0], *o1 = a.out[1], *o2 = a.out[2], *o3 = a.out[3]; const int nq = a.nq;
    c->q.parallel_for(nd_range<1>((size_t)T * D, 256), [=](nd_item<1> it) {
      size_t i = it.get_global_id(0); float v = src[i]; o0[i] = v; if (nq > 1) o1[i] = v; if (nq > 2) o2[i] = v; if (nq > 3) o3[i] = v; });
    return;
  }
#define MIXCASE(S, Q) if (a.ns == S && a.nq == Q) return k_mix_t<S, Q>(c, a, T);
  MIXCASE(2, 1) MIXCASE(3, 1) MIXCASE(4, 1) MIXCASE(5, 1)
  MIXCASE(2, 3) MIXCASE(3, 3) MIXCASE(4, 3) MIXCASE(5, 3)
  MIXCASE(2, 4)
#undef MIXCASE
  throw std::runtime_error("unsupported mix shape");
}

struct NormArgs {
  const float *x[3];
  const uint16_t *w[3];
  float *out[3];
  int n;
};
// out = rbf(rms(x) * w) for up to 3 independent (x, w, out) triples
template <int N>
void k_wnorm_t(xik_ctx *c, const NormArgs &a, int T) {
  c->q.parallel_for(nd_range<1>((size_t)T * N * 256, 256), [=](nd_item<1> it) {
    int gi = it.get_group(0), l = it.get_local_id(0);
    int t = gi / N, k = gi % N;
    float v[9], ss = 0.f;
    for (int i = 0; i < 9; i++) { v[i] = a.x[k][(size_t)t * D + l + i * 256]; ss += v[i] * v[i]; }
    ss = reduce_over_group(it.get_group(), ss, plus<float>());
    float inv = sycl::rsqrt(ss / D + EPS);
    for (int i = 0; i < 9; i++) a.out[k][(size_t)t * D + l + i * 256] = rbf(v[i] * inv * bf2f(a.w[k][l + i * 256]));
  });
}
void k_wnorm(xik_ctx *c, const NormArgs &a, int T) { if (abl_mask() & 4) return; if (a.n == 1) k_wnorm_t<1>(c, a, T); else k_wnorm_t<3>(c, a, T); }

struct PairArgs {
  const float *dest[3];
  const float *msg[3];
  float *pair[3];
  int n;
};
template <int N>
void k_pairnorm_t(xik_ctx *c, const PairArgs &a, int T) {
  c->q.parallel_for(nd_range<1>((size_t)T * N * 2 * 256, 256), [=](nd_item<1> it) {
    int gi = it.get_group(0), l = it.get_local_id(0);
    int h = gi % 2, k = (gi / 2) % N, t = gi / (2 * N);
    const float *x = h ? a.msg[k] : a.dest[k];
    float v[9], ss = 0.f;
    for (int i = 0; i < 9; i++) { v[i] = x[(size_t)t * D + l + i * 256]; ss += v[i] * v[i]; }
    ss = reduce_over_group(it.get_group(), ss, plus<float>());
    float inv = sycl::rsqrt(ss / D + EPS);
    for (int i = 0; i < 9; i++) a.pair[k][(size_t)t * 2 * D + h * D + l + i * 256] = rbf(v[i] * inv);
  });
}
void k_pairnorm(xik_ctx *c, const PairArgs &a, int T) { if (a.n == 1) k_pairnorm_t<1>(c, a, T); else k_pairnorm_t<3>(c, a, T); }

struct BlendArgs {
  const float *dest[3], *msg[3], *g[3], *f[3];
  const uint16_t *nw[3];
  float *out[3];
  int n;
};
// out = rbf(rms((1 - tanh f) * dest + tanh g * msg) * w)
template <int N>
void k_blend_t(xik_ctx *c, const BlendArgs &a, int T) {
  const bool lat = lat_on();
  c->q.parallel_for(nd_range<1>((size_t)T * N * 256, 256), [=](nd_item<1> it) {
    int gi = it.get_group(0), l = it.get_local_id(0);
    int t = gi / N, k = gi % N;
    float v[9], ss = 0.f;
    if (lat) {
      // all 36 independent loads are issued before the first use (one latency instead of nine); arithmetic order unchanged
      float fv[9], gv[9], dv[9], mv[9];
#pragma unroll
      for (int i = 0; i < 9; i++) {
        size_t o = (size_t)t * D + l + i * 256;
        fv[i] = a.f[k][o]; gv[i] = a.g[k][o]; dv[i] = a.dest[k][o]; mv[i] = a.msg[k][o];
      }
#pragma unroll
      for (int i = 0; i < 9; i++) {
        v[i] = (1.f - sycl::tanh(fv[i])) * dv[i] + sycl::tanh(gv[i]) * mv[i];
        ss += v[i] * v[i];
      }
    } else {
      for (int i = 0; i < 9; i++) {
        size_t o = (size_t)t * D + l + i * 256;
        v[i] = (1.f - sycl::tanh(a.f[k][o])) * a.dest[k][o] + sycl::tanh(a.g[k][o]) * a.msg[k][o];
        ss += v[i] * v[i];
      }
    }
    ss = reduce_over_group(it.get_group(), ss, plus<float>());
    float inv = sycl::rsqrt(ss / D + EPS);
    for (int i = 0; i < 9; i++) a.out[k][(size_t)t * D + l + i * 256] = rbf(v[i] * inv * bf2f(a.nw[k][l + i * 256]));
  });
}
// ---- tanh-input statistics (XIK_TANH_HIST=1): histograms of the controller gate inputs f and g (the arguments of tanh in k_blend) over every
// logical visit of a run.  Observation only: the statistics kernel reads f and g after k_blend has been enqueued; results are unchanged.
// Layout per tensor (0 = f "forget", 1 = g "gain"): lin[2048] |x| in steps of 1/256 below 8, mid[64] steps of 1/4 in [8,24), expo[256] float exponent field,
// cnt[8] = {n, negative, zero, nonfinite, |x|>=19.06 (saturation), |x|<2^-12, min key, max key}; ord[48][4] = {n, sum|x| (x1e3 fixed), max|x| key, n(|x|>=19.06)}.
struct ThHist { uint32_t lin[2048], mid[64], expo[256], cnt[8], ord[48][4]; };
static thread_local ThHist *g_th = nullptr;   // device, [2]
static thread_local int g_th_ctr = 0;
static bool th_on() { static const bool v = getenv("XIK_TANH_HIST") && atoi(getenv("XIK_TANH_HIST")); return v; }
static inline uint32_t th_key(float x) { uint32_t b = sycl::bit_cast<uint32_t>(x); return (b & 0x80000000u) ? ~b : (b | 0x80000000u); }  // monotone float -> uint
static void th_record(xik_ctx *c, const BlendArgs &a, int T) {
  if (!g_th) { g_th = sycl::malloc_device<ThHist>(2, c->q.q); c->q.memset(g_th, 0, 2 * sizeof(ThHist)).wait(); uint32_t init[2] = {0xFFFFFFFFu, 0u}; for (int t = 0; t < 2; t++) { c->q.memcpy(&g_th[t].cnt[6], &init[0], 4).wait(); c->q.memcpy(&g_th[t].cnt[7], &init[1], 4).wait(); } }
  const int ord = g_th_ctr++ % 48;
  ThHist *H = g_th;
  for (int k = 0; k < a.n; k++)
    for (int tsr = 0; tsr < 2; tsr++) {
      const float *x = tsr ? a.g[k] : a.f[k];
      c->q.parallel_for(range<1>((size_t)T * D), [=](id<1> id) {
        float v = x[id[0]]; float av = sycl::fabs(v); uint32_t bits = sycl::bit_cast<uint32_t>(av);
        ThHist &h = H[tsr];
        using AR = sycl::atomic_ref<uint32_t, sycl::memory_order::relaxed, sycl::memory_scope::device, sycl::access::address_space::global_space>;
        AR(h.cnt[0]).fetch_add(1);
        if (v < 0.f) AR(h.cnt[1]).fetch_add(1);
        if (v == 0.f) AR(h.cnt[2]).fetch_add(1);
        if (!(av < 3.0e38f)) AR(h.cnt[3]).fetch_add(1);
        if (av >= 19.06f) AR(h.cnt[4]).fetch_add(1);
        if (av < 2.44140625e-4f) AR(h.cnt[5]).fetch_add(1);
        if (av < 8.0f) AR(h.lin[(int)(av * 256.f)]).fetch_add(1); else if (av < 24.f) AR(h.mid[(int)((av - 8.f) * 4.f)]).fetch_add(1);
        AR(h.expo[(bits >> 23) & 255]).fetch_add(1);
        uint32_t key = th_key(v);
        sycl::atomic_ref<uint32_t, sycl::memory_order::relaxed, sycl::memory_scope::device, sycl::access::address_space::global_space>(h.cnt[6]).fetch_min(key);
        sycl::atomic_ref<uint32_t, sycl::memory_order::relaxed, sycl::memory_scope::device, sycl::access::address_space::global_space>(h.cnt[7]).fetch_max(key);
        AR(h.ord[ord][0]).fetch_add(1);
        AR(h.ord[ord][1]).fetch_add((uint32_t)(sycl::fmin(av, 1000.f) * 1000.f));
        sycl::atomic_ref<uint32_t, sycl::memory_order::relaxed, sycl::memory_scope::device, sycl::access::address_space::global_space>(h.ord[ord][2]).fetch_max(bits);
        if (av >= 19.06f) AR(h.ord[ord][3]).fetch_add(1);
      });
    }
}
extern "C" int xik_tanh_dump(xik_ctx *c, const char *path) {
  try {
    c->q.wait();
    if (!g_th) return 0;
    std::vector<ThHist> h(2); c->q.memcpy(h.data(), g_th, 2 * sizeof(ThHist)).wait();
    FILE *f = fopen(path, "wb"); if (!f) throw std::runtime_error("cannot write tanh histogram");
    fwrite(h.data(), sizeof(ThHist), 2, f); fclose(f);
    fprintf(stderr, "tanh histogram: %u values per tensor written to %s\n", h[0].cnt[0], path);
    return 0;
  } catch (std::exception &e) { g_err = e.what(); return 1; }
}
void k_blend(xik_ctx *c, const BlendArgs &a, int T) {
  if (a.n == 1) k_blend_t<1>(c, a, T); else k_blend_t<3>(c, a, T);
  if (th_on()) th_record(c, a, T);
}

// ------------------------------------------------------------- short conv
// Depthwise causal conv over [3 state | T chunk], taps lag 0..3, fp32, bf16 output.
// Static weights (bf16 [C,1,4], tap j multiplies x[t-3+j]) or dynamic taps.
// The new 3-row history is written to `state_new` (ping-pong), so the kernel
// never overwrites what other work-items still read.
struct ConvArgs {
  const float *x;          // [T, C]
  const float *state;      // [3, C] oldest first (read)
  float *state_new;        // [3, C] (written)
  float *out;              // [T, C]
  const float *add_to;     // optional: out = add_to + conv
  int C, T;
  const uint16_t *wst;     // static weights [C,1,4]
  const uint16_t *sw;      // dynamic: static_w [4, C]
  const float *dyn;        // dynamic: [T, heads*4]
  int heads;
  float denom;
};
inline float conv_in(const ConvArgs &a, int t, int lag, int ch) {
  int s = t - lag;
  return s >= 0 ? a.x[(size_t)s * a.C + ch] : a.state[(size_t)(3 + s) * a.C + ch];
}
inline float conv_one(const ConvArgs &a, int t, int ch) {
  float acc = 0.f;
  if (a.wst) {
    for (int lag = 0; lag < 4; lag++) acc += bf2f(a.wst[(size_t)ch * 4 + (3 - lag)]) * conv_in(a, t, lag, ch);
  } else {
    int cph = a.C / a.heads, h = ch / cph;
    for (int lag = 0; lag < 4; lag++) {
      float w = bf2f(a.sw[(size_t)lag * a.C + ch]) + a.dyn[(size_t)t * a.heads * 4 + h * 4 + lag];
      acc += w * conv_in(a, t, lag, ch);
    }
  }
  return rbf((acc + a.x[(size_t)t * a.C + ch]) / a.denom);
}
inline void conv_state_write(const ConvArgs &a, int idx) {
  int s = idx / a.C, ch = idx % a.C;
  int src = a.T - 3 + s;
  a.state_new[idx] = src >= 0 ? a.x[(size_t)src * a.C + ch] : a.state[(size_t)(a.T + s) * a.C + ch];
}
void k_conv(xik_ctx *c, const ConvArgs &a) {
  if (abl_mask() & 8) return;
  size_t n = (size_t)a.T * a.C;
  size_t extra = a.state_new ? 3 * (size_t)a.C : 0;
  c->q.parallel_for(range<1>(n + extra), [=](id<1> i) {
    if (i[0] < n) {
      int t = (int)(i[0] / a.C), ch = (int)(i[0] % a.C);
      float v = conv_one(a, t, ch);
      a.out[i[0]] = a.add_to ? a.add_to[i[0]] + v : v;
    } else {
      conv_state_write(a, (int)(i[0] - n));
    }
  });
}

// ---- fused single-work-group chains for T == 1 (same arithmetic as k_conv / k_mix_t / k_wnorm_t, one launch)
//   CONV: the newest state stream is the output of the short conv (computed in registers, also stored and the conv history written);
//   NN > 0: the NN mix outputs are RMS-normalised with the weights of NormArgs (as k_wnorm_t).
template <int NS, int NQ, bool CONV, int NN>
void k_chain_t(xik_ctx *c, const ConvArgs &ca, const MixArgs &a, const NormArgs &na) {
  const float qscale = 1.0f / sycl::sqrt((float)D);
  c->q.submit([&](handler &h) {
    local_accessor<float, 1> red(range<1>(16 * 32), h);
    h.parallel_for(nd_range<1>((size_t)256, 256), [=](nd_item<1> it) SUBGROUP16 {
      int l = it.get_local_id(0);
      auto sg = it.get_sub_group();
      int sgid = l / 16, lane = l % 16;
      float xv[NS][9];
      float qv[NQ][9];
      float part[5 + 5 * NQ];
      for (int j = 0; j < NQ; j++)
        for (int i = 0; i < 9; i++) qv[j][i] = a.qry[j][l + i * 256] * qscale;
      for (int b = 0; b < NS; b++) {
        float ss = 0.f;
        if (CONV && b == NS - 1) {
          for (int i = 0; i < 9; i++) {
            int ch = l + i * 256;
            float v = conv_one(ca, 0, ch);
            float o = ca.add_to ? ca.add_to[ch] + v : v;
            ca.out[ch] = o; xv[b][i] = o; ss += o * o;
          }
          if (ca.state_new) for (int idx = l; idx < 3 * D; idx += 256) conv_state_write(ca, idx);
        } else {
          for (int i = 0; i < 9; i++) { xv[b][i] = a.st[b][l + i * 256]; ss += xv[b][i] * xv[b][i]; }
        }
        part[b] = ss;
        for (int j = 0; j < NQ; j++) {
          float s2 = 0.f;
          for (int i = 0; i < 9; i++) s2 += qv[j][i] * xv[b][i];
          part[5 + b * NQ + j] = s2;
        }
      }
      int nv = 5 + NS * NQ;
      for (int v = 0; v < nv; v++) {
        float r = reduce_over_group(sg, part[v], plus<float>());
        if (lane == 0) red[sgid * 32 + v] = r;
      }
      group_barrier(it.get_group());
      float tot[5 + 5 * NQ];
      for (int v = 0; v < nv; v++) {
        float s2 = 0.f;
        for (int g = 0; g < 16; g++) s2 += red[g * 32 + v];
        tot[v] = s2;
      }
      float inv[5];
      for (int b = 0; b < NS; b++) inv[b] = sycl::rsqrt(tot[b] / D + EPS);
      for (int j = 0; j < NQ; j++) {
        float sc[5], mx = -3.0e38f;
        for (int b = 0; b < NS; b++) { sc[b] = tot[5 + b * NQ + j] * inv[b]; mx = sycl::fmax(mx, sc[b]); }
        float den = 0.f;
        for (int b = 0; b < NS; b++) { sc[b] = sycl::exp(sc[b] - mx); den += sc[b]; }
        for (int b = 0; b < NS; b++) sc[b] = sc[b] / den * inv[b];
        float ov[9], ss = 0.f;
        for (int i = 0; i < 9; i++) {
          float o = 0.f;
          for (int b = 0; b < NS; b++) o += sc[b] * xv[b][i];
          ov[i] = o; a.out[j][l + i * 256] = o; ss += o * o;
        }
        if (NN > 0) {
          ss = reduce_over_group(it.get_group(), ss, plus<float>());
          float nr = sycl::rsqrt(ss / D + EPS);
          for (int i = 0; i < 9; i++) na.out[j][l + i * 256] = rbf(ov[i] * nr * bf2f(na.w[j][l + i * 256]));
        }
      }
    });
  });
}
// returns false when the shape is not covered (caller runs the separate kernels)
static int chain_mask() { static const int v = getenv("XIK_CHAIN") ? atoi(getenv("XIK_CHAIN")) : 0; return v; }
static bool chain_on() { return chain_mask() != 0; }
bool k_chain(xik_ctx *c, const ConvArgs *ca, const MixArgs &a, const NormArgs *na) {
  if (!chain_on() || abl_mask()) return false;
  ConvArgs cz{}; NormArgs nz{};
  const int nn = na ? na->n : 0;
  if (nn != 0 && nn != a.nq) return false;
#define CH(S, Q, CV, NN) if (a.ns == S && a.nq == Q && (ca != nullptr) == CV && (nn > 0) == (NN > 0)) { k_chain_t<S, Q, CV, NN>(c, ca ? *ca : cz, a, na ? *na : nz); return true; }
#define CHS(S) CH(S, 1, true, 0) CH(S, 1, true, 1) CH(S, 1, false, 1) CH(S, 3, false, 3) CH(S, 3, false, 0) CH(S, 1, false, 0)
  CHS(2) CHS(3) CHS(4) CHS(5)
#undef CHS
#undef CH
  return false;
}

// ------------------------------------------------------------- attention
// per (t, head): q clip with scale; r clip with scale. One sub-group per (t,h).
void k_qr_clip(xik_ctx *c, const LayerW &lw, int T) {
  if (abl_mask() & 64) return;
  float *q = c->qb, *r = c->rb;
  const uint16_t *qs = lw.q_clip, *rs = lw.rel_clip;
  c->q.parallel_for(nd_range<1>((size_t)T * NH * 16, 16), [=](nd_item<1> it) SUBGROUP16 {
    auto sg = it.get_sub_group();
    int lane = sg.get_local_linear_id();
    int idx = it.get_group(0);
    int t = idx / NH, h = idx % NH;
    float *qp = q + (size_t)t * QD + h * HD;
    float v[8], ss = 0.f;
    for (int i = 0; i < 8; i++) { v[i] = qp[lane + i * 16] * bf2f(qs[h * HD + lane + i * 16]); ss += v[i] * v[i]; }
    ss = reduce_over_group(sg, ss, plus<float>());
    float f = sycl::fmin(QK_CLIP / (sycl::sqrt(ss) + 1e-6f), 1.0f);
    for (int i = 0; i < 8; i++) qp[lane + i * 16] = rbf(v[i] * f);
    float *rp = r + (size_t)t * RD + h * DREL;
    float rv = rp[lane] * bf2f(rs[h * DREL + lane]);
    float s2 = reduce_over_group(sg, rv * rv, plus<float>());
    float f2 = sycl::fmin(REL_CLIP / (sycl::sqrt(s2) + 1e-6f), 1.0f);
    rp[lane] = rbf(rv * f2);
  });
}

// K/V: conv (static or dynamic) -> clip(k)/rms(v) -> cache, plus the new conv histories.
// One group per (t, kv head); extra groups write the state.
void k_kv(xik_ctx *c, const LayerW &lw, int slot, bool local, int T, int pos0) {
  int par = c->cpar[slot];
  float *so = c->convst[slot][par], *sn = c->defer ? nullptr : c->convst[slot][1 - par];
  ConvArgs ak{c->kb, so, sn, nullptr, nullptr, KVD, T, local ? lw.k_conv : nullptr, lw.k_static, c->dynk, NKV,
              local ? 2.2360679775f : 3.0f};
  ConvArgs av{c->vb, so + 3 * KVD, sn ? sn + 3 * KVD : nullptr, nullptr, nullptr, KVD, T, local ? lw.v_conv : nullptr, lw.v_static,
              c->dynv, NKV, local ? 2.2360679775f : 3.0f};
  float *kc = c->kcache[slot], *vc = c->vcache[slot];
  const bool kbf = c->kbf16;
  const int32_t *dpp = c->dparams;
  int ngrp = T * NKV, nst = sn ? 3 * KVD / HD : 0;
  // XIK_FUSE3 (default on): the per-head q / r clipping (k_qr_clip) runs as extra work-groups of this launch (one group of 128 threads per (token, head))
  static const bool f3 = !getenv("XIK_FUSE3") || atoi(getenv("XIK_FUSE3")) != 0;
  const bool qr = f3 && !(abl_mask() & 64);
  float *qq = c->qb, *rr = c->rb; const uint16_t *qcl = lw.q_clip, *rcl = lw.rel_clip;
  const int nqr = qr ? T * NH : 0;
  const PfSlot pf = take_pf();
  c->q.parallel_for(nd_range<1>((size_t)(ngrp + nst + nqr) * HD, HD), [=](nd_item<1> it) {
    if (pf.n) PF_ISSUE(pf, it.get_global_linear_id(), it.get_global_range(0));
    int idx = it.get_group(0), d = it.get_local_id(0);
    if (idx >= ngrp + nst) {
      const int j = idx - ngrp - nst, t = j / NH, h = j % NH;
      auto g = it.get_group();
      float *qp = qq + (size_t)t * QD + h * HD;
      const float v = qp[d] * bf2f(qcl[h * HD + d]);
      const float ss = reduce_over_group(g, v * v, plus<float>());
      const float f = sycl::fmin(QK_CLIP / (sycl::sqrt(ss) + 1e-6f), 1.0f);
      qp[d] = rbf(v * f);
      float *rp = rr + (size_t)t * RD + h * DREL;
      const float rv = d < DREL ? rp[d] * bf2f(rcl[h * DREL + d]) : 0.f;
      const float s2 = reduce_over_group(g, rv * rv, plus<float>());
      const float f2 = sycl::fmin(REL_CLIP / (sycl::sqrt(s2) + 1e-6f), 1.0f);
      if (d < DREL) rp[d] = rbf(rv * f2);
      return;
    }
    if (idx >= ngrp) {
      int j = (idx - ngrp) * HD + d;
      conv_state_write(ak, j);
      conv_state_write(av, j);
      return;
    }
    int t = idx / NKV, h = idx % NKV;
    int ch = h * HD + d;
    float kv = conv_one(ak, t, ch);
    float vv = conv_one(av, t, ch);
    auto g = it.get_group();
    float ks = reduce_over_group(g, kv * kv, plus<float>());
    float vs = reduce_over_group(g, vv * vv, plus<float>());
    float f = sycl::fmin(QK_CLIP / (sycl::sqrt(ks) + 1e-6f), 1.0f);
    int pos = dpp[0] + t;
    size_t slotpos = local ? (pos % RING) : pos;
    if (kbf) reinterpret_cast<uint16_t *>(kc)[slotpos * KVD + ch] = (uint16_t)(sycl::bit_cast<uint32_t>(rbf(kv * f)) >> 16);  // exact: rbf() already cleared the low 16 bits
    else kc[slotpos * KVD + ch] = rbf(kv * f);
    vc[slotpos * KVD + ch] = vv * sycl::rsqrt(vs / HD + EPS);
  });
}

template <int VW, int UNR = -1, int ABL = 0>
void k_attn_w(xik_ctx *c, const LayerW &lw, int slot, bool local, int T, int pos0) {
  const float *q = c->qb, *r = c->rb, *sink = c->sinkb, *gate = c->gateb;
  const float *kc = c->kcache[slot], *vc = c->vcache[slot];
  const bool kbf = c->kbf16;
  const uint16_t *rp = lw.rel_proj;
  float *out = c->attn_o;
  const int32_t *dpp = c->dparams;
  int maxkeys = local ? WIN : c->max_ctx;
  const float scale = 1.0f / sycl::sqrt((float)HD);
  c->q.submit([&](handler &h) {
    local_accessor<float, 1> lg(range<1>(maxkeys), h);
    local_accessor<float, 1> qs(range<1>(HD), h);
    local_accessor<float, 1> red(range<1>(HD), h);
    h.parallel_for(nd_range<1>((size_t)T * NH * HD, HD), [=](nd_item<1> it) {
      int idx = it.get_group(0), tid = it.get_local_id(0);
      int t = idx / NH, hh = idx % NH, kvh = hh / (NH / NKV);
      auto g = it.get_group();
      int pos = dpp[0] + t;
      int lo = local ? sycl::max(0, pos - WIN + 1) : 0;
      int nk = pos - lo + 1;
      qs[tid] = q[(size_t)t * QD + hh * HD + tid];
      float rv[DREL];
      for (int e = 0; e < DREL; e++) rv[e] = r[(size_t)t * RD + hh * DREL + e];
      float sk = sink[(size_t)t * NH + hh];
      group_barrier(g);
      float mx = 0.f;  // the extra sink logit is 0
      for (int j = tid; j < nk; j += HD) {
        int kp = lo + j, dist = pos - kp;
        size_t slotpos = local ? (kp % RING) : kp;
        float s = 0.f;
        if (kbf) {  // bf16 K: 16 B (8 dims) per load; the dot product is accumulated in exactly the same order as the fp32 path (groups of 4 dims)
          const uint16_t *kb = reinterpret_cast<const uint16_t *>(kc) + slotpos * KVD + kvh * HD;
          for (int d = 0; d < HD; d += 8) {
            vec<uint16_t, 8> u = *reinterpret_cast<const vec<uint16_t, 8> *>(kb + d);
            float k0 = sycl::bit_cast<float>((uint32_t)u[0] << 16), k1 = sycl::bit_cast<float>((uint32_t)u[1] << 16),
                  k2 = sycl::bit_cast<float>((uint32_t)u[2] << 16), k3 = sycl::bit_cast<float>((uint32_t)u[3] << 16);
            s += qs[d] * k0 + qs[d + 1] * k1 + qs[d + 2] * k2 + qs[d + 3] * k3;
            float k4 = sycl::bit_cast<float>((uint32_t)u[4] << 16), k5 = sycl::bit_cast<float>((uint32_t)u[5] << 16),
                  k6 = sycl::bit_cast<float>((uint32_t)u[6] << 16), k7 = sycl::bit_cast<float>((uint32_t)u[7] << 16);
            s += qs[d + 4] * k4 + qs[d + 5] * k5 + qs[d + 6] * k6 + qs[d + 7] * k7;
          }
        } else {
          const float *kr = kc + slotpos * KVD + kvh * HD;
          for (int d = 0; d < HD; d += 4) {
            vec<float, 4> kk = *reinterpret_cast<const vec<float, 4> *>(kr + d);
            s += qs[d] * kk[0] + qs[d + 1] * kk[1] + qs[d + 2] * kk[2] + qs[d + 3] * kk[3];
          }
        }
        float bias = 0.f;
        if (dist < EXT)
          for (int e = 0; e < DREL; e++) bias += rv[e] * bf2f(rp[(size_t)e * EXT + dist]);
        float l = s * scale + bias - sk;
        lg[j] = l;
        mx = sycl::fmax(mx, l);
      }
      mx = reduce_over_group(g, mx, maximum<float>());
      float den = 0.f;
      for (int j = tid; j < nk; j += HD) {
        float e = sycl::exp(lg[j] - mx);
        lg[j] = e;
        den += e;
      }
      den = reduce_over_group(g, den, plus<float>()) + sycl::exp(-mx);
      group_barrier(g);
      float o = 0.f;
      // ABL (timing-only ablations, wrong numbers): bit0 = lg[] value from a register expression instead of the SLM read, bit1 = V value
      // from a register expression instead of the global load.  ABL=0 is the real kernel.
#define XA_LG(jj) ((ABL & 1) ? (float)((jj) & 7) * 0.125f : lg[jj])
#define XA_VV(kpp) ((ABL & 2) ? (float)((kpp) & 15) * 0.01f + (float)tid * 1e-3f : vc[(local ? ((kpp) % RING) : (kpp)) * KVD + kvh * HD + tid])
#define XA_SERIAL_BODY { int kp = lo + j; o += XA_LG(j) * XA_VV(kp); }
      // accumulation order is j ascending with one rounded multiply and one rounded add per key in every variant
      if constexpr (VW > 0) {
        int j = 0;
        if constexpr (UNR == 9) {  // two-stage ring: block k+1 is loaded into the second register set while block k is accumulated
          float va[VW], vb[VW];
          if (j + VW <= nk) {
#pragma unroll
            for (int u = 0; u < VW; u++) va[u] = XA_VV(lo + u);
          }
          for (; j + 2 * VW <= nk; j += 2 * VW) {
#pragma unroll
            for (int u = 0; u < VW; u++) vb[u] = XA_VV(lo + j + VW + u);
#pragma unroll
            for (int u = 0; u < VW; u++) o += XA_LG(j + u) * va[u];
            if (j + 3 * VW <= nk) {
#pragma unroll
              for (int u = 0; u < VW; u++) va[u] = XA_VV(lo + j + 2 * VW + u);
            }
#pragma unroll
            for (int u = 0; u < VW; u++) o += XA_LG(j + VW + u) * vb[u];
          }
          if (j + VW <= nk) {
#pragma unroll
            for (int u = 0; u < VW; u++) o += XA_LG(j + u) * va[u];
            j += VW;
          }
        } else if constexpr (UNR == 0) {
#pragma nounroll
          for (; j + VW <= nk; j += VW) {
            float vv8[VW];
#pragma unroll
            for (int u = 0; u < VW; u++) vv8[u] = XA_VV(lo + j + u);
#pragma unroll
            for (int u = 0; u < VW; u++) o += XA_LG(j + u) * vv8[u];
          }
        } else if constexpr (UNR == 4) {
#pragma unroll 4
          for (; j + VW <= nk; j += VW) {
            float vv8[VW];
#pragma unroll
            for (int u = 0; u < VW; u++) vv8[u] = XA_VV(lo + j + u);
#pragma unroll
            for (int u = 0; u < VW; u++) o += XA_LG(j + u) * vv8[u];
          }
        } else {
          for (; j + VW <= nk; j += VW) {
            float vv8[VW];
#pragma unroll
            for (int u = 0; u < VW; u++) vv8[u] = XA_VV(lo + j + u);
#pragma unroll
            for (int u = 0; u < VW; u++) o += XA_LG(j + u) * vv8[u];
          }
        }
        for (; j < nk; j++) XA_SERIAL_BODY
      } else {
        if constexpr (UNR == 0) {
#pragma nounroll
          for (int j = 0; j < nk; j++) XA_SERIAL_BODY
        } else if constexpr (UNR == 4) {
#pragma unroll 4
          for (int j = 0; j < nk; j++) XA_SERIAL_BODY
        } else {
          for (int j = 0; j < nk; j++) XA_SERIAL_BODY
        }
      }
#undef XA_LG
#undef XA_VV
#undef XA_SERIAL_BODY
      o /= den;
      float gt = sigmoidf(gate[(size_t)t * QD + hh * HD + tid]);
      out[(size_t)t * QD + hh * HD + tid] = rbf(o * gt);
    });
  });
}

// Key-split attention (APPROXIMATE accumulation order, XIK_ATTNP = NSPL, 0 = off): a work-group of NSPL x 128 threads per (token, head); the logits use all threads
// (one key per thread), the P.V sum of each of the 128 dims is accumulated over NSPL contiguous key chunks in parallel (each chunk in ascending key order, as before)
// and the NSPL partial sums are added in chunk order.  The split depends only on the number of keys of the token, so plain decode and verify passes agree.
// pf / pfb (optional, XIK_PFWO): an L2 prefetch of the next kernel's weights (the int4 wo of this layer) issued by every work-item at start; the attention
// itself barely uses DRAM, so the transfer overlaps it and the wo GEMV then reads from L2.  Fire-and-forget (no waiting).
template <int NSPL>
void k_attn_p(xik_ctx *c, const LayerW &lw, int slot, bool local, int T, int pos0, const uint8_t *pf0 = nullptr, size_t pfb0 = 0, const uint8_t *pf1 = nullptr, size_t pfb1 = 0) {
  const float *q = c->qb, *r = c->rb, *sink = c->sinkb, *gate = c->gateb;
  const float *kc = c->kcache[slot], *vc = c->vcache[slot];
  const bool kbf = c->kbf16;
  const uint16_t *rp = lw.rel_proj;
  float *out = c->attn_o;
  const int32_t *dpp = c->dparams;
  int maxkeys = local ? WIN : c->max_ctx;
  const float scale = 1.0f / sycl::sqrt((float)HD);
  constexpr int WGS = NSPL * HD;
  const PfSlot pf = take_pf();
  c->q.submit([&](handler &h) {
    local_accessor<float, 1> lg(range<1>(maxkeys), h);
    local_accessor<float, 1> qs(range<1>(HD), h);
    local_accessor<float, 1> red(range<1>(WGS), h);
    h.parallel_for(nd_range<1>((size_t)T * NH * WGS, WGS), [=](nd_item<1> it) {
      int idx = it.get_group(0), tid = it.get_local_id(0);
      if (pf.n) PF_ISSUE(pf, it.get_global_linear_id(), it.get_global_range(0));
      if (pf0) {
        const size_t gid = it.get_global_linear_id(), nwi = it.get_global_range(0);
        for (size_t o = gid * 64; o < pfb0; o += nwi * 64) sycl::ext::oneapi::experimental::prefetch((void *)(pf0 + o), sycl::ext::oneapi::experimental::properties{sycl::ext::oneapi::experimental::prefetch_hint_L2});
        for (size_t o = gid * 64; o < pfb1; o += nwi * 64) sycl::ext::oneapi::experimental::prefetch((void *)(pf1 + o), sycl::ext::oneapi::experimental::properties{sycl::ext::oneapi::experimental::prefetch_hint_L2});
      }
      int t = idx / NH, hh = idx % NH, kvh = hh / (NH / NKV);
      auto g = it.get_group();
      int pos = dpp[0] + t;
      int lo = local ? sycl::max(0, pos - WIN + 1) : 0;
      int nk = pos - lo + 1;
      if (tid < HD) qs[tid] = q[(size_t)t * QD + hh * HD + tid];
      float rv[DREL];
      for (int e = 0; e < DREL; e++) rv[e] = r[(size_t)t * RD + hh * DREL + e];
      float sk = sink[(size_t)t * NH + hh];
      group_barrier(g);
      float mx = 0.f;
      for (int j = tid; j < nk; j += WGS) {
        int kp = lo + j, dist = pos - kp;
        size_t slotpos = local ? (kp % RING) : kp;
        float s = 0.f;
        if (kbf) {
          const uint16_t *kb = reinterpret_cast<const uint16_t *>(kc) + slotpos * KVD + kvh * HD;
          for (int d = 0; d < HD; d += 8) {
            vec<uint16_t, 8> u = *reinterpret_cast<const vec<uint16_t, 8> *>(kb + d);
            float k0 = sycl::bit_cast<float>((uint32_t)u[0] << 16), k1 = sycl::bit_cast<float>((uint32_t)u[1] << 16),
                  k2 = sycl::bit_cast<float>((uint32_t)u[2] << 16), k3 = sycl::bit_cast<float>((uint32_t)u[3] << 16);
            s += qs[d] * k0 + qs[d + 1] * k1 + qs[d + 2] * k2 + qs[d + 3] * k3;
            float k4 = sycl::bit_cast<float>((uint32_t)u[4] << 16), k5 = sycl::bit_cast<float>((uint32_t)u[5] << 16),
                  k6 = sycl::bit_cast<float>((uint32_t)u[6] << 16), k7 = sycl::bit_cast<float>((uint32_t)u[7] << 16);
            s += qs[d + 4] * k4 + qs[d + 5] * k5 + qs[d + 6] * k6 + qs[d + 7] * k7;
          }
        } else {
          const float *kr = kc + slotpos * KVD + kvh * HD;
          for (int d = 0; d < HD; d += 4) {
            vec<float, 4> kk = *reinterpret_cast<const vec<float, 4> *>(kr + d);
            s += qs[d] * kk[0] + qs[d + 1] * kk[1] + qs[d + 2] * kk[2] + qs[d + 3] * kk[3];
          }
        }
        float bias = 0.f;
        if (dist < EXT)
          for (int e = 0; e < DREL; e++) bias += rv[e] * bf2f(rp[(size_t)e * EXT + dist]);
        float l = s * scale + bias - sk;
        lg[j] = l;
        mx = sycl::fmax(mx, l);
      }
      mx = reduce_over_group(g, mx, maximum<float>());
      float den = 0.f;
      for (int j = tid; j < nk; j += WGS) {
        float e = sycl::exp(lg[j] - mx);
        lg[j] = e;
        den += e;
      }
      den = reduce_over_group(g, den, plus<float>()) + sycl::exp(-mx);
      group_barrier(g);
      const int cs = tid / HD, d = tid % HD;
      const int j0 = (int)((long)nk * cs / NSPL), j1 = (int)((long)nk * (cs + 1) / NSPL);
      float o = 0.f;
      int j = j0;
      for (; j + 8 <= j1; j += 8) {
        float vv[8];
#pragma unroll
        for (int u = 0; u < 8; u++) { int kp = lo + j + u; vv[u] = vc[(local ? (kp % RING) : kp) * KVD + kvh * HD + d]; }
#pragma unroll
        for (int u = 0; u < 8; u++) o += lg[j + u] * vv[u];
      }
      for (; j < j1; j++) { int kp = lo + j; o += lg[j] * vc[(local ? (kp % RING) : kp) * KVD + kvh * HD + d]; }
      red[tid] = o;
      group_barrier(g);
      if (tid < HD) {
        float tot = red[tid];
#pragma unroll
        for (int k = 1; k < NSPL; k++) tot += red[k * HD + tid];
        tot /= den;
        float gt = sigmoidf(gate[(size_t)t * QD + hh * HD + tid]);
        out[(size_t)t * QD + hh * HD + tid] = rbf(tot * gt);
      }
    });
  });
}

// T > 1 attention with K / V loads shared by TB consecutive tokens of one head (verify / prefill).  Per (token, head) the arithmetic is that of
// k_attn_p<NSPL> operation for operation: the score of every key is the same left-to-right chain of products and adds, the softmax numerator /
// denominator use the same per-thread partial sums (j = tid, tid + WGS, ...) followed by the same group reduction, the PV sum runs over the same
// key range of the same key split in ascending order, and the 4 split partials are added in the same order.  Only the thread -> (token, key) mapping
// changes: a K row is loaded once and scored against the TB query vectors, a V row once and accumulated into the TB outputs it belongs to.
// bf16 K cache only.  work-group = (token block, head), WGS = NSPL * HD threads.
template <int NSPL, int TB>
void k_attn_pm(xik_ctx *c, const LayerW &lw, int slot, bool local, int T, int pos0) {
  const float *q = c->qb, *r = c->rb, *sink = c->sinkb, *gate = c->gateb;
  const float *vc = c->vcache[slot];
  const uint16_t *kcb = reinterpret_cast<const uint16_t *>(c->kcache[slot]);
  const uint16_t *rp = lw.rel_proj;
  float *out = c->attn_o;
  const int32_t *dpp = c->dparams;
  const int nkmax = local ? std::min(WIN, pos0 + T) : pos0 + T;
  const float scale = 1.0f / sycl::sqrt((float)HD);
  constexpr int WGS = NSPL * HD;
  const int nblk = (T + TB - 1) / TB;
  static const int abl_s = getenv("XIK_ATTN_PM_ABL") ? atoi(getenv("XIK_ATTN_PM_ABL")) : 0; const int abl = abl_s;  // timing ablation (result invalid): 1 no QK chain, 2 no bias, 4 no PV, 8 no softmax
  c->q.submit([&](handler &h) {
    local_accessor<float, 1> lg(range<1>((size_t)TB * (nkmax + TB)), h);  // interleaved: lg[(kp - kp_lo) * TB + tt]
    local_accessor<float, 1> qs(range<1>(TB * HD), h);
    local_accessor<float, 1> rvs(range<1>(TB * DREL), h);
    local_accessor<float, 1> red(range<1>(WGS), h);
    h.parallel_for(nd_range<1>((size_t)nblk * NH * WGS, WGS), [=](nd_item<1> it) {
      const int idx = it.get_group(0), tid = it.get_local_id(0);
      const int tb = idx / NH, hh = idx % NH, kvh = hh / (NH / NKV);
      auto g = it.get_group();
      const int t0 = tb * TB, ntb = std::min(TB, T - t0);
      const int base = dpp[0] + t0;
      int pos[TB], lo[TB], nk[TB];
#pragma unroll
      for (int tt = 0; tt < TB; tt++) {
        const int ttc = tt < ntb ? tt : ntb - 1;  // clamp: unused slots repeat the last token (their results are never stored)
        pos[tt] = base + ttc;
        lo[tt] = local ? sycl::max(0, pos[tt] - WIN + 1) : 0;
        nk[tt] = pos[tt] - lo[tt] + 1;
      }
      for (int tt = 0; tt < ntb; tt++) {
        if (tid < HD) qs[tt * HD + tid] = q[(size_t)(t0 + tt) * QD + hh * HD + tid];
        if (tid < DREL) rvs[tt * DREL + tid] = r[(size_t)(t0 + tt) * RD + hh * DREL + tid];
      }
      group_barrier(g);
      float sk[TB];
#pragma unroll
      for (int tt = 0; tt < TB; tt++) sk[tt] = sink[(size_t)(t0 + (tt < ntb ? tt : ntb - 1)) * NH + hh];
      float mx[TB];
#pragma unroll
      for (int tt = 0; tt < TB; tt++) mx[tt] = 0.f;
      // ---- scores: thread = key (union range), K row loaded once for the TB tokens
      const int kp_lo = lo[0], kp_hi = pos[ntb - 1];
      for (int kp = kp_lo + tid; kp <= kp_hi; kp += WGS) {
        const size_t slotpos = local ? (size_t)(kp % RING) : (size_t)kp;
        const uint16_t *kb = kcb + slotpos * KVD + kvh * HD;
        float s[TB];
#pragma unroll
        for (int tt = 0; tt < TB; tt++) s[tt] = 0.f;
        for (int d = 0; d < ((abl & 1) ? 8 : HD); d += 8) {
          vec<uint16_t, 8> u = *reinterpret_cast<const vec<uint16_t, 8> *>(kb + d);
          float k0 = sycl::bit_cast<float>((uint32_t)u[0] << 16), k1 = sycl::bit_cast<float>((uint32_t)u[1] << 16),
                k2 = sycl::bit_cast<float>((uint32_t)u[2] << 16), k3 = sycl::bit_cast<float>((uint32_t)u[3] << 16);
          float k4 = sycl::bit_cast<float>((uint32_t)u[4] << 16), k5 = sycl::bit_cast<float>((uint32_t)u[5] << 16),
                k6 = sycl::bit_cast<float>((uint32_t)u[6] << 16), k7 = sycl::bit_cast<float>((uint32_t)u[7] << 16);
#pragma unroll
          for (int tt = 0; tt < TB; tt++) {
            const float *qv = &qs[tt * HD + d];
            s[tt] += qv[0] * k0 + qv[1] * k1 + qv[2] * k2 + qv[3] * k3;
            s[tt] += qv[4] * k4 + qv[5] * k5 + qv[6] * k6 + qv[7] * k7;
          }
        }
#pragma unroll
        for (int tt = 0; tt < TB; tt++) {
          if (tt < ntb && kp >= lo[tt] && kp <= pos[tt]) {
            const int dist = pos[tt] - kp;
            float bias = 0.f;
            if (dist < EXT && !(abl & 2))
              for (int e = 0; e < DREL; e++) bias += rvs[tt * DREL + e] * bf2f(rp[(size_t)e * EXT + dist]);
            float l = s[tt] * scale + bias - sk[tt];
            lg[(kp - kp_lo) * TB + tt] = l;
            mx[tt] = sycl::fmax(mx[tt], l);
          }
        }
      }
      group_barrier(g);
      // ---- softmax pieces per token (same per-thread partials + same group reductions as k_attn_p)
      float den[TB];
#pragma unroll
      for (int tt = 0; tt < TB; tt++) {
        if (tt < ntb) {
          const float m = reduce_over_group(g, mx[tt], maximum<float>());
          mx[tt] = m;
          float dn = 0.f;
          for (int j = tid; j < nk[tt]; j += WGS) {
            float e = sycl::exp(lg[(lo[tt] + j - kp_lo) * TB + tt] - m);
            lg[(lo[tt] + j - kp_lo) * TB + tt] = e;
            dn += e;
          }
          den[tt] = reduce_over_group(g, dn, plus<float>()) + sycl::exp(-m);
        }
      }
      group_barrier(g);
      // ---- PV: thread (key split cs, dim d); V row loaded once for the tokens whose split range contains it
      const int cs = tid / HD, d = tid % HD;
      int ks[TB], ke[TB];  // key range [ks, ke) of this thread's split per token
      int ku0 = 0x7fffffff, ku1 = 0;
#pragma unroll
      for (int tt = 0; tt < TB; tt++) {
        const int j0 = (int)((long)nk[tt] * cs / NSPL), j1 = (int)((long)nk[tt] * (cs + 1) / NSPL);
        ks[tt] = tt < ntb ? lo[tt] + j0 : 0; ke[tt] = tt < ntb ? lo[tt] + j1 : 0;
        if (tt < ntb) { ku0 = sycl::min(ku0, ks[tt]); ku1 = sycl::max(ku1, ke[tt]); }
      }
      float o[TB];
#pragma unroll
      for (int tt = 0; tt < TB; tt++) o[tt] = 0.f;
      // keys every token of the block accumulates: [ki0, ki1); the edges (at most TB keys each side) need the per-token range test.  Per token the keys are
      // still visited in ascending order (head edge, interior, tail edge), so every sum is the one of k_attn_p.
      int ki0 = 0, ki1 = 0x7fffffff;
#pragma unroll
      for (int tt = 0; tt < TB; tt++) if (tt < ntb) { ki0 = sycl::max(ki0, ks[tt]); ki1 = sycl::min(ki1, ke[tt]); }
      if (ki1 < ki0) { ki0 = ku0; ki1 = ku0; }  // no common range: everything through the predicated loops
      int kp = ku0;
      if (abl & 4) kp = ku1;
      for (; kp < ki0 && kp < ku1; kp++) {
        const float v1 = vc[(local ? (size_t)(kp % RING) : (size_t)kp) * KVD + kvh * HD + d];
#pragma unroll
        for (int tt = 0; tt < TB; tt++)
          if (kp >= ks[tt] && kp < ke[tt]) o[tt] += lg[(kp - kp_lo) * TB + tt] * v1;
      }
      for (; kp + 8 <= ki1 && kp >= ki0; kp += 8) {
        float vv[8];
#pragma unroll
        for (int u = 0; u < 8; u++) vv[u] = vc[(local ? (size_t)((kp + u) % RING) : (size_t)(kp + u)) * KVD + kvh * HD + d];
#pragma unroll
        for (int u = 0; u < 8; u++) {
          float w[TB];  // the TB weights of one key are adjacent: vector SLM loads
#pragma unroll
          for (int g4 = 0; g4 < TB; g4 += 4) {
            if constexpr (TB >= 4) {
              const vec<float, 4> w4 = *reinterpret_cast<const vec<float, 4> *>(&lg[(kp + u - kp_lo) * TB + g4]);
              w[g4] = w4[0]; w[g4 + 1] = w4[1]; w[g4 + 2] = w4[2]; w[g4 + 3] = w4[3];
            } else {
              for (int tt = 0; tt < TB; tt++) w[tt] = lg[(kp + u - kp_lo) * TB + tt];
            }
          }
#pragma unroll
          for (int tt = 0; tt < TB; tt++) o[tt] += w[tt] * vv[u];
        }
      }
      for (; kp < ku1; kp++) {
        const float v1 = vc[(local ? (size_t)(kp % RING) : (size_t)kp) * KVD + kvh * HD + d];
#pragma unroll
        for (int tt = 0; tt < TB; tt++)
          if (kp >= ks[tt] && kp < ke[tt]) o[tt] += lg[(kp - kp_lo) * TB + tt] * v1;
      }
      // ---- combine the NSPL partials per token (same order) and write
#pragma unroll
      for (int tt = 0; tt < TB; tt++) {
        if (tt < ntb) {
          red[tid] = o[tt];
          group_barrier(g);
          if (tid < HD) {
            float tot = red[tid];
#pragma unroll
            for (int k = 1; k < NSPL; k++) tot += red[k * HD + tid];
            tot /= den[tt];
            float gt = sigmoidf(gate[(size_t)(t0 + tt) * QD + hh * HD + tid]);
            out[(size_t)(t0 + tt) * QD + hh * HD + tid] = rbf(tot * gt);
          }
          group_barrier(g);
        }
      }
    });
  });
}

// T = 1 fusion of k_kv (+ q / r clipping) into the key-split attention (XIK_FUSE_KVA, default off): one launch instead of two, no inter-work-group waiting.
// Work-group (head hh) computes the new token's k / v of its kv head itself (redundantly in the 3 heads of a kv group; head hh % 3 == 0 writes the cache), clips its
// own q / r, and uses the new k / v from SLM for the current position (same rounding as the cache value).  Extra work-groups write the conv state (no consumer here).
// Reductions run over the 512-thread group (zeros outside the first 128 threads): sums may differ in the last bit from the 128-thread k_kv (APPROXIMATE).
template <int NSPL>
void k_attn_kv(xik_ctx *c, const LayerW &lw, int slot, bool local) {
  int par = c->cpar[slot];
  float *so = c->convst[slot][par], *sn = c->defer ? nullptr : c->convst[slot][1 - par];
  ConvArgs ak{c->kb, so, sn, nullptr, nullptr, KVD, 1, local ? lw.k_conv : nullptr, lw.k_static, c->dynk, NKV, local ? 2.2360679775f : 3.0f};
  ConvArgs av{c->vb, so + 3 * KVD, sn ? sn + 3 * KVD : nullptr, nullptr, nullptr, KVD, 1, local ? lw.v_conv : nullptr, lw.v_static, c->dynv, NKV, local ? 2.2360679775f : 3.0f};
  float *q = c->qb, *r = c->rb; const float *sink = c->sinkb, *gate = c->gateb;
  float *kc = c->kcache[slot], *vc = c->vcache[slot];
  const bool kbf = c->kbf16;
  const uint16_t *rp = lw.rel_proj, *qcl = lw.q_clip, *rcl = lw.rel_clip;
  float *out = c->attn_o;
  const int32_t *dpp = c->dparams;
  const int maxkeys = local ? WIN : c->max_ctx;
  const float scale = 1.0f / sycl::sqrt((float)HD);
  constexpr int WGS = NSPL * HD;
  const int nst = sn ? 3 * KVD / HD : 0, nstg = (nst * HD + WGS - 1) / WGS;
  c->q.submit([&](handler &h) {
    local_accessor<float, 1> lg(range<1>(maxkeys), h);
    local_accessor<float, 1> qs(range<1>(HD), h);
    local_accessor<float, 1> kn(range<1>(HD), h);
    local_accessor<float, 1> vn(range<1>(HD), h);
    local_accessor<float, 1> rs(range<1>(DREL), h);
    local_accessor<float, 1> red(range<1>(WGS), h);
    h.parallel_for(nd_range<1>((size_t)(NH + nstg) * WGS, WGS), [=](nd_item<1> it) {
      const int idx = it.get_group(0), tid = it.get_local_id(0);
      if (idx >= NH) {  // conv state write (independent of the attention)
        const int j = (idx - NH) * WGS + tid;
        if (j < nst * HD) { conv_state_write(ak, j); conv_state_write(av, j); }
        return;
      }
      const int hh = idx, kvh = hh / (NH / NKV);
      auto g = it.get_group();
      const int pos = dpp[0];
      const int lo = local ? sycl::max(0, pos - WIN + 1) : 0;
      const int nk = pos - lo + 1;
      // new k / v of this kv head (k_kv), q / r clipping of this head (k_qr_clip part of k_kv)
      const int d0 = tid < HD ? tid : 0, ch = kvh * HD + d0;
      const float kv = tid < HD ? conv_one(ak, 0, ch) : 0.f, vv = tid < HD ? conv_one(av, 0, ch) : 0.f;
      const float qv = tid < HD ? q[hh * HD + d0] * bf2f(qcl[hh * HD + d0]) : 0.f;
      const float rv0 = tid < DREL ? r[hh * DREL + tid] * bf2f(rcl[hh * DREL + tid]) : 0.f;
      // the four sums of squares: sub-group reductions of the first 128 threads, partials in SLM, one work-group barrier
      auto sg = it.get_sub_group();
      const int sgs = (int)sg.get_max_local_range()[0], sid = (int)sg.get_group_id()[0], nsg = HD / sgs;
      const float p0 = reduce_over_group(sg, kv * kv, plus<float>()), p1 = reduce_over_group(sg, vv * vv, plus<float>());
      const float p2 = reduce_over_group(sg, qv * qv, plus<float>()), p3 = reduce_over_group(sg, rv0 * rv0, plus<float>());
      if (tid < HD && sg.get_local_id()[0] == 0) { red[4 * sid] = p0; red[4 * sid + 1] = p1; red[4 * sid + 2] = p2; red[4 * sid + 3] = p3; }
      group_barrier(g);
      float ks = 0.f, vs = 0.f, qss = 0.f, rss = 0.f;
      for (int k = 0; k < nsg; k++) { ks += red[4 * k]; vs += red[4 * k + 1]; qss += red[4 * k + 2]; rss += red[4 * k + 3]; }
      if (tid < HD) {
        const float fk = sycl::fmin(QK_CLIP / (sycl::sqrt(ks) + 1e-6f), 1.0f);
        const float knew = rbf(kv * fk), vnew = vv * sycl::rsqrt(vs / HD + EPS);
        kn[tid] = knew; vn[tid] = vnew;
        if (hh % (NH / NKV) == 0) {
          const size_t slotpos = local ? (pos % RING) : pos;
          if (kbf) reinterpret_cast<uint16_t *>(kc)[slotpos * KVD + ch] = (uint16_t)(sycl::bit_cast<uint32_t>(knew) >> 16);
          else kc[slotpos * KVD + ch] = knew;
          vc[slotpos * KVD + ch] = vnew;
        }
        const float fq = sycl::fmin(QK_CLIP / (sycl::sqrt(qss) + 1e-6f), 1.0f);
        const float qc = rbf(qv * fq); qs[tid] = qc; q[hh * HD + tid] = qc;
        if (tid < DREL) { const float fr = sycl::fmin(REL_CLIP / (sycl::sqrt(rss) + 1e-6f), 1.0f); const float rc = rbf(rv0 * fr); rs[tid] = rc; r[hh * DREL + tid] = rc; }
      }
      group_barrier(g);
      float rv[DREL];
      for (int e = 0; e < DREL; e++) rv[e] = rs[e];
      const float sk = sink[hh];
      float mx = 0.f;
      for (int j = tid; j < nk - 1; j += WGS) {
        const int kp = lo + j, dist = pos - kp;
        const size_t slotpos = local ? (kp % RING) : kp;
        float s = 0.f;
        if (kbf) {
          const uint16_t *kb = reinterpret_cast<const uint16_t *>(kc) + slotpos * KVD + kvh * HD;
          for (int d = 0; d < HD; d += 8) {
            vec<uint16_t, 8> u = *reinterpret_cast<const vec<uint16_t, 8> *>(kb + d);
            float k0 = sycl::bit_cast<float>((uint32_t)u[0] << 16), k1 = sycl::bit_cast<float>((uint32_t)u[1] << 16),
                  k2 = sycl::bit_cast<float>((uint32_t)u[2] << 16), k3 = sycl::bit_cast<float>((uint32_t)u[3] << 16);
            s += qs[d] * k0 + qs[d + 1] * k1 + qs[d + 2] * k2 + qs[d + 3] * k3;
            float k4 = sycl::bit_cast<float>((uint32_t)u[4] << 16), k5 = sycl::bit_cast<float>((uint32_t)u[5] << 16),
                  k6 = sycl::bit_cast<float>((uint32_t)u[6] << 16), k7 = sycl::bit_cast<float>((uint32_t)u[7] << 16);
            s += qs[d + 4] * k4 + qs[d + 5] * k5 + qs[d + 6] * k6 + qs[d + 7] * k7;
          }
        } else {
          const float *kr = kc + slotpos * KVD + kvh * HD;
          for (int d = 0; d < HD; d += 4) {
            vec<float, 4> kk = *reinterpret_cast<const vec<float, 4> *>(kr + d);
            s += qs[d] * kk[0] + qs[d + 1] * kk[1] + qs[d + 2] * kk[2] + qs[d + 3] * kk[3];
          }
        }
        float bias = 0.f;
        if (dist < EXT)
          for (int e = 0; e < DREL; e++) bias += rv[e] * bf2f(rp[(size_t)e * EXT + dist]);
        const float l = s * scale + bias - sk;
        lg[j] = l;
        mx = sycl::fmax(mx, l);
      }
      if ((nk - 1) % WGS == tid) {  // the new key (dist 0): from SLM, same grouping as the cache paths
        float s = 0.f;
        if (kbf) { for (int d = 0; d < HD; d += 8) { s += qs[d] * kn[d] + qs[d + 1] * kn[d + 1] + qs[d + 2] * kn[d + 2] + qs[d + 3] * kn[d + 3]; s += qs[d + 4] * kn[d + 4] + qs[d + 5] * kn[d + 5] + qs[d + 6] * kn[d + 6] + qs[d + 7] * kn[d + 7]; } }
        else { for (int d = 0; d < HD; d += 4) s += qs[d] * kn[d] + qs[d + 1] * kn[d + 1] + qs[d + 2] * kn[d + 2] + qs[d + 3] * kn[d + 3]; }
        float bias = 0.f;
        if (0 < EXT) for (int e = 0; e < DREL; e++) bias += rv[e] * bf2f(rp[(size_t)e * EXT + 0]);
        const float l = s * scale + bias - sk;
        lg[nk - 1] = l;
        mx = sycl::fmax(mx, l);
      }
      mx = reduce_over_group(g, mx, maximum<float>());
      float den = 0.f;
      for (int j = tid; j < nk; j += WGS) { const float e = sycl::exp(lg[j] - mx); lg[j] = e; den += e; }
      den = reduce_over_group(g, den, plus<float>()) + sycl::exp(-mx);
      group_barrier(g);
      const int cs = tid / HD, d = tid % HD;
      const int j0 = (int)((long)nk * cs / NSPL), j1 = (int)((long)nk * (cs + 1) / NSPL);
      const int jl = nk - 1;  // index of the new key
      float o = 0.f;
      const int je = j1 > jl ? jl : j1;
      int j = j0;
      for (; j + 8 <= je; j += 8) {
        float vv8[8];
#pragma unroll
        for (int u = 0; u < 8; u++) { const int kp = lo + j + u; vv8[u] = vc[(local ? (kp % RING) : kp) * KVD + kvh * HD + d]; }
#pragma unroll
        for (int u = 0; u < 8; u++) o += lg[j + u] * vv8[u];
      }
      for (; j < je; j++) { const int kp = lo + j; o += lg[j] * vc[(local ? (kp % RING) : kp) * KVD + kvh * HD + d]; }
      if (j1 > jl && j0 <= jl) o += lg[jl] * vn[d];
      red[tid] = o;
      group_barrier(g);
      if (tid < HD) {
        float tot = red[tid];
#pragma unroll
        for (int k = 1; k < NSPL; k++) tot += red[k * HD + tid];
        tot /= den;
        const float gt = sigmoidf(gate[hh * HD + tid]);
        out[hh * HD + tid] = rbf(tot * gt);
      }
    });
  });
}
// GQA-shared attention for T = 1 (XIK_ATTN_GQA=1, default off until measured): one work-group of NSPL x 128 threads per kv head handles its NH / NKV = 3 query heads;
// every K row and V element is loaded once and used by the 3 heads (k_attn_p loads them once per query head).  Key partition, reductions and accumulation order per
// head are those of k_attn_p<NSPL> (same work-group size), so each head's result is computed with the same operations.
template <int NSPL>
void k_attn_g(xik_ctx *c, const LayerW &lw, int slot, bool local) {
  constexpr int G = NH / NKV;
  const float *q = c->qb, *r = c->rb, *sink = c->sinkb, *gate = c->gateb;
  const float *kc = c->kcache[slot], *vc = c->vcache[slot];
  const bool kbf = c->kbf16;
  const uint16_t *rp = lw.rel_proj;
  float *out = c->attn_o;
  const int32_t *dpp = c->dparams;
  const int maxkeys = local ? WIN : c->max_ctx;
  const float scale = 1.0f / sycl::sqrt((float)HD);
  constexpr int WGS = NSPL * HD;
  c->q.submit([&](handler &h) {
    local_accessor<float, 1> lg(range<1>((size_t)G * maxkeys), h);
    local_accessor<float, 1> qs(range<1>(G * HD), h);
    local_accessor<float, 1> red(range<1>(G * WGS), h);
    h.parallel_for(nd_range<1>((size_t)NKV * WGS, WGS), [=](nd_item<1> it) {
      const int kvh = it.get_group(0), tid = it.get_local_id(0);
      auto g = it.get_group();
      const int pos = dpp[0];
      const int lo = local ? sycl::max(0, pos - WIN + 1) : 0;
      const int nk = pos - lo + 1;
      if (tid < HD) for (int hq = 0; hq < G; hq++) qs[hq * HD + tid] = q[(kvh * G + hq) * HD + tid];
      float rv[G][DREL], sk[G];
      for (int hq = 0; hq < G; hq++) { for (int e = 0; e < DREL; e++) rv[hq][e] = r[(kvh * G + hq) * DREL + e]; sk[hq] = sink[kvh * G + hq]; }
      group_barrier(g);
      float mx[G];
      for (int hq = 0; hq < G; hq++) mx[hq] = 0.f;
      for (int j = tid; j < nk; j += WGS) {
        const int kp = lo + j, dist = pos - kp;
        const size_t slotpos = local ? (kp % RING) : kp;
        float s[G];
        for (int hq = 0; hq < G; hq++) s[hq] = 0.f;
        if (kbf) {
          const uint16_t *kb = reinterpret_cast<const uint16_t *>(kc) + slotpos * KVD + kvh * HD;
          for (int d = 0; d < HD; d += 8) {
            vec<uint16_t, 8> u = *reinterpret_cast<const vec<uint16_t, 8> *>(kb + d);
            float k0 = sycl::bit_cast<float>((uint32_t)u[0] << 16), k1 = sycl::bit_cast<float>((uint32_t)u[1] << 16),
                  k2 = sycl::bit_cast<float>((uint32_t)u[2] << 16), k3 = sycl::bit_cast<float>((uint32_t)u[3] << 16);
            float k4 = sycl::bit_cast<float>((uint32_t)u[4] << 16), k5 = sycl::bit_cast<float>((uint32_t)u[5] << 16),
                  k6 = sycl::bit_cast<float>((uint32_t)u[6] << 16), k7 = sycl::bit_cast<float>((uint32_t)u[7] << 16);
#pragma unroll
            for (int hq = 0; hq < G; hq++) {
              const int o = hq * HD + d;
              s[hq] += qs[o] * k0 + qs[o + 1] * k1 + qs[o + 2] * k2 + qs[o + 3] * k3;
              s[hq] += qs[o + 4] * k4 + qs[o + 5] * k5 + qs[o + 6] * k6 + qs[o + 7] * k7;
            }
          }
        } else {
          const float *kr = kc + slotpos * KVD + kvh * HD;
          for (int d = 0; d < HD; d += 4) {
            vec<float, 4> kk = *reinterpret_cast<const vec<float, 4> *>(kr + d);
#pragma unroll
            for (int hq = 0; hq < G; hq++) { const int o = hq * HD + d; s[hq] += qs[o] * kk[0] + qs[o + 1] * kk[1] + qs[o + 2] * kk[2] + qs[o + 3] * kk[3]; }
          }
        }
#pragma unroll
        for (int hq = 0; hq < G; hq++) {
          float bias = 0.f;
          if (dist < EXT)
            for (int e = 0; e < DREL; e++) bias += rv[hq][e] * bf2f(rp[(size_t)e * EXT + dist]);
          const float l = s[hq] * scale + bias - sk[hq];
          lg[hq * maxkeys + j] = l;
          mx[hq] = sycl::fmax(mx[hq], l);
        }
      }
      float den[G];
#pragma unroll
      for (int hq = 0; hq < G; hq++) mx[hq] = reduce_over_group(g, mx[hq], maximum<float>());
#pragma unroll
      for (int hq = 0; hq < G; hq++) {
        float dd = 0.f;
        for (int j = tid; j < nk; j += WGS) { const float e = sycl::exp(lg[hq * maxkeys + j] - mx[hq]); lg[hq * maxkeys + j] = e; dd += e; }
        den[hq] = reduce_over_group(g, dd, plus<float>()) + sycl::exp(-mx[hq]);
      }
      group_barrier(g);
      const int cs = tid / HD, d = tid % HD;
      const int j0 = (int)((long)nk * cs / NSPL), j1 = (int)((long)nk * (cs + 1) / NSPL);
      float o[G];
#pragma unroll
      for (int hq = 0; hq < G; hq++) o[hq] = 0.f;
      int j = j0;
      for (; j + 8 <= j1; j += 8) {
        float vv[8];
#pragma unroll
        for (int u = 0; u < 8; u++) { const int kp = lo + j + u; vv[u] = vc[(local ? (kp % RING) : kp) * KVD + kvh * HD + d]; }
#pragma unroll
        for (int hq = 0; hq < G; hq++)
#pragma unroll
          for (int u = 0; u < 8; u++) o[hq] += lg[hq * maxkeys + j + u] * vv[u];
      }
      for (; j < j1; j++) { const int kp = lo + j; const float v = vc[(local ? (kp % RING) : kp) * KVD + kvh * HD + d];
#pragma unroll
        for (int hq = 0; hq < G; hq++) o[hq] += lg[hq * maxkeys + j] * v; }
#pragma unroll
      for (int hq = 0; hq < G; hq++) red[hq * WGS + tid] = o[hq];
      group_barrier(g);
      if (tid < HD) {
#pragma unroll
        for (int hq = 0; hq < G; hq++) {
          float tot = red[hq * WGS + tid];
#pragma unroll
          for (int k = 1; k < NSPL; k++) tot += red[hq * WGS + k * HD + tid];
          tot /= den[hq];
          const int hh = kvh * G + hq;
          const float gt = sigmoidf(gate[hh * HD + tid]);
          out[hh * HD + tid] = rbf(tot * gt);
        }
      }
    });
  });
}
void k_attn(xik_ctx *c, const LayerW &lw, int slot, bool local, int T, int pos0) {
  // XIK_ATTN = V prefetch width VW (0 = original loop, default 8); XIK_ATTN_UNR = outer-loop unroll (-1 compiler default, 0 none, 4 forced x4);
  // XIK_ATTN_ABL = timing-only ablation bits (1 no SLM read, 2 no V load) -- wrong numbers, benchmark only.
  // Default (measured fastest at every context, output bit-identical): VW=8 loads issued ahead, outer loop unrolled x4.  XIK_ATTN=0 = original loop.
  static const int atp = getenv("XIK_ATTNP") ? atoi(getenv("XIK_ATTNP")) : 4;
  static const bool gqa = getenv("XIK_ATTN_GQA") && atoi(getenv("XIK_ATTN_GQA")) != 0;
  if (gqa && T == 1 && atp == 4 && (size_t)(NH / NKV) * (local ? WIN : c->max_ctx) * 4 + 8192 <= 60 * 1024) return k_attn_g<4>(c, lw, slot, local);
  if (atp == 2) return k_attn_p<2>(c, lw, slot, local, T, pos0);
  static const bool pfwo = getenv("XIK_PFWO") && atoi(getenv("XIK_PFWO")) != 0;
  if (atp == 4 && pfwo && T == 1) {
    auto it2 = g_w4alt.find(lw.wo);
    if (it2 != g_w4alt.end()) return k_attn_p<4>(c, lw, slot, local, T, pos0, (const uint8_t *)it2->second.w, it2->second.wb, (const uint8_t *)it2->second.sz, it2->second.sb);
  }
  {  // XIK_ATTN_TB: tokens per work-group of the shared-load attention (0 = k_attn_p, default off until validated)
    // default 4 tokens per work-group for T >= 8 (measured: T = 2..4 are slower with it, T = 8: -5 %, T = 64: -9 %, T = 256: -11 % of the pass); XIK_ATTN_TB=0 restores k_attn_p
    static const int tbe = getenv("XIK_ATTN_TB") ? atoi(getenv("XIK_ATTN_TB")) : 4;
    static const int tmin = getenv("XIK_ATTN_TB_MIN") ? atoi(getenv("XIK_ATTN_TB_MIN")) : 8;
    if (tbe > 0 && atp == 4 && T >= tmin && c->kbf16) {
      const int nkmax = local ? std::min(WIN, pos0 + T) : pos0 + T;
      int tb = std::min(tbe, 8);
      while (tb > 1 && (size_t)tb * nkmax * 4 > 88 * 1024) tb /= 2;
      if (tb >= 8) return k_attn_pm<4, 8>(c, lw, slot, local, T, pos0);
      if (tb >= 4) return k_attn_pm<4, 4>(c, lw, slot, local, T, pos0);
      if (tb >= 2) return k_attn_pm<4, 2>(c, lw, slot, local, T, pos0);
    }
  }
  if (atp == 4) return k_attn_p<4>(c, lw, slot, local, T, pos0);
  if (atp == 8) return k_attn_p<8>(c, lw, slot, local, T, pos0);
  static const int vw = getenv("XIK_ATTN") ? atoi(getenv("XIK_ATTN")) : 8;
  static const int unr = getenv("XIK_ATTN_UNR") ? atoi(getenv("XIK_ATTN_UNR")) : (getenv("XIK_ATTN") ? -1 : 4);
  static const int abl = getenv("XIK_ATTN_ABL") ? atoi(getenv("XIK_ATTN_ABL")) : 0;
#define KA(V, U, A) if (vw == V && unr == U && abl == A) return k_attn_w<V, U, A>(c, lw, slot, local, T, pos0);
#define KAU(V) KA(V, -1, 0) KA(V, 0, 0) KA(V, 4, 0)
  KAU(0) KAU(1) KAU(8)
  KA(2, -1, 0) KA(4, -1, 0) KA(12, -1, 0) KA(16, -1, 0) KA(24, -1, 0) KA(32, -1, 0) KA(12, 0, 0) KA(16, 0, 0) KA(32, 0, 0)
  KA(4, 9, 0) KA(6, 9, 0) KA(8, 9, 0) KA(12, 9, 0)
  KA(0, -1, 1) KA(0, -1, 2) KA(0, -1, 3) KA(1, -1, 1) KA(1, -1, 2) KA(1, -1, 3) KA(8, 0, 1) KA(8, 0, 2) KA(8, 0, 3)
#undef KAU
#undef KA
  throw std::runtime_error("unsupported XIK_ATTN / XIK_ATTN_UNR / XIK_ATTN_ABL combination");
}

// ------------------------------------------------------------------- MoE
// Routing record / replay (benchmark infrastructure; T == 1 router calls only, i.e. one entry per logical visit of a decode step).
//  XIK_ROUTE_REC=1      : record the expert ids and routing weights chosen by the real router (dump with xik_route_dump).
//  XIK_ROUTE_REPLAY=file: replace the router by a copy of the recorded entry (call counter modulo the table size), so every configuration of an
//                         ablation / dispatch experiment sees the identical expert sequence (same DRAM pattern, locality and cache reuse).
struct RouteTab { int32_t *ids = nullptr; float *w = nullptr; size_t n = 0, cap = 0; };
static thread_local RouteTab g_rec, g_rep;
static thread_local size_t g_rr_ctr = 0;
static void rr_load(xik_ctx *c, const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) throw std::runtime_error(std::string("XIK_ROUTE_REPLAY: cannot open ") + path);
  uint64_t n = 0;
  if (fread(&n, 8, 1, f) != 1 || n == 0) throw std::runtime_error("bad routing file");
  std::vector<int32_t> ids(n * TOPK); std::vector<float> w(n * TOPK);
  if (fread(ids.data(), 4, ids.size(), f) != ids.size() || fread(w.data(), 4, w.size(), f) != w.size()) throw std::runtime_error("short routing file");
  fclose(f);
  g_rep.ids = sycl::malloc_device<int32_t>(ids.size(), c->q.q); g_rep.w = sycl::malloc_device<float>(w.size(), c->q.q); g_rep.n = n;
  c->q.memcpy(g_rep.ids, ids.data(), ids.size() * 4).wait(); c->q.memcpy(g_rep.w, w.data(), w.size() * 4).wait();
  fprintf(stderr, "routing replay: %zu logical visits loaded from %s\n", (size_t)n, path);
}
extern "C" int xik_top2(xik_ctx *c, int rows, float *dst) {
  try { if (!g_top2) throw std::runtime_error("XIK_TOP2 not enabled"); c->q.wait(); c->q.memcpy(dst, g_top2, (size_t)rows * 8).wait(); return 0; }
  catch (std::exception &e) { g_err = e.what(); return 1; }
}
// diagnostics (no effect on the normal path): what 0 logits rows of the last forward/verify (softcapped), 1 K cache of a slot (fp32 out), 2 V cache, 3 / 4 the two
// ping-pong conv-state buffers of a slot (3 = the one the next pass reads). offset / n in floats.
extern "C" int xik_diag_copy(xik_ctx *c, int what, int slot, long offset, long n, float *dst) {
  try {
    c->q.wait();
    if (what == 0) { c->q.memcpy(dst, c->logits + offset, (size_t)n * 4).wait(); return 0; }
    if (slot < 0 || slot >= NSLOT) throw std::runtime_error("bad slot");
    if (what == 1 && c->kbf16) {
      std::vector<uint16_t> h((size_t)n); c->q.memcpy(h.data(), reinterpret_cast<uint16_t *>(c->kcache[slot]) + offset, (size_t)n * 2).wait();
      for (long i = 0; i < n; i++) { uint32_t u = (uint32_t)h[i] << 16; memcpy(dst + i, &u, 4); }
      return 0;
    }
    const float *src = what == 1 ? c->kcache[slot] : what == 2 ? c->vcache[slot] : what == 3 ? c->convst[slot][c->cpar[slot]] : c->convst[slot][c->cpar[slot] ^ 1];
    c->q.memcpy(dst, src + offset, (size_t)n * 4).wait();
    return 0;
  } catch (std::exception &e) { g_err = e.what(); return 1; }
}
extern "C" int xik_diag_route(xik_ctx *, int layer, int pass, int pos, int32_t *out) {
  auto it = g_diag_route.find({layer, pass, pos});
  if (it == g_diag_route.end()) return 1;
  for (int k = 0; k < TOPK; k++) out[k] = it->second[k];
  return 0;
}
extern "C" void xik_diag_route_clear() { g_diag_route.clear(); }
extern "C" int xik_route_dump(xik_ctx *c, const char *path) {
  try {
    c->q.wait();
    if (!g_rec.n) return 0;
    std::vector<int32_t> ids(g_rec.n * TOPK); std::vector<float> w(g_rec.n * TOPK);
    c->q.memcpy(ids.data(), g_rec.ids, ids.size() * 4).wait(); c->q.memcpy(w.data(), g_rec.w, w.size() * 4).wait();
    FILE *f = fopen(path, "wb");
    if (!f) throw std::runtime_error("cannot write routing file");
    uint64_t n = g_rec.n; fwrite(&n, 8, 1, f); fwrite(ids.data(), 4, ids.size(), f); fwrite(w.data(), 4, w.size(), f); fclose(f);
    fprintf(stderr, "routing record: %zu logical visits -> %s\n", g_rec.n, path);
    return 0;
  } catch (std::exception &e) { g_err = e.what(); return 1; }
}
// top-8 of sigmoid(logit) + bias for one token with one sub-group (16 lanes x 8 experts); ties -> lower index; weights normalised and scaled (as k_router)
template <class SG>
inline void route_top8(SG sg, int lane, const float *logit, const float *bias, int32_t *ridx, float *rwt) {
  float s[8], cur[8];
#pragma unroll
  for (int j = 0; j < 8; j++) { s[j] = sigmoidf(logit[lane + 16 * j]); cur[j] = s[j] + bias[lane + 16 * j]; }
  float chosen_w[TOPK]; int chosen_i[TOPK];
  for (int k = 0; k < TOPK; k++) {
    float lb = cur[0]; int le = lane;
#pragma unroll
    for (int j = 1; j < 8; j++) if (cur[j] > lb) { lb = cur[j]; le = lane + 16 * j; }
    float m = reduce_over_group(sg, lb, maximum<float>());
    int cand = (lb == m) ? le : NE;
    int idx = reduce_over_group(sg, cand, minimum<int>());
    float sv = 0.f;
#pragma unroll
    for (int j = 0; j < 8; j++) if (lane + 16 * j == idx) sv = s[j];
    float sw = reduce_over_group(sg, sv, plus<float>());
    chosen_i[k] = idx; chosen_w[k] = sw;
#pragma unroll
    for (int j = 0; j < 8; j++) if (lane + 16 * j == idx) cur[j] = -3.0e38f;
  }
  if (lane == 0) {
    float sum = 0.f;
    for (int k = 0; k < TOPK; k++) sum += chosen_w[k];
    for (int k = 0; k < TOPK; k++) { ridx[k] = chosen_i[k]; rwt[k] = chosen_w[k] / (sum + 1e-20f) * ROUTE_SCALE; }
  }
}
// T == 1: router GEMV (K split in 4 chunks per row, partials added in chunk order: APPROXIMATE rounding order) and top-8 in one launch: the last work-group to finish
// (atomic ticket) selects the experts.  XIK_RFUSE=0 restores the separate GEMV / top-8 launches.
static void router_fused(xik_ctx *c, const LayerW &lw, bool grp, int32_t *qrec = nullptr) {
  const uint16_t *W = lw.router; const float *X = c->in[0]; const float *bias = lw.router_bias;
  float *logit = c->tmp1; int32_t *ridx = c->ridx; float *rwt = c->rwt;
  thread_local uint32_t *ctr = nullptr;
  if (!ctr) { ctr = sycl::malloc_device<uint32_t>(16, c->q.q); c->q.memset(ctr, 0, 64).wait(); }
  uint32_t *ctr_ = ctr;
  const float *xin = c->in[0]; sycl::half *x16 = c->x16_in;
  int32_t *ecnt = c->ecnt, *elist = c->elist, *actl = c->act_e, *nact = c->nact, *desc = c->desc;
  constexpr int NWG = NE / 2, KB = D / 8, QB = KB / 4;
  // XIK_RPF = number of 128-K tiles of each selected expert's planar w13 prefetched into L2 by the last work-group right after the top-8 (0 = off)
  static const int rpf_env = getenv("XIK_RPF") ? atoi(getenv("XIK_RPF")) : 0;
  const int rpf = (grp && qrec && lw.w3p) ? rpf_env : 0;
  const uint8_t *w13p = lw.w13;
  const PfSlot pf = take_pf();
  c->q.submit([&](handler &h) {
    local_accessor<float, 1> red(range<1>(8), h);
    local_accessor<int, 1> last(range<1>(1), h);
    h.parallel_for(nd_range<1>((size_t)NWG * 128, 128), [=](nd_item<1> it) SUBGROUP16 {
      auto sg = it.get_sub_group();
      const int lane = sg.get_local_linear_id(), wg = it.get_group(0), sgid = it.get_local_id(0) / 16;
      const int row = wg * 2 + sgid / 4, q = sgid % 4;
      if (grp && !qrec && it.get_local_id(0) < D / NWG) { const int i = wg * (D / NWG) + (int)it.get_local_id(0); x16[i] = (sycl::half)xin[i]; }  // cvt_f16 of the MLP input (36 elements per work-group)
      if (qrec && wg < D / 64 && sgid == 0) {  // int8 chunk records (32 K each) of 64-element group `wg` of the MLP input (planar INT3 experts): one sub-group, 4 elements per lane
        float v[4], amax = 0.f;
        for (int e4 = 0; e4 < 4; e4++) { v[e4] = xin[wg * 64 + lane * 4 + e4]; amax = sycl::fmax(amax, sycl::fabs(v[e4])); }
        for (int m = 1; m < 8; m <<= 1) amax = sycl::fmax(amax, sycl::permute_group_by_xor(sg, amax, m));
        const float inv = amax > 0.f ? 127.f / amax : 0.f;
        int sum = 0; uint32_t w = 0;
        for (int e4 = 0; e4 < 4; e4++) { int q = (int)sycl::fmax(-127.f, sycl::fmin(127.f, sycl::rint(v[e4] * inv))); sum += q; w |= (uint32_t)(uint8_t)(int8_t)q << (8 * e4); }
        for (int m = 1; m < 8; m <<= 1) sum += sycl::permute_group_by_xor(sg, sum, m);
        int32_t *r = qrec + ((size_t)wg * 2 + lane / 8) * 16;
        r[lane % 8] = (int32_t)w;
        if (lane % 8 == 0) { r[8] = sycl::bit_cast<int32_t>(amax / 127.f); r[9] = sum; }
      }
      float acc = 0.f;
      for (int kb = q * QB + lane; kb < (q + 1) * QB; kb += 16) {
        vec<float, 4> a = *reinterpret_cast<const vec<float, 4> *>(X + kb * 8);
        vec<float, 4> b = *reinterpret_cast<const vec<float, 4> *>(X + kb * 8 + 4);
        vec<uint32_t, 4> w = *reinterpret_cast<const vec<uint32_t, 4> *>(W + (size_t)row * D + kb * 8);
        float xv[8], wf[8];
        for (int i = 0; i < 4; i++) { xv[i] = a[i]; xv[4 + i] = b[i]; wf[2 * i] = sycl::bit_cast<float>(w[i] << 16); wf[2 * i + 1] = sycl::bit_cast<float>(w[i] & 0xFFFF0000u); }
        for (int i = 0; i < 8; i++) acc += wf[i] * xv[i];
      }
      float r = reduce_over_group(sg, acc, plus<float>());
      if (lane == 0) red[sgid] = r;
      group_barrier(it.get_group());
      if (lane == 0 && q == 0) logit[row] = ((red[sgid] + red[sgid + 1]) + red[sgid + 2]) + red[sgid + 3];
      group_barrier(it.get_group());
      if (it.get_local_id(0) == 0) {
        sycl::atomic_fence(sycl::memory_order::release, sycl::memory_scope::device);
        sycl::atomic_ref<uint32_t, sycl::memory_order::relaxed, sycl::memory_scope::device, sycl::access::address_space::global_space> ar(*ctr_);
        const uint32_t old = ar.fetch_add(1u);
        last[0] = (old == NWG - 1) ? 1 : 0;
        if (old == NWG - 1) ar.store(0u);
      }
      group_barrier(it.get_group());
      if (last[0] && sgid == 0) {
        sycl::atomic_fence(sycl::memory_order::acquire, sycl::memory_scope::device);
        route_top8(sg, lane, logit, bias, ridx, rwt);
      }
      if (grp && last[0]) {
        // expert grouping (k_group for T = 1: 8 pairs) by the same last work-group, after its top-8 result is visible
        group_barrier(it.get_group());
        sycl::atomic_fence(sycl::memory_order::acq_rel, sycl::memory_scope::work_group);
        const int e = (int)it.get_local_id(0);  // 128 threads = NE experts
        int cnt = 0;
        for (int p = 0; p < TOPK; p++)
          if (ridx[p] == e) elist[(size_t)e * 1 + cnt++] = p;
        ecnt[e] = cnt;
        const int flag = cnt > 0 ? 1 : 0;
        const int pos = exclusive_scan_over_group(it.get_group(), flag, plus<int>());
        if (flag) {
          actl[pos] = e;
          int32_t *d = desc + pos * 16;
          d[0] = e; d[1] = cnt;
          for (int i = 0; i < 8; i++) d[2 + i] = elist[(size_t)e * 1 + (i < cnt ? i : 0)];
        }
        const int tot = reduce_over_group(it.get_group(), flag, plus<int>());
        if (e == 0) nact[0] = tot;
        for (int j = tot + e; j < TOPK; j += NE) desc[j * 16 + 1] = 0;
        if (rpf > 0) {  // L2 prefetch of the first rpf tiles (all 144 row blocks) of each selected expert: fire-and-forget, no waiting
          constexpr size_t TILEB = (size_t)(2 * FI / 16) * 192 * 4;  // bytes of one 128-K tile over all row blocks (tile-major layout)
          const size_t span = TILEB * (size_t)rpf, chunk = (span + 127) / 128;
          for (int p = 0; p < TOPK; p++) {
            const int ee = ridx[p];
            const uint8_t *base = w13p + (size_t)ee * (D / 128) * TILEB + (size_t)e * chunk;
            for (size_t o = 0; o < chunk; o += 64)
              sycl::ext::oneapi::experimental::prefetch((void *)(base + o), sycl::ext::oneapi::experimental::properties{sycl::ext::oneapi::experimental::prefetch_hint_L2});
          }
        }
      }
      if (pf.n) PF_ISSUE(pf, it.get_global_linear_id(), it.get_global_range(0));
    });
  });
}
// T > 1 router logits with the arithmetic of router_fused (same lane / K-chunk decomposition and partial order), token per work-group row
static void router_logits_T(xik_ctx *c, const LayerW &lw, int T) {
  const uint16_t *W = lw.router; const float *X0 = c->in[0]; float *logit0 = c->tmp1;
  constexpr int NWG = NE / 2, KB = D / 8, QB = KB / 4;
  c->q.submit([&](handler &h) {
    local_accessor<float, 1> red(range<1>(8), h);
    h.parallel_for(nd_range<1>((size_t)T * NWG * 128, 128), [=](nd_item<1> it) SUBGROUP16 {
      auto sg = it.get_sub_group();
      const int lane = sg.get_local_linear_id(), wgt = it.get_group(0), sgid = it.get_local_id(0) / 16;
      const int t = wgt / NWG, wg = wgt % NWG;
      const int row = wg * 2 + sgid / 4, q = sgid % 4;
      const float *X = X0 + (size_t)t * D; float *logit = logit0 + (size_t)t * NE;
      float acc = 0.f;
      for (int kb = q * QB + lane; kb < (q + 1) * QB; kb += 16) {
        vec<float, 4> a = *reinterpret_cast<const vec<float, 4> *>(X + kb * 8);
        vec<float, 4> b = *reinterpret_cast<const vec<float, 4> *>(X + kb * 8 + 4);
        vec<uint32_t, 4> w = *reinterpret_cast<const vec<uint32_t, 4> *>(W + (size_t)row * D + kb * 8);
        float xv[8], wf[8];
        for (int i = 0; i < 4; i++) { xv[i] = a[i]; xv[4 + i] = b[i]; wf[2 * i] = sycl::bit_cast<float>(w[i] << 16); wf[2 * i + 1] = sycl::bit_cast<float>(w[i] & 0xFFFF0000u); }
        for (int i = 0; i < 8; i++) acc += wf[i] * xv[i];
      }
      float r = reduce_over_group(sg, acc, plus<float>());
      if (lane == 0) red[sgid] = r;
      group_barrier(it.get_group());
      if (lane == 0 && q == 0) logit[row] = ((red[sgid] + red[sgid + 1]) + red[sgid + 2]) + red[sgid + 3];
    });
  });
}
void k_router(xik_ctx *c, const LayerW &lw, int T) {
  static const char *rr_path = getenv("XIK_ROUTE_REPLAY");
  static const bool rec = getenv("XIK_ROUTE_REC") && atoi(getenv("XIK_ROUTE_REC"));
  if (T == 1 && rr_path) {
    if (!g_rep.ids) rr_load(c, rr_path);
    const size_t idx = g_rr_ctr++ % g_rep.n;
    int32_t *ri = c->ridx; float *rw = c->rwt; const int32_t *si = g_rep.ids + idx * TOPK; const float *sw = g_rep.w + idx * TOPK;
    c->q.single_task([=]() { for (int k = 0; k < TOPK; k++) { ri[k] = si[k]; rw[k] = sw[k]; } });
    return;
  }
  if (abl_mask() & 128) {  // no replay file: synthetic, realistic-spread routing (8 distinct experts per token, varies per call)
    thread_local int ctr = 0;
    const int cc = ctr++;
    int32_t *ri = c->ridx; float *rw = c->rwt;
    c->q.single_task([=]() {
      for (int t = 0; t < T; t++)
        for (int k = 0; k < TOPK; k++) { ri[t * TOPK + k] = (k * 7 + 3 + 11 * cc + 5 * t) % NE; rw[t * TOPK + k] = 0.125f; }
    });
    return;
  }
  const float *logit = c->tmp1;  // [T, 128] router logits (fp32 gemv result)
  const float *bias = lw.router_bias;
  int32_t *ridx = c->ridx;
  float *rwt = c->rwt;
  static const bool sg1 = !getenv("XIK_ROUTER1") || atoi(getenv("XIK_ROUTER1")) != 0;
  if (sg1) {
    // one sub-group (16 lanes x 8 experts) per token: the 8 arg-max rounds use register shuffles instead of work-group reductions; same result (ties -> lower index)
    c->q.parallel_for(nd_range<1>((size_t)T * 16, 16), [=](nd_item<1> it) SUBGROUP16 {
      auto sg = it.get_sub_group();
      const int t = it.get_group(0), lane = sg.get_local_linear_id();
      float s[8], cur[8];
#pragma unroll
      for (int j = 0; j < 8; j++) { s[j] = sigmoidf(logit[(size_t)t * NE + lane + 16 * j]); cur[j] = s[j] + bias[lane + 16 * j]; }
      float chosen_w[TOPK]; int chosen_i[TOPK];
      for (int k = 0; k < TOPK; k++) {
        float lb = cur[0]; int le = lane;
#pragma unroll
        for (int j = 1; j < 8; j++) if (cur[j] > lb) { lb = cur[j]; le = lane + 16 * j; }
        float m = reduce_over_group(sg, lb, maximum<float>());
        int cand = (lb == m) ? le : NE;
        int idx = reduce_over_group(sg, cand, minimum<int>());
        float sv = 0.f;
#pragma unroll
        for (int j = 0; j < 8; j++) if (lane + 16 * j == idx) sv = s[j];
        float sw = reduce_over_group(sg, sv, plus<float>());  // exactly one lane holds a non-zero contribution (others add 0.0f)
        chosen_i[k] = idx; chosen_w[k] = sw;
#pragma unroll
        for (int j = 0; j < 8; j++) if (lane + 16 * j == idx) cur[j] = -3.0e38f;
      }
      if (lane == 0) {
        float sum = 0.f;
        for (int k = 0; k < TOPK; k++) sum += chosen_w[k];
        for (int k = 0; k < TOPK; k++) { ridx[t * TOPK + k] = chosen_i[k]; rwt[t * TOPK + k] = chosen_w[k] / (sum + 1e-20f) * ROUTE_SCALE; }
      }
    });
  } else
  c->q.parallel_for(nd_range<1>((size_t)T * NE, NE), [=](nd_item<1> it) {
    int t = it.get_group(0), e = it.get_local_id(0);
    auto g = it.get_group();
    float s = sigmoidf(logit[(size_t)t * NE + e]);
    float sel = s + bias[e];
    // top-8 by repeated arg-max (ties -> lower index)
    float chosen_w[TOPK];
    int chosen_i[TOPK];
    float cur = sel;
    for (int k = 0; k < TOPK; k++) {
      float m = reduce_over_group(g, cur, maximum<float>());
      int cand = (cur == m) ? e : NE;
      int idx = reduce_over_group(g, cand, minimum<int>());
      float sw = group_broadcast(g, s, idx);
      chosen_i[k] = idx;
      chosen_w[k] = sw;
      if (e == idx) cur = -3.0e38f;
    }
    if (e == 0) {
      float sum = 0.f;
      for (int k = 0; k < TOPK; k++) sum += chosen_w[k];
      for (int k = 0; k < TOPK; k++) {
        ridx[t * TOPK + k] = chosen_i[k];
        rwt[t * TOPK + k] = chosen_w[k] / (sum + 1e-20f) * ROUTE_SCALE;
      }
    }
  });
  if (rec && T == 1) {
    if (!g_rec.ids) { g_rec.cap = 1 << 16; g_rec.ids = sycl::malloc_device<int32_t>(g_rec.cap * TOPK, c->q.q); g_rec.w = sycl::malloc_device<float>(g_rec.cap * TOPK, c->q.q); }
    if (g_rec.n < g_rec.cap) {
      int32_t *ri2 = g_rec.ids + g_rec.n * TOPK; float *rw2 = g_rec.w + g_rec.n * TOPK; const int32_t *src_i = c->ridx; const float *src_w = c->rwt;
      c->q.single_task([=]() { for (int k = 0; k < TOPK; k++) { ri2[k] = src_i[k]; rw2[k] = src_w[k]; } });
      g_rec.n++;
    }
  }
}

// T == 1 fusion of k_router + k_cvt_f16 + k_group (one work-group of NE items; same arithmetic, same results).
// k_group reads ridx[p] for p < 8; every work-item already holds the chosen experts, so no global round trip is needed.
void k_route_fused1(xik_ctx *c, const LayerW &lw) {
  const float *logit = c->tmp1;
  const float *bias = lw.router_bias;
  int32_t *ridx = c->ridx;
  float *rwt = c->rwt;
  const float *xin = c->in[0];
  sycl::half *x16 = c->x16_in;
  int32_t *ecnt = c->ecnt, *elist = c->elist, *actl = c->act_e, *nact = c->nact, *desc = c->desc;
  const int np = TOPK, maxper = 1, maxslots = std::min(NE, TOPK);
  c->q.parallel_for(nd_range<1>(NE, NE), [=](nd_item<1> it) {
    int e = it.get_local_id(0);
    auto g = it.get_group();
    // ---- k_cvt_f16 (independent of routing)
    for (int i = e; i < D; i += NE) x16[i] = (sycl::half)xin[i];
    // ---- k_router (identical code, t = 0)
    float s = sigmoidf(logit[e]);
    float sel = s + bias[e];
    float chosen_w[TOPK];
    int chosen_i[TOPK];
    float cur = sel;
    for (int k = 0; k < TOPK; k++) {
      float m = reduce_over_group(g, cur, maximum<float>());
      int cand = (cur == m) ? e : NE;
      int idx = reduce_over_group(g, cand, minimum<int>());
      float sw = group_broadcast(g, s, idx);
      chosen_i[k] = idx;
      chosen_w[k] = sw;
      if (e == idx) cur = -3.0e38f;
    }
    if (e == 0) {
      float sum = 0.f;
      for (int k = 0; k < TOPK; k++) sum += chosen_w[k];
      for (int k = 0; k < TOPK; k++) {
        ridx[k] = chosen_i[k];
        rwt[k] = chosen_w[k] / (sum + 1e-20f) * ROUTE_SCALE;
      }
    }
    // ---- k_group (identical code; ridx[p] == chosen_i[p])
    int cnt = 0;
    for (int p = 0; p < np; p++)
      if (chosen_i[p] == e) elist[(size_t)e * maxper + cnt++] = p;
    ecnt[e] = cnt;
    int flag = cnt > 0 ? 1 : 0;
    int pos = exclusive_scan_over_group(g, flag, plus<int>());
    if (flag) {
      actl[pos] = e;
      int32_t *d = desc + pos * 16;
      d[0] = e;
      d[1] = cnt;
      for (int i = 0; i < 8; i++) d[2 + i] = elist[(size_t)e * maxper + (i < cnt ? i : 0)];
    }
    int tot = reduce_over_group(g, flag, plus<int>());
    if (e == 0) nact[0] = tot;
    for (int j = tot + e; j < maxslots; j += NE) desc[j * 16 + 1] = 0;
  });
}
static bool fuse_route() { static const bool v = getenv("XIK_FUSE_ROUTE") && atoi(getenv("XIK_FUSE_ROUTE")); return v; }

void k_act(xik_ctx *c, int npairs, int nks) {
  if (abl_mask() & 16) return;
  const float *gu = c->gu_part;
  float *act = c->act;
  sycl::half *act16 = c->x16_act;
  size_t stride = (size_t)npairs * 2 * FI;
  c->q.parallel_for(range<1>((size_t)npairs * FI), [=](id<1> i) {
    size_t p = i[0] / FI;
    int j = (int)(i[0] % FI);
    float g = 0.f, u = 0.f;
    for (int k = 0; k < nks; k++) {
      g += gu[k * stride + p * 2 * FI + 2 * j];
      u += gu[k * stride + p * 2 * FI + 2 * j + 1];
    }
    float a = rbf(softcap(g, GATE_CAP) * sigmoidf(g) * softcap(u, UP_CAP));
    act[i[0]] = a;
    act16[i[0]] = (sycl::half)a;
  });
}

// k_cvt_f16 + k_group in one launch (work-group 0 builds the expert groups, the others convert the activations)
void k_cvt_group(xik_ctx *c, const float *x, sycl::half *y, size_t n, int np, int maxper) {
  const int32_t *ridx = c->ridx;
  int32_t *ecnt = c->ecnt, *elist = c->elist, *act = c->act_e, *nact = c->nact, *desc = c->desc;
  int maxslots = std::min(NE, np);
  const size_t ncvt = (n + NE - 1) / NE;
  c->q.parallel_for(nd_range<1>((ncvt + 1) * NE, NE), [=](nd_item<1> it) {
    int e = it.get_local_id(0);
    auto g = it.get_group();
    const size_t wg = it.get_group(0);
    if (wg != 0) { size_t i = (wg - 1) * NE + e; if (i < n) y[i] = (sycl::half)x[i]; return; }
    int cnt = 0;
    for (int p = 0; p < np; p++)
      if (ridx[p] == e) elist[(size_t)e * maxper + cnt++] = p;
    ecnt[e] = cnt;
    int flag = cnt > 0 ? 1 : 0;
    int pos = exclusive_scan_over_group(g, flag, plus<int>());
    if (flag) {
      act[pos] = e;
      int32_t *d = desc + pos * 16;
      d[0] = e;
      d[1] = cnt;
      for (int i = 0; i < 8; i++) d[2 + i] = elist[(size_t)e * maxper + (i < cnt ? i : 0)];
    }
    int tot = reduce_over_group(g, flag, plus<int>());
    if (e == 0) nact[0] = tot;
    for (int j = tot + e; j < maxslots; j += NE) desc[j * 16 + 1] = 0;
  });
}
static int fuse2_mask() { static const int v = getenv("XIK_FUSE2") ? atoi(getenv("XIK_FUSE2")) : 3; return v; }
// T == 1: k_moe_combine + the MLP short conv (+ residual) in one launch; same arithmetic, the conv history is written by the thread that owns the channel
void k_combine_conv(xik_ctx *c, int nks, const ConvArgs &a) {
  const float *y = c->yp_part, *w = c->rwt;
  float *out = c->moe_o;
  const size_t stride = (size_t)TOPK * D;
  const PfSlot pf = take_pf();
  c->q.parallel_for(range<1>((size_t)D), [=](id<1> id) {
    const int d = (int)id[0];
    float s = 0.f;
    for (int k = 0; k < TOPK; k++) {
      float yy = 0.f;
      for (int q = 0; q < nks; q++) yy += y[q * stride + (size_t)k * D + d];
      s += rbf(yy) * w[k];
    }
    const float xv = rbf(s);
    out[d] = xv;
    float acc = 0.f;
    for (int lag = 0; lag < 4; lag++) {
      const float cin = lag == 0 ? xv : a.state[(size_t)(3 - lag) * a.C + d];
      acc += bf2f(a.wst[(size_t)d * 4 + (3 - lag)]) * cin;
    }
    const float v = rbf((acc + xv) / a.denom);
    a.out[d] = a.add_to ? a.add_to[d] + v : v;
    if (a.state_new) { a.state_new[d] = a.state[(size_t)1 * a.C + d]; a.state_new[a.C + d] = a.state[(size_t)2 * a.C + d]; a.state_new[2 * a.C + d] = xv; }
    if (pf.n) PF_ISSUE(pf, id[0], D);  // after the work-item's own loads (issued first, the prefetches delayed them)
  });
}
void k_moe_combine(xik_ctx *c, int T, int nks) {
  if (abl_mask() & 16) return;
  const float *y = c->yp_part, *w = c->rwt;
  float *out = c->moe_o;
  size_t stride = (size_t)T * TOPK * D;
  c->q.parallel_for(range<1>((size_t)T * D), [=](id<1> i) {
    size_t t = i[0] / D;
    int d = (int)(i[0] % D);
    float s = 0.f;
    for (int k = 0; k < TOPK; k++) {
      float yy = 0.f;
      for (int q = 0; q < nks; q++) yy += y[q * stride + (t * TOPK + k) * D + d];
      s += rbf(yy) * w[t * TOPK + k];
    }
    out[i[0]] = rbf(s);
  });
}

void k_add(xik_ctx *c, float *stream, const float *x, int T) {
  c->q.parallel_for(range<1>((size_t)T * D), [=](id<1> i) { stream[i[0]] += x[i[0]]; });
}

void k_sigmoid_inplace(xik_ctx *c, float *x, size_t n) {
  c->q.parallel_for(range<1>(n), [=](id<1> i) { x[i[0]] = sigmoidf(x[i[0]]); });
}

// ------------------------------------------------------------------ head
void k_softcap_argmax(xik_ctx *c, int rows) {
  float *lg = c->logits;
  int32_t *am = c->am_d;
  static const bool two = !getenv("XIK_ARGMAX2") || atoi(getenv("XIK_ARGMAX2")) != 0;
  if (two && rows <= 64) {
    // two launches: 64 work-groups per row each softcap a slice of the vocabulary (in place) and keep (max, lowest index); then one group per row picks the global
    // maximum with the lowest index (same result as the single-group kernel, including ties)
    constexpr int NW = 64, WGS = 256;
    thread_local float *pv = nullptr; thread_local int32_t *pi = nullptr;
    if (!pv) { pv = sycl::malloc_device<float>(64 * NW, c->q.q); pi = sycl::malloc_device<int32_t>(64 * NW, c->q.q); }
    float *pv_ = pv; int32_t *pi_ = pi;
    c->q.parallel_for(nd_range<1>((size_t)rows * NW * WGS, WGS), [=](nd_item<1> it) {
      int grp = it.get_group(0), l = it.get_local_id(0);
      int r = grp / NW, w = grp % NW;
      auto g = it.get_group();
      float best = -3.0e38f; int bi = VOCAB_U;
      for (int i = w * WGS + l; i < VOCAB; i += NW * WGS) {
        float v = softcap(lg[(size_t)r * VOCAB + i], FINAL_CAP);
        lg[(size_t)r * VOCAB + i] = v;
        if (i < VOCAB_U && v > best) { best = v; bi = i; }
      }
      float m = reduce_over_group(g, best, maximum<float>());
      int cand = (best == m) ? bi : VOCAB_U;
      int idx = reduce_over_group(g, cand, minimum<int>());
      if (l == 0) { pv_[r * NW + w] = m; pi_[r * NW + w] = idx; }
    });
    c->q.parallel_for(nd_range<1>((size_t)rows * NW, NW), [=](nd_item<1> it) {
      int r = it.get_group(0), l = it.get_local_id(0);
      auto g = it.get_group();
      float v = pv_[r * NW + l]; int i = pi_[r * NW + l];
      float m = reduce_over_group(g, v, maximum<float>());
      int cand = (v == m) ? i : VOCAB_U;
      int idx = reduce_over_group(g, cand, minimum<int>());
      if (l == 0) am[r] = idx;
    });
    return;
  }
  c->q.parallel_for(nd_range<1>((size_t)rows * 1024, 1024), [=](nd_item<1> it) {
    int r = it.get_group(0), l = it.get_local_id(0);
    auto g = it.get_group();
    float best = -3.0e38f;
    int bi = VOCAB_U;
    for (int i = l; i < VOCAB; i += 1024) {
      float v = softcap(lg[(size_t)r * VOCAB + i], FINAL_CAP);
      lg[(size_t)r * VOCAB + i] = v;
      if (i < VOCAB_U && v > best) { best = v; bi = i; }
    }
    float m = reduce_over_group(g, best, maximum<float>());
    int cand = (best == m) ? bi : VOCAB_U;
    int idx = reduce_over_group(g, cand, minimum<int>());
    if (l == 0) am[r] = idx;
  });
}

}  // namespace

// =============================================================== public API
namespace { void init_drafter(xik_ctx *c); }
static const uint16_t *tp16(xik_ctx *c, const std::string &n, bool must = true) {
  auto it = c->tensors.find(n);
  if (it == c->tensors.end()) {
    if (must) throw std::runtime_error("missing tensor " + n);
    return nullptr;
  }
  return (const uint16_t *)it->second.p;
}
static const float *tpf(xik_ctx *c, const std::string &n) { return (const float *)tp16(c, n); }
static const uint8_t *tp8(xik_ctx *c, const std::string &n) { return (const uint8_t *)tp16(c, n); }

extern "C" {

const char *xik_last_error(void) { return g_err.c_str(); }

static xik_ctx *xik_create_impl(int max_ctx, int max_tokens) {
  try {
    auto *c = new xik_ctx();
    c->max_ctx = max_ctx;
    c->max_tokens = max_tokens;
    if (const char *e = getenv("XIK_MOE_CFG")) c->moe_cfg = atoi(e);
    if (max_tokens > 1024) throw std::runtime_error("max_tokens > 1024 unsupported (local KV ring)");
    return c;
  } catch (std::exception &e) {
    g_err = e.what();
    return nullptr;
  }
}

void xik_destroy(xik_ctx *c) {
  if (!c) return;
  for (auto &kv : c->tensors) sycl::free(kv.second.base ? kv.second.base : kv.second.p, c->q);
  delete c;
}

// Experiment: shift the start of every repacked expert tensor by XIK_WOFF bytes (content untouched).
// Range: 0..4096 and a multiple of 16 (the ESIMD block loads below are compiled with alignment<16>; a shift that is not a
// multiple of 16 would make that promise false).
static size_t woff_bytes() {
  static const size_t v = [] {
    size_t w = getenv("XIK_WOFF") ? (size_t)atol(getenv("XIK_WOFF")) : 0;
    if (w > 4096 || w % 16 != 0) throw std::runtime_error("XIK_WOFF must be a multiple of 16 in [0, 4096]");
    return w;
  }();
  return v;
}
// Weight-tensor allocation.  Measured (docs/alignment.md): an expert tensor whose base is not a multiple of 256 B makes every 256 B
// weight load straddle two 256 B regions: NVFP4 w13 T=1 61 -> 66 us (+192) / 114 us (+128) / 166 us (+64), DRAM bytes read up to 2.7x.
// So the base alignment is guaranteed by the API (aligned_alloc_device, 4096) instead of being whatever the driver happens to return
// (it currently returns 2 MiB-aligned blocks, identical addresses).  XIK_ALLOC=plain restores malloc_device.
static thread_local bool g_w3sel[24][2];  // layer/matrix stored as W3A16
static void *alloc_expert(xik_ctx *c, size_t bytes) {
  static const bool plain = getenv("XIK_ALLOC") && std::string(getenv("XIK_ALLOC")) == "plain";
  return plain ? malloc_device(bytes, c->q) : sycl::aligned_alloc_device(4096, bytes, c->q.q);
}
// A pointer handed to an alignment<A> load must really be A-byte aligned.
static void require_aligned(const void *p, size_t a, const char *what) {
  if ((uintptr_t)p % a != 0) {
    char b[160];
    snprintf(b, sizeof b, "%s: address %p is not %zu-byte aligned (an alignment<%zu> load would be undefined)", what, p, a, a);
    throw std::runtime_error(b);
  }
}

// ---- activation statistics (XIK_ACT_STATS=1): mean square of every dense-weight input channel over all visits/tokens of a run (for activation-aware quantisation)
struct ActSt { float *s[24][4]; float cnt[24][4]; float *head = nullptr; float hcnt = 0; bool init = false; };
static thread_local ActSt g_as;
static bool as_on() { static const bool v = getenv("XIK_ACT_STATS") && atoi(getenv("XIK_ACT_STATS")); return v; }
static void as_rec(xik_ctx *c, int layer, int kind, const float *x, int K, int T) {  // kind 0..2 = in[0..2], 3 = attn_o, 4 = head input
  if (!g_as.init) { memset(&g_as, 0, sizeof g_as); g_as.init = true; }
  float *&acc = kind == 4 ? g_as.head : g_as.s[layer][kind];
  if (!acc) { acc = sycl::malloc_device<float>(K, c->q.q); c->q.memset(acc, 0, K * 4).wait(); }
  if (kind == 4) g_as.hcnt += T; else g_as.cnt[layer][kind] += T;
  float *a = acc;
  c->q.parallel_for(range<1>(K), [=](id<1> i) { float t = 0.f; for (int r = 0; r < T; r++) { float v = x[(size_t)r * K + i[0]]; t += v * v; } a[i[0]] += t; });
}
extern "C" int xik_actstats_dump(xik_ctx *c, const char *path) {
  try {
    c->q.wait(); if (!g_as.init) return 0;
    FILE *f = fopen(path, "wb"); if (!f) throw std::runtime_error("cannot write activation statistics");
    const int Ks[4] = {D, D, D, QD};
    for (int l = 0; l < 24; l++) for (int k = 0; k < 4; k++) {
      std::vector<float> h(Ks[k], 0.f); if (g_as.s[l][k]) c->q.memcpy(h.data(), g_as.s[l][k], Ks[k] * 4).wait();
      float n = g_as.cnt[l][k]; fwrite(&n, 4, 1, f); fwrite(h.data(), 4, Ks[k], f);
    }
    std::vector<float> h(D, 0.f); if (g_as.head) c->q.memcpy(h.data(), g_as.head, D * 4).wait();
    fwrite(&g_as.hcnt, 4, 1, f); fwrite(h.data(), 4, D, f); fclose(f);
    fprintf(stderr, "activation statistics -> %s\n", path); return 0;
  } catch (std::exception &e) { g_err = e.what(); return 1; }
}
// Quality simulation of group-wise int4 weights (XIK_W4SIM=group size, XIK_W4MASK bits: 1 q/k/v/r/gate, 2 wo, 4 head, XIK_W4ASYM=1 asymmetric (zero point),
// XIK_W4OBJ: 0 plain min/max, 1 clipping search by squared error, 2 clipping search by activation-weighted squared error (XIK_ACT_STATS_FILE)): the bf16
// weights are replaced in place by (q - zp) * scale, scale = fp16, rounded back to bf16.  Run in the bf16 dense mode; this is the error an int4 kernel with the
// same grouping sees (plus the bf16 rounding of the product).
static void k_w4sim(xik_ctx *c, uint16_t *w, int rows, int K, int G, int asym, int obj, const float *h) {
  const int ng = K / G;
  c->q.parallel_for(range<1>((size_t)rows * ng), [=](id<1> id) {
    size_t r = id[0] / ng; int g = (int)(id[0] % ng);
    uint16_t *p = w + r * K + (size_t)g * G;
    const float *hh = h ? h + (size_t)g * G : nullptr;
    float amax = 0.f, lo = 1e30f, hi = -1e30f;
    for (int i = 0; i < G; i++) { float x = bf2f(p[i]); amax = sycl::fmax(amax, sycl::fabs(x)); lo = sycl::fmin(lo, x); hi = sycl::fmax(hi, x); }
    lo = sycl::fmin(lo, 0.f); hi = sycl::fmax(hi, 0.f);
    float bs = 0.f, bz = 8.f, be = 1e30f;
    const int ncand = obj ? 12 : 1;
    for (int cdt = 0; cdt < ncand; cdt++) {
      float sc, zp;
      const float shrink = 1.f - 0.04f * cdt;  // 1.00 .. 0.56 of the full range
      if (asym) { sc = (float)(sycl::half)((hi - lo) * shrink / 15.f); if (sc == 0.f) continue; zp = sycl::fmin(15.f, sycl::fmax(0.f, sycl::rint(-lo * shrink / sc))); }
      else { sc = (float)(sycl::half)(amax * shrink / 7.5f); if (sc == 0.f) continue; zp = 8.f; }
      float e = 0.f;
      for (int i = 0; i < G; i++) {
        float x = bf2f(p[i]); float q = sycl::fmin(15.f, sycl::fmax(0.f, sycl::rint(x / sc) + zp)); float d = x - (q - zp) * sc;
        e += (obj == 2 && hh ? hh[i] : 1.f) * d * d;
      }
      if (e < be) { be = e; bs = sc; bz = zp; }
    }
    if (bs == 0.f) return;
    for (int i = 0; i < G; i++) {
      float x = bf2f(p[i]); float q = sycl::fmin(15.f, sycl::fmax(0.f, sycl::rint(x / bs) + bz));
      float y = (q - bz) * bs;
      uint32_t u = sycl::bit_cast<uint32_t>(y); u += 0x7FFFu + ((u >> 16) & 1u); p[i] = (uint16_t)(u >> 16);
    }
  });
}
}  // extern "C"
// ---------------------------------------------------------------------------------------------------------------------------------
// Int4 output head: weights in the W4 tile layout (see w4_gemv), group 64, symmetric (nibble - 8) * scale, scale chosen by (activation-weighted) squared error.
static void k_w4pack(xik_ctx *c, const uint16_t *w, int rows, int K, int obj, const float *h, uint32_t *out, uint16_t *sc) {
  const int ngrp = K / 64;
  c->q.parallel_for(range<1>((size_t)rows * ngrp), [=](id<1> id) {
    const size_t r = id[0] / ngrp; const int g = (int)(id[0] % ngrp);
    const uint16_t *p = w + r * K + (size_t)g * 64;
    const float *hh = h ? h + (size_t)g * 64 : nullptr;
    float amax = 0.f;
    for (int i = 0; i < 64; i++) amax = sycl::fmax(amax, sycl::fabs(bf2f(p[i])));
    float bs = (float)(sycl::half)(amax / 7.5f), be = 1e30f;
    if (obj) {
      for (int cdt = 0; cdt < 12; cdt++) {
        float s2 = (float)(sycl::half)(amax * (1.f - 0.04f * cdt) / 7.5f); if (s2 == 0.f) continue;
        float e = 0.f;
        for (int i = 0; i < 64; i++) { float x = bf2f(p[i]); float q = sycl::fmin(15.f, sycl::fmax(0.f, sycl::rint(x / s2) + 8.f)); float d = x - (q - 8.f) * s2; e += (hh ? hh[i] : 1.f) * d * d; }
        if (e < be) { be = e; bs = s2; }
      }
    }
    const int rb = (int)(r / 16), n = (int)(r % 16);
    sc[((size_t)rb * ngrp + g) * 16 + n] = sycl::bit_cast<uint16_t>((sycl::half)bs);
    for (int bl = 0; bl < 2; bl++)
      for (int q4 = 0; q4 < 4; q4++) {
        uint32_t d = 0;
        for (int j = 0; j < 8; j++) {
          float x = bf2f(p[bl * 32 + q4 * 8 + j]);
          uint32_t qv = bs == 0.f ? 8u : (uint32_t)sycl::fmin(15.f, sycl::fmax(0.f, sycl::rint(x / bs) + 8.f));
          d |= (j & 1) ? (qv << (16 + 4 * (j / 2))) : (qv << (4 * (j / 2)));
        }
        out[((size_t)rb * (K / 32) + g * 2 + bl) * 64 + q4 * 16 + n] = d;
      }
  });
}
// W4A16 GEMV for R <= 8 tokens: Y[t][row] = sum_g scale[row][g] * sum_{k in g} (nibble - 8) * x_fp16[t][k]  (fp16 DPAS, fp32 accumulate per 64-K group)
template <int KSD, int R>
static void w4_gemv_r(xik_ctx *c, const uint32_t *W, const uint16_t *S, const float *X, int ldx, float *Y, int ldy, int rows, int K, int t0, int nt, bool rnd) {
  const int nrb = rows / 16, ngrp = K / 64, per = ngrp / KSD;
  c->q.parallel_for(nd_range<1>((size_t)nrb * KSD, KSD), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    slm_init<KSD * 16 * R * 4>();
    const int rb = (int)it.get_group(0), tid = (int)it.get_local_id(0);
    const int g0 = tid * per;
    const uint32_t *wp = W + ((size_t)rb * (K / 32) + (size_t)g0 * 2) * 64;
    const uint16_t *sp = S + ((size_t)rb * ngrp + g0) * 16;
    simd<float, 16 * R> acc = 0.f;
    simd<uint32_t, 128> cur, nxt;
    cur.template select<64, 1>(0) = block_load<uint32_t, 64>(wp);
    cur.template select<64, 1>(64) = block_load<uint32_t, 64>(wp + 64);
    simd<uint16_t, 16> scur = block_load<uint16_t, 16>(sp);
    for (int g = 0; g < per; g++) {
      simd<uint16_t, 16> snx;
      if (g + 1 < per) {
        nxt.template select<64, 1>(0) = block_load<uint32_t, 64>(wp + (size_t)(g + 1) * 128);
        nxt.template select<64, 1>(64) = block_load<uint32_t, 64>(wp + (size_t)(g + 1) * 128 + 64);
        snx = block_load<uint16_t, 16>(sp + (size_t)(g + 1) * 16);
      }
      simd<float, 16 * R> ag = 0.f;
#pragma unroll
      for (int t = 0; t < 4; t++) {
        simd<uint32_t, 128> B;
#pragma unroll
        for (int h = 0; h < 2; h++) {
          simd<uint32_t, 16> x = cur.template select<16, 1>(64 * (t / 2) + 16 * (2 * (t % 2) + h));
#pragma unroll
          for (int pp = 0; pp < 4; pp++) {
            simd<uint32_t, 16> v = (pp == 0 ? x : (x >> (4 * pp))) & 0x000F000Fu;
            B.template select<16, 1>(16 * (4 * h + pp)) = v | 0x64006400u;
          }
        }
        simd<sycl::half, 256> bh = B.template bit_cast_view<sycl::half>();
        bh -= (sycl::half)1032.0f;
        simd<int32_t, 128> bi = bh.template bit_cast_view<int32_t>();
        simd<int32_t, 8 * R> av;
#pragma unroll
        for (int r = 0; r < R; r++) {
          simd<float, 16> xv; xv.copy_from(X + (size_t)(t0 + (r < nt ? r : 0)) * ldx + (size_t)(g0 + g) * 64 + t * 16);
          simd<sycl::half, 16> xh = xv;
          av.template select<8, 1>(8 * r) = xh.template bit_cast_view<int32_t>();
        }
        simd<float, 16 * R> z = 0.f;
        ag = xmx::dpas<8, R, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(t == 0 ? z : ag, bi, av);
      }
      simd<sycl::half, 16> sh = scur.template bit_cast_view<sycl::half>();
      simd<float, 16> sf = sh;
#pragma unroll
      for (int r = 0; r < R; r++) acc.template select<16, 1>(16 * r) += ag.template select<16, 1>(16 * r) * sf;
      if (g + 1 < per) { cur = nxt; scur = snx; }
    }
    slm_block_store<float, 16 * R>(tid * 16 * R * 4, acc);
    barrier();
    if (tid == 0) {
      simd<float, 16 * R> sum = slm_block_load<float, 16 * R>(0);
      for (int j = 1; j < KSD; j++) sum += slm_block_load<float, 16 * R>(j * 16 * R * 4);
      if (rnd) {
        simd<uint32_t, 16 * R> u = sum.template bit_cast_view<uint32_t>();
        u += 0x7FFFu + ((u >> 16) & 1u); u &= 0xFFFF0000u;
        sum = u.template bit_cast_view<float>();
      }
#pragma unroll
      for (int r = 0; r < R; r++)
        if (r < nt) { simd<float, 16> o = sum.template select<16, 1>(16 * r); o.copy_to(Y + (size_t)(t0 + r) * ldy + rb * 16); }
    }
  });
}
// output head GEMV: int4 when XIK_HEAD_W4 is set, otherwise the dense path
static void head_gemv(xik_ctx *c, const float *X, int ldx, float *Y, int T, bool rnd, int ksd, int cls) {
  if (!c->head_w4) { gemv_bf16(c, c->unembed, X, ldx, Y, VOCAB, VOCAB, D, T, rnd, ksd, cls); return; }
  for (int t0 = 0; t0 < T; t0 += 8) {
    const int n = std::min(8, T - t0);
    if (n == 1) w4_gemv_r<12, 1>(c, c->head_w4, c->head_s4, X, ldx, Y, VOCAB, VOCAB, D, t0, n, rnd);
    else if (n == 2) w4_gemv_r<12, 2>(c, c->head_w4, c->head_s4, X, ldx, Y, VOCAB, VOCAB, D, t0, n, rnd);
    else if (n <= 4) w4_gemv_r<12, 4>(c, c->head_w4, c->head_s4, X, ldx, Y, VOCAB, VOCAB, D, t0, n, rnd);
    else w4_gemv_r<12, 8>(c, c->head_w4, c->head_s4, X, ldx, Y, VOCAB, VOCAB, D, t0, n, rnd);
  }
}
// ---------------------------------------------------------------------------------------------------------------------------------
// attention int4 (XIK_AW4): quantiser (group 64, optional zero point, squared-error / activation-weighted scale search) and the multi-segment GEMV
static void k_w4zpack(xik_ctx *c, const uint16_t *w, int rows, int K, int asym, int obj, const float *h, uint32_t *out, uint32_t *sz) {
  const int ngrp = K / 64, nrbp = rows / 16;
  const bool tm = getenv("XIK_W4TM") != nullptr;
  const bool nat = false;  // the pair-order layout serves both kernels: the native path permutes the int8 activations instead (k_aq)
  c->q.parallel_for(range<1>((size_t)rows * ngrp), [=](id<1> id) {
    const size_t r = id[0] / ngrp; const int g = (int)(id[0] % ngrp);
    const uint16_t *p = w + r * K + (size_t)g * 64;
    const float *hh = h ? h + (size_t)g * 64 : nullptr;
    float amax = 0.f, lo = 1e30f, hi = -1e30f;
    for (int i = 0; i < 64; i++) { float x = bf2f(p[i]); amax = sycl::fmax(amax, sycl::fabs(x)); lo = sycl::fmin(lo, x); hi = sycl::fmax(hi, x); }
    lo = sycl::fmin(lo, 0.f); hi = sycl::fmax(hi, 0.f);
    float bs = 0.f, bz = 8.f, be = 1e30f;
    const int ncand = obj ? 12 : 1;
    for (int cdt = 0; cdt < ncand; cdt++) {
      float sc, zp; const float shrink = 1.f - 0.04f * cdt;
      if (asym) { sc = (float)(sycl::half)((hi - lo) * shrink / 15.f); if (sc == 0.f) continue; zp = sycl::fmin(15.f, sycl::fmax(0.f, sycl::rint(-lo * shrink / sc))); }
      else { sc = (float)(sycl::half)(amax * shrink / 7.5f); if (sc == 0.f) continue; zp = 8.f; }
      float e = 0.f;
      for (int i = 0; i < 64; i++) { float x = bf2f(p[i]); float q = sycl::fmin(15.f, sycl::fmax(0.f, sycl::rint(x / sc) + zp)); float d = x - (q - zp) * sc; e += (obj == 2 && hh ? hh[i] : 1.f) * d * d; }
      if (e < be) { be = e; bs = sc; bz = zp; }
    }
    const int rb = (int)(r / 16), n = (int)(r % 16);
    sz[(tm ? ((size_t)g * nrbp + rb) : ((size_t)rb * ngrp + g)) * 16 + n] = (uint32_t)sycl::bit_cast<uint16_t>((sycl::half)bs) | ((uint32_t)sycl::bit_cast<uint16_t>((sycl::half)(1024.f + bz)) << 16);
    for (int bl = 0; bl < 2; bl++)
      for (int q4 = 0; q4 < 4; q4++) {
        uint32_t d = 0;
        for (int j = 0; j < 8; j++) {
          float x = bf2f(p[bl * 32 + q4 * 8 + j]);
          uint32_t qv = bs == 0.f ? (uint32_t)bz : (uint32_t)sycl::fmin(15.f, sycl::fmax(0.f, sycl::rint(x / bs) + bz));
          d |= nat ? (qv << (4 * j)) : ((j & 1) ? (qv << (16 + 4 * (j / 2))) : (qv << (4 * (j / 2))));
        }
        out[(tm ? (((size_t)g * nrbp + rb) * 2 + bl) : ((size_t)rb * (K / 32) + g * 2 + bl)) * 64 + q4 * 16 + n] = d;
      }
  });
}
namespace {
// W4A16 GEMV over several matrices in one launch: one work-group of KSD = 12 threads per 16-row block, K split in KSD parts of K/64/12 groups (3 or 4), partials summed in thread order.
template <int R, int KSD = 12, int ABL = 0>
static void w4z_r(xik_ctx *c, const W4Args &a, int t0, int nt) {
  const bool tm = getenv("XIK_W4TM") != nullptr;
  static const bool pe_on = getenv("XIK_W4PE") && atoi(getenv("XIK_W4PE")) != 0;
  const bool pe = pe_on;
  sycl::ext::oneapi::experimental::properties pr{sycl::ext::intel::experimental::grf_size<(R > 16 ? 256 : 128)>};
  c->q.parallel_for(nd_range<1>((size_t)a.total_wg * KSD, KSD), pr, [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    slm_init<KSD * 16 * R * 4>();
    const int wgi = (int)it.get_group(0), tid = (int)it.get_local_id(0);
    // segment by constant indices (a dynamic index moves the argument struct to scratch and costs a chain of dependent loads at start)
    W4Seg sd = a.s[0];
#pragma unroll
    for (int i_ = 1; i_ < 8; i_++) if (i_ < a.n && wgi >= a.s[i_].wg0) sd = a.s[i_];
    const int rb = wgi - sd.wg0, K = sd.K, ngrp = K / 64, per = ngrp / KSD, g0 = tid * per;
    const int nrbw = sd.rows / 16;
    const size_t wst = tm ? (size_t)nrbw * 128 : 128, sst = tm ? (size_t)nrbw * 16 : 16;  // tm: group-major layout [group][row block]
    const uint32_t *wp = tm ? sd.W + ((size_t)g0 * nrbw + rb) * 128 : sd.W + ((size_t)rb * (K / 32) + (size_t)g0 * 2) * 64;
    const uint32_t *sp = tm ? sd.SZ + ((size_t)g0 * nrbw + rb) * 16 : sd.SZ + ((size_t)rb * ngrp + g0) * 16;
    simd<float, 16 * R> acc = 0.f;
    simd<uint32_t, 128> cur, nxt;
    cur.template select<64, 1>(0) = block_load<uint32_t, 64>(wp);
    cur.template select<64, 1>(64) = block_load<uint32_t, 64>(wp + 64);
    simd<uint32_t, 16> scur = block_load<uint32_t, 16>(sp);
    for (int g = 0; g < per; g++) {
      simd<uint32_t, 16> snx;
      if (g + 1 < per && ABL != 2) {
        nxt.template select<64, 1>(0) = block_load<uint32_t, 64>(wp + (size_t)(g + 1) * wst);
        nxt.template select<64, 1>(64) = block_load<uint32_t, 64>(wp + (size_t)(g + 1) * wst + 64);
        snx = block_load<uint32_t, 16>(sp + (size_t)(g + 1) * sst);
      }
      simd<uint32_t, 16> zpair = (scur >> 16) * 0x10001u;  // (1024 + zero point) in both halves
      simd<float, 16 * R> ag = 0.f;
#pragma unroll
      for (int t = 0; t < 4; t++) {
        simd<uint32_t, 128> B;
#pragma unroll
        for (int h = 0; h < 2; h++) {
          simd<uint32_t, 16> x = cur.template select<16, 1>(64 * (t / 2) + 16 * (2 * (t % 2) + h));
#pragma unroll
          for (int pp = 0; pp < 4; pp++) {
            simd<uint32_t, 16> v = (pp == 0 ? x : (x >> (4 * pp))) & 0x000F000Fu;
            B.template select<16, 1>(16 * (4 * h + pp)) = v | 0x64006400u;
          }
        }
        simd<sycl::half, 256> bh = B.template bit_cast_view<sycl::half>();
        simd<uint32_t, 128> Z;
#pragma unroll
        for (int i = 0; i < 8; i++) Z.template select<16, 1>(16 * i) = zpair;
        bh -= Z.template bit_cast_view<sycl::half>();
        simd<int32_t, 128> bi = bh.template bit_cast_view<int32_t>();
        simd<int32_t, 8 * R> av;
#pragma unroll
        for (int r = 0; r < R; r++) {
          simd<float, 16> xv; xv.copy_from(sd.X + (size_t)(t0 + (r < nt ? r : 0)) * sd.ldx + (size_t)(g0 + g) * 64 + t * 16);
          simd<sycl::half, 16> xh = xv;
          av.template select<8, 1>(8 * r) = xh.template bit_cast_view<int32_t>();
        }
        simd<float, 16 * R> z = 0.f;
        if constexpr (ABL == 1) { simd<int32_t, 16 * R> f = 0; f.template select<16, 1>(0) = cur.template select<16, 1>(32 * t).template bit_cast_view<int32_t>().read() ^ cur.template select<16, 1>(32 * t + 16).template bit_cast_view<int32_t>().read(); f.template select<8 * R, 1>(0) ^= av; ag += convert<float>(f); }
        else if constexpr (R <= 8) ag = xmx::dpas<8, R, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(t == 0 ? z : ag, bi, av);
        else {  // R > 8: 8-row DPAS chunks on the same expanded weight tile (every row: the operations of the R <= 8 kernel)
#pragma unroll
          for (int hh = 0; hh < R / 8; hh++) {
            simd<float, 128> ah = ag.template select<128, 1>(128 * hh);
            simd<float, 128> z8 = 0.f;
            simd<int32_t, 64> a8 = av.template select<64, 1>(64 * hh);
            ag.template select<128, 1>(128 * hh) = xmx::dpas<8, 8, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(t == 0 ? z8 : ah, bi, a8);
          }
        }
      }
      simd<uint16_t, 32> sv16 = scur.template bit_cast_view<uint16_t>();
      simd<uint16_t, 16> slo = sv16.template select<16, 2>(0);
      simd<sycl::half, 16> sh = slo.template bit_cast_view<sycl::half>();
      simd<float, 16> sf = sh;
#pragma unroll
      for (int r = 0; r < R; r++) acc.template select<16, 1>(16 * r) += ag.template select<16, 1>(16 * r) * sf;
      if (g + 1 < per && ABL != 2) { cur = nxt; scur = snx; }
    }
    slm_block_store<float, 16 * R>(tid * 16 * R * 4, acc);
    barrier();
    if (pe && R > 1) {
      // parallel epilogue (XIK_W4PE): thread r sums token r's 16 outputs over the KSD partials in the same order j = 0..KSD-1 and stores them
      if (tid < R && tid < nt) {
        const int r = tid;
        simd<float, 16> sum = slm_block_load<float, 16>(r * 16 * 4);
        for (int j = 1; j < KSD; j++) sum += slm_block_load<float, 16>((j * 16 * R + r * 16) * 4);
        if (sd.rnd) {
          simd<uint32_t, 16> u = sum.template bit_cast_view<uint32_t>();
          u += 0x7FFFu + ((u >> 16) & 1u); u &= 0xFFFF0000u;
          sum = u.template bit_cast_view<float>();
        }
        if ((rb + 1) * 16 <= sd.rows) sum.copy_to(sd.Y + (size_t)(t0 + r) * sd.ldy + rb * 16);
        else for (int i = 0; i < 16; i++) if (rb * 16 + i < sd.rows) sd.Y[(size_t)(t0 + r) * sd.ldy + rb * 16 + i] = sum[i];
      }
    } else
    if (tid == 0) {
      simd<float, 16 * R> sum = slm_block_load<float, 16 * R>(0);
      for (int j = 1; j < KSD; j++) sum += slm_block_load<float, 16 * R>(j * 16 * R * 4);
      if (sd.rnd) {
        simd<uint32_t, 16 * R> u = sum.template bit_cast_view<uint32_t>();
        u += 0x7FFFu + ((u >> 16) & 1u); u &= 0xFFFF0000u;
        sum = u.template bit_cast_view<float>();
      }
#pragma unroll
      for (int r = 0; r < R; r++)
        if (r < nt) {
          simd<float, 16> o = sum.template select<16, 1>(16 * r);
          if ((rb + 1) * 16 <= sd.rows) o.copy_to(sd.Y + (size_t)(t0 + r) * sd.ldy + rb * 16);
          else for (int i = 0; i < 16; i++) if (rb * 16 + i < sd.rows) sd.Y[(size_t)(t0 + r) * sd.ldy + rb * 16 + i] = o[i];  // rows padded to a multiple of 16
        }
    }
  });
}

// T = 2..16 int4 GEMV reading the activations pre-converted to fp16 and tiled per (64-K group, 8 tokens) (XIK_W4X16): one 1 KB block per group for all
// tokens of the tile instead of R x 4 loads of 64 B with conversion; the fp32 -> fp16 conversion is the same round-to-nearest (identical results).
template <int R, int KSD = 12>
static void w4z_rx(xik_ctx *c, const W4Args &a, const W4AuxArr &aux, int t0, int nt, int ntile) {
  const bool tm = getenv("XIK_W4TM") != nullptr;
  c->q.parallel_for(nd_range<1>((size_t)a.total_wg * KSD, KSD), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    slm_init<KSD * 16 * R * 4>();
    const int wgi = (int)it.get_group(0), tid = (int)it.get_local_id(0);
    // segment by constant indices (a dynamic index moves the argument struct to scratch and costs a chain of dependent loads at start)
    W4Seg sd = a.s[0]; const int32_t *x16 = aux.v[0].aq;
#pragma unroll
    for (int i_ = 1; i_ < 8; i_++) if (i_ < a.n && wgi >= a.s[i_].wg0) { sd = a.s[i_]; x16 = aux.v[i_].aq; }
    const int rb = wgi - sd.wg0, K = sd.K, ngrp = K / 64, per = ngrp / KSD, g0 = tid * per;
    const int nrbw = sd.rows / 16;
    const size_t wst = tm ? (size_t)nrbw * 128 : 128, sst = tm ? (size_t)nrbw * 16 : 16;  // tm: group-major layout [group][row block]
    const uint32_t *wp = tm ? sd.W + ((size_t)g0 * nrbw + rb) * 128 : sd.W + ((size_t)rb * (K / 32) + (size_t)g0 * 2) * 64;
    const uint32_t *sp = tm ? sd.SZ + ((size_t)g0 * nrbw + rb) * 16 : sd.SZ + ((size_t)rb * ngrp + g0) * 16;
    simd<float, 16 * R> acc = 0.f;
    simd<uint32_t, 128> cur, nxt;
    cur.template select<64, 1>(0) = block_load<uint32_t, 64>(wp);
    cur.template select<64, 1>(64) = block_load<uint32_t, 64>(wp + 64);
    simd<uint32_t, 16> scur = block_load<uint32_t, 16>(sp);
    for (int g = 0; g < per; g++) {
      simd<uint32_t, 16> snx;
      if (g + 1 < per) {
        nxt.template select<64, 1>(0) = block_load<uint32_t, 64>(wp + (size_t)(g + 1) * wst);
        nxt.template select<64, 1>(64) = block_load<uint32_t, 64>(wp + (size_t)(g + 1) * wst + 64);
        snx = block_load<uint32_t, 16>(sp + (size_t)(g + 1) * sst);
      }
      simd<int32_t, 32 * R> xt;  // the tile's R tokens x 64 fp16 of group g0 + g (32 dwords per token)
      {
        const int32_t *xp = x16 + (((size_t)(g0 + g) * ntile + t0 / 8) * 8) * 32;
#pragma unroll
        for (int q = 0; q < R / 2 + (R == 1); q++) xt.template select<(R == 1 ? 32 : 64), 1>(64 * q) = block_load<int32_t, (R == 1 ? 32 : 64)>(xp + 64 * q);
      }
      simd<uint32_t, 16> zpair = (scur >> 16) * 0x10001u;  // (1024 + zero point) in both halves
      simd<float, 16 * R> ag = 0.f;
#pragma unroll
      for (int t = 0; t < 4; t++) {
        simd<uint32_t, 128> B;
#pragma unroll
        for (int h = 0; h < 2; h++) {
          simd<uint32_t, 16> x = cur.template select<16, 1>(64 * (t / 2) + 16 * (2 * (t % 2) + h));
#pragma unroll
          for (int pp = 0; pp < 4; pp++) {
            simd<uint32_t, 16> v = (pp == 0 ? x : (x >> (4 * pp))) & 0x000F000Fu;
            B.template select<16, 1>(16 * (4 * h + pp)) = v | 0x64006400u;
          }
        }
        simd<sycl::half, 256> bh = B.template bit_cast_view<sycl::half>();
        simd<uint32_t, 128> Z;
#pragma unroll
        for (int i = 0; i < 8; i++) Z.template select<16, 1>(16 * i) = zpair;
        bh -= Z.template bit_cast_view<sycl::half>();
        simd<int32_t, 128> bi = bh.template bit_cast_view<int32_t>();
        simd<int32_t, 8 * R> av;
#pragma unroll
        for (int r = 0; r < R; r++) av.template select<8, 1>(8 * r) = xt.template select<8, 1>(32 * r + 8 * t);
        simd<float, 16 * R> z = 0.f;
        ag = xmx::dpas<8, R, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(t == 0 ? z : ag, bi, av);
      }
      simd<uint16_t, 32> sv16 = scur.template bit_cast_view<uint16_t>();
      simd<uint16_t, 16> slo = sv16.template select<16, 2>(0);
      simd<sycl::half, 16> sh = slo.template bit_cast_view<sycl::half>();
      simd<float, 16> sf = sh;
#pragma unroll
      for (int r = 0; r < R; r++) acc.template select<16, 1>(16 * r) += ag.template select<16, 1>(16 * r) * sf;
      if (g + 1 < per) { cur = nxt; scur = snx; }
    }
    slm_block_store<float, 16 * R>(tid * 16 * R * 4, acc);
    barrier();
    if (tid == 0) {
      simd<float, 16 * R> sum = slm_block_load<float, 16 * R>(0);
      for (int j = 1; j < KSD; j++) sum += slm_block_load<float, 16 * R>(j * 16 * R * 4);
      if (sd.rnd) {
        simd<uint32_t, 16 * R> u = sum.template bit_cast_view<uint32_t>();
        u += 0x7FFFu + ((u >> 16) & 1u); u &= 0xFFFF0000u;
        sum = u.template bit_cast_view<float>();
      }
#pragma unroll
      for (int r = 0; r < R; r++)
        if (r < nt) {
          simd<float, 16> o = sum.template select<16, 1>(16 * r);
          if ((rb + 1) * 16 <= sd.rows) o.copy_to(sd.Y + (size_t)(t0 + r) * sd.ldy + rb * 16);
          else for (int i = 0; i < 16; i++) if (rb * 16 + i < sd.rows) sd.Y[(size_t)(t0 + r) * sd.ldy + rb * 16 + i] = o[i];  // rows padded to a multiple of 16
        }
    }
  });
}
// ---- native int4 x int8 DPAS path (XIK_W4N=1): weights stay unsigned nibbles in the DPAS B layout (no expansion), activations are quantised to int8 per token and 64-K group
// (scale amax / 127, sum of the quantised values for the zero point), acc = sum(q * a) in int32, out = scale_w * scale_a * (acc - zero * sum_a)
// XIK_W4N: 1 = native u4 x s8 DPAS for T = 17..64 (prefill-sized passes; decode / verify T <= 16 keep the fp16-expansion kernel), 2 = native for every T
static int w4n_mode() { static const int v = getenv("XIK_W4N") ? atoi(getenv("XIK_W4N")) : 1; return v; }
static bool w4n_on() { return w4n_mode() != 0; }
// native int8-activation path only in the fast prefill mode (exact modes never quantise activations, whatever T is)
static bool w4n_dbg_verify() { static const bool v = getenv("XIK_VERIFY_W4N") && atoi(getenv("XIK_VERIFY_W4N")) != 0; return v; }  // measurement only: NOT exact
static bool w4n_use(int T) { return (!exact_mode() || (w4n_dbg_verify() && g_mode == XMode::Verify)) && (w4n_mode() == 2 || (w4n_mode() == 1 && T > 16)); }
static void k_aq(xik_ctx *c, const float *X, int ldx, int T, int K, int32_t *aq, float *as, int32_t *asum, bool perm = true, bool rec = false) {
  const int ngrp = K / 64;
  if (rec) {
    // 32-K chunk records for the planar INT3 experts: [8 dwords int8, scale = amax / 127, sum, 6 pad] (finer activation scale than the 64-K groups: GSM8K)
    const int nch = K / 32;
    c->q.parallel_for(range<1>((size_t)T * nch), [=](id<1> id) {
      const int t = (int)(id[0] / nch), ch = (int)(id[0] % nch);
      const float *x = X + (size_t)t * ldx + ch * 32;
      float v[32], amax = 0.f;
      for (int i = 0; i < 32; i++) { v[i] = x[i]; amax = sycl::fmax(amax, sycl::fabs(v[i])); }
      const float inv = amax > 0.f ? 127.f / amax : 0.f;
      int sum = 0; int32_t *r = aq + ((size_t)t * nch + ch) * 16;
      for (int d = 0; d < 8; d++) {
        uint32_t w = 0;
        for (int pb = 0; pb < 4; pb++) { int q = (int)sycl::fmax(-127.f, sycl::fmin(127.f, sycl::rint(v[4 * d + pb] * inv))); sum += q; w |= (uint32_t)(uint8_t)(int8_t)q << (8 * pb); }
        r[d] = (int32_t)w;
      }
      r[8] = sycl::bit_cast<int32_t>(amax / 127.f); r[9] = sum;
    });
    return;
  }
  c->q.parallel_for(range<1>((size_t)T * ngrp), [=](id<1> id) {
    const int t = (int)(id[0] / ngrp), g = (int)(id[0] % ngrp);
    const float *x = X + (size_t)t * ldx + g * 64;
    float v[64], amax = 0.f;
    for (int i = 0; i < 64; i++) { v[i] = x[i]; amax = sycl::fmax(amax, sycl::fabs(v[i])); }
    const float inv = amax > 0.f ? 127.f / amax : 0.f;
    int sum = 0;
    for (int d = 0; d < 16; d++) {
      uint32_t w = 0;
      // byte position 8 (e / 8) + slot(e % 8) holds element e, slot(j) = (j & 1) * 4 + j / 2: the nibble order of the pair-order weight layout
      for (int pb = 0; pb < 4; pb++) {
        const int pos = 4 * d + pb, grp = pos / 8, sl = pos % 8, j = perm ? (sl % 4) * 2 + sl / 4 : sl;  // inverse of slot(j) (perm), or linear K order
        int q = (int)sycl::fmax(-127.f, sycl::fmin(127.f, sycl::rint(v[8 * grp + j] * inv))); sum += q; w |= (uint32_t)(uint8_t)(int8_t)q << (8 * pb);
      }
      aq[((size_t)t * ngrp + g) * 16 + d] = (int32_t)w;
    }
    as[t * ngrp + g] = amax / 127.f; asum[t * ngrp + g] = sum;
  });
}
namespace {
// RC tokens per DPAS (repeat count) x NP passes: one launch handles up to RC * NP tokens, the B tile (weights) of each 32-K chunk is loaded once and used by all NP passes
template <int RC, int NP>
static void w4n_r(xik_ctx *c, const W4Args &a, const W4AuxArr &aux, int t0, int nt) {
  constexpr int KSD = 12;
  c->q.parallel_for(nd_range<1>((size_t)a.total_wg * KSD, KSD), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    slm_init<KSD * 16 * RC * NP * 4>();
    const int wgi = (int)it.get_group(0), tid = (int)it.get_local_id(0);
    int si = 0;
    while (si + 1 < a.n && wgi >= a.s[si + 1].wg0) si++;
    const W4Seg &sd = a.s[si];
    const W4Aux &ax = aux.v[si];
    const int rb = wgi - sd.wg0, K = sd.K, ngrp = K / 64, per = ngrp / KSD, g0 = tid * per;
    const uint32_t *wp = sd.W + ((size_t)rb * (K / 32) + (size_t)g0 * 2) * 64;
    const uint32_t *sp = sd.SZ + ((size_t)rb * ngrp + g0) * 16;
    simd<float, 16 * RC> acc[NP];
#pragma unroll
    for (int p = 0; p < NP; p++) acc[p] = 0.f;
    simd<int32_t, 128> cur, nxt;
    cur.template select<64, 1>(0) = block_load<int32_t, 64>(reinterpret_cast<const int32_t *>(wp));
    cur.template select<64, 1>(64) = block_load<int32_t, 64>(reinterpret_cast<const int32_t *>(wp) + 64);
    simd<uint32_t, 16> scur = block_load<uint32_t, 16>(sp);
    for (int g = 0; g < per; g++) {
      simd<uint32_t, 16> snx;
      if (g + 1 < per) {
        nxt.template select<64, 1>(0) = block_load<int32_t, 64>(reinterpret_cast<const int32_t *>(wp) + (size_t)(g + 1) * 128);
        nxt.template select<64, 1>(64) = block_load<int32_t, 64>(reinterpret_cast<const int32_t *>(wp) + (size_t)(g + 1) * 128 + 64);
        snx = block_load<uint32_t, 16>(sp + (size_t)(g + 1) * 16);
      }
      const int gg = g0 + g;
      simd<uint16_t, 32> sv16 = scur.template bit_cast_view<uint16_t>();
      simd<sycl::half, 16> shs = sv16.template select<16, 2>(0).template bit_cast_view<sycl::half>();
      simd<sycl::half, 16> shz = sv16.template select<16, 2>(1).template bit_cast_view<sycl::half>();
      simd<float, 16> ws = shs, zp = shz;
      zp -= 1024.f;
      simd<int32_t, 64> b0 = cur.template select<64, 1>(0), b1 = cur.template select<64, 1>(64);
#pragma unroll
      for (int p = 0; p < NP; p++) {
        simd<int32_t, 8 * RC> a0, a1;
#pragma unroll
        for (int r = 0; r < RC; r++) {
          const int tl = p * RC + r, tr = t0 + (tl < nt ? tl : 0);
          a0.template select<8, 1>(8 * r) = block_load<int32_t, 8>(ax.aq + ((size_t)tr * ngrp + gg) * 16);
          a1.template select<8, 1>(8 * r) = block_load<int32_t, 8>(ax.aq + ((size_t)tr * ngrp + gg) * 16 + 8);
        }
        simd<int32_t, 16 * RC> ia = 0;
        ia = xmx::dpas<8, RC, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u4, xmx::dpas_argument_type::s8>(ia, b0, a0);
        ia = xmx::dpas<8, RC, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u4, xmx::dpas_argument_type::s8>(ia, b1, a1);
        simd<float, 16 * RC> fa = convert<float>(ia);
#pragma unroll
        for (int r = 0; r < RC; r++) {
          const int tl = p * RC + r, tr = t0 + (tl < nt ? tl : 0);
          const float asr = ax.as[tr * ngrp + gg], sm = (float)ax.asum[tr * ngrp + gg];
          acc[p].template select<16, 1>(16 * r) += (fa.template select<16, 1>(16 * r) - zp * sm) * ws * asr;
        }
      }
      if (g + 1 < per) { cur = nxt; scur = snx; }
    }
#pragma unroll
    for (int p = 0; p < NP; p++) slm_block_store<float, 16 * RC>((p * KSD + tid) * 16 * RC * 4, acc[p]);
    barrier();
    if (tid == 0) {
#pragma unroll
      for (int p = 0; p < NP; p++) {
        simd<float, 16 * RC> sum = slm_block_load<float, 16 * RC>(p * KSD * 16 * RC * 4);
        for (int j = 1; j < KSD; j++) sum += slm_block_load<float, 16 * RC>((p * KSD + j) * 16 * RC * 4);
        if (sd.rnd) {
          simd<uint32_t, 16 * RC> u = sum.template bit_cast_view<uint32_t>();
          u += 0x7FFFu + ((u >> 16) & 1u); u &= 0xFFFF0000u;
          sum = u.template bit_cast_view<float>();
        }
#pragma unroll
        for (int r = 0; r < RC; r++) {
          const int tl = p * RC + r;
          if (tl < nt) {
            simd<float, 16> o = sum.template select<16, 1>(16 * r);
            if ((rb + 1) * 16 <= sd.rows) o.copy_to(sd.Y + (size_t)(t0 + tl) * sd.ldy + rb * 16);
            else for (int i = 0; i < 16; i++) if (rb * 16 + i < sd.rows) sd.Y[(size_t)(t0 + tl) * sd.ldy + rb * 16 + i] = o[i];
          }
        }
      }
    }
  });
}
}  // namespace
// ---- software-pipelined native attention GEMM (XIK_W4NP, default on): activations pre-tiled per (64-K group, 8-token tile) as [a0: 64 dwords][a1: 64 dwords][scale, sum: 16 dwords]
// (three contiguous block loads per pass instead of 16 small loads + 16 scalar loads), PER = groups per thread is a compile-time constant so the group x pass loop is fully unrolled and
// the weight (WD groups ahead) / activation (AD passes ahead) prefetch rings are static registers; zero-point term folded per group: acc += fa * (ws * as) - (zp * ws) * (as * sum)
constexpr int W4NP_TS = 144;  // dwords per tile of 8 tokens: 64 + 64 + 16, padded to a multiple of 16
static void k_aqt(xik_ctx *c, const float *X, int ldx, int T, int K, int32_t *act) {
  const int ngrp = K / 64, ntile = (T + 7) / 8;
  c->q.parallel_for(range<1>((size_t)ntile * 8 * ngrp), [=](id<1> id) {
    const int t = (int)(id[0] / ngrp), g = (int)(id[0] % ngrp), tp = t / 8, r = t % 8;
    float v[64], amax = 0.f;
    for (int i = 0; i < 64; i++) { v[i] = t < T ? X[(size_t)t * ldx + g * 64 + i] : 0.f; amax = sycl::fmax(amax, sycl::fabs(v[i])); }
    const float inv = amax > 0.f ? 127.f / amax : 0.f;
    int sum = 0; int32_t *d = act + ((size_t)g * ntile + tp) * W4NP_TS;
    for (int dd = 0; dd < 16; dd++) {
      uint32_t w = 0;
      for (int pb = 0; pb < 4; pb++) {
        const int pos = 4 * dd + pb, grp = pos / 8, sl = pos % 8, j = (sl % 4) * 2 + sl / 4;  // nibble order of the pair-order weight layout (as k_aq perm)
        int q = (int)sycl::fmax(-127.f, sycl::fmin(127.f, sycl::rint(v[8 * grp + j] * inv))); sum += q; w |= (uint32_t)(uint8_t)(int8_t)q << (8 * pb);
      }
      d[(dd < 8 ? 0 : 64) + 8 * r + (dd & 7)] = (int32_t)w;
    }
    d[128 + 2 * r] = sycl::bit_cast<int32_t>(amax / 127.f); d[128 + 2 * r + 1] = sum;
  });
}
template <int KK, int NP, int KSD, int WD, int AD>
static void w4np_r(xik_ctx *c, const W4Args &a, const W4AuxArr &aux, int t0, int nt, int ntile) {
  constexpr int RC = 8, NGRP = KK / 64, PER = NGRP / KSD, NS = PER * NP, TS = W4NP_TS;
  sycl::ext::oneapi::experimental::properties pr{sycl::ext::intel::experimental::grf_size<256>};
  c->q.parallel_for(nd_range<1>((size_t)a.total_wg * KSD, KSD), pr, [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    slm_init<KSD * 16 * RC * NP * 4>();
    const int wgi = (int)it.get_group(0), tid = (int)it.get_local_id(0);
    // segment select with constant indices (a dynamic index into the argument struct would move the whole struct to scratch memory)
    const uint32_t *segW = a.s[0].W, *segSZ = a.s[0].SZ; float *segY = a.s[0].Y; int segRows = a.s[0].rows, segLdy = a.s[0].ldy, segRnd = a.s[0].rnd, segWg0 = 0; const int32_t *act = aux.v[0].aq;
#pragma unroll
    for (int i = 1; i < 8; i++)
      if (i < a.n && wgi >= a.s[i].wg0) { segW = a.s[i].W; segSZ = a.s[i].SZ; segY = a.s[i].Y; segRows = a.s[i].rows; segLdy = a.s[i].ldy; segRnd = a.s[i].rnd; segWg0 = a.s[i].wg0; act = aux.v[i].aq; }
    const int rb = wgi - segWg0, g0 = tid * PER;
    const int32_t *wp = reinterpret_cast<const int32_t *>(segW) + ((size_t)rb * (KK / 32) + (size_t)g0 * 2) * 64;
    const uint32_t *sp = segSZ + ((size_t)rb * NGRP + g0) * 16;
    const int32_t *ap = act + ((size_t)g0 * ntile + t0 / 8) * TS;
    simd<int32_t, 128> wb[PER]; simd<uint32_t, 16> sb[PER];
    simd<int32_t, 8 * RC> a0[NS], a1[NS]; simd<int32_t, 2 * RC> sc[NS];
    simd<float, 16 * RC> acc[NP];
#pragma unroll
    for (int p = 0; p < NP; p++) acc[p] = 0.f;
#define XW4_LDW(g) { wb[g].template select<64, 1>(0) = block_load<int32_t, 64>(wp + (size_t)(g) * 128); wb[g].template select<64, 1>(64) = block_load<int32_t, 64>(wp + (size_t)(g) * 128 + 64); sb[g] = block_load<uint32_t, 16>(sp + (size_t)(g) * 16); }
#define XW4_LDA(s) { const int32_t *t_ = ap + ((size_t)((s) / NP) * ntile + ((s) % NP)) * TS; a0[s] = block_load<int32_t, 8 * RC>(t_); a1[s] = block_load<int32_t, 8 * RC>(t_ + 8 * RC); sc[s] = block_load<int32_t, 2 * RC>(t_ + 16 * RC); }
#pragma unroll
    for (int g = 0; g < WD && g < PER; g++) XW4_LDW(g);
#pragma unroll
    for (int s = 0; s < AD && s < NS; s++) XW4_LDA(s);
    simd<float, 16> ws, zw;
#pragma unroll
    for (int s = 0; s < NS; s++) {
      const int g = s / NP, p = s % NP;
      if (p == 0 && g + WD < PER) XW4_LDW(g + WD);
      if (s + AD < NS) XW4_LDA(s + AD);
      if (p == 0) {
        simd<uint16_t, 32> sv16 = sb[g].template bit_cast_view<uint16_t>();
        simd<sycl::half, 16> shs = sv16.template select<16, 2>(0).template bit_cast_view<sycl::half>();
        simd<sycl::half, 16> shz = sv16.template select<16, 2>(1).template bit_cast_view<sycl::half>();
        ws = shs; simd<float, 16> zp = shz; zp -= 1024.f; zw = zp * ws;
      }
      simd<int32_t, 64> bw0 = wb[g].template select<64, 1>(0), bw1 = wb[g].template select<64, 1>(64);
      simd<int32_t, 16 * RC> ia = 0;
      ia = xmx::dpas<8, RC, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u4, xmx::dpas_argument_type::s8>(ia, bw0, a0[s]);
      ia = xmx::dpas<8, RC, int32_t, int32_t, int32_t, int32_t, xmx::dpas_argument_type::u4, xmx::dpas_argument_type::s8>(ia, bw1, a1[s]);
      simd<float, 16 * RC> fa = convert<float>(ia);
      simd<float, 2 * RC> scf = sc[s].template bit_cast_view<float>();
#pragma unroll
      for (int r = 0; r < RC; r++) {
        const float asr = scf[2 * r], sm = (float)sc[s][2 * r + 1];
        simd<float, 16> f = fa.template select<16, 1>(16 * r);
        acc[p].template select<16, 1>(16 * r) += f * (ws * asr) - zw * (asr * sm);
      }
    }
#undef XW4_LDW
#undef XW4_LDA
#pragma unroll
    for (int p = 0; p < NP; p++) slm_block_store<float, 16 * RC>((p * KSD + tid) * 16 * RC * 4, acc[p]);
    barrier();
    // reduction over the KSD threads and the output stores are spread over the threads of the work-group (pass p belongs to thread p % KSD)
#pragma unroll
    for (int p = 0; p < NP; p++) {
      if (p % KSD != tid) continue;
      simd<float, 16 * RC> sum = slm_block_load<float, 16 * RC>(p * KSD * 16 * RC * 4);
#pragma unroll
      for (int j = 1; j < KSD; j++) sum += slm_block_load<float, 16 * RC>((p * KSD + j) * 16 * RC * 4);
      if (segRnd) {
        simd<uint32_t, 16 * RC> u = sum.template bit_cast_view<uint32_t>();
        u += 0x7FFFu + ((u >> 16) & 1u); u &= 0xFFFF0000u;
        sum = u.template bit_cast_view<float>();
      }
#pragma unroll
      for (int r = 0; r < RC; r++) {
        const int tl = p * RC + r;
        if (tl < nt) {
          simd<float, 16> o = sum.template select<16, 1>(16 * r);
          if ((rb + 1) * 16 <= segRows) o.copy_to(segY + (size_t)(t0 + tl) * segLdy + rb * 16);
          else for (int i = 0; i < 16; i++) if (rb * 16 + i < segRows) segY[(size_t)(t0 + tl) * segLdy + rb * 16 + i] = o[i];
        }
      }
    }
  });
}
template <int KK, int NP>
static void w4np_disp(xik_ctx *c, const W4Args &a, const W4AuxArr &aux, int t0, int nt, int ntile) {
  if constexpr (NP <= 2) { if constexpr (KK == 2304) w4np_r<KK, NP, 12, 3, 4>(c, a, aux, t0, nt, ntile); else w4np_r<KK, NP, 12, 1, 2>(c, a, aux, t0, nt, ntile); }
  else w4np_r<KK, NP, 6, 1, 2>(c, a, aux, t0, nt, ntile);
}
template <int KK>
static void w4np_np(xik_ctx *c, const W4Args &a, const W4AuxArr &aux, int t0, int n, int ntile) {
  switch ((n + 7) / 8) {
    case 2: w4np_disp<KK, 2>(c, a, aux, t0, n, ntile); break; case 3: w4np_disp<KK, 3>(c, a, aux, t0, n, ntile); break; case 4: w4np_disp<KK, 4>(c, a, aux, t0, n, ntile); break;
    case 5: w4np_disp<KK, 5>(c, a, aux, t0, n, ntile); break; case 6: w4np_disp<KK, 6>(c, a, aux, t0, n, ntile); break; case 7: w4np_disp<KK, 7>(c, a, aux, t0, n, ntile); break;
    default: w4np_disp<KK, 8>(c, a, aux, t0, n, ntile); break;
  }
}
static bool w4np_on() { static const bool v = !getenv("XIK_W4NP") || atoi(getenv("XIK_W4NP")) != 0; return v; }
// T = 1 int4 GEMV with all of a thread's loads issued up front (XIK_W4Z1P): PER = K / 64 / 12 groups (3 for K = 2304, 4 for K = 3072) of weights, scales and
// activations are requested before the first expansion, so the thread has its whole stream (PER x 512 B weights) in flight instead of one group ahead.
// Arithmetic, accumulation order and the reduction over the 12 threads are those of w4z_r<1, 12> (identical results).
// T = 2..8 int4 GEMV with all of a thread's weight / scale loads issued up front (XIK_W4Z8P): PER groups of 512 B in flight; activations per group as in
// w4z_r<R, 12>; per-token update as an explicit fused multiply-add (the form the compiled w4z_r uses).
template <int R, int PER>
static void w4z_rRp(xik_ctx *c, const W4Args &a, int t0, int nt) {
  constexpr int KSD = 12, KK = PER * KSD * 64;
  c->q.parallel_for(nd_range<1>((size_t)a.total_wg * KSD, KSD), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    slm_init<KSD * 16 * R * 4>();
    const int wgi = (int)it.get_group(0), tid = (int)it.get_local_id(0);
    W4Seg sd = a.s[0];
#pragma unroll
    for (int i_ = 1; i_ < 8; i_++) if (i_ < a.n && wgi >= a.s[i_].wg0) sd = a.s[i_];
    const int rb = wgi - sd.wg0, ngrp = KK / 64, g0 = tid * PER;
    const uint32_t *wp = sd.W + ((size_t)rb * (KK / 32) + (size_t)g0 * 2) * 64;
    const uint32_t *sp = sd.SZ + ((size_t)rb * ngrp + g0) * 16;
    simd<uint32_t, 128> wb[PER]; simd<uint32_t, 16> sb[PER];
#pragma unroll
    for (int g = 0; g < PER; g++) { wb[g].template select<64, 1>(0) = block_load<uint32_t, 64>(wp + (size_t)g * 128); wb[g].template select<64, 1>(64) = block_load<uint32_t, 64>(wp + (size_t)g * 128 + 64); }
#pragma unroll
    for (int g = 0; g < PER; g++) sb[g] = block_load<uint32_t, 16>(sp + (size_t)g * 16);
    simd<float, 16 * R> acc = 0.f;
#pragma unroll
    for (int g = 0; g < PER; g++) {
      simd<uint32_t, 16> zpair = (sb[g] >> 16) * 0x10001u;
      simd<float, 16 * R> ag = 0.f;
#pragma unroll
      for (int t = 0; t < 4; t++) {
        simd<uint32_t, 128> B;
#pragma unroll
        for (int h = 0; h < 2; h++) {
          simd<uint32_t, 16> x = wb[g].template select<16, 1>(64 * (t / 2) + 16 * (2 * (t % 2) + h));
#pragma unroll
          for (int pp = 0; pp < 4; pp++) {
            simd<uint32_t, 16> v = (pp == 0 ? x : (x >> (4 * pp))) & 0x000F000Fu;
            B.template select<16, 1>(16 * (4 * h + pp)) = v | 0x64006400u;
          }
        }
        simd<sycl::half, 256> bh = B.template bit_cast_view<sycl::half>();
        simd<uint32_t, 128> Z;
#pragma unroll
        for (int i = 0; i < 8; i++) Z.template select<16, 1>(16 * i) = zpair;
        bh -= Z.template bit_cast_view<sycl::half>();
        simd<int32_t, 128> bi = bh.template bit_cast_view<int32_t>();
        simd<int32_t, 8 * R> av;
#pragma unroll
        for (int r = 0; r < R; r++) {
          simd<float, 16> xv; xv.copy_from(sd.X + (size_t)(t0 + (r < nt ? r : 0)) * sd.ldx + (size_t)(g0 + g) * 64 + t * 16);
          simd<sycl::half, 16> xh = xv;
          av.template select<8, 1>(8 * r) = xh.template bit_cast_view<int32_t>();
        }
        simd<float, 16 * R> z = 0.f;
        ag = xmx::dpas<8, R, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(t == 0 ? z : ag, bi, av);
      }
      simd<uint16_t, 32> sv16 = sb[g].template bit_cast_view<uint16_t>();
      simd<uint16_t, 16> slo = sv16.template select<16, 2>(0);
      simd<sycl::half, 16> sh = slo.template bit_cast_view<sycl::half>();
      simd<float, 16> sf = sh;
#pragma unroll
      for (int r = 0; r < R; r++) { simd<float, 16> ac = acc.template select<16, 1>(16 * r); simd<float, 16> agr = ag.template select<16, 1>(16 * r); acc.template select<16, 1>(16 * r) = sycl::ext::intel::experimental::esimd::fma(agr, sf, ac); }
    }
    slm_block_store<float, 16 * R>(tid * 16 * R * 4, acc);
    barrier();
    if (tid == 0) {
      simd<float, 16 * R> sum = slm_block_load<float, 16 * R>(0);
      for (int j = 1; j < KSD; j++) sum += slm_block_load<float, 16 * R>(j * 16 * R * 4);
      if (sd.rnd) {
        simd<uint32_t, 16 * R> u = sum.template bit_cast_view<uint32_t>();
        u += 0x7FFFu + ((u >> 16) & 1u); u &= 0xFFFF0000u;
        sum = u.template bit_cast_view<float>();
      }
#pragma unroll
      for (int r = 0; r < R; r++)
        if (r < nt) {
          simd<float, 16> o = sum.template select<16, 1>(16 * r);
          if ((rb + 1) * 16 <= sd.rows) o.copy_to(sd.Y + (size_t)(t0 + r) * sd.ldy + rb * 16);
          else for (int i = 0; i < 16; i++) if (rb * 16 + i < sd.rows) sd.Y[(size_t)(t0 + r) * sd.ldy + rb * 16 + i] = o[i];
        }
    }
  });
}
template <int PER, int ABL = 0>
static void w4z_r1p(xik_ctx *c, const W4Args &a) {
  constexpr int KSD = 12, KK = PER * KSD * 64;
  c->q.parallel_for(nd_range<1>((size_t)a.total_wg * KSD, KSD), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    slm_init<KSD * 16 * 4>();
    const int wgi = (int)it.get_group(0), tid = (int)it.get_local_id(0);
    W4Seg sd = a.s[0];
#pragma unroll
    for (int i_ = 1; i_ < 8; i_++) if (i_ < a.n && wgi >= a.s[i_].wg0) sd = a.s[i_];
    const int rb = wgi - sd.wg0, ngrp = KK / 64, g0 = tid * PER;
    const uint32_t *wp = sd.W + ((size_t)rb * (KK / 32) + (size_t)g0 * 2) * 64;
    const uint32_t *sp = sd.SZ + ((size_t)rb * ngrp + g0) * 16;
    simd<uint32_t, 128> wb[PER]; simd<uint32_t, 16> sb[PER]; simd<float, 64> xb[PER];
#pragma unroll
    for (int g = 0; g < PER; g++) {
      if (ABL == 2 && g > 0) { wb[g] = wb[0] ^ (uint32_t)g; continue; }
      wb[g].template select<64, 1>(0) = block_load<uint32_t, 64>(wp + (size_t)g * 128);
      wb[g].template select<64, 1>(64) = block_load<uint32_t, 64>(wp + (size_t)g * 128 + 64);
    }
#pragma unroll
    for (int g = 0; g < PER; g++) sb[g] = block_load<uint32_t, 16>(sp + (size_t)g * 16);
#pragma unroll
    for (int g = 0; g < PER; g++) xb[g] = block_load<float, 64>(sd.X + (size_t)(g0 + g) * 64);
    simd<float, 16> acc = 0.f;
#pragma unroll
    for (int g = 0; g < PER; g++) {
      simd<uint32_t, 16> zpair = (sb[g] >> 16) * 0x10001u;
      simd<float, 16> ag = 0.f;
#pragma unroll
      for (int t = 0; t < 4; t++) {
        simd<uint32_t, 128> B;
#pragma unroll
        for (int h = 0; h < 2; h++) {
          simd<uint32_t, 16> x = wb[g].template select<16, 1>(64 * (t / 2) + 16 * (2 * (t % 2) + h));
#pragma unroll
          for (int pp = 0; pp < 4; pp++) {
            simd<uint32_t, 16> v = (pp == 0 ? x : (x >> (4 * pp))) & 0x000F000Fu;
            B.template select<16, 1>(16 * (4 * h + pp)) = v | 0x64006400u;
          }
        }
        simd<sycl::half, 256> bh = B.template bit_cast_view<sycl::half>();
        simd<uint32_t, 128> Z;
#pragma unroll
        for (int i = 0; i < 8; i++) Z.template select<16, 1>(16 * i) = zpair;
        bh -= Z.template bit_cast_view<sycl::half>();
        simd<int32_t, 128> bi = bh.template bit_cast_view<int32_t>();
        simd<float, 16> xv = xb[g].template select<16, 1>(16 * t);
        simd<sycl::half, 16> xh = xv;
        simd<int32_t, 8> av = xh.template bit_cast_view<int32_t>();
        simd<float, 16> z = 0.f;
        if constexpr (ABL == 1) { simd<int32_t, 16> f = wb[g].template select<16, 1>(32 * t).template bit_cast_view<int32_t>().read() ^ wb[g].template select<16, 1>(32 * t + 16).template bit_cast_view<int32_t>().read(); f.template select<8, 1>(0) ^= av; ag += convert<float>(f); }
        else ag = xmx::dpas<8, 1, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(t == 0 ? z : ag, bi, av);
      }
      simd<uint16_t, 32> sv16 = sb[g].template bit_cast_view<uint16_t>();
      simd<uint16_t, 16> slo = sv16.template select<16, 2>(0);
      simd<sycl::half, 16> sh = slo.template bit_cast_view<sycl::half>();
      simd<float, 16> sf = sh;
      acc = sycl::ext::intel::experimental::esimd::fma(ag, sf, acc);  // one fused multiply-add per group, as the compiled w4z_r
    }
    slm_block_store<float, 16>(tid * 16 * 4, acc);
    barrier();
    if (tid == 0) {
      simd<float, 16> sum = slm_block_load<float, 16>(0);
      for (int j = 1; j < KSD; j++) sum += slm_block_load<float, 16>(j * 16 * 4);
      if (sd.rnd) {
        simd<uint32_t, 16> u = sum.template bit_cast_view<uint32_t>();
        u += 0x7FFFu + ((u >> 16) & 1u); u &= 0xFFFF0000u;
        sum = u.template bit_cast_view<float>();
      }
      if ((rb + 1) * 16 <= sd.rows) sum.copy_to(sd.Y + rb * 16);
      else for (int i = 0; i < 16; i++) if (rb * 16 + i < sd.rows) sd.Y[rb * 16 + i] = sum[i];
    }
  });
}
struct W4C { const uint32_t *W[6], *SZ[6]; const float *X[6]; float *Y[6]; int rows[6], wg0[6], rnd[6]; int n, total_wg; };  // 268 B (W4Args: 456 B)
template <int PER>
static void w4z_r1c(xik_ctx *c, const W4C a) {
  constexpr int KSD = 12, KK = PER * KSD * 64;
  c->q.parallel_for(nd_range<1>((size_t)a.total_wg * KSD, KSD), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    slm_init<KSD * 16 * 4>();
    const int wgi = (int)it.get_group(0), tid = (int)it.get_local_id(0);
    int si = 0;
#pragma unroll
    for (int i_ = 1; i_ < 6; i_++) if (i_ < a.n && wgi >= a.wg0[i_]) si = i_;
    W4Seg sd; sd.W = a.W[0]; sd.SZ = a.SZ[0]; sd.X = a.X[0]; sd.Y = a.Y[0]; sd.rows = a.rows[0]; sd.rnd = a.rnd[0]; sd.wg0 = 0;
#pragma unroll
    for (int i_ = 1; i_ < 6; i_++) if (i_ == si) { sd.W = a.W[i_]; sd.SZ = a.SZ[i_]; sd.X = a.X[i_]; sd.Y = a.Y[i_]; sd.rows = a.rows[i_]; sd.rnd = a.rnd[i_]; sd.wg0 = a.wg0[i_]; }
    const int rb = wgi - sd.wg0, ngrp = KK / 64, g0 = tid * PER;
    const uint32_t *wp = sd.W + ((size_t)rb * (KK / 32) + (size_t)g0 * 2) * 64;
    const uint32_t *sp = sd.SZ + ((size_t)rb * ngrp + g0) * 16;
    simd<uint32_t, 128> wb[PER]; simd<uint32_t, 16> sb[PER]; simd<float, 64> xb[PER];
#pragma unroll
    for (int g = 0; g < PER; g++) {
      wb[g].template select<64, 1>(0) = block_load<uint32_t, 64>(wp + (size_t)g * 128);
      wb[g].template select<64, 1>(64) = block_load<uint32_t, 64>(wp + (size_t)g * 128 + 64);
    }
#pragma unroll
    for (int g = 0; g < PER; g++) sb[g] = block_load<uint32_t, 16>(sp + (size_t)g * 16);
#pragma unroll
    for (int g = 0; g < PER; g++) xb[g] = block_load<float, 64>(sd.X + (size_t)(g0 + g) * 64);
    simd<float, 16> acc = 0.f;
#pragma unroll
    for (int g = 0; g < PER; g++) {
      simd<uint32_t, 16> zpair = (sb[g] >> 16) * 0x10001u;
      simd<float, 16> ag = 0.f;
#pragma unroll
      for (int t = 0; t < 4; t++) {
        simd<uint32_t, 128> B;
#pragma unroll
        for (int h = 0; h < 2; h++) {
          simd<uint32_t, 16> x = wb[g].template select<16, 1>(64 * (t / 2) + 16 * (2 * (t % 2) + h));
#pragma unroll
          for (int pp = 0; pp < 4; pp++) {
            simd<uint32_t, 16> v = (pp == 0 ? x : (x >> (4 * pp))) & 0x000F000Fu;
            B.template select<16, 1>(16 * (4 * h + pp)) = v | 0x64006400u;
          }
        }
        simd<sycl::half, 256> bh = B.template bit_cast_view<sycl::half>();
        simd<uint32_t, 128> Z;
#pragma unroll
        for (int i = 0; i < 8; i++) Z.template select<16, 1>(16 * i) = zpair;
        bh -= Z.template bit_cast_view<sycl::half>();
        simd<int32_t, 128> bi = bh.template bit_cast_view<int32_t>();
        simd<float, 16> xv = xb[g].template select<16, 1>(16 * t);
        simd<sycl::half, 16> xh = xv;
        simd<int32_t, 8> av = xh.template bit_cast_view<int32_t>();
        simd<float, 16> z = 0.f;
        ag = xmx::dpas<8, 1, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(t == 0 ? z : ag, bi, av);
      }
      simd<uint16_t, 32> sv16 = sb[g].template bit_cast_view<uint16_t>();
      simd<uint16_t, 16> slo = sv16.template select<16, 2>(0);
      simd<sycl::half, 16> sh = slo.template bit_cast_view<sycl::half>();
      simd<float, 16> sf = sh;
      acc = sycl::ext::intel::experimental::esimd::fma(ag, sf, acc);  // one fused multiply-add per group, as the compiled w4z_r
    }
    slm_block_store<float, 16>(tid * 16 * 4, acc);
    barrier();
    if (tid == 0) {
      simd<float, 16> sum = slm_block_load<float, 16>(0);
      for (int j = 1; j < KSD; j++) sum += slm_block_load<float, 16>(j * 16 * 4);
      if (sd.rnd) {
        simd<uint32_t, 16> u = sum.template bit_cast_view<uint32_t>();
        u += 0x7FFFu + ((u >> 16) & 1u); u &= 0xFFFF0000u;
        sum = u.template bit_cast_view<float>();
      }
      if ((rb + 1) * 16 <= sd.rows) sum.copy_to(sd.Y + rb * 16);
      else for (int i = 0; i < 16; i++) if (rb * 16 + i < sd.rows) sd.Y[rb * 16 + i] = sum[i];
    }
  });
}
// ---- externally assembled kernels (hand-written / hand-edited Xe2 ISA): a zebin is loaded into the queue's Level Zero context and launched in place of
// the JIT kernel with the same arguments.  XIK_ISA_W4Z1=<zebin>: replaces w4z_r<1, 12> (T = 1 int4 attention GEMV); the zebin must contain the kernel under
// the name XIK_ISA_W4Z1_NAME (default: the mangled name of w4z_r<1, 12>'s lambda) with the argument order (W4Args, bool tm, int t0, int nt).
struct IsaKernel { bool tried = false, ok = false; sycl::kernel *k = nullptr; };
static sycl::kernel *isa_load(xik_ctx *c, IsaKernel &ik, const char *path, const char *name) {
  if (ik.tried) return ik.ok ? ik.k : nullptr;
  ik.tried = true;
  FILE *f = fopen(path, "rb");
  if (!f) { fprintf(stderr, "ISA: cannot open %s\n", path); return nullptr; }
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET); std::vector<unsigned char> bin(n);
  if (fread(bin.data(), 1, n, f) != (size_t)n) { fclose(f); return nullptr; }
  fclose(f);
  sycl::context ctx = c->q.q.get_context(); sycl::device dev = c->q.q.get_device();
  auto zctx = sycl::get_native<sycl::backend::ext_oneapi_level_zero>(ctx);
  auto zdev = sycl::get_native<sycl::backend::ext_oneapi_level_zero>(dev);
  ze_module_desc_t md = {ZE_STRUCTURE_TYPE_MODULE_DESC}; md.format = ZE_MODULE_FORMAT_NATIVE; md.inputSize = (size_t)n; md.pInputModule = bin.data();
  ze_module_handle_t mod; ze_result_t r = zeModuleCreate(zctx, zdev, &md, &mod, nullptr);
  if (r) { fprintf(stderr, "ISA: zeModuleCreate 0x%x\n", (unsigned)r); return nullptr; }
  ze_kernel_desc_t kd = {ZE_STRUCTURE_TYPE_KERNEL_DESC}; kd.pKernelName = name; ze_kernel_handle_t zk;
  r = zeKernelCreate(mod, &kd, &zk);
  if (r) { fprintf(stderr, "ISA: zeKernelCreate(%s) 0x%x\n", name, (unsigned)r); return nullptr; }
  zeKernelSetIndirectAccess(zk, ZE_KERNEL_INDIRECT_ACCESS_FLAG_DEVICE | ZE_KERNEL_INDIRECT_ACCESS_FLAG_SHARED | ZE_KERNEL_INDIRECT_ACCESS_FLAG_HOST);
  auto kb = sycl::make_kernel_bundle<sycl::backend::ext_oneapi_level_zero, sycl::bundle_state::executable>({mod, sycl::ext::oneapi::level_zero::ownership::keep}, ctx);
  ik.k = new sycl::kernel(sycl::make_kernel<sycl::backend::ext_oneapi_level_zero>({kb, zk, sycl::ext::oneapi::level_zero::ownership::keep}, ctx));
  ik.ok = true;
  fprintf(stderr, "ISA: loaded %s from %s (%ld bytes)\n", name, path, n);
  return ik.k;
}
static bool isa_w4z1(xik_ctx *c, const W4Args &a) {
  static const char *path = getenv("XIK_ISA_W4Z1");
  if (!path) return false;
  static const char *name = getenv("XIK_ISA_W4Z1_NAME") ? getenv("XIK_ISA_W4Z1_NAME") : "_ZTSZN12_GLOBAL__N_15w4z_rILi1ELi12EEEvP7xik_ctxRKNS_6W4ArgsEiiEUlN4sycl3_V17nd_itemILi1EEEE_";
  thread_local IsaKernel ik;
  sycl::kernel *k = isa_load(c, ik, path, name);
  if (!k) return false;
  const bool tm = getenv("XIK_W4TM") != nullptr; const int t0 = 0, nt = 1;
  c->q.submit([&](sycl::handler &h) { h.set_args(a, tm, t0, nt); h.parallel_for(sycl::nd_range<1>((size_t)a.total_wg * 12, 12), *k); });
  return true;
}
static bool isa_p3(xik_ctx *c, const P3IArgs &a, int maxslots) {
  static const char *path = getenv("XIK_ISA_P3");
  if (!path) return false;
  static const char *name = getenv("XIK_ISA_P3_NAME") ? getenv("XIK_ISA_P3_NAME") : "_ZTSZN12_GLOBAL__N_110moe_p3_isaEP7xik_ctxNS_7P3IArgsEiEUlN4sycl3_V17nd_itemILi1EEEE_";
  thread_local IsaKernel ik;
  sycl::kernel *k = isa_load(c, ik, path, name);
  if (!k) return false;
  c->q.submit([&](sycl::handler &h) { h.set_args(a); h.parallel_for(sycl::nd_range<1>((size_t)maxslots * a.nrb, expert_lws()), *k); });
  return true;
}
thread_local int tl_w4z_abl = 0;  // replay-harness only: 1 loads only, 2 GRF-resident expand + DPAS (timing, wrong numbers)
static void w4z_run(xik_ctx *c, const W4Args &a_in, int T) {
  W4Args a = a_in;
  if (w4n_use(T)) {
    thread_local int32_t *aqb[4]; thread_local float *asb[4]; thread_local int32_t *smb[4]; thread_local int32_t *actb[4]; thread_local bool inited = false;
    const size_t mt = (size_t)std::max(64, c->max_tokens);
    if (!inited) { for (int i = 0; i < 4; i++) { aqb[i] = sycl::malloc_device<int32_t>(mt * 3072 / 4, c->q.q); asb[i] = sycl::malloc_device<float>(mt * 48, c->q.q); smb[i] = sycl::malloc_device<int32_t>(mt * 48, c->q.q); actb[i] = sycl::malloc_device<int32_t>((size_t)48 * ((mt + 7) / 8) * W4NP_TS, c->q.q); } inited = true; }
    bool samek = true; for (int i = 1; i < a.n; i++) if (a.s[i].K != a.s[0].K) samek = false;
    const int KK = a.s[0].K;
    const bool pip = w4np_on() && samek && (KK == 2304 || KK == 3072) && (size_t)T <= mt;
    bool anyold = !pip; if (pip) for (int t0 = 0; t0 < T; t0 += 64) if (std::min(64, T - t0) <= 8) anyold = true;
    const int ntile = (T + 7) / 8;
    const float *seenX[4] = {nullptr, nullptr, nullptr, nullptr}; int nseen = 0; W4AuxArr aux, auxp;
    for (int i = 0; i < a.n; i++) {
      int k = -1; for (int j = 0; j < nseen; j++) if (seenX[j] == a.s[i].X) { k = j; break; }
      if (k < 0) {
        k = nseen++; seenX[k] = a.s[i].X;
        if (anyold) k_aq(c, a.s[i].X, a.s[i].ldx, T, a.s[i].K, aqb[k], asb[k], smb[k]);
        if (pip) k_aqt(c, a.s[i].X, a.s[i].ldx, T, a.s[i].K, actb[k]);
      }
      aux.v[i].aq = aqb[k]; aux.v[i].as = asb[k]; aux.v[i].asum = smb[k];
      auxp.v[i].aq = actb[k];
    }
    for (int t0 = 0; t0 < T; t0 += 64) {
      const int n = std::min(64, T - t0);
      if (pip && n > 8) { if (KK == 2304) w4np_np<2304>(c, a, auxp, t0, n, ntile); else w4np_np<3072>(c, a, auxp, t0, n, ntile); continue; }
      if (n == 1) w4n_r<1, 1>(c, a, aux, t0, n); else if (n == 2) w4n_r<2, 1>(c, a, aux, t0, n); else if (n <= 4) w4n_r<4, 1>(c, a, aux, t0, n); else if (n <= 8) w4n_r<8, 1>(c, a, aux, t0, n);
      else if (n <= 16) w4n_r<8, 2>(c, a, aux, t0, n); else if (n <= 24) w4n_r<8, 3>(c, a, aux, t0, n); else if (n <= 32) w4n_r<8, 4>(c, a, aux, t0, n);
      else if (n <= 40) w4n_r<8, 5>(c, a, aux, t0, n); else if (n <= 48) w4n_r<8, 6>(c, a, aux, t0, n); else if (n <= 56) w4n_r<8, 7>(c, a, aux, t0, n); else w4n_r<8, 8>(c, a, aux, t0, n);
    }
    return;
  }
  // XIK_W4WO_KSD: threads per 16-row block of the T = 1 launches whose segments all have K = 3072 (the attention output projection); 12 = previous
  static const int wo_ksd = getenv("XIK_W4WO_KSD") ? atoi(getenv("XIK_W4WO_KSD")) : 12;
  bool all3072 = true; for (int i = 0; i < a.n; i++) if (a.s[i].K != 3072) all3072 = false;
  if (T == 1 && all3072 && wo_ksd != 12) {
    switch (wo_ksd) { case 6: w4z_r<1, 6>(c, a, 0, 1); return; case 8: w4z_r<1, 8>(c, a, 0, 1); return; case 16: w4z_r<1, 16>(c, a, 0, 1); return;
      case 24: w4z_r<1, 24>(c, a, 0, 1); return; case 48: w4z_r<1, 48>(c, a, 0, 1); return; default: break; }
  }
  if (T == 1 && isa_w4z1(c, a)) return;
  static const int w4z1p = getenv("XIK_W4Z1P") ? atoi(getenv("XIK_W4Z1P")) : 1;  // default on (bit-identical, +0.5 %); 2 = run both and compare
  if (T == 1 && w4z1p && !getenv("XIK_W4TM")) {
    bool k23 = true, k30 = true; for (int i = 0; i < a.n; i++) { k23 = k23 && a.s[i].K == 2304; k30 = k30 && a.s[i].K == 3072; }
    if (w4z1p == 2 && (k23 || k30)) {  // debug: run both kernels, compare
      thread_local float *scr = nullptr; thread_local int ncmp = 0;
      if (!scr) scr = sycl::malloc_shared<float>(16 * 16384, c->q.q);
      W4Args b = a; size_t off = 0;
      for (int i = 0; i < b.n; i++) { b.s[i].Y = scr + off; b.s[i].ldy = b.s[i].rows; off += ((size_t)b.s[i].rows + 15) / 16 * 16; }
      w4z_r<1>(c, a, 0, 1);
      if (k23) w4z_r1p<3>(c, b); else w4z_r1p<4>(c, b);
      c->q.wait();
      if (ncmp < 40) {
        ncmp++; double md = 0; long nd = 0, nn = 0;
        for (int i = 0; i < a.n; i++) { std::vector<float> y(a.s[i].rows); c->q.q.memcpy(y.data(), a.s[i].Y, y.size() * 4).wait();
          for (int r2 = 0; r2 < a.s[i].rows; r2++) { float v1 = y[r2], v2 = b.s[i].Y[r2]; nn++; if (v1 != v2) { nd++; md = std::max(md, (double)std::fabs(v1 - v2) / (std::fabs(v1) + 1e-30)); } } }
        fprintf(stderr, "W4Z1P check K=%d: %ld / %ld outputs differ, max rel %.3g\n", a.s[0].K, nd, nn, md);
        if (ncmp == 1) { std::vector<float> y(a.s[0].rows); c->q.q.memcpy(y.data(), a.s[0].Y, y.size() * 4).wait();
          for (int r2 = 0; r2 < 40; r2 += 1) fprintf(stderr, "  row %d: ref %g new %g\n", r2, y[r2], b.s[0].Y[r2]); }
      }
      return;
    }
    static const bool w4c = getenv("XIK_W4C") && atoi(getenv("XIK_W4C")) != 0;  // compact 268-B argument struct
    if (w4c && a.n <= 6 && (k23 || k30)) {
      W4C cc{}; cc.n = a.n; cc.total_wg = a.total_wg;
      for (int i = 0; i < a.n; i++) { cc.W[i] = a.s[i].W; cc.SZ[i] = a.s[i].SZ; cc.X[i] = a.s[i].X; cc.Y[i] = a.s[i].Y; cc.rows[i] = a.s[i].rows; cc.wg0[i] = a.s[i].wg0; cc.rnd[i] = a.s[i].rnd; }
      if (k23) w4z_r1c<3>(c, cc); else w4z_r1c<4>(c, cc);
      return;
    }
    if (tl_w4z_abl == 1) { if (k23) w4z_r1p<3, 1>(c, a); else if (k30) w4z_r1p<4, 1>(c, a); if (k23 || k30) return; }
    if (tl_w4z_abl == 2) { if (k23) w4z_r1p<3, 2>(c, a); else if (k30) w4z_r1p<4, 2>(c, a); if (k23 || k30) return; }
    if (k23) { w4z_r1p<3>(c, a); return; }
    if (k30) { w4z_r1p<4>(c, a); return; }
  }
  static const bool w4x16 = getenv("XIK_W4X16") && atoi(getenv("XIK_W4X16")) != 0;
  if (w4x16 && T > 1) {
    thread_local int32_t *xb[4] = {nullptr, nullptr, nullptr, nullptr};
    const int ntile = (T + 7) / 8;
    if (!xb[0]) { const size_t mt = (size_t)std::max(64, c->max_tokens); for (int i = 0; i < 4; i++) xb[i] = sycl::malloc_device<int32_t>((size_t)48 * ((mt + 7) / 8) * 8 * 32, c->q.q); }
    const float *seen[4] = {nullptr, nullptr, nullptr, nullptr}; int ns = 0; W4AuxArr aux;
    for (int i = 0; i < a.n; i++) {
      int k = -1; for (int j = 0; j < ns; j++) if (seen[j] == a.s[i].X) k = j;
      if (k < 0) {
        k = ns++; seen[k] = a.s[i].X;
        const float *X = a.s[i].X; const int ldx = a.s[i].ldx, ngrp = a.s[i].K / 64; int32_t *o = xb[k];
        sycl::half *oh = reinterpret_cast<sycl::half *>(o);
        c->q.parallel_for(range<1>((size_t)ntile * 8 * ngrp * 64), [=](id<1> id) {
          const size_t i2 = id[0]; const int e = (int)(i2 % 64); const size_t r2 = i2 / 64; const int g = (int)(r2 % ngrp), t = (int)(r2 / ngrp);
          oh[(((size_t)g * ntile + t / 8) * 8 + t % 8) * 64 + e] = t < T ? sycl::half(X[(size_t)t * ldx + (size_t)g * 64 + e]) : sycl::half(0.f);
        });
      }
      aux.v[i].aq = xb[k];
    }
    for (int t0 = 0; t0 < T; t0 += 8) {
      const int n = std::min(8, T - t0);
      if (n == 1) w4z_rx<1>(c, a, aux, t0, n, ntile); else if (n == 2) w4z_rx<2>(c, a, aux, t0, n, ntile); else if (n <= 4) w4z_rx<4>(c, a, aux, t0, n, ntile); else w4z_rx<8>(c, a, aux, t0, n, ntile);
    }
    return;
  }
  static const bool w4z8p = getenv("XIK_W4Z8P") && atoi(getenv("XIK_W4Z8P")) != 0;
  bool k23_ = true, k30_ = true; for (int i = 0; i < a.n; i++) { k23_ = k23_ && a.s[i].K == 2304; k30_ = k30_ && a.s[i].K == 3072; }
  // XIK_W4Z16=1: passes wider than 8 tokens run 16 / 32 tokens per launch (weights read and expanded once for all of them; bit-identical rows)
  static const int w4z16 = getenv("XIK_W4Z16") ? atoi(getenv("XIK_W4Z16")) : 3;  // default 3 (chunks of 16, R = 16, 128 GRF; 1 = R 32 with 256 GRF: slower, docs section 27)
  if (w4z16 && T > 8 && !tl_w4z_abl && !w4z8p) {
    const int cw = w4z16 == 3 ? 16 : 32;  // 3: chunks of 16 tokens (R = 16, 128 GRF)
    for (int t0 = 0; t0 < T; t0 += cw) {
      const int n = std::min(cw, T - t0);
      if (n <= 8) { if (n == 1) w4z_r<1>(c, a, t0, n); else if (n == 2) w4z_r<2>(c, a, t0, n); else if (n <= 4) w4z_r<4>(c, a, t0, n); else w4z_r<8>(c, a, t0, n); }
      else if (n <= 16) w4z_r<16>(c, a, t0, n);
      else if (n <= 24 && w4z16 >= 2) w4z_r<24>(c, a, t0, n);
      else w4z_r<32>(c, a, t0, n);
    }
    return;
  }
  for (int t0 = 0; t0 < T; t0 += 8) {
    const int n = std::min(8, T - t0);
    if (w4z8p && n > 1 && !getenv("XIK_W4TM") && (k23_ || k30_)) {
      if (n <= 2) { if (k23_) w4z_rRp<2, 3>(c, a, t0, n); else w4z_rRp<2, 4>(c, a, t0, n); }
      else if (n <= 4) { if (k23_) w4z_rRp<4, 3>(c, a, t0, n); else w4z_rRp<4, 4>(c, a, t0, n); }
      else { if (k23_) w4z_rRp<8, 3>(c, a, t0, n); else w4z_rRp<8, 4>(c, a, t0, n); }
      continue;
    }
    if (tl_w4z_abl == 1) { if (n <= 2) w4z_r<2, 12, 1>(c, a, t0, n); else if (n <= 4) w4z_r<4, 12, 1>(c, a, t0, n); else w4z_r<8, 12, 1>(c, a, t0, n); continue; }
    if (tl_w4z_abl == 2) { if (n <= 2) w4z_r<2, 12, 2>(c, a, t0, n); else if (n <= 4) w4z_r<4, 12, 2>(c, a, t0, n); else w4z_r<8, 12, 2>(c, a, t0, n); continue; }
    if (n == 1) w4z_r<1>(c, a, t0, n);
    else if (n == 2) w4z_r<2>(c, a, t0, n);
    else if (n <= 4) w4z_r<4>(c, a, t0, n);
    else w4z_r<8>(c, a, t0, n);
  }
}
}  // namespace
// L2 prefetch of the int4 attention weights of the NEXT visit, issued after the MoE of the current visit: the expert streams bypass L2 (ldp policy), the
// small kernels in between leave DRAM idle, and the attention GEMV of the next visit then reads its weights from L2 (XIK_AWPF=1, T <= 16 only).
struct PfArgs { const uint8_t *p[12]; uint32_t n256[12]; int n = 0; uint32_t total = 0; uint32_t start[12]; };
static void w4_prefetch_layer(xik_ctx *c, int layer, bool side) {
  if (layer < 0 || layer >= NLAYER || g_w4alt.empty()) return;
  // XIK_AWPF_KB: prefetch only the first KB of the layer's relocated block (projections first), with XIK_AWPF_THR issuing threads (side queue: runs concurrently)
  static const size_t cap = getenv("XIK_AWPF_KB") ? (size_t)atoi(getenv("XIK_AWPF_KB")) * 1024 : 0;
  static const uint32_t pthr = getenv("XIK_AWPF_THR") ? (uint32_t)atoi(getenv("XIK_AWPF_THR")) : 256;
  if (cap && g_ablk_built && g_ablk[layer].base) {
    const uint8_t *b = g_ablk[layer].base; const size_t n = std::min(cap, g_ablk[layer].bytes); const uint32_t n256 = (uint32_t)((n + 255) / 256), pt = pthr;
    thread_local sycl::queue *q2b = nullptr;
    if (side && !q2b) { q2b = new sycl::queue(c->q.q.get_context(), c->q.q.get_device(), sycl::property_list{sycl::property::queue::in_order{}}); g_nq_side++; }
    if (side) g_nsub_side++;
    auto body2 = [=](id<1> id) SYCL_ESIMD_KERNEL {
      using namespace es;
      for (uint32_t u = id[0]; u < n256; u += pt)
        prefetch<uint32_t, 64>((const uint32_t *)(b + (size_t)u * 256), sycl::ext::oneapi::experimental::properties{es::cache_hint_L1<es::cache_hint::uncached>, es::cache_hint_L2<es::cache_hint::cached>});
    };
    if (side) q2b->parallel_for(range<1>(pt), body2); else c->q.parallel_for(range<1>(pt), body2);
    return;
  }
  const LayerW &lw = c->L[layer];
  const void *keys[6] = {lw.wq, lw.wk, lw.wv, lw.wo, lw.wr, lw.gate_attn};
  PfArgs a;
  for (int i = 0; i < 6; i++) {
    auto it = g_w4alt.find(keys[i]);
    if (it == g_w4alt.end()) continue;
    for (int part = 0; part < 2; part++) {
      const uint8_t *pp = (const uint8_t *)(part ? it->second.sz : it->second.w); size_t bytes = part ? it->second.sb : it->second.wb;
      a.p[a.n] = pp; a.n256[a.n] = (uint32_t)((bytes + 255) / 256); a.start[a.n] = a.total; a.total += a.n256[a.n]; a.n++;
    }
  }
  if (!a.total) return;
  const uint32_t nthr = 4096;
  thread_local sycl::queue *q2 = nullptr;
  if (side && !q2) { q2 = new sycl::queue(c->q.q.get_context(), c->q.q.get_device(), sycl::property_list{sycl::property::queue::in_order{}}); g_nq_side++; }
  if (side) g_nsub_side++;
  auto body = [=](id<1> id) SYCL_ESIMD_KERNEL {
    using namespace es;
    for (uint32_t u = id[0]; u < a.total; u += nthr) {
      int s2 = 0; while (s2 + 1 < a.n && u >= a.start[s2 + 1]) s2++;
      prefetch<uint32_t, 64>((const uint32_t *)(a.p[s2] + (size_t)(u - a.start[s2]) * 256), sycl::ext::oneapi::experimental::properties{es::cache_hint_L1<es::cache_hint::uncached>, es::cache_hint_L2<es::cache_hint::cached>});
    }
  };
  if (side) q2->parallel_for(range<1>(nthr), body); else c->q.parallel_for(range<1>(nthr), body);
}
// activation statistics (XIK_ACT_STATS_FILE, written by XIK_ACT_STATS runs): mean squares per input channel, [layer][kind 0..3] and the head
static thread_local std::vector<float> g_ast[24][4]; static thread_local bool g_ast_loaded = false;
static void ensure_ast() {
  if (g_ast_loaded || !getenv("XIK_ACT_STATS_FILE")) return;
  g_ast_loaded = true; FILE *f = fopen(getenv("XIK_ACT_STATS_FILE"), "rb"); const int Ks[4] = {D, D, D, QD};
  if (!f) throw std::runtime_error("cannot open XIK_ACT_STATS_FILE");
  for (int l = 0; l < 24; l++) for (int k = 0; k < 4; k++) { float n; if (fread(&n, 4, 1, f) != 1) throw std::runtime_error("short stats file"); g_ast[l][k].resize(Ks[k]); if (fread(g_ast[l][k].data(), 4, Ks[k], f) != (size_t)Ks[k]) throw std::runtime_error("short stats file"); }
  fclose(f);
}
// XIK_AW4 = "wq_du=0-23;wk_dv=0-23;wo_ud=0-5,18-23": matrices (name substring) and layers that get an int4 copy
static bool aw4_selected(const std::string &name, int layer) {
  const char *e = getenv("XIK_AW4"); if (!e || layer < 0) return false;
  std::string spec = e; size_t b = 0;
  while (b < spec.size()) {
    size_t se = spec.find(';', b); if (se == std::string::npos) se = spec.size();
    std::string item = spec.substr(b, se - b); b = se + 1;
    size_t eq = item.find('='); if (eq == std::string::npos) continue;
    if (name.find(item.substr(0, eq)) == std::string::npos) continue;
    const char *q = item.c_str() + eq + 1;
    while (*q) { int lo = 0, hi = -1, nn = 0; if (sscanf(q, "%d-%d%n", &lo, &hi, &nn) < 2) { if (sscanf(q, "%d%n", &lo, &nn) < 1) break; hi = lo; } if (layer >= lo && layer <= hi) return true; q += nn; if (*q == ',') q++; }
  }
  return false;
}
extern "C" {
static int xik_upload_impl(xik_ctx *c, const char *name, int dtype, const void *src, size_t bytes) {
  try {
    Buf b;
    b.p = malloc_device(bytes + 64, c->q);
    g_alloc_total += bytes + 64;
    if (!b.p) throw std::runtime_error(std::string("device alloc failed for ") + name);
    b.bytes = bytes;
    b.dtype = dtype;
    c->q.memcpy(b.p, src, bytes).wait();
    c->tensors[name] = b;
    return 0;
  } catch (std::exception &e) {
    g_err = e.what();
    return 1;
  }
}

// XIK_BYTES_EST=<first position>: diagnostic estimate of the bytes the decode phase must read from device memory (positions >= the given one,
// i.e. after the prompt). Host sync per MoE call: timings of such a run are not valid. Per MoE call: distinct experts x per-expert bytes of
// the layer (stored container sizes) + the layer's other weights (AW4 / FP8 repacked sizes) + the K / V rows the attention reads
// (window-limited for local layers); per forward / verify the output head once; per draft the drafter weights (mtp.* + folded head);
// per ingested row group the drafter's K / V context projections. Each byte counted once per pass (no L2 reuse across passes,
// none within): an estimate, not a hardware counter. Printed (and cleared) at every xik_reset and at exit.
struct BytesEst { double exp = 0, dense = 0, attn = 0, kv = 0, head = 0, draft = 0, ingest = 0; long moe = 0, dist = 0, passes = 0, rows = 0, drafts = 0, ingests = 0; };
static BytesEst g_be;
static double g_eb[NLAYER], g_db[NLAYER], g_ab[NLAYER], g_headb = 0, g_mtpb = 0, g_ingb = 0; static bool g_be_sized = false;
static long be_min() { static const long v = getenv("XIK_BYTES_EST") ? atol(getenv("XIK_BYTES_EST")) : -1; return v; }
static void be_size(xik_ctx *c) {
  if (g_be_sized) return; g_be_sized = true;
  for (auto &kv : c->tensors) {
    const std::string &n = kv.first; double b = (double)kv.second.bytes;
    auto a = g_w4alt.find(kv.second.p); if (a != g_w4alt.end()) b = (double)(a->second.wb + a->second.sb);
    if (n.rfind("mtp.", 0) == 0) { g_mtpb += b; continue; }
    if (n == "model.llm.unembed.weight") { g_headb += b; continue; }
    if (n.rfind("model.llm.layers.", 0) != 0) continue;
    int l = atoi(n.c_str() + 17); if (l < 0 || l >= NLAYER) continue;
    if (n.find("mlp.experts.") != std::string::npos) g_eb[l] += b / NE; else g_db[l] += b;
    if (n.find(".attn.") != std::string::npos || n.find(".self_attn.") != std::string::npos) g_ab[l] += b;  // attention projections (part of dense)
  }
  if (c->head_w4) g_headb += (double)VOCAB * D / 2 + (double)VOCAB * (D / 32) * 2;
  if (c->foldW) g_mtpb += (double)VOCAB * 256 /* DRANK */ * 2 + (double)VOCAB * 2;
  g_ingb = 2.0 * KVD * D * 2;  // per drafter layer and ingest call: kpc / vpc (bf16)
  double e = 0, d = 0, at = 0; for (int l = 0; l < NLAYER; l++) { e += g_eb[l]; d += g_db[l]; at += g_ab[l]; }
  fprintf(stderr, "BYTES_EST sizes: per-expert bytes layer0 %.0f layer23 %.0f, dense weights (all 24 layers) %.1f MB (attention %.1f MB), head %.1f MB, drafter %.1f MB\n", g_eb[0], g_eb[23], d / 1e6, at / 1e6, g_headb / 1e6, g_mtpb / 1e6);
}
// XIK_BYTES_EST_LOG=<file>: one line per decode event: "P <pos> <T> <fixed bytes> <cum_1> .. <cum_T>" for a target pass (fixed =
// dense + head + K/V, cum_t = expert bytes of the distinct experts used by rows 1..t, summed over the pass's MoE calls), "D <bytes>" per
// draft, "I <bytes>" per ingest call. With the round log's committed count n, rows n+1..T of a pass are the rejected part.
static std::vector<double> g_pcum; static double g_pfix = 0; static long g_ppos = -1; static FILE *g_plog = nullptr;
static FILE *be_log() { static bool tried = false; if (!tried) { tried = true; if (getenv("XIK_BYTES_EST_LOG")) g_plog = fopen(getenv("XIK_BYTES_EST_LOG"), "w"); } return g_plog; }
static void be_flush() {
  if (!be_log() || g_ppos < 0) return;
  fprintf(g_plog, "P %ld %zu %.0f", g_ppos, g_pcum.size(), g_pfix); for (double v : g_pcum) fprintf(g_plog, " %.0f", v); fprintf(g_plog, "\n");
  g_ppos = -1; fflush(g_plog);
}
static void be_print() {
  be_flush();
  if (be_min() < 0 || !g_be.passes) return;
  BytesEst &b = g_be; double tot = b.exp + b.dense + b.kv + b.head + b.draft + b.ingest;
  fprintf(stderr, "BYTES_EST decode: target passes %ld (rows %ld), MoE calls %ld (distinct experts/call %.2f), drafts %ld, ingest calls %ld | GB: experts %.3f dense %.3f (attention %.3f) kv %.3f head %.3f drafter %.3f ingest %.3f total %.3f\n",
          b.passes, b.rows, b.moe, b.moe ? (double)b.dist / b.moe : 0.0, b.drafts, b.ingests, b.exp / 1e9, b.dense / 1e9, b.attn / 1e9, b.kv / 1e9, b.head / 1e9, b.draft / 1e9, b.ingest / 1e9, tot / 1e9);
  g_be = BytesEst{};
}
static void devinfo_exit() {
  be_print();
  fprintf(stderr, "DEVINFO exit: SYCL queues created main=%d side=%d, side-queue submissions=%ld\n", g_nq_main.load(), g_nq_side.load(), g_nsub_side.load());
}
static void devinfo_report(xik_ctx *c) {
  if (be_min() >= 0) { static bool r2 = false; if (!r2) { r2 = true; std::atexit(be_print); } }
  static const bool on = getenv("XIK_DEVINFO") && atoi(getenv("XIK_DEVINFO")) != 0;
  if (!on) return;
  sycl::device dev = c->q.q.get_device(); sycl::context ctx = c->q.q.get_context();
  auto all = sycl::device::get_devices(sycl::info::device_type::gpu);
  fprintf(stderr, "DEVINFO process-visible GPUs: %zu (ONEAPI_DEVICE_SELECTOR=%s, ZE_AFFINITY_MASK=%s, XIK_MGPU=%s)\n", all.size(),
          getenv("ONEAPI_DEVICE_SELECTOR") ? getenv("ONEAPI_DEVICE_SELECTOR") : "-", getenv("ZE_AFFINITY_MASK") ? getenv("ZE_AFFINITY_MASK") : "-", getenv("XIK_MGPU") ? getenv("XIK_MGPU") : "-");
  for (size_t i = 0; i < all.size(); i++) {
    auto z = sycl::get_native<sycl::backend::ext_oneapi_level_zero>(all[i]);
    ze_device_properties_t dp = {ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES}; zeDeviceGetProperties(z, &dp);
    ze_pci_ext_properties_t pp = {ZE_STRUCTURE_TYPE_PCI_EXT_PROPERTIES}; zeDevicePciGetPropertiesExt(z, &pp);
    char u[64]; int o = 0; for (int k = 0; k < ZE_MAX_DEVICE_UUID_SIZE; k++) o += snprintf(u + o, sizeof u - o, "%02x", dp.uuid.id[k]);
    fprintf(stderr, "DEVINFO   gpu[%zu] %s deviceId=0x%04x pci=%04x:%02x:%02x.%x uuid=%s ze_device=%p%s\n", i, dp.name, dp.deviceId, pp.address.domain, pp.address.bus,
            pp.address.device, pp.address.function, u, (void *)z, all[i] == dev ? "   <== engine queue device" : "");
  }
  auto zd = sycl::get_native<sycl::backend::ext_oneapi_level_zero>(dev);
  auto zc = sycl::get_native<sycl::backend::ext_oneapi_level_zero>(ctx);
  auto qn = sycl::get_native<sycl::backend::ext_oneapi_level_zero>(c->q.q);
  void *qh = std::holds_alternative<ze_command_queue_handle_t>(qn) ? (void *)std::get<ze_command_queue_handle_t>(qn) : (void *)std::get<ze_command_list_handle_t>(qn);
  fprintf(stderr, "DEVINFO engine: ze_device=%p ze_context=%p (context devices=%zu) queue native=%p (%s), in_order=%d; target forward, verify, commit, DSpark ingest/draft all submit to this queue\n",
          (void *)zd, (void *)zc, ctx.get_devices().size(), qh, std::holds_alternative<ze_command_queue_handle_t>(qn) ? "ze_command_queue" : "immediate ze_command_list", (int)c->q.q.is_in_order());
  devinfo_exit();
  static bool reg = false; if (!reg) { reg = true; std::atexit(devinfo_exit); }
}
static int xik_finalize_impl(xik_ctx *c) {
  try {
    const bool dense_fp8 = getenv("XIK_DENSE_FP8") != nullptr, head_fp8 = getenv("XIK_HEAD_FP8") != nullptr;
    auto repack = [&](const std::string &name, int rows, int K) {
      auto it = c->tensors.find(name);
      if (it == c->tensors.end()) return;
      int rows_pad = (rows + 15) / 16 * 16;
      bool mtp = name.rfind("mtp.", 0) == 0;
      bool want8 = !mtp && (name == "model.llm.unembed.weight" ? head_fp8 : dense_fp8);
      size_t nb = (size_t)rows_pad * K * (want8 ? 1 : 2);
      uint32_t *nw = (uint32_t *)alloc_expert(c, nb + 64);
      if (!nw) throw std::runtime_error("repack alloc failed: " + name);
      require_aligned(nw, 256, "dense repacked weights");
      {
        static const int w4g = getenv("XIK_W4SIM") ? atoi(getenv("XIK_W4SIM")) : 0, w4m = getenv("XIK_W4MASK") ? atoi(getenv("XIK_W4MASK")) : 7;
        static const int w4a = getenv("XIK_W4ASYM") ? atoi(getenv("XIK_W4ASYM")) : 0, w4o = getenv("XIK_W4OBJ") ? atoi(getenv("XIK_W4OBJ")) : 1;
        thread_local std::vector<float> st_h[24][4]; thread_local std::vector<float> st_head; thread_local bool st_loaded = false;
        if (w4g && w4o == 2 && !st_loaded && getenv("XIK_ACT_STATS_FILE")) {  // activation mean squares written by XIK_ACT_STATS runs
          st_loaded = true; FILE *f = fopen(getenv("XIK_ACT_STATS_FILE"), "rb"); const int Ks[4] = {D, D, D, QD};
          if (!f) throw std::runtime_error("cannot open XIK_ACT_STATS_FILE");
          for (int l = 0; l < 24; l++) for (int k = 0; k < 4; k++) { float n; if (fread(&n, 4, 1, f) != 1) throw std::runtime_error("short stats file"); st_h[l][k].resize(Ks[k]); if (fread(st_h[l][k].data(), 4, Ks[k], f) != (size_t)Ks[k]) throw std::runtime_error("short stats file"); for (auto &v : st_h[l][k]) v /= std::max(n, 1.f); }
          float n; st_head.resize(D); if (fread(&n, 4, 1, f) != 1 || fread(st_head.data(), 4, D, f) != (size_t)D) throw std::runtime_error("short stats file"); for (auto &v : st_head) v /= std::max(n, 1.f);
          fclose(f);
        }
        auto has = [&](const char *sub) { return name.find(sub) != std::string::npos; };
        int bit = (has("attn.wq_du") || has("attn.wk_dv") || has("attn.wv_dv") || has("attn.wr_du") || has("attn.gate_attn")) ? 1 : has("attn.wo_ud") ? 2 : name == "model.llm.unembed.weight" ? 4 : 0;
        if (w4g && getenv("XIK_W4SEL")) {  // per-matrix / per-layer selection: XIK_W4SEL=comma list of name substrings (wq_du,wk_dv,wv_dv,wr_du,gate_attn,wo_ud,unembed), XIK_W4LAYERS=lo-hi
          bool hit = false; std::string sel = getenv("XIK_W4SEL"); size_t b0 = 0;
          while (b0 <= sel.size()) { size_t e0 = sel.find(',', b0); if (e0 == std::string::npos) e0 = sel.size(); if (e0 > b0 && has(sel.substr(b0, e0 - b0).c_str())) hit = true; b0 = e0 + 1; }
          size_t lp = name.find("layers."); int ly = lp == std::string::npos ? -1 : atoi(name.c_str() + lp + 7);
          if (hit && getenv("XIK_W4LAYERS") && ly >= 0) { int lo = 0, hi = 99; sscanf(getenv("XIK_W4LAYERS"), "%d-%d", &lo, &hi); if (ly < lo || ly > hi) hit = false; }
          bit = hit ? w4m : 0;
        }
        if (w4g && (w4m & bit) && K % w4g == 0) {
          float *dh = nullptr;
          if (w4o == 2 && st_loaded) {
            const float *hp = nullptr; size_t pos = name.find("layers.");
            int layer = pos == std::string::npos ? -1 : atoi(name.c_str() + pos + 7);
            if (name == "model.llm.unembed.weight") hp = st_head.data();
            else if (layer >= 0 && layer < 24) {
              int kind = has("attn.wo_ud") ? 3 : (has("attn.wk_dv") && !is_local(layer)) ? 1 : (has("attn.wv_dv") && !is_local(layer)) ? 2 : 0;
              hp = st_h[layer][kind].data();
            }
            if (hp) { dh = sycl::malloc_device<float>(K, c->q.q); c->q.memcpy(dh, hp, K * 4).wait(); }
          }
          k_w4sim(c, (uint16_t *)it->second.p, rows, K, w4g, w4a, w4o, dh); c->q.wait();
          if (dh) sycl::free(dh, c->q);
        }
      }
      {
        size_t lp = name.find("layers."); int ly = lp == std::string::npos ? -1 : atoi(name.c_str() + lp + 7);
        if (!mtp && ly >= 0 && ly < 24 && K % 64 == 0 && (rows % 16 == 0 || name.find("attn_sink_proj") != std::string::npos) && aw4_selected(name, ly)) {
          static const int aasym = getenv("XIK_AW4_ASYM") ? atoi(getenv("XIK_AW4_ASYM")) : 1;
          static const int aobj = getenv("XIK_AW4_OBJ") ? atoi(getenv("XIK_AW4_OBJ")) : (getenv("XIK_ACT_STATS_FILE") ? 2 : 1);
          ensure_ast();
          auto has2 = [&](const char *sub) { return name.find(sub) != std::string::npos; };
          int kind = has2("attn.wo_ud") ? 3 : ((has2("attn.wk_dv") || has2("k_sconv.weight_proj")) && !is_local(ly)) ? 1 : ((has2("attn.wv_dv") || has2("v_sconv.weight_proj")) && !is_local(ly)) ? 2 : 0;
          float *dh = nullptr;
          if (aobj == 2 && g_ast_loaded) { dh = sycl::malloc_device<float>(K, c->q.q); c->q.memcpy(dh, g_ast[ly][kind].data(), K * 4).wait(); }
          const int rows16 = (rows + 15) / 16 * 16;  // sink projection has 24 rows: zero-padded to 32, the GEMV masks the extra outputs
          uint16_t *padw = nullptr; const uint16_t *src = (const uint16_t *)it->second.p;
          if (rows16 != rows) { padw = sycl::malloc_device<uint16_t>((size_t)rows16 * K, c->q.q); c->q.memset(padw, 0, (size_t)rows16 * K * 2).wait(); c->q.memcpy(padw, src, (size_t)rows * K * 2).wait(); src = padw; }
          uint32_t *w4 = (uint32_t *)alloc_expert(c, (size_t)rows16 * K / 2 + 4096), *sz = (uint32_t *)alloc_expert(c, (size_t)rows16 * (K / 64) * 4 + 4096);
          require_aligned(w4, 256, "attention int4 weights");
          k_w4zpack(c, src, rows16, K, aasym, aobj, dh, w4, sz); c->q.wait();
          if (dh) sycl::free(dh, c->q);
          if (padw) sycl::free(padw, c->q);
          g_w4alt[nw] = W4Alt{w4, sz, (size_t)rows16 * K / 2, (size_t)rows16 * (K / 64) * 4};
        }
      }
      if (want8) {
        float *sc = (float *)malloc_device((size_t)rows_pad * 4 + 64, c->q);
        k_quant_fp8(c, (const uint16_t *)it->second.p, nw, sc, rows, rows_pad, K);
        g_fp8_scale[nw] = sc;
      } else {
        k_repack_bf16(c, (const uint16_t *)it->second.p, nw, rows, rows_pad, K);
      }
      c->q.wait();
      sycl::free(it->second.p, c->q);
      it->second.p = nw;
      it->second.bytes = nb;
    };
    for (int l = 0; l < NLAYER; l++) {
      std::string p = "model.llm.layers." + std::to_string(l) + ".";
      repack(p + "attn.wq_du.weight", QD, D);
      repack(p + "attn.wk_dv.weight", KVD, D);
      repack(p + "attn.wv_dv.weight", KVD, D);
      repack(p + "attn.wr_du.weight", RD, D);
      repack(p + "attn.attn_sink_proj.weight", NH, D);
      repack(p + "attn.gate_attn.weight", QD, D);
      repack(p + "attn.wo_ud.weight", D, QD);
      repack(p + "attn.k_sconv.weight_proj", 32, D);
      repack(p + "attn.v_sconv.weight_proj", 32, D);
      for (const char *cn : {"attn", "k", "v", "mlp"}) {
        std::string cp = p + "controllers." + cn + ".";
        repack(cp + "down_weight", RANK, 2 * D);
        repack(cp + "gain_weight", D, RANK);
        repack(cp + "forget_weight", D, RANK);
      }
    }
    for (int i = 0; i < 3; i++) {
      std::string p = "mtp.layers." + std::to_string(i) + ".";
      repack(p + "self_attn.q_proj.weight", QD, D);
      repack(p + "self_attn.k_proj.weight", KVD, D);
      repack(p + "self_attn.v_proj.weight", KVD, D);
      repack(p + "self_attn.k_proj_ctx.weight", KVD, D);
      repack(p + "self_attn.v_proj_ctx.weight", KVD, D);
      repack(p + "self_attn.o_proj.weight", D, QD);
      repack(p + "mlp.gate_proj.weight", DFF_, D);
      repack(p + "mlp.up_proj.weight", DFF_, D);
      repack(p + "mlp.down_proj.weight", D, DFF_);
    }
    c->embed = tp16(c, "model.llm.embed.weight");
    c->embed_norm = tp16(c, "model.llm.embed_norm.weight");
    c->unembed = tp16(c, "model.llm.unembed.weight");
    c->final_norm = tp16(c, "model.llm.norm.weight");
    for (int l = 0; l < NLAYER - 1; l++) c->attnres_q[l] = tpf(c, "model.llm.attn_res.attn_queries." + std::to_string(l));
    for (int l = 0; l < NLAYER; l++) c->attnres_mlp[l] = tpf(c, "model.llm.attn_res.mlp_queries." + std::to_string(l));
    c->attnres_out = tpf(c, "model.llm.attn_res.output_query");
    c->xpass_q = tpf(c, "model.llm.middle_cycle_cross_pass_queries");
    c->xpass_kvq = tpf(c, "model.llm.middle_cycle_cross_pass_kv_queries");
    for (int l = 0; l < NLAYER; l++) {
      std::string p = "model.llm.layers." + std::to_string(l) + ".";
      LayerW &w = c->L[l];
      memset(&w, 0, sizeof(w));
      w.wq = tp16(c, p + "attn.wq_du.weight");
      w.wk = tp16(c, p + "attn.wk_dv.weight");
      w.wv = tp16(c, p + "attn.wv_dv.weight");
      w.wr = tp16(c, p + "attn.wr_du.weight");
      w.sink = tp16(c, p + "attn.attn_sink_proj.weight");
      w.gate_attn = tp16(c, p + "attn.gate_attn.weight");
      w.wo = tp16(c, p + "attn.wo_ud.weight");
      w.q_clip = tp16(c, p + "attn.q_l2_clip.scale");
      w.rel_clip = tp16(c, p + "attn.rel_l2_clip.scale");
      w.rel_proj = tp16(c, p + "attn.rel_logits_proj.proj");
      if (is_local(l)) {
        w.k_conv = tp16(c, p + "attn.k_sconv.weight");
        w.v_conv = tp16(c, p + "attn.v_sconv.weight");
        w.attn_norm = tp16(c, p + "attn_norm.weight");
      } else {
        w.k_static = tp16(c, p + "attn.k_sconv.static_w");
        w.k_dynw = tp16(c, p + "attn.k_sconv.weight_proj");
        w.v_static = tp16(c, p + "attn.v_sconv.static_w");
        w.v_dynw = tp16(c, p + "attn.v_sconv.weight_proj");
        w.q_norm = tp16(c, p + "q_input_norm.weight");
        w.k_norm = tp16(c, p + "k_input_norm.weight");
        w.v_norm = tp16(c, p + "v_input_norm.weight");
      }
      w.attn_conv = tp16(c, p + "attn_sconv.weight");
      w.mlp_conv = tp16(c, p + "mlp_sconv.weight");
      w.mlp_norm = tp16(c, p + "mlp_norm.weight");
      w.router = tp16(c, p + "mlp.gate.weight");
      w.router_bias = tpf(c, p + "mlp.gate.bias");
      if (l >= CORE0 && l < CORE1) {
        const char *cn[4] = {"attn", "k", "v", "mlp"};
        for (int j = 0; j < 4; j++) {
          std::string cp = p + "controllers." + cn[j] + ".";
          w.ctl_down[j] = tp16(c, cp + "down_weight");
          w.ctl_gain[j] = tp16(c, cp + "gain_weight");
          w.ctl_forget[j] = tp16(c, cp + "forget_weight");
        }
      }
      if (is_mxfp8(l) && use_int8()) {
        for (int m = 0; m < 2; m++) {
          std::string wn = p + (m ? "mlp.experts.w2_weight" : "mlp.experts.w13_weight");
          std::string sn = wn + "_scale";
          int rows = m ? D : 2 * FI, K = m ? FI : D;
          Buf &wb = c->tensors.at(wn), &sb = c->tensors.at(sn);
          size_t nbw = (size_t)NE * rows * K, nbs = (size_t)NE * rows * (K / 32) * 2;
          uint8_t *nw = (uint8_t *)malloc_device(nbw + 64, c->q), *ns = (uint8_t *)malloc_device(nbs + 64, c->q);
          if (!nw || !ns) throw std::runtime_error("int8 repack alloc failed");
          k_requant_int8(c, (const uint8_t *)wb.p, (const uint8_t *)sb.p, (uint32_t *)nw, (uint16_t *)ns, rows, K);
          c->q.wait();
          sycl::free(wb.p, c->q); sycl::free(sb.p, c->q);
          wb.p = nw; sb.p = ns; wb.bytes = nbw; sb.bytes = nbs;
        }
      } else if (is_mxfp8(l) && !getenv("XIK_OLD_FP8")) {
        for (int m = 0; m < 2; m++) {
          std::string wn = p + (m ? "mlp.experts.w2_weight" : "mlp.experts.w13_weight");
          std::string sn = wn + "_scale";
          int rows = m ? D : 2 * FI, K = m ? FI : D;
          Buf &wb = c->tensors.at(wn), &sb = c->tensors.at(sn);
          size_t wo = woff_bytes();
          uint8_t *nw0 = (uint8_t *)alloc_expert(c, wb.bytes + 64 + 4096), *ns0 = (uint8_t *)alloc_expert(c, sb.bytes + 64 + 4096);
          if (!nw0 || !ns0) throw std::runtime_error("repack alloc failed");
          uint8_t *nw = nw0 + wo, *ns = ns0 + wo;
          require_aligned(nw0, 256, "MXFP8 expert weights (allocation)"); require_aligned(ns0, 256, "MXFP8 expert scales (allocation)");
          require_aligned(nw, 16, "MXFP8 expert weights"); require_aligned(ns, 16, "MXFP8 expert scales");
          if (wo == 0) { require_aligned(nw, 256, "MXFP8 expert weights"); require_aligned(ns, 256, "MXFP8 expert scales"); }
          k_repack_mxfp8(c, (const uint8_t *)wb.p, (uint32_t *)nw, (const uint8_t *)sb.p, ns, rows, K);
          c->q.wait();
          sycl::free(wb.base ? wb.base : wb.p, c->q); sycl::free(sb.base ? sb.base : sb.p, c->q);
          wb.p = nw; sb.p = ns; wb.base = nw0; sb.base = ns0;
        }
      }
      if (!is_mxfp8(l)) {
        for (int m = 0; m < 2; m++) {
          std::string wn = p + (m ? "mlp.experts.w2_weight" : "mlp.experts.w13_weight");
          std::string sn = wn + "_scale";
          int rows = m ? D : 2 * FI, K = m ? FI : D;
          Buf &wb = c->tensors.at(wn), &sb = c->tensors.at(sn);
          {  // W3A16 experts: XIK_W3=1, XIK_W3L=lo-hi layers (default all NVFP4 layers), XIK_W3W=1 w13 / 2 w2 / 3 both (default 3), XIK_W3NC clipping candidates
            static const bool w3on = getenv("XIK_W3") && atoi(getenv("XIK_W3")) != 0;
            static const int w3w = getenv("XIK_W3W") ? atoi(getenv("XIK_W3W")) : 3, w3nc = getenv("XIK_W3NC") ? atoi(getenv("XIK_W3NC")) : 8;
            bool in3 = !getenv("XIK_W3L");  // XIK_W3L = comma separated layers / ranges, e.g. "0-5,7,9-11"
            if (!in3) { const char *q = getenv("XIK_W3L"); while (*q) { int lo = 0, hi = -1, nn = 0; if (sscanf(q, "%d-%d%n", &lo, &hi, &nn) < 2) { if (sscanf(q, "%d%n", &lo, &nn) < 1) break; hi = lo; } if (l >= lo && l <= hi) in3 = true; q += nn; if (*q == ',') q++; } }
            if (w3on && (w3w & (1 << m)) && in3) {
              Buf &ab = c->tensors.at(wn + "_amax"), &db = c->tensors.at(wn + "_outer_scale_denominator");
              const size_t nwb = (size_t)NE * (rows / 16) * (K / 128) * 768, nsb = (size_t)NE * (rows / 16) * (K / 64) * 32;
              uint8_t *w0 = (uint8_t *)alloc_expert(c, nwb + 4096), *s0 = (uint8_t *)alloc_expert(c, nsb + 4096);
              if (!w0 || !s0) throw std::runtime_error("W3 alloc failed");
              require_aligned(w0, 256, "W3 expert weights"); require_aligned(s0, 256, "W3 expert scales");
              k_w3pack(c, (const uint8_t *)wb.p, (const uint8_t *)sb.p, (const float *)ab.p, (const float *)db.p, rows, K, (uint32_t *)w0, (uint16_t *)s0, w3nc);
              c->q.wait();
              sycl::free(wb.base ? wb.base : wb.p, c->q); sycl::free(sb.base ? sb.base : sb.p, c->q);
              wb.p = w0; sb.p = s0; wb.base = w0; sb.base = s0; wb.bytes = nwb; sb.bytes = nsb;
              g_w3sel[l][m] = true;
              continue;
            }
          }
          size_t wo = woff_bytes();
          uint8_t *nw0 = (uint8_t *)alloc_expert(c, wb.bytes + 64 + 4096), *ns0 = (uint8_t *)alloc_expert(c, sb.bytes + 64 + 4096);
          if (!nw0 || !ns0) throw std::runtime_error("repack alloc failed");
          uint8_t *nw = nw0 + wo, *ns = ns0 + wo;
          require_aligned(nw0, 256, "NVFP4 expert weights (allocation)"); require_aligned(ns0, 256, "NVFP4 expert scales (allocation)");
          require_aligned(nw, 16, "NVFP4 expert weights"); require_aligned(ns, 16, "NVFP4 expert scales");
          if (wo == 0) { require_aligned(nw, 256, "NVFP4 expert weights"); require_aligned(ns, 256, "NVFP4 expert scales"); }
          {  // expert quantisation simulation: XIK_E3SIM=bits (3|2), XIK_E3G=group (default 64), XIK_E3W=1 w13 /2 w2 /3 both, XIK_E3L=lo-hi layers, XIK_E3NC scale candidates, XIK_E3MAP=file (bytes [l][m][e] = bits 4|3|2 overrides), XIK_E3ERR=csv path
            static const int e3b = getenv("XIK_E3SIM") ? atoi(getenv("XIK_E3SIM")) : 0, e3g = getenv("XIK_E3G") ? atoi(getenv("XIK_E3G")) : 64;
            static const int e3w = getenv("XIK_E3W") ? atoi(getenv("XIK_E3W")) : 3, e3nc = getenv("XIK_E3NC") ? atoi(getenv("XIK_E3NC")) : 8;
            thread_local std::vector<uint8_t> e3map; thread_local bool e3loaded = false;
            if (!e3loaded) { e3loaded = true; if (getenv("XIK_E3MAP")) { FILE *f = fopen(getenv("XIK_E3MAP"), "rb"); if (!f) throw std::runtime_error("XIK_E3MAP"); e3map.resize(24 * 2 * NE); if (fread(e3map.data(), 1, e3map.size(), f) != e3map.size()) throw std::runtime_error("short XIK_E3MAP"); fclose(f); } }
            int lo = 0, hi = 99; if (getenv("XIK_E3L")) sscanf(getenv("XIK_E3L"), "%d-%d", &lo, &hi);
            if ((e3b || !e3map.empty()) && (e3w & (1 << m)) && l >= lo && l <= hi) {
              // MAP mode: per expert bits; uniform mode: all experts.  Run the kernel per bits class on the whole tensor, then restore other experts from a backup.
              size_t nw_b = (size_t)NE * rows * (K / 2), ns_b = (size_t)NE * rows * (K / 16);
              std::vector<uint8_t> bits_e(NE, (uint8_t)e3b);
              if (!e3map.empty()) for (int e = 0; e < NE; e++) bits_e[e] = e3map[((size_t)l * 2 + m) * NE + e];
              uint8_t *bw = nullptr, *bs2 = nullptr;
              if (!e3map.empty()) { bw = sycl::malloc_device<uint8_t>(nw_b, c->q.q); bs2 = sycl::malloc_device<uint8_t>(ns_b, c->q.q); c->q.memcpy(bw, wb.p, nw_b); c->q.memcpy(bs2, sb.p, ns_b); c->q.wait(); }
              float *derr = sycl::malloc_device<float>((size_t)NE * rows * 2, c->q.q);
              int done_bits = 0;
              for (int bt : {3, 2}) {
                bool any = false; for (int e = 0; e < NE; e++) if (bits_e[e] == bt) any = true;
                if (!any) continue; done_bits |= bt;
                k_e3sim(c, (uint8_t *)wb.p, (uint8_t *)sb.p, rows, K, e3g, bt, e3nc, derr); c->q.wait();
                if (!e3map.empty()) {  // keep only the experts of this class; others return to the backup (re-run overwrites in order: restore later)
                  std::vector<uint8_t> hm(NE); for (int e = 0; e < NE; e++) hm[e] = bits_e[e] == bt;
                  // copy this class's result to a side buffer by swapping: simple approach = process classes sequentially from the backup
                  uint8_t *tw = sycl::malloc_device<uint8_t>(nw_b, c->q.q), *ts2 = sycl::malloc_device<uint8_t>(ns_b, c->q.q);
                  c->q.memcpy(tw, wb.p, nw_b); c->q.memcpy(ts2, sb.p, ns_b); c->q.memcpy(wb.p, bw, nw_b); c->q.memcpy(sb.p, bs2, ns_b); c->q.wait();
                  // merge: wb/sb currently original; write class experts from tw/ts2 into the backup arrays (bw/bs2 hold the running merge)
                  for (int e = 0; e < NE; e++) if (hm[e]) { c->q.memcpy(bw + (size_t)e * rows * (K / 2), tw + (size_t)e * rows * (K / 2), (size_t)rows * (K / 2)); c->q.memcpy(bs2 + (size_t)e * rows * (K / 16), ts2 + (size_t)e * rows * (K / 16), (size_t)rows * (K / 16)); }
                  c->q.wait(); sycl::free(tw, c->q); sycl::free(ts2, c->q);
                }
              }
              if (!e3map.empty()) { c->q.memcpy(wb.p, bw, nw_b); c->q.memcpy(sb.p, bs2, ns_b); c->q.wait(); sycl::free(bw, c->q); sycl::free(bs2, c->q); }
              if (getenv("XIK_E3ERR")) {
                std::vector<float> he((size_t)NE * rows * 2); c->q.memcpy(he.data(), derr, he.size() * 4).wait();
                FILE *f = fopen(getenv("XIK_E3ERR"), "a");
                for (int e = 0; e < NE; e++) { double a = 0, b = 0; for (int r = 0; r < rows; r++) { a += he[2 * ((size_t)e * rows + r)]; b += he[2 * ((size_t)e * rows + r) + 1]; } fprintf(f, "%d,%d,%d,%d,%.6g\n", l, m, e, bits_e[e], b > 0 ? a / b : 0.0); }
                fclose(f);
              }
              sycl::free(derr, c->q);
              (void)done_bits;
            }
          }
          k_repack_fp4(c, (const uint8_t *)wb.p, nw, (const uint8_t *)sb.p, ns, rows, K);
          c->q.wait();
          sycl::free(wb.base ? wb.base : wb.p, c->q); sycl::free(sb.base ? sb.base : sb.p, c->q);
          wb.p = nw; sb.p = ns; wb.base = nw0; sb.base = ns0;
        }
      }
      w.w3_13 = g_w3sel[l][0]; w.w3_2 = g_w3sel[l][1];
      w.w3p = w.w3_13 && w.w3_2 && (!getenv("XIK_W3P") || atoi(getenv("XIK_W3P")) != 0);
      w.w13 = tp8(c, p + "mlp.experts.w13_weight");
      w.w13_s = tp8(c, p + "mlp.experts.w13_weight_scale");
      w.w2 = tp8(c, p + "mlp.experts.w2_weight");
      w.w2_s = tp8(c, p + "mlp.experts.w2_weight_scale");
      if (!is_mxfp8(l)) {
        w.w13_amax = tpf(c, p + "mlp.experts.w13_weight_amax");
        w.w2_amax = tpf(c, p + "mlp.experts.w2_weight_amax");
        w.w13_den = tpf(c, p + "mlp.experts.w13_weight_outer_scale_denominator");
        w.w2_den = tpf(c, p + "mlp.experts.w2_weight_outer_scale_denominator");
      }
    }
    // state
    int T = c->max_tokens;
    for (int s = 0; s < NSLOT; s++) {
      int layer = s < NLAYER ? s : CORE0 + (s - NLAYER) % NCORE;
      size_t cap = is_local(layer) ? RING : (size_t)c->max_ctx;
      c->kbf16 = !(getenv("XIK_KBF16") && atoi(getenv("XIK_KBF16")) == 0);  // default on (lossless, see docs/attention-vprefetch.md); XIK_KBF16=0 = fp32 K cache
      c->kcache[s] = c->kbf16 ? reinterpret_cast<float *>(dalloc<uint16_t>(c, cap * KVD)) : dalloc<float>(c, cap * KVD);
      c->vcache[s] = dalloc<float>(c, cap * KVD);
      for (int k = 0; k < 2; k++) c->convst[s][k] = dalloc<float>(c, 3 * (2 * KVD + 2 * D));
    }
    auto A = [&](size_t n) { return dalloc<float>(c, n); };
    c->stream = A((size_t)T * D);
    for (auto &b : c->pool) b = A((size_t)T * D);
    for (int j = 0; j < 3; j++) {
      c->pairb3[j] = A((size_t)T * 2 * D); c->hid3[j] = A((size_t)T * RANK);
      c->cg3[j] = A((size_t)T * D); c->cf3[j] = A((size_t)T * D);
    }
    for (auto &b : c->mix) b = A((size_t)T * D);
    for (auto &b : c->msg) b = A((size_t)T * D);
    for (auto &b : c->in) b = A((size_t)T * D);
    c->tmp0 = A((size_t)T * D * 2);
    c->tmp1 = A((size_t)T * D * 2);
    c->qb = A((size_t)T * QD);
    c->kb = A((size_t)T * KVD);
    c->vb = A((size_t)T * KVD);
    c->rb = A((size_t)T * RD);
    c->sinkb = A((size_t)T * NH);
    c->gateb = A((size_t)T * QD);
    c->dynk = A((size_t)T * 32);
    c->dynv = A((size_t)T * 32);
    c->attn_o = A((size_t)T * QD);
    c->ao2 = A((size_t)T * D);
    c->hid = A((size_t)T * RANK);
    c->pairb = A((size_t)T * 2 * D);
    c->gu = A((size_t)T * TOPK * 2 * FI);
    c->act = A((size_t)T * TOPK * FI);
    c->ypair = A((size_t)T * TOPK * D);
    c->gu_part = A((size_t)KSMAX * T * TOPK * 2 * FI);
    c->yp_part = A((size_t)KSMAX * T * TOPK * D);
    c->x16_in = dalloc<sycl::half>(c, (size_t)T * D);
    c->x16_act = dalloc<sycl::half>(c, (size_t)T * TOPK * FI);
    require_aligned(c->x16_in, 256, "x16_in"); require_aligned(c->x16_act, 256, "x16_act"); require_aligned(c->gu_part, 16, "gu_part"); require_aligned(c->yp_part, 16, "yp_part");
    c->rwt = A((size_t)T * TOPK);
    c->moe_o = A((size_t)T * D);
    c->convout = A((size_t)T * D);
    c->scr = A(8192);
    c->ahi = dalloc<int8_t>(c, (size_t)T * TOPK * 2304); c->alo = dalloc<uint8_t>(c, (size_t)T * TOPK * 2304); c->asx = dalloc<float>(c, (size_t)T * TOPK);
    c->ecnt = dalloc<int32_t>(c, NE); c->elist = dalloc<int32_t>(c, (size_t)NE * T); c->act_e = dalloc<int32_t>(c, NE); c->nact = dalloc<int32_t>(c, 4); c->desc = dalloc<int32_t>(c, (size_t)NE * 16);
    c->cap = A((size_t)CAPR * 4 * D);
    for (int sl = 0; sl < NSLOT; sl++) {
      c->sv_k[sl] = A((size_t)T * KVD); c->sv_v[sl] = A((size_t)T * KVD);
      c->sv_a[sl] = A((size_t)T * D); c->sv_m[sl] = A((size_t)T * D);
    }
    c->logits = A((size_t)T * VOCAB);
    c->ridx = dalloc<int32_t>(c, (size_t)T * TOPK);
    c->ids_d = dalloc<int32_t>(c, T + 8);
    c->dparams = c->ids_d + T;
    c->am_d = dalloc<int32_t>(c, T);
    c->trace_dev = A((size_t)NSLOT * T * D);
    init_drafter(c);
    // int4 head is the head format of the approximate (FP8) mode: XIK_HEAD_FP8=1 now selects it; XIK_HEAD_W4=0 keeps the FP8 head, XIK_HEAD_W4=64 forces it
    const int head_w4 = getenv("XIK_HEAD_W4") ? atoi(getenv("XIK_HEAD_W4")) : (getenv("XIK_HEAD_FP8") ? 64 : 0);
    if (head_w4 == 64) {  // int4 head: quantise the bf16 checkpoint weights (group 64, symmetric, squared-error scale search)
      auto it = c->tensors.find("model.llm.unembed.weight");
      if (it == c->tensors.end()) throw std::runtime_error("unembed missing");
      c->head_w4 = (uint32_t *)alloc_expert(c, (size_t)VOCAB * D / 2 + 64);
      c->head_s4 = (uint16_t *)alloc_expert(c, (size_t)VOCAB / 16 * (D / 64) * 32 + 64);
      require_aligned(c->head_w4, 256, "int4 head weights");
      float *dh = nullptr;
      if (getenv("XIK_ACT_STATS_FILE") && getenv("XIK_HEAD_W4_OBJ") && atoi(getenv("XIK_HEAD_W4_OBJ")) == 2) {  // activation-weighted error: needs the statistics file written by XIK_ACT_STATS runs
        FILE *f = fopen(getenv("XIK_ACT_STATS_FILE"), "rb"); const int Ks[4] = {D, D, D, QD}; if (!f) throw std::runtime_error("cannot open XIK_ACT_STATS_FILE");
        size_t skip = 0; for (int l = 0; l < 24; l++) for (int k = 0; k < 4; k++) skip += 4 + (size_t)Ks[k] * 4;
        fseek(f, (long)skip, SEEK_SET); float n = 1; std::vector<float> hv(D); if (fread(&n, 4, 1, f) != 1 || fread(hv.data(), 4, D, f) != (size_t)D) throw std::runtime_error("short stats file"); fclose(f);
        for (auto &v : hv) v /= std::max(n, 1.f);
        dh = sycl::malloc_device<float>(D, c->q.q); c->q.memcpy(dh, hv.data(), D * 4).wait();
      }
      k_w4pack(c, (const uint16_t *)it->second.p, VOCAB, D, getenv("XIK_HEAD_W4_OBJ") ? std::min(1, atoi(getenv("XIK_HEAD_W4_OBJ"))) : 1, dh, c->head_w4, c->head_s4);
      c->q.wait(); if (dh) sycl::free(dh, c->q);
      sycl::free(it->second.p, c->q); it->second.p = nullptr; it->second.bytes = 0;
      c->unembed = nullptr;
    } else {
      repack("model.llm.unembed.weight", VOCAB, D);
      c->unembed = tp16(c, "model.llm.unembed.weight");
    }
    c->q.wait();
    devinfo_report(c);
    return 0;
  } catch (std::exception &e) {
    g_err = e.what();
    return 1;
  }
}

static void xik_reset_impl(xik_ctx *c) {
  be_print();
  if (be_log()) { fprintf(g_plog, "R\n"); fflush(g_plog); }
  c->pos = 0;
  c->dpos = 0;
  c->cap_pos = c->ing_pos = 0;
  // KV needs no clearing (positions are tracked); conv history must be zero.
  for (int s = 0; s < NSLOT; s++) {
    c->cpar[s] = 0;
    for (int k = 0; k < 2; k++) c->q.memset(c->convst[s][k], 0, 3 * (2 * KVD + 2 * D) * 4);
  }
  c->q.wait();
}
int xik_pos(xik_ctx *c) { return c->pos; }
void xik_trace(xik_ctx *c, float *buf) { c->trace_host = buf; }
void xik_prof_enable(xik_ctx *c, int on) { c->prof = on; memset(c->prof_us, 0, sizeof(c->prof_us)); }
void xik_prof_get(xik_ctx *c, double *us) { memcpy(us, c->prof_us, sizeof(c->prof_us)); }

}  // extern "C"

// ------------------------------------------------------------ forward pass
namespace {

// prof phase ids
enum { P_MIX = 0, P_NORM, P_GEMV_ATTN, P_KV, P_ATTN, P_WO, P_CONV, P_MOE_ROUTE, P_MOE_W13, P_MOE_W2, P_LOOP, P_HEAD, P_MISC };

void k_capture(xik_ctx *c, const float *src, int idx, int T) {
  float *dst = c->cap;
  const int32_t *dpp = c->dparams;
  c->q.parallel_for(range<1>((size_t)T * D), [=](id<1> i) {
    size_t t = i[0] / D;
    int d = (int)(i[0] % D);
    size_t row = (size_t)((dpp[1] + (int)t) % CAPR);
    dst[(row * 4 + idx) * D + d] = src[i[0]];
  });
}

// state' = last 3 of [old state ; first n rows of the saved chunk inputs], all four streams of one slot
void k_commit_slot(xik_ctx *c, int slot, int n) {
  int par = c->cpar[slot];
  const float *old = c->convst[slot][par];
  float *nw = c->convst[slot][1 - par];
  const float *xk = c->sv_k[slot], *xv = c->sv_v[slot], *xa = c->sv_a[slot], *xm = c->sv_m[slot];
  c->q.parallel_for(range<1>((size_t)3 * (2 * KVD + 2 * D)), [=](id<1> id) {
    size_t i = id[0];
    int stream, C;
    const float *x;
    size_t base;
    if (i < (size_t)3 * KVD) { stream = 0; C = KVD; x = xk; base = 0; }
    else if (i < (size_t)6 * KVD) { stream = 1; C = KVD; x = xv; base = (size_t)3 * KVD; }
    else if (i < (size_t)6 * KVD + 3 * D) { stream = 2; C = D; x = xa; base = (size_t)6 * KVD; }
    else { stream = 3; C = D; x = xm; base = (size_t)6 * KVD + 3 * D; }
    (void)stream;
    size_t j = i - base;
    int s = (int)(j / C), ch = (int)(j % C);
    int src = n - 3 + s;
    nw[i] = src >= 0 ? x[(size_t)src * C + ch] : old[base + (size_t)(n + s) * C + ch];
  });
  c->cpar[slot] = 1 - par;
}

// ============================================================ DSpark drafter
// 3-layer block drafter (diffusion-style): the anchor token plus 7 mask positions are processed
// bidirectionally against a cache of target-hidden-state keys, then an RNN "markov" head picks the 7 tokens
// one after the other. Follows inkling2_dspark (MLX) semantics; bf16 rounding at the same places.
constexpr int DNL = 3, DFF = 9216, DRANK = 256, DB = 8, DCNT = 7;
constexpr float ROPE_BASE = 1000000.0f;
inline bool d_local(int i) { return i == 0 || i == 2; }

// out[t] = rbf(rms_w( sum_j alpha[j] * rbf(cap[t][j]) , w ))
void d_mix(xik_ctx *c, const float *cap, int n, const float *alpha, const uint16_t *w, float *out) {
  c->q.parallel_for(nd_range<1>((size_t)n * 256, 256), [=](nd_item<1> it) {
    int t = it.get_group(0), l = it.get_local_id(0);
    float v[9], ss = 0.f;
    for (int i = 0; i < 9; i++) {
      float a = 0.f;
      for (int j = 0; j < 4; j++) a += rbf(cap[((size_t)t * 4 + j) * D + l + i * 256]) * alpha[j];
      v[i] = a;
      ss += a * a;
    }
    ss = reduce_over_group(it.get_group(), ss, plus<float>());
    float inv = sycl::rsqrt(ss / D + EPS);
    for (int i = 0; i < 9; i++) out[(size_t)t * D + l + i * 256] = rbf(v[i] * inv * bf2f(w[l + i * 256]));
  });
}

// per (token, head): optional RMS norm (weight w), optional RoPE (non-traditional, pairs i / i+64), write to dst.
// cache: dst token slot = ring ? pos % ring : pos ; otherwise slot = t.
void d_head_prep(xik_ctx *c, const float *src, int nheads, const uint16_t *w, bool rope, int pos0, int n, float *dst,
                 int ring, bool cache) {
  c->q.parallel_for(nd_range<1>((size_t)n * nheads * 64, 64), [=](nd_item<1> it) {
    int idx = it.get_group(0), l = it.get_local_id(0);
    int t = idx / nheads, h = idx % nheads;
    const float *sp = src + (size_t)t * nheads * HD + h * HD;
    float a = sp[l], b = sp[l + 64];
    if (w) {
      float ss = reduce_over_group(it.get_group(), a * a + b * b, plus<float>());
      float inv = sycl::rsqrt(ss / HD + EPS);
      a = rbf(a * inv * bf2f(w[l]));
      b = rbf(b * inv * bf2f(w[l + 64]));
    }
    if (rope) {
      float ang = (float)(pos0 + t) * sycl::exp(-sycl::log(ROPE_BASE) * (float)l / 64.0f);
      float cs = sycl::cos(ang), sn = sycl::sin(ang);
      float o1 = a * cs - b * sn, o2 = a * sn + b * cs;
      a = rbf(o1);
      b = rbf(o2);
    }
    size_t slot = cache ? (size_t)(ring ? (pos0 + t) % ring : (pos0 + t)) : (size_t)t;
    float *dp = dst + slot * nheads * HD + h * HD;
    dp[l] = a;
    dp[l + 64] = b;
  });
}

// block attention: 8 queries x 24 heads, keys = cached context (window for local layers) + all 8 block keys.
void d_attn_old(xik_ctx *c, int li, const float *q, const float *kb, const float *vb, float *out);
void d_attn(xik_ctx *c, int li, const float *q, const float *kb, const float *vb, float *out);
void d_attn_old(xik_ctx *c, int li, const float *q, const float *kb, const float *vb, float *out) {
  bool local = d_local(li);
  int dpos = c->dpos;
  int lo = local ? std::max(0, dpos - WIN) : 0;
  int nctx = dpos - lo;
  const float *kc = c->dkc[li], *vc = c->dvc[li];
  int maxk = (local ? WIN : c->max_ctx) + DB;
  const float scale = 1.0f / sycl::sqrt((float)HD);
  c->q.submit([&](handler &h) {
    local_accessor<float, 1> lg(range<1>(maxk), h);
    local_accessor<float, 1> qs(range<1>(HD), h);
    h.parallel_for(nd_range<1>((size_t)DB * NH * HD, HD), [=](nd_item<1> it) {
      int idx = it.get_group(0), tid = it.get_local_id(0);
      int r = idx / NH, hh = idx % NH, kvh = hh / (NH / NKV);
      auto g = it.get_group();
      qs[tid] = q[(size_t)r * QD + hh * HD + tid];
      group_barrier(g);
      int nk = nctx + DB;
      float mx = -3.0e38f;
      for (int j = tid; j < nk; j += HD) {
        const float *kr;
        if (j < nctx) {
          int p = lo + j;
          kr = kc + (size_t)(local ? p % RING : p) * KVD + kvh * HD;
        } else {
          kr = kb + (size_t)(j - nctx) * KVD + kvh * HD;
        }
        float sacc = 0.f;
        for (int d = 0; d < HD; d += 4) {
          vec<float, 4> kk = *reinterpret_cast<const vec<float, 4> *>(kr + d);
          sacc += qs[d] * kk[0] + qs[d + 1] * kk[1] + qs[d + 2] * kk[2] + qs[d + 3] * kk[3];
        }
        sacc *= scale;
        lg[j] = sacc;
        mx = sycl::fmax(mx, sacc);
      }
      mx = reduce_over_group(g, mx, maximum<float>());
      float den = 0.f;
      for (int j = tid; j < nk; j += HD) {
        float e = sycl::exp(lg[j] - mx);
        lg[j] = e;
        den += e;
      }
      den = reduce_over_group(g, den, plus<float>());
      group_barrier(g);
      float o = 0.f;
      for (int j = 0; j < nk; j++) {
        const float *vr;
        if (j < nctx) {
          int p = lo + j;
          vr = vc + (size_t)(local ? p % RING : p) * KVD + kvh * HD;
        } else {
          vr = vb + (size_t)(j - nctx) * KVD + kvh * HD;
        }
        o += lg[j] * vr[tid];
      }
      out[(size_t)r * QD + hh * HD + tid] = rbf(o / den);
    });
  });
}

// Drafter attention with the K / V rows shared by RB query rows (all DB rows of a block attend the same keys): work-group = (row block, head), 128 threads.
// Per (row, head) the operations are those of d_attn: the same left-to-right score chain per 4 dims, the same per-thread partial sums and group
// reductions of the softmax, the same ascending PV sum, so the drafts are bit-identical; only the K / V loads are shared.
template <int RB>
void d_attn_rb(xik_ctx *c, int li, const float *q, const float *kb, const float *vb, float *out) {
  const bool local = d_local(li);
  const int dpos = c->dpos;
  const int lo = local ? std::max(0, dpos - WIN) : 0;
  const int nctx = dpos - lo;
  const float *kc = c->dkc[li], *vc = c->dvc[li];
  const int nk = nctx + DB;
  const float scale = 1.0f / sycl::sqrt((float)HD);
  c->q.submit([&](handler &h) {
    local_accessor<float, 1> lg(range<1>((size_t)RB * nk), h);
    local_accessor<float, 1> qs(range<1>(RB * HD), h);
    h.parallel_for(nd_range<1>((size_t)(DB / RB) * NH * HD, HD), [=](nd_item<1> it) {
      const int idx = it.get_group(0), tid = it.get_local_id(0);
      const int rbk = idx / NH, hh = idx % NH, kvh = hh / (NH / NKV);
      const int r0 = rbk * RB;
      auto g = it.get_group();
#pragma unroll
      for (int rr = 0; rr < RB; rr++) qs[rr * HD + tid] = q[(size_t)(r0 + rr) * QD + hh * HD + tid];
      group_barrier(g);
      float mx[RB];
#pragma unroll
      for (int rr = 0; rr < RB; rr++) mx[rr] = -3.0e38f;
      for (int j = tid; j < nk; j += HD) {
        const float *kr;
        if (j < nctx) { int p = lo + j; kr = kc + (size_t)(local ? p % RING : p) * KVD + kvh * HD; }
        else kr = kb + (size_t)(j - nctx) * KVD + kvh * HD;
        float sacc[RB];
#pragma unroll
        for (int rr = 0; rr < RB; rr++) sacc[rr] = 0.f;
        for (int d = 0; d < HD; d += 4) {
          vec<float, 4> kk = *reinterpret_cast<const vec<float, 4> *>(kr + d);
#pragma unroll
          for (int rr = 0; rr < RB; rr++) sacc[rr] += qs[rr * HD + d] * kk[0] + qs[rr * HD + d + 1] * kk[1] + qs[rr * HD + d + 2] * kk[2] + qs[rr * HD + d + 3] * kk[3];
        }
#pragma unroll
        for (int rr = 0; rr < RB; rr++) { sacc[rr] *= scale; lg[rr * nk + j] = sacc[rr]; mx[rr] = sycl::fmax(mx[rr], sacc[rr]); }
      }
      float den[RB];
#pragma unroll
      for (int rr = 0; rr < RB; rr++) {
        const float m = reduce_over_group(g, mx[rr], maximum<float>());
        mx[rr] = m;
        float dn = 0.f;
        for (int j = tid; j < nk; j += HD) { float e = sycl::exp(lg[rr * nk + j] - m); lg[rr * nk + j] = e; dn += e; }
        den[rr] = reduce_over_group(g, dn, plus<float>());
      }
      group_barrier(g);
      float o[RB];
#pragma unroll
      for (int rr = 0; rr < RB; rr++) o[rr] = 0.f;
      auto vrow = [&](int j) -> const float * {
        if (j < nctx) { int p = lo + j; return vc + (size_t)(local ? p % RING : p) * KVD + kvh * HD; }
        return vb + (size_t)(j - nctx) * KVD + kvh * HD;
      };
      int j = 0;
      for (; j + 8 <= nk; j += 8) {  // the 8 V loads are issued together; the sums keep the ascending-j order
        float vv[8];
#pragma unroll
        for (int u = 0; u < 8; u++) vv[u] = vrow(j + u)[tid];
#pragma unroll
        for (int u = 0; u < 8; u++)
#pragma unroll
          for (int rr = 0; rr < RB; rr++) o[rr] += lg[rr * nk + j + u] * vv[u];
      }
      for (; j < nk; j++) {
        const float v = vrow(j)[tid];
#pragma unroll
        for (int rr = 0; rr < RB; rr++) o[rr] += lg[rr * nk + j] * v;
      }
#pragma unroll
      for (int rr = 0; rr < RB; rr++) out[(size_t)(r0 + rr) * QD + hh * HD + tid] = rbf(o[rr] / den[rr]);
    });
  });
}

void d_attn(xik_ctx *c, int li, const float *q, const float *kb, const float *vb, float *out) {
  static const int rbe = getenv("XIK_DATTN_RB") ? atoi(getenv("XIK_DATTN_RB")) : 8;  // rows per work-group of the shared-load drafter attention (bit-identical to d_attn_old; 0 = d_attn_old)
  if (rbe > 0) {
    const bool local = d_local(li);
    const int nk = (local ? std::min(WIN, c->dpos) : c->dpos) + DB;
    int rb = std::min(rbe, DB);
    while (rb > 1 && (size_t)rb * nk * 4 > 88 * 1024) rb /= 2;
    if (rb >= 8) return d_attn_rb<8>(c, li, q, kb, vb, out);
    if (rb >= 4) return d_attn_rb<4>(c, li, q, kb, vb, out);
    if (rb >= 2) return d_attn_rb<2>(c, li, q, kb, vb, out);
  }
  d_attn_old(c, li, q, kb, vb, out);
}
// sum = (first ? x : x + res); res = rbf(sum)
void d_addres(xik_ctx *c, const float *x, float *res, float *sum, bool first, size_t n) {
  c->q.parallel_for(range<1>(n), [=](id<1> i) {
    float v = first ? x[i[0]] : x[i[0]] + res[i[0]];
    sum[i[0]] = v;
    res[i[0]] = rbf(v);
  });
}
void d_silu_mul(xik_ctx *c, const float *g, const float *u, float *act, size_t n) {
  c->q.parallel_for(range<1>(n), [=](id<1> i) { act[i[0]] = rbf(g[i[0]] * sigmoidf(g[i[0]]) * u[i[0]]); });
}
void d_mask_rows(xik_ctx *c) {
  float *dx = c->dx;
  const uint16_t *m = c->d_mask;
  c->q.parallel_for(range<1>((size_t)(DB - 1) * D), [=](id<1> i) { dx[D + i[0]] = bf2f(m[i[0] % D]); });
}
void d_mk_in(xik_ctx *c) {
  float *in = c->dmkin;
  const float *xf = c->dxf, *fr = c->dfrnn;
  c->q.parallel_for(range<1>((size_t)DCNT * 2 * D), [=](id<1> i) {
    size_t r = i[0] / (2 * D);
    int k = (int)(i[0] % (2 * D));
    in[r * 2 * D + k] = k < D ? xf[(r + 1) * D + k] : fr[k - D];
  });
}
// RNN step: raw = rbf(W[:, :512] @ [state; w1[prev]] + ctx[i] + b); state' ; latent
void d_mk_state(xik_ctx *c, int i, int32_t anchor_tok_dev_idx) {
  const uint16_t *rw = c->mk_rw, *rb = c->mk_rb, *w1 = c->mk_w1;
  const float *ctxv = c->dmkctx + (size_t)i * 768;
  float *st = c->dmkst, *raw = c->dmkraw, *lat = c->dmklat;
  const int32_t *prevp = c->dtok + (i == 0 ? DCNT : i - 1);
  (void)anchor_tok_dev_idx;
  c->q.submit([&](handler &h) {
    h.parallel_for(nd_range<1>(768, 768), [=](nd_item<1> it) {
      int o = it.get_local_id(0);
      auto g = it.get_group();
      int prev = prevp[0];
      float acc = 0.f;
      const uint16_t *row = rw + (size_t)o * 5120;
      const uint16_t *wp = w1 + (size_t)prev * DRANK;
      // 16-byte vector loads (8 bf16 / 8 floats at a time); the products are added in the same ascending-k order as the scalar loops
      for (int k = 0; k < DRANK; k += 8) {
        vec<uint16_t, 8> wv = *reinterpret_cast<const vec<uint16_t, 8> *>(row + k);
        vec<float, 8> sv = *reinterpret_cast<const vec<float, 8> *>(st + k);
#pragma unroll
        for (int e = 0; e < 8; e++) acc += bf2f(wv[e]) * sv[e];
      }
      for (int k = 0; k < DRANK; k += 8) {
        vec<uint16_t, 8> wv = *reinterpret_cast<const vec<uint16_t, 8> *>(row + DRANK + k);
        vec<uint16_t, 8> pv = *reinterpret_cast<const vec<uint16_t, 8> *>(wp + k);
#pragma unroll
        for (int e = 0; e < 8; e++) acc += bf2f(wv[e]) * bf2f(pv[e]);
      }
      raw[o] = rbf(acc + ctxv[o] + bf2f(rb[o]));
      group_barrier(g);
      if (o < DRANK) {
        float gt = rbf(sigmoidf(raw[o])), cd = rbf(sycl::tanh(raw[DRANK + o]));
        st[o] = rbf(rbf(gt * st[o]) + rbf((1.f - gt) * cd));
        lat[o] = rbf(sycl::tanh(raw[2 * DRANK + o]));
      }
    });
  });
}
// logits[v] = softcap(rbf(base[i][v] + rbf(foldB[v] + latent . foldW[v])))
void d_mk_logits(xik_ctx *c, int i) {
  const uint16_t *fw = c->foldW, *fb = c->foldB;
  const float *lat = c->dmklat, *base = c->dbase + (size_t)i * VOCAB;
  float *lg = c->dlg;
  int nsg = VOCAB / 4, wg = 128;
  int nwg = (nsg * 16 + wg - 1) / wg;
  c->q.parallel_for(nd_range<1>((size_t)nwg * wg, wg), [=](nd_item<1> it) SUBGROUP16 {
    auto sg = it.get_sub_group();
    int lane = sg.get_local_linear_id();
    int gsg = (int)(it.get_global_linear_id() / 16);
    if (gsg >= nsg) return;
    int row0 = gsg * 4;
    float acc[4] = {0, 0, 0, 0};
    for (int k8 = lane; k8 < DRANK / 8; k8 += 16) {
      float xv[8];
      for (int e = 0; e < 8; e++) xv[e] = lat[k8 * 8 + e];
      for (int r = 0; r < 4; r++) {
        vec<uint32_t, 4> w = *reinterpret_cast<const vec<uint32_t, 4> *>(fw + (size_t)(row0 + r) * DRANK + k8 * 8);
        for (int e = 0; e < 4; e++) {
          acc[r] += sycl::bit_cast<float>(w[e] << 16) * xv[2 * e] + sycl::bit_cast<float>(w[e] & 0xFFFF0000u) * xv[2 * e + 1];
        }
      }
    }
    for (int r = 0; r < 4; r++) {
      float sm = reduce_over_group(sg, acc[r], plus<float>());
      if (lane == 0) {
        float bias = rbf(bf2f(fb[row0 + r]) + sm);
        float l = rbf(base[row0 + r] + bias);
        lg[row0 + r] = rbf(FINAL_CAP * sycl::tanh(l / FINAL_CAP));
      }
    }
  });
}
// XIK_MKQ=1: draft-head logits from int8 fold weights (per-row scale): half the bytes of the bf16 matrix that is re-read at each of the 7 sequential draft steps.  Drafts only: the target verification is unchanged.
static bool mkq_on() { static const bool v = !getenv("XIK_MKQ") || atoi(getenv("XIK_MKQ")) != 0; return v; }
void d_mk_quant(xik_ctx *c) {
  const uint16_t *fw = c->foldW; int8_t *q8 = c->foldW8; float *sc = c->foldS;
  c->q.parallel_for(range<1>((size_t)VOCAB), [=](id<1> id) {
    const int r = (int)id[0];
    float amax = 0.f;
    for (int k = 0; k < DRANK; k++) amax = sycl::fmax(amax, sycl::fabs(bf2f(fw[(size_t)r * DRANK + k])));
    const float s = amax > 0.f ? amax / 127.f : 1.f, inv = amax > 0.f ? 127.f / amax : 0.f;
    sc[r] = s;
    for (int k = 0; k < DRANK; k++) q8[(size_t)r * DRANK + k] = (int8_t)sycl::rint(bf2f(fw[(size_t)r * DRANK + k]) * inv);
  });
}
void d_mk_logits8(xik_ctx *c, int i) {
  const int8_t *fw = c->foldW8; const float *fs = c->foldS; const uint16_t *fb = c->foldB;
  const float *lat = c->dmklat, *base = c->dbase + (size_t)i * VOCAB;
  float *lg = c->dlg;
  int nsg = VOCAB / 4, wg = 128;
  int nwg = (nsg * 16 + wg - 1) / wg;
  c->q.parallel_for(nd_range<1>((size_t)nwg * wg, wg), [=](nd_item<1> it) SUBGROUP16 {
    auto sg = it.get_sub_group();
    int lane = sg.get_local_linear_id();
    int gsg = (int)(it.get_global_linear_id() / 16);
    if (gsg >= nsg) return;
    int row0 = gsg * 4;
    float acc[4] = {0, 0, 0, 0};
    for (int k16 = lane; k16 < DRANK / 16; k16 += 16) {
      float xv[16];
      for (int e = 0; e < 16; e++) xv[e] = lat[k16 * 16 + e];
      for (int r = 0; r < 4; r++) {
        vec<uint32_t, 4> w = *reinterpret_cast<const vec<uint32_t, 4> *>(fw + (size_t)(row0 + r) * DRANK + k16 * 16);
        for (int e = 0; e < 4; e++)
          for (int b = 0; b < 4; b++) acc[r] += (float)(int8_t)((w[e] >> (8 * b)) & 0xFF) * xv[4 * e + b];
      }
    }
    for (int r = 0; r < 4; r++) {
      float sm = reduce_over_group(sg, acc[r], plus<float>()) * fs[row0 + r];
      if (lane == 0) {
        float bias = rbf(bf2f(fb[row0 + r]) + sm);
        float l = rbf(base[row0 + r] + bias);
        lg[row0 + r] = rbf(FINAL_CAP * sycl::tanh(l / FINAL_CAP));
      }
    }
  });
}
// two-stage parallel argmax of dlg (lowest index among ties, as d_argmax); also the softmax probability of the top token
// (drafter confidence, dconf[i]: used by the scheduler to choose the verified draft length; the token choice is unchanged)
void d_argmax2(xik_ctx *c, int i) {
  const float *lg = c->dlg; int32_t *out = c->dtok + i; float *conf = c->dconf + i;
  float *pv = c->argv_; int32_t *pi = c->argi_;
  constexpr int NW = 64, WGS = 256;
  c->q.parallel_for(nd_range<1>((size_t)NW * WGS, WGS), [=](nd_item<1> it) {
    int w = it.get_group(0), l = it.get_local_id(0);
    auto g = it.get_group();
    float best = -3.0e38f; int bi = VOCAB_U;
    for (int k = w * WGS + l; k < VOCAB_U; k += NW * WGS)
      if (lg[k] > best) { best = lg[k]; bi = k; }
    float m = reduce_over_group(g, best, maximum<float>());
    int cand = (best == m) ? bi : VOCAB_U;
    int idx = reduce_over_group(g, cand, minimum<int>());
    float se = 0.f;
    for (int k = w * WGS + l; k < VOCAB_U; k += NW * WGS) se += sycl::exp(lg[k] - m);
    se = reduce_over_group(g, se, plus<float>());
    if (l == 0) { pv[w] = m; pi[w] = idx; pv[NW + w] = se; }
  });
  c->q.parallel_for(nd_range<1>(NW, NW), [=](nd_item<1> it) {
    int l = it.get_local_id(0);
    auto g = it.get_group();
    float v = pv[l]; int k = pi[l];
    float m = reduce_over_group(g, v, maximum<float>());
    int cand = (v == m) ? k : VOCAB_U;
    int idx = reduce_over_group(g, cand, minimum<int>());
    float s = reduce_over_group(g, pv[NW + l] * sycl::exp(v - m), plus<float>());
    if (l == 0) { out[0] = idx; conf[0] = 1.f / s; }
  });
}
void d_argmax(xik_ctx *c, int i) {
  const float *lg = c->dlg;
  int32_t *out = c->dtok + i;
  c->q.parallel_for(nd_range<1>(1024, 1024), [=](nd_item<1> it) {
    int l = it.get_local_id(0);
    auto g = it.get_group();
    float best = -3.0e38f;
    int bi = VOCAB_U;
    for (int k = l; k < VOCAB_U; k += 1024)
      if (lg[k] > best) { best = lg[k]; bi = k; }
    float m = reduce_over_group(g, best, maximum<float>());
    int cand = (best == m) ? bi : VOCAB_U;
    int idx = reduce_over_group(g, cand, minimum<int>());
    if (l == 0) out[0] = idx;
  });
}
// fold = unembed @ hidden_out.weight (bf16, fp32 accumulate), once at load
void d_fold(xik_ctx *c) {
  const uint16_t *U = c->unembed, *hw = c->mk_hw, *hb = c->mk_hb;
  uint16_t *fw = c->foldW, *fbias = c->foldB;
  c->q.parallel_for(range<1>((size_t)VOCAB * DRANK), [=](id<1> id) {
    size_t v = id[0] / DRANK;
    int r = (int)(id[0] % DRANK);
    float acc = 0.f;
    const uint16_t *ur = U + v * D;
    for (int d = 0; d < D; d++) acc += bf2f(ur[d]) * bf2f(hw[(size_t)d * DRANK + r]);
    uint32_t u = sycl::bit_cast<uint32_t>(acc);
    u += 0x7FFFu + ((u >> 16) & 1u);
    fw[id[0]] = (uint16_t)(u >> 16);
  });
  c->q.parallel_for(range<1>((size_t)VOCAB), [=](id<1> id) {
    float acc = 0.f;
    const uint16_t *ur = U + id[0] * D;
    for (int d = 0; d < D; d++) acc += bf2f(ur[d]) * bf2f(hb[d]);
    uint32_t u = sycl::bit_cast<uint32_t>(acc);
    u += 0x7FFFu + ((u >> 16) & 1u);
    fbias[id[0]] = (uint16_t)(u >> 16);
  });
}

void init_drafter(xik_ctx *c) {
  auto tp = [&](const std::string &n) { return (const uint16_t *)c->tensors.at(n).p; };
    if (c->tensors.count("mtp.fuse_weight")) {
      auto M = [&](const std::string &n) { return tp("mtp." + n); };
      c->d_fuse = M("fuse_weight"); c->d_norm = M("norm.weight"); c->d_mask = M("mask_embed");
      c->mk_dfl = M("markov_head.dflare_norm.weight"); c->mk_hw = M("markov_head.hidden_out.weight");
      c->mk_hb = M("markov_head.hidden_out.bias"); c->mk_w1 = M("markov_head.markov_w1.weight");
      c->mk_rw = M("markov_head.rnn_proj.weight"); c->mk_rb = M("markov_head.rnn_proj.bias");
      for (int i = 0; i < DNL; i++) {
        std::string p = "layers." + std::to_string(i) + ".";
        auto &d = c->dl[i];
        d.inln = M(p + "input_layernorm.weight"); d.postln = M(p + "post_attention_layernorm.weight"); d.dfl = M(p + "dflare_norm.weight");
        d.qp = M(p + "self_attn.q_proj.weight"); d.kp = M(p + "self_attn.k_proj.weight"); d.vp = M(p + "self_attn.v_proj.weight");
        d.kpc = M(p + "self_attn.k_proj_ctx.weight"); d.vpc = M(p + "self_attn.v_proj_ctx.weight"); d.op = M(p + "self_attn.o_proj.weight");
        d.qn = M(p + "self_attn.q_norm.weight"); d.kn = M(p + "self_attn.k_norm.weight"); d.knc = M(p + "self_attn.k_norm_ctx.weight");
        d.gp = M(p + "mlp.gate_proj.weight"); d.up = M(p + "mlp.up_proj.weight"); d.dp = M(p + "mlp.down_proj.weight");
        size_t cap = d_local(i) ? RING : (size_t)c->max_ctx;
        c->dkc[i] = dalloc<float>(c, cap * KVD);
        c->dvc[i] = dalloc<float>(c, cap * KVD);
      }
      {  // alpha = bf16(softmax(fuse_weight rows))
        uint16_t fw[16];
        c->q.memcpy(fw, c->d_fuse, 32).wait();
        float al[16];
        for (int r = 0; r < 4; r++) {
          float mx = -1e30f, e[4], sum = 0;
          for (int j = 0; j < 4; j++) { uint32_t u = (uint32_t)fw[r * 4 + j] << 16; float f; memcpy(&f, &u, 4); e[j] = f; mx = std::max(mx, f); }
          for (int j = 0; j < 4; j++) { e[j] = sycl::exp(e[j] - mx); sum += e[j]; }
          for (int j = 0; j < 4; j++) {
            float a = e[j] / sum; uint32_t u; memcpy(&u, &a, 4); u += 0x7FFF + ((u >> 16) & 1); u &= 0xFFFF0000u; memcpy(&a, &u, 4);
            al[r * 4 + j] = a;
          }
        }
        c->d_alpha = dalloc<float>(c, 16);
        c->q.memcpy(c->d_alpha, al, 64).wait();
      }
      c->foldW = dalloc<uint16_t>(c, (size_t)VOCAB * DRANK);
      c->foldB = dalloc<uint16_t>(c, VOCAB);
      d_fold(c);
      if (mkq_on()) {
        c->foldW8 = dalloc<int8_t>(c, (size_t)VOCAB * DRANK); c->foldS = dalloc<float>(c, VOCAB); c->argv_ = dalloc<float>(c, 128); c->argi_ = dalloc<int32_t>(c, 64); c->dconf = dalloc<float>(c, 8);
        d_mk_quant(c); c->q.wait();
      }
      auto A2 = [&](size_t n) { return dalloc<float>(c, n); };
      size_t TT = (size_t)std::max(c->max_tokens, DB);
      c->dx = A2(DB * D); c->dres = A2(DB * D); c->dsum = A2(DB * D); c->dnorm = A2(DB * D);
      c->dq = A2(DB * QD); c->dk = A2(DB * KVD); c->dv = A2(DB * KVD); c->dat = A2(DB * QD); c->dtmp = A2(DB * D);
      c->dg = A2(DB * DFF); c->du = A2(DB * DFF); c->dact = A2(DB * DFF);
      c->dctxn = A2(TT * D); c->dkctx = A2(TT * KVD); c->dvctx = A2(TT * KVD);
      c->dbase = A2((size_t)DCNT * VOCAB); c->dxf = A2(DB * D);
      c->dmkin = A2(DCNT * 2 * D); c->dmkctx = A2(DCNT * 768); c->dmkst = A2(DRANK); c->dmkraw = A2(768); c->dmklat = A2(DRANK);
      c->dlg = A2(VOCAB); c->dfrnn = A2(D);
      c->dtok = dalloc<int32_t>(c, 16);
      c->has_dr = true;
      c->q.wait();
    }
}

struct Fwd {
  float *blk[4] = {nullptr, nullptr, nullptr, nullptr};
  int nb = 0;
  float *cur = nullptr;
  float *bank[2] = {nullptr, nullptr};
  std::vector<float *> freel;
  float *pop() { float *p = freel.back(); freel.pop_back(); return p; }
};

// ---------------------------------------------------------------------------------------------------------------------------------
// Fused ESIMD controller tail (T == 1): gain/forget GEMV (same DPAS recipe and summation order as dgemm_t, K = RANK = 64) + tanh + blend + rms norm
// in one launch with one software grid barrier.  Phase 1: every thread owns two 16-row blocks, computes gain g and forget f of its channels exactly as the
// GEMV kernel does, forms v = (1 - tanh f) * dest + tanh g * msg and stores v.  Barrier.  Phase 2: every thread recomputes the sum of squares over all
// 2304 channels in exactly the order of reduce_over_group (per work-item 9 values ascending, then halving trees over a sub-group of 32 and over the 8
// sub-groups -- verified bit for bit by --test-ctl) and writes rbf(v * rsqrt(ss/D + eps) * w).  tanh is the only part that is not bit-identical:
// XIK_CTL_TANH selects the variant (0 = exp/inv short sequence, 1 = piecewise polynomial; see ctl_tanh_*).
// Deadlock safety: 9 work-groups of 8 threads per stream, at most 3 streams (216 threads, far below the 1280 resident hardware threads); the spin is bounded.
namespace ctlx {
using namespace sycl::ext::intel::esimd;
template <int TV>
ESIMD_INLINE simd<float, 16> th(simd<float, 16> x) {
  simd<float, 16> ax = abs(x);
  simd<float, 16> r;
  if constexpr (TV == 0) {  // B: tanh|x| = 1 - 2/(exp(2|x|)+1), small |x| by the odd Taylor series
    simd<float, 16> e = exp(ax * 2.0f);
    r = 1.0f - 2.0f * inv(e + 1.0f);
    simd<float, 16> x2 = ax * ax;
    simd<float, 16> sm = ax * (1.0f + x2 * (-0.33333334f + x2 * (0.13333334f + x2 * -0.05396825f)));
    r.merge(sm, ax < 0.12f);
    r.merge(simd<float, 16>(1.0f), ax > 9.0f);
  } else if constexpr (TV == 2) {  // timing-only (WRONG numbers): the cheapest possible stand-in, bounds what any faster tanh could save
    r = ax * 0.5f;
  } else {  // C: placeholder = same as B (replaced by the fitted piecewise polynomial)
    simd<float, 16> e = exp(ax * 2.0f);
    r = 1.0f - 2.0f * inv(e + 1.0f);
    simd<float, 16> x2 = ax * ax;
    simd<float, 16> sm = ax * (1.0f + x2 * (-0.33333334f + x2 * (0.13333334f + x2 * -0.05396825f)));
    r.merge(sm, ax < 0.12f);
    r.merge(simd<float, 16>(1.0f), ax > 9.0f);
  }
  r.merge(-r, x < 0.0f);
  return r;
}
ESIMD_INLINE simd<int32_t, 8> pack_a(const float *hid, int t, bool fp8) {  // 16 fp32 activations as a DPAS A operand, as dgemm_t does: fp8 weights -> fp16 pairs, bf16 weights -> truncated bf16 pairs
  simd<float, 16> xv; xv.copy_from(hid + t * 16);
  if (fp8) {
    simd<sycl::half, 16> xh = xv;
    return xh.template bit_cast_view<int32_t>();
  }
  simd<uint32_t, 16> xb = xv.template bit_cast_view<uint32_t>();
  simd<uint32_t, 8> ev = xb.template select<8, 2>(0), od = xb.template select<8, 2>(1);
  simd<uint32_t, 8> pk = (ev >> 16) | (od & 0xFFFF0000u);
  return pk.template bit_cast_view<int32_t>();
}
// 16 rows, K = 64: four tiles, each its own accumulator from 0 (dgemm_t keeps one tile per thread), summed t0+t1+t2+t3, then (fp8) the per-row scale * 256
ESIMD_INLINE simd<float, 16> gemv64(const uint32_t *wp, const float *scale, int rb, simd<int32_t, 32> av, simd<int32_t, 32> avh) {
  simd<float, 16> s = 0.f;
  if (scale) {
#pragma unroll
    for (int t = 0; t < 4; t++) {
      simd<uint32_t, 64> bq; bq.copy_from(wp + (size_t)t * 64);
      simd<uint32_t, 128> B;
#pragma unroll
      for (int q = 0; q < 4; q++) {
        simd<uint32_t, 16> xq = bq.template select<16, 1>(16 * q);
        simd<uint32_t, 16> m0 = xq & 0x00FF00FFu, m1 = (xq >> 8) & 0x00FF00FFu;
        B.template select<16, 1>(16 * (2 * q)) = ((m0 & 0x007F007Fu) << 7) | ((m0 & 0x00800080u) << 8);
        B.template select<16, 1>(16 * (2 * q + 1)) = ((m1 & 0x007F007Fu) << 7) | ((m1 & 0x00800080u) << 8);
      }
      simd<int32_t, 128> bi = B.template bit_cast_view<int32_t>();
      simd<int32_t, 8> a8 = avh.template select<8, 1>(8 * t);
      simd<float, 16> z = 0.f;
      simd<float, 16> d = xmx::dpas<8, 1, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(z, bi, a8);
      if (t == 0) s = d; else s += d;
    }
    simd<float, 16> sv; sv.copy_from(scale + rb * 16);
    sv *= 256.0f;
    s *= sv;
    return s;
  }
#pragma unroll
  for (int t = 0; t < 4; t++) {
    simd<uint32_t, 64> t0v, t1v;
    t0v.copy_from(wp + (size_t)t * 128); t1v.copy_from(wp + (size_t)t * 128 + 64);
    simd<uint32_t, 128> b; b.template select<64, 1>(0) = t0v; b.template select<64, 1>(64) = t1v;
    simd<int32_t, 128> bi = b.template bit_cast_view<int32_t>();
    simd<float, 16> z = 0.f;
    simd<int32_t, 8> a8 = av.template select<8, 1>(8 * t);
    simd<float, 16> d = xmx::dpas<8, 1, float, float, int32_t, int32_t, xmx::dpas_argument_type::bf16, xmx::dpas_argument_type::bf16>(z, bi, a8);
    if (t == 0) s = d; else s += d;
  }
  return s;
}
// gemv64 (fp8 path) on weight tiles and row scales already in registers: same arithmetic and order as gemv64
ESIMD_INLINE simd<float, 16> gemv64_pre(simd<uint32_t, 256> wq, simd<float, 16> sv, simd<int32_t, 32> avh) {
  simd<float, 16> s = 0.f;
#pragma unroll
  for (int t = 0; t < 4; t++) {
    simd<uint32_t, 64> bq = wq.template select<64, 1>(64 * t);
    simd<uint32_t, 128> B;
#pragma unroll
    for (int q = 0; q < 4; q++) {
      simd<uint32_t, 16> xq = bq.template select<16, 1>(16 * q);
      simd<uint32_t, 16> m0 = xq & 0x00FF00FFu, m1 = (xq >> 8) & 0x00FF00FFu;
      B.template select<16, 1>(16 * (2 * q)) = ((m0 & 0x007F007Fu) << 7) | ((m0 & 0x00800080u) << 8);
      B.template select<16, 1>(16 * (2 * q + 1)) = ((m1 & 0x007F007Fu) << 7) | ((m1 & 0x00800080u) << 8);
    }
    simd<int32_t, 128> bi = B.template bit_cast_view<int32_t>();
    simd<int32_t, 8> a8 = avh.template select<8, 1>(8 * t);
    simd<float, 16> z = 0.f;
    simd<float, 16> d = xmx::dpas<8, 1, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(z, bi, a8);
    if (t == 0) s = d; else s += d;
  }
  sv *= 256.0f;
  s *= sv;
  return s;
}
// gemv64_pre for R tokens at once: A rows of tile t at avhR[(t * R + r) * 8 ..], one DPAS with repeat count R per tile (row r == gemv64_pre of token r
// if the DPAS rows are computed independently; checked bit for bit by xi-diverge)
template <int R>
ESIMD_INLINE simd<float, 16 * R> gemv64_preR(simd<uint32_t, 256> wq, simd<float, 16> sv, simd<int32_t, 32 * R> avhR) {
  simd<float, 16 * R> s = 0.f;
#pragma unroll
  for (int t = 0; t < 4; t++) {
    simd<uint32_t, 64> bq = wq.template select<64, 1>(64 * t);
    simd<uint32_t, 128> B;
#pragma unroll
    for (int q = 0; q < 4; q++) {
      simd<uint32_t, 16> xq = bq.template select<16, 1>(16 * q);
      simd<uint32_t, 16> m0 = xq & 0x00FF00FFu, m1 = (xq >> 8) & 0x00FF00FFu;
      B.template select<16, 1>(16 * (2 * q)) = ((m0 & 0x007F007Fu) << 7) | ((m0 & 0x00800080u) << 8);
      B.template select<16, 1>(16 * (2 * q + 1)) = ((m1 & 0x007F007Fu) << 7) | ((m1 & 0x00800080u) << 8);
    }
    simd<int32_t, 128> bi = B.template bit_cast_view<int32_t>();
    simd<int32_t, 8 * R> aR = avhR.template select<8 * R, 1>(8 * R * t);
    constexpr int RH = R > 8 ? 8 : R;
    simd<float, 16 * R> d;
#pragma unroll
    for (int hh = 0; hh < R / RH; hh++) {
      simd<float, 16 * RH> z = 0.f;
      simd<int32_t, 8 * RH> ahA = aR.template select<8 * RH, 1>(8 * RH * hh);
      d.template select<16 * RH, 1>(16 * RH * hh) = xmx::dpas<8, RH, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(z, bi, ahA);
    }
    if (t == 0) s = d; else s += d;
  }
#pragma unroll
  for (int r = 0; r < R; r++) { simd<float, 16> sr = s.template select<16, 1>(16 * r); simd<float, 16> svr = sv; svr *= 256.0f; sr *= svr; s.template select<16, 1>(16 * r) = sr; }
  return s;
}
ESIMD_INLINE simd<int32_t, 8> pack_v(simd<float, 16> xv, bool fp8) {  // same as pack_a for a register operand
  if (fp8) { simd<sycl::half, 16> xh = xv; return xh.template bit_cast_view<int32_t>(); }
  simd<uint32_t, 16> xb = xv.template bit_cast_view<uint32_t>();
  simd<uint32_t, 8> ev = xb.template select<8, 2>(0), od = xb.template select<8, 2>(1);
  simd<uint32_t, 8> pk = (ev >> 16) | (od & 0xFFFF0000u);
  return pk.template bit_cast_view<int32_t>();
}
// sum of squares of 2304 values in the exact order of reduce_over_group over 256 work-items x 9 values (see --test-ctl), then rsqrt(ss/D + eps)
template <int DV = 0>
ESIMD_INLINE float norm_inv(const float *x, bool coherent) {
  simd<float, 256> p;
#pragma unroll
  for (int i = 0; i < 9; i++) {
    simd<float, 256> v;
#pragma unroll
    for (int q4 = 0; q4 < 4; q4++) {
      if (coherent) v.template select<64, 1>(64 * q4) = block_load<float, 64>(x + i * 256 + 64 * q4, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::cached>, alignment<16>});
      else v.template select<64, 1>(64 * q4) = block_load<float, 64>(x + i * 256 + 64 * q4);
    }
    if (i == 0) p = v * v; else p += v * v;
  }
  simd<float, 8> sg;
#pragma unroll
  for (int g = 0; g < 8; g++) {
    simd<float, 16> h = p.template select<16, 1>(32 * g) + p.template select<16, 1>(32 * g + 16);
    simd<float, 8> h8 = h.template select<8, 1>(0) + h.template select<8, 1>(8);
    simd<float, 4> h4 = h8.template select<4, 1>(0) + h8.template select<4, 1>(4);
    simd<float, 2> h2 = h4.template select<2, 1>(0) + h4.template select<2, 1>(2);
    sg[g] = h2[0] + h2[1];
  }
  simd<float, 4> w4 = sg.template select<4, 1>(0) + sg.template select<4, 1>(4);
  simd<float, 2> w2 = w4.template select<2, 1>(0) + w4.template select<2, 1>(2);
  const float ss = w2[0] + w2[1];
  float q;
  if constexpr (DV == 0) q = ss / (float)D;
  else if constexpr (DV == 1) q = ss * (1.0f / (float)D);
  else if constexpr (DV == 2) q = ss * inv(simd<float, 1>((float)D))[0];
  else q = (ss * 0.00390625f) / 9.0f;  // exact scaling by 2^-8, then /9
  return rsqrt(simd<float, 1>(q + EPS))[0];
}
ESIMD_INLINE simd<int32_t, 128> unpack_fp8(simd<uint32_t, 64> bq) {  // one 16x16 fp8 e4m3 tile -> fp16 bit patterns (value * 2^-8), as dgemm_t
  simd<uint32_t, 128> B;
#pragma unroll
  for (int q = 0; q < 4; q++) {
    simd<uint32_t, 16> xq = bq.template select<16, 1>(16 * q);
    simd<uint32_t, 16> m0 = xq & 0x00FF00FFu, m1 = (xq >> 8) & 0x00FF00FFu;
    B.template select<16, 1>(16 * (2 * q)) = ((m0 & 0x007F007Fu) << 7) | ((m0 & 0x00800080u) << 8);
    B.template select<16, 1>(16 * (2 * q + 1)) = ((m1 & 0x007F007Fu) << 7) | ((m1 & 0x00800080u) << 8);
  }
  return B.template bit_cast_view<int32_t>();
}
ESIMD_INLINE simd<float, 16> rbf16(simd<float, 16> x) {
  simd<uint32_t, 16> u = x.template bit_cast_view<uint32_t>();
  u += 0x7FFFu + ((u >> 16) & 1u);
  u &= 0xFFFF0000u;
  return u.template bit_cast_view<float>();
}
}  // namespace ctlx

#define GRID_BARRIER(TARGET)                                                                                                                        \
  {                                                                                                                                                 \
    fence<memory_kind::global, fence_flush_op::none, fence_scope::gpu>();                                                                           \
    barrier();                                                                                                                                      \
    if (tid == 0) {                                                                                                                                 \
      atomic_update<atomic_op::inc, uint32_t, 1>(a.bar, simd<uint32_t, 1>(0));                                                                      \
      uint32_t spins = 0;                                                                                                                           \
      while (!(a.dbg & 1) && spins < 200000u) {                                                                                                     \
        uint32_t cur = atomic_update<atomic_op::add, uint32_t, 1>(a.bar, simd<uint32_t, 1>(0), simd<uint32_t, 1>(0))[0];                            \
        if (cur >= (TARGET)) break;                                                                                                                 \
        spins++;                                                                                                                                    \
      }                                                                                                                                             \
      if (spins >= 200000u) atomic_update<atomic_op::inc, uint32_t, 1>(a.err, simd<uint32_t, 1>(0));                                              \
    }                                                                                                                                               \
    barrier();                                                                                                                                      \
    fence<memory_kind::global, fence_flush_op::none, fence_scope::gpu>();                                                                           \
  }
#define CTL_STAMP(I) if (a.ts && tid == 0) { simd<uint64_t, 1> tv_ = rdtsc(); a.ts[((size_t)a.tsidx * 54 + wg) * 8 + (I)] = tv_[0]; }
struct CtlFArgs {
  const uint32_t *wg[3], *wf[3];
  const float *sg[3], *sf[3];  // fp8 per-row scales (null = bf16 weights)
  const float *hid[3], *dest[3], *msg[3];
  const uint16_t *nw[3];
  float *out[3], *vbuf[3];
  uint32_t *bar;
  uint32_t target;
  uint32_t *err;
  int dbg;  // 1: no grid barrier wait (debug)
  // full fusion (pairnorm + down GEMV in the same launch)
  const uint32_t *wd[3]; const float *sd[3]; float *hp[3]; float *hdbg[3]; uint32_t base;
  uint64_t *ts; int tsidx;  // optional per-work-group phase timestamps (XIK_CTL_TS=1): 6 stamps per work-group
};
template <int TV, bool FULL = false>
void k_ctl_fused(xik_ctx *c, const CtlFArgs &a, int n) {
  const uint32_t nwg = (uint32_t)n * 9;
  // XIK_CTL_PRE (default on): the gain / forget fp8 weight tiles, their row scales and the dest / msg rows of both units of a thread are loaded at kernel
  // start (they do not depend on phase 0); issued after phase 0 (its registers are free, 128 GRF) so their latency hides behind the grid barrier and the hid sum
  static const bool pre_on = !getenv("XIK_CTL_PRE") || atoi(getenv("XIK_CTL_PRE")) != 0;
  const bool pre = pre_on;
  static const bool p0all_on = getenv("XIK_CTL_P0ALL") && atoi(getenv("XIK_CTL_P0ALL")) != 0;  // default off: no E2E gain over the work-group norm
  const bool p0all = p0all_on;
  c->q.parallel_for(nd_range<1>((size_t)nwg * 8, 8), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace sycl::ext::intel::esimd;
    slm_init<64>();
    const int wg = (int)it.get_group(0), tid = (int)it.get_local_id(0);
    if (a.dbg & 8) return;  // debug: empty kernel
    CTL_STAMP(0)
    const int k = wg / 9, ts = (wg % 9) * 8 + tid;  // thread index within the stream, 0..71
    const bool use_pre = pre && a.sg[k] && a.sf[k];
    simd<uint32_t, 256> pwg[2], pwf[2]; simd<float, 16> psg[2], psf[2], pde[2], pms[2];
#define CTL_PRELOAD \
    if (use_pre) { \
      _Pragma("unroll") for (int u = 0; u < 2; u++) { \
        const int rb = ts + 72 * u; \
        _Pragma("unroll") for (int t = 0; t < 4; t++) { \
          pwg[u].template select<64, 1>(64 * t) = block_load<uint32_t, 64>(a.wg[k] + (size_t)rb * 4 * 64 + (size_t)t * 64); \
          pwf[u].template select<64, 1>(64 * t) = block_load<uint32_t, 64>(a.wf[k] + (size_t)rb * 4 * 64 + (size_t)t * 64); \
        } \
        psg[u].copy_from(a.sg[k] + rb * 16); psf[u].copy_from(a.sf[k] + rb * 16); \
        pde[u].copy_from(a.dest[k] + rb * 16); pms[u].copy_from(a.msg[k] + rb * 16); \
      } \
    }
    if constexpr (!FULL) { CTL_PRELOAD }
    simd<int32_t, 32> av, avh;
    if constexpr (FULL) {
      // ---- phase 0: pairnorm (recomputed per unit, exact order) + ctl_down GEMV partials.  Unit u = rb * 16 + t16: row block rb of the 64 rank rows,
      //      tiles 18*t16 .. 18*t16+17 of the 288 K tiles (the K split of dgemm_t with KSD = 16, per = 18).  Partials -> global, barrier, then every
      //      thread sums the 16 partials of each row block in the order dgemm_t uses, applies scale and bf16 rounding -> hid (registers).
      const bool fpd = a.sd[k] != nullptr;
      const int tw = fpd ? 64 : 128;
      if (ts < 64) {
        const int rb0 = ts / 16, t16 = ts % 16;  // 16 K-partials of 18 tiles per row block, as dgemm_t (KSD = 16)
        const float *xseg = (t16 < 8) ? a.dest[k] : a.msg[k];
        const int off = (t16 & 7) * 288;
        // XIK_CTL_P0ALL (default off): all 18 fp8 weight tiles and the 18 activation vectors of this thread are issued before the norm
        const uint32_t *wp0 = a.wd[k] + ((size_t)rb0 * 288 + t16 * 18) * tw;
        simd<uint32_t, 1152> wall; simd<float, 288> xall;
        if (fpd && p0all) {
#pragma unroll
          for (int i = 0; i < 18; i++) wall.template select<64, 1>(64 * i) = block_load<uint32_t, 64>(wp0 + (size_t)i * 64);
#pragma unroll
          for (int i = 0; i < 18; i++) xall.template select<16, 1>(16 * i) = block_load<float, 16>(xseg + off + 16 * i);
        }
        float inv_;
        if (a.dbg & 32) inv_ = ctlx::norm_inv(xseg, false);
        else {
          // the 8 threads of this work-group share xseg (t16 < 8 for every thread of an even work-group, >= 8 for an odd one): thread tid computes the
          // partial sg[tid] of norm_inv from lanes 32 tid .. 32 tid + 31 of the 256-lane accumulator (same order), the 8 partials are exchanged in SLM
          simd<float, 32> pp;
#pragma unroll
          for (int i = 0; i < 9; i++) { simd<float, 32> v = block_load<float, 32>(xseg + i * 256 + 32 * tid); if (i == 0) pp = v * v; else pp += v * v; }
          simd<float, 16> h = pp.template select<16, 1>(0) + pp.template select<16, 1>(16);
          simd<float, 8> h8 = h.template select<8, 1>(0) + h.template select<8, 1>(8);
          simd<float, 4> h4 = h8.template select<4, 1>(0) + h8.template select<4, 1>(4);
          simd<float, 2> h2 = h4.template select<2, 1>(0) + h4.template select<2, 1>(2);
          slm_scalar_store<float>(tid * 4, h2[0] + h2[1]);
          barrier();
          simd<float, 8> sg = slm_block_load<float, 8>(0);
          simd<float, 4> w4 = sg.template select<4, 1>(0) + sg.template select<4, 1>(4);
          simd<float, 2> w2 = w4.template select<2, 1>(0) + w4.template select<2, 1>(2);
          const float ss = w2[0] + w2[1];
          inv_ = rsqrt(simd<float, 1>(ss / (float)D + EPS))[0];
        }
        const uint32_t *wp = a.wd[k] + ((size_t)rb0 * 288 + t16 * 18) * tw;
        simd<float, 16> acc = 0.f;
        if (fpd && p0all) {
#pragma unroll
          for (int i = 0; i < 18; i++) {
            simd<float, 16> xv = xall.template select<16, 1>(16 * i);
            xv = ctlx::rbf16(xv * inv_);
            simd<int32_t, 8> a8 = ctlx::pack_v(xv, true);
            simd<int32_t, 128> bi = ctlx::unpack_fp8(wall.template select<64, 1>(64 * i));
            acc = xmx::dpas<8, 1, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(acc, bi, a8);
          }
        } else if (fpd) {
          simd<uint32_t, 384> cur, nxt;
#pragma unroll
          for (int i = 0; i < 6; i++) cur.template select<64, 1>(64 * i) = block_load<uint32_t, 64>(wp + (size_t)i * 64);
#pragma unroll
          for (int g3 = 0; g3 < 3; g3++) {
            if (g3 < 2) {
#pragma unroll
              for (int i = 0; i < 6; i++) nxt.template select<64, 1>(64 * i) = block_load<uint32_t, 64>(wp + (size_t)((g3 + 1) * 6 + i) * 64);
            }
#pragma unroll
            for (int i = 0; i < 6; i++) {
              simd<float, 16> xv; xv.copy_from(xseg + off + 16 * (g3 * 6 + i));
              xv = ctlx::rbf16(xv * inv_);
              simd<int32_t, 8> a8 = ctlx::pack_v(xv, true);
              simd<int32_t, 128> bi = ctlx::unpack_fp8(cur.template select<64, 1>(64 * i));
              acc = xmx::dpas<8, 1, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(acc, bi, a8);
            }
            if (g3 < 2) cur = nxt;
          }
        } else {
          for (int i = 0; i < 18; i++) {
            simd<uint32_t, 64> t0v, t1v;
            t0v.copy_from(wp + (size_t)i * 128); t1v.copy_from(wp + (size_t)i * 128 + 64);
            simd<uint32_t, 128> b2; b2.template select<64, 1>(0) = t0v; b2.template select<64, 1>(64) = t1v;
            simd<int32_t, 128> bi = b2.template bit_cast_view<int32_t>();
            simd<float, 16> xv; xv.copy_from(xseg + off + 16 * i);
            xv = ctlx::rbf16(xv * inv_);
            simd<int32_t, 8> a8 = ctlx::pack_v(xv, false);
            acc = xmx::dpas<8, 1, float, float, int32_t, int32_t, xmx::dpas_argument_type::bf16, xmx::dpas_argument_type::bf16>(acc, bi, a8);
          }
        }
        acc.copy_to(a.hp[k] + ts * 16);
      }
      CTL_STAMP(1)
      GRID_BARRIER(a.base + nwg)
      CTL_PRELOAD  // after the barrier: its fence would otherwise wait for these loads
      CTL_STAMP(2)
#pragma unroll
      for (int rb = 0; rb < 4; rb++) {
        // the 16 partials of this row block: 4 loads of 256 B (was 16 loads of 64 B), summed in the same order j = 0..15
        simd<float, 256> hpv;
#pragma unroll
        for (int q4 = 0; q4 < 4; q4++) hpv.template select<64, 1>(64 * q4) = block_load<float, 64>(a.hp[k] + rb * 256 + q4 * 64, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::cached>, alignment<16>});
        simd<float, 16> sum = hpv.template select<16, 1>(0);
#pragma unroll
        for (int j = 1; j < 16; j++) sum += hpv.template select<16, 1>(16 * j);
        if (fpd) { simd<float, 16> sv; sv.copy_from(a.sd[k] + rb * 16); sv *= 256.0f; sum *= sv; }
        sum = ctlx::rbf16(sum);
        av.template select<8, 1>(8 * rb) = ctlx::pack_v(sum, false);
        avh.template select<8, 1>(8 * rb) = ctlx::pack_v(sum, true);
        if (a.hdbg[k] && ts == 0) sum.copy_to(a.hdbg[k] + rb * 16);
      }
    } else {
#pragma unroll
      for (int t = 0; t < 4; t++) { av.template select<8, 1>(8 * t) = ctlx::pack_a(a.hid[k], t, false); avh.template select<8, 1>(8 * t) = ctlx::pack_a(a.hid[k], t, true); }
    }
    CTL_STAMP(6)
    const int tile = a.sg[k] ? 64 : 128;
    if (a.dbg & 16) return;  // debug: after the A-operand packing only
    simd<float, 16> vv[2];
#pragma unroll
    for (int u = 0; u < 2; u++) {
      const int rb = ts + 72 * u;
      simd<float, 16> g, f, de, ms;
      if (use_pre) { g = ctlx::gemv64_pre(pwg[u], psg[u], avh); f = ctlx::gemv64_pre(pwf[u], psf[u], avh); de = pde[u]; ms = pms[u]; }
      else {
        g = ctlx::gemv64(a.wg[k] + (size_t)rb * 4 * tile, a.sg[k], rb, av, avh);
        f = ctlx::gemv64(a.wf[k] + (size_t)rb * 4 * tile, a.sf[k], rb, av, avh);
        de.copy_from(a.dest[k] + rb * 16); ms.copy_from(a.msg[k] + rb * 16);
      }
      simd<float, 16> tf = ctlx::th<TV>(f), tg = ctlx::th<TV>(g);
      simd<float, 16> m1 = (1.0f - tf) * de, m2 = tg * ms;
      vv[u] = m1 + m2;
      vv[u].copy_to(a.vbuf[k] + rb * 16);
      if (u == 0) CTL_STAMP(7)
    }
    if (a.dbg & 2) return;  // debug: phase 1 only
    if (a.dbg & 2) return;  // debug: phase 1 only
    CTL_STAMP(3)
    GRID_BARRIER(a.base + (FULL ? 2u : 1u) * nwg)
    CTL_STAMP(4)
    // ---- phase 2: sum of squares in the exact order of reduce_over_group
    simd<float, 256> p;
    {
      simd<float, 256> v0;
#pragma unroll
      for (int q4 = 0; q4 < 4; q4++)
        v0.template select<64, 1>(64 * q4) = block_load<float, 64>(a.vbuf[k] + 64 * q4, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::cached>, alignment<16>});
      p = v0 * v0;
    }
    for (int i = 1; i < 9; i++) {
      simd<float, 256> vi;
#pragma unroll
      for (int q4 = 0; q4 < 4; q4++)
        vi.template select<64, 1>(64 * q4) = block_load<float, 64>(a.vbuf[k] + i * 256 + 64 * q4, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::cached>, alignment<16>});
      p += vi * vi;
    }
    simd<float, 8> sg;
#pragma unroll
    for (int g = 0; g < 8; g++) {
      simd<float, 16> h = p.template select<16, 1>(32 * g) + p.template select<16, 1>(32 * g + 16);
      simd<float, 8> h8 = h.template select<8, 1>(0) + h.template select<8, 1>(8);
      simd<float, 4> h4 = h8.template select<4, 1>(0) + h8.template select<4, 1>(4);
      simd<float, 2> h2 = h4.template select<2, 1>(0) + h4.template select<2, 1>(2);
      sg[g] = h2[0] + h2[1];
    }
    simd<float, 4> w4 = sg.template select<4, 1>(0) + sg.template select<4, 1>(4);
    simd<float, 2> w2 = w4.template select<2, 1>(0) + w4.template select<2, 1>(2);
    const float ss = w2[0] + w2[1];
    const float inv_ = rsqrt(simd<float, 1>(ss / (float)D + EPS))[0];
#pragma unroll
    for (int u = 0; u < 2; u++) {
      const int rb = ts + 72 * u;
      simd<float, 16> vcur;
      vcur = block_load<float, 16>(a.vbuf[k] + rb * 16, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::cached>, alignment<16>});
      simd<uint16_t, 16> wb; wb.copy_from(a.nw[k] + rb * 16);
      simd<uint32_t, 16> wu = wb; wu <<= 16;
      simd<float, 16> w = wu.template bit_cast_view<float>();
      simd<float, 16> o = ctlx::rbf16(vcur * inv_ * w);
      o.copy_to(a.out[k] + rb * 16);
    }
    CTL_STAMP(5)
  });
}

// T > 1 controller with the arithmetic of the T == 1 fused kernel, token by token (k_ctl_fused<TV, true>, fp8 weights, preloaded gain / forget tiles): the same
// n x 9 work-groups and the same two bounded grid barriers per launch; each thread loops over the nt <= TT tokens inside every phase, so weights are read
// once per launch and every token sees exactly the operations (and order) of a T == 1 call.  Row stride of dest / msg / out / vbuf: D; hp: 1024 per token.
template <int TV, int TT, bool MR = false>
void k_ctl_fusedT(xik_ctx *c, const CtlFArgs &a, int n, int nt) {
  const uint32_t nwg = (uint32_t)n * 9;
  // TT == 16 spills 4.3 KB per thread with 128 GRF: 256 GRF (27 work-groups x 8 threads stay far below the resident-thread limit of the grid barrier)
  sycl::ext::oneapi::experimental::properties pr{sycl::ext::intel::experimental::grf_size<(TT > 8 ? 256 : 128)>};
  c->q.parallel_for(nd_range<1>((size_t)nwg * 8, 8), pr, [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace sycl::ext::intel::esimd;
    slm_init<8 * TT * 4>();
    const int wg = (int)it.get_group(0), tid = (int)it.get_local_id(0);
    const int k = wg / 9, ts = (wg % 9) * 8 + tid;
    // ---- phase 0: per-token pair norm + ctl_down partials (DPAS per token on the shared expanded weight tile)
    if (ts < 64) {
      const int rb0 = ts / 16, t16 = ts % 16;
      const float *xseg0 = (t16 < 8) ? a.dest[k] : a.msg[k];
      const int off = (t16 & 7) * 288;
      float invt[TT];
#pragma unroll
      for (int t = 0; t < TT; t++) {
        if (t < nt) {
          const float *xseg = xseg0 + (size_t)t * D;
          simd<float, 32> pp;
#pragma unroll
          for (int i = 0; i < 9; i++) { simd<float, 32> v = block_load<float, 32>(xseg + i * 256 + 32 * tid); if (i == 0) pp = v * v; else pp += v * v; }
          simd<float, 16> h = pp.template select<16, 1>(0) + pp.template select<16, 1>(16);
          simd<float, 8> h8 = h.template select<8, 1>(0) + h.template select<8, 1>(8);
          simd<float, 4> h4 = h8.template select<4, 1>(0) + h8.template select<4, 1>(4);
          simd<float, 2> h2 = h4.template select<2, 1>(0) + h4.template select<2, 1>(2);
          slm_scalar_store<float>((t * 8 + tid) * 4, h2[0] + h2[1]);
        }
      }
      barrier();
#pragma unroll
      for (int t = 0; t < TT; t++) {
        if (t < nt) {
          simd<float, 8> sg = slm_block_load<float, 8>(t * 32);
          simd<float, 4> w4 = sg.template select<4, 1>(0) + sg.template select<4, 1>(4);
          simd<float, 2> w2 = w4.template select<2, 1>(0) + w4.template select<2, 1>(2);
          const float ss = w2[0] + w2[1];
          invt[t] = rsqrt(simd<float, 1>(ss / (float)D + EPS))[0];
        }
      }
      const uint32_t *wp = a.wd[k] + ((size_t)rb0 * 288 + t16 * 18) * 64;
      simd<float, 16 * TT> acc = 0.f;
      simd<uint32_t, 384> cur, nxt;
#pragma unroll
      for (int i = 0; i < 6; i++) cur.template select<64, 1>(64 * i) = block_load<uint32_t, 64>(wp + (size_t)i * 64);
#pragma unroll
      for (int g3 = 0; g3 < 3; g3++) {
        if (g3 < 2) {
#pragma unroll
          for (int i = 0; i < 6; i++) nxt.template select<64, 1>(64 * i) = block_load<uint32_t, 64>(wp + (size_t)((g3 + 1) * 6 + i) * 64);
        }
#pragma unroll
        for (int i = 0; i < 6; i++) {
          simd<int32_t, 128> bi = ctlx::unpack_fp8(cur.template select<64, 1>(64 * i));
          if constexpr (MR) {
            simd<int32_t, 8 * TT> aR = 0;
#pragma unroll
            for (int t = 0; t < TT; t++) {
              if (t < nt) {
                simd<float, 16> xv; xv.copy_from(xseg0 + (size_t)t * D + off + 16 * (g3 * 6 + i));
                xv = ctlx::rbf16(xv * invt[t]);
                aR.template select<8, 1>(8 * t) = ctlx::pack_v(xv, true);
              }
            }
            constexpr int RH = TT > 8 ? 8 : TT;
#pragma unroll
            for (int hh = 0; hh < TT / RH; hh++) {
              simd<float, 16 * RH> ah = acc.template select<16 * RH, 1>(16 * RH * hh);
              simd<int32_t, 8 * RH> ahA = aR.template select<8 * RH, 1>(8 * RH * hh);
              acc.template select<16 * RH, 1>(16 * RH * hh) = xmx::dpas<8, RH, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(ah, bi, ahA);
            }
          } else {
#pragma unroll
          for (int t = 0; t < TT; t++) {
            if (t < nt) {
              simd<float, 16> xv; xv.copy_from(xseg0 + (size_t)t * D + off + 16 * (g3 * 6 + i));
              xv = ctlx::rbf16(xv * invt[t]);
              simd<int32_t, 8> a8 = ctlx::pack_v(xv, true);
              simd<float, 16> at = acc.template select<16, 1>(16 * t);
              acc.template select<16, 1>(16 * t) = xmx::dpas<8, 1, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(at, bi, a8);
            }
          }
          }
        }
        if (g3 < 2) cur = nxt;
      }
#pragma unroll
      for (int t = 0; t < TT; t++) if (t < nt) { simd<float, 16> at = acc.template select<16, 1>(16 * t); at.copy_to(a.hp[k] + (size_t)t * 1024 + ts * 16); }
    }
    GRID_BARRIER(a.base + nwg)
    // gain / forget tiles and row scales of both units (token independent)
    simd<uint32_t, 256> pwg[2], pwf[2]; simd<float, 16> psg[2], psf[2];
#pragma unroll
    for (int u = 0; u < 2; u++) {
      const int rb = ts + 72 * u;
#pragma unroll
      for (int q = 0; q < 4; q++) {
        pwg[u].template select<64, 1>(64 * q) = block_load<uint32_t, 64>(a.wg[k] + (size_t)rb * 4 * 64 + (size_t)q * 64);
        pwf[u].template select<64, 1>(64 * q) = block_load<uint32_t, 64>(a.wf[k] + (size_t)rb * 4 * 64 + (size_t)q * 64);
      }
      psg[u].copy_from(a.sg[k] + rb * 16); psf[u].copy_from(a.sf[k] + rb * 16);
    }
    // ---- phase 1, per token: hid (16 partials per row block in order, scale, bf16) -> gain / forget GEMV -> tanh blend -> vbuf
    if constexpr (MR) {
      simd<int32_t, 32 * TT> avhR = 0;  // [tile][token][8]
      for (int t = 0; t < nt; t++) {
#pragma unroll
        for (int rb = 0; rb < 4; rb++) {
          simd<float, 256> hpv;
#pragma unroll
          for (int q4 = 0; q4 < 4; q4++) hpv.template select<64, 1>(64 * q4) = block_load<float, 64>(a.hp[k] + (size_t)t * 1024 + rb * 256 + q4 * 64, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::cached>, alignment<16>});
          simd<float, 16> sum = hpv.template select<16, 1>(0);
#pragma unroll
          for (int j = 1; j < 16; j++) sum += hpv.template select<16, 1>(16 * j);
          { simd<float, 16> sv; sv.copy_from(a.sd[k] + rb * 16); sv *= 256.0f; sum *= sv; }
          sum = ctlx::rbf16(sum);
          avhR.template select<8, 1>(8 * (rb * TT + t)) = ctlx::pack_v(sum, true);
        }
      }
#pragma unroll
      for (int u = 0; u < 2; u++) {
        const int rb = ts + 72 * u;
        simd<float, 16 * TT> gR = ctlx::gemv64_preR<TT>(pwg[u], psg[u], avhR), fR = ctlx::gemv64_preR<TT>(pwf[u], psf[u], avhR);
        for (int t = 0; t < nt; t++) {
          simd<float, 16> g = gR.template select<16, 1>(16 * t), f = fR.template select<16, 1>(16 * t), de, ms;
          de.copy_from(a.dest[k] + (size_t)t * D + rb * 16); ms.copy_from(a.msg[k] + (size_t)t * D + rb * 16);
          simd<float, 16> tf = ctlx::th<TV>(f), tg = ctlx::th<TV>(g);
          simd<float, 16> m1 = (1.0f - tf) * de, m2 = tg * ms;
          simd<float, 16> vv = m1 + m2;
          vv.copy_to(a.vbuf[k] + (size_t)t * D + rb * 16);
        }
      }
    } else
    for (int t = 0; t < nt; t++) {
      simd<int32_t, 32> avh;
#pragma unroll
      for (int rb = 0; rb < 4; rb++) {
        simd<float, 256> hpv;
#pragma unroll
        for (int q4 = 0; q4 < 4; q4++) hpv.template select<64, 1>(64 * q4) = block_load<float, 64>(a.hp[k] + (size_t)t * 1024 + rb * 256 + q4 * 64, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::cached>, alignment<16>});
        simd<float, 16> sum = hpv.template select<16, 1>(0);
#pragma unroll
        for (int j = 1; j < 16; j++) sum += hpv.template select<16, 1>(16 * j);
        { simd<float, 16> sv; sv.copy_from(a.sd[k] + rb * 16); sv *= 256.0f; sum *= sv; }
        sum = ctlx::rbf16(sum);
        avh.template select<8, 1>(8 * rb) = ctlx::pack_v(sum, true);
      }
#pragma unroll
      for (int u = 0; u < 2; u++) {
        const int rb = ts + 72 * u;
        simd<float, 16> g = ctlx::gemv64_pre(pwg[u], psg[u], avh), f = ctlx::gemv64_pre(pwf[u], psf[u], avh), de, ms;
        de.copy_from(a.dest[k] + (size_t)t * D + rb * 16); ms.copy_from(a.msg[k] + (size_t)t * D + rb * 16);
        simd<float, 16> tf = ctlx::th<TV>(f), tg = ctlx::th<TV>(g);
        simd<float, 16> m1 = (1.0f - tf) * de, m2 = tg * ms;
        simd<float, 16> vv = m1 + m2;
        vv.copy_to(a.vbuf[k] + (size_t)t * D + rb * 16);
      }
    }
    GRID_BARRIER(a.base + 2u * nwg)
    // ---- phase 2, per token: sum of squares in the order of the T == 1 kernel (8 lane-slice partials of the 256-lane accumulator, exchanged in SLM)
    for (int t = 0; t < nt; t++) {
      const float *vb = a.vbuf[k] + (size_t)t * D;
      simd<float, 32> pp;
#pragma unroll
      for (int i = 0; i < 9; i++) { simd<float, 32> v = block_load<float, 32>(vb + i * 256 + 32 * tid, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::cached>, alignment<16>}); if (i == 0) pp = v * v; else pp += v * v; }
      simd<float, 16> h = pp.template select<16, 1>(0) + pp.template select<16, 1>(16);
      simd<float, 8> h8 = h.template select<8, 1>(0) + h.template select<8, 1>(8);
      simd<float, 4> h4 = h8.template select<4, 1>(0) + h8.template select<4, 1>(4);
      simd<float, 2> h2 = h4.template select<2, 1>(0) + h4.template select<2, 1>(2);
      slm_scalar_store<float>((t * 8 + tid) * 4, h2[0] + h2[1]);
    }
    barrier();
    for (int t = 0; t < nt; t++) {
      simd<float, 8> sg = slm_block_load<float, 8>(t * 32);
      simd<float, 4> w4 = sg.template select<4, 1>(0) + sg.template select<4, 1>(4);
      simd<float, 2> w2 = w4.template select<2, 1>(0) + w4.template select<2, 1>(2);
      const float ss = w2[0] + w2[1];
      const float inv_ = rsqrt(simd<float, 1>(ss / (float)D + EPS))[0];
#pragma unroll
      for (int u = 0; u < 2; u++) {
        const int rb = ts + 72 * u;
        simd<float, 16> vcur = block_load<float, 16>(a.vbuf[k] + (size_t)t * D + rb * 16, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::cached>, alignment<16>});
        simd<uint16_t, 16> wb; wb.copy_from(a.nw[k] + rb * 16);
        simd<uint32_t, 16> wu = wb; wu <<= 16;
        simd<float, 16> w = wu.template bit_cast_view<float>();
        simd<float, 16> o = ctlx::rbf16(vcur * inv_ * w);
        o.copy_to(a.out[k] + (size_t)t * D + rb * 16);
      }
    }
  });
}

// error statistics of the fused tail against the SYCL k_blend path (XIK_CTL_CHECK=1)
struct CtlChk { double n = 0, mism = 0, maxabs = 0, maxulp = 0; long calls = 0; };
static thread_local CtlChk g_chk;

// controller blend for n parallel streams: dest[j] (+) msg[j] -> out[j]
void run_ctl(xik_ctx *c, const LayerW &lw, const int *cid, int n, const float **dest, const float **msg,
             const uint16_t **nw, float **out, int T) {
  if (abl_mask() & 1) return;
  PairArgs pa{};
  GArgs g1, g2;
  BlendArgs ba{};
  pa.n = n;
  ba.n = n;
  for (int j = 0; j < n; j++) {
    pa.dest[j] = dest[j]; pa.msg[j] = msg[j]; pa.pair[j] = c->pairb3[j];
    g1.add(lw.ctl_down[cid[j]], c->pairb3[j], 2 * D, c->hid3[j], RANK, RANK, 2 * D, true);
    g2.add(lw.ctl_gain[cid[j]], c->hid3[j], RANK, c->cg3[j], D, D, RANK, false);
    g2.add(lw.ctl_forget[cid[j]], c->hid3[j], RANK, c->cf3[j], D, D, RANK, false);
    ba.dest[j] = dest[j]; ba.msg[j] = msg[j]; ba.g[j] = c->cg3[j]; ba.f[j] = c->cf3[j]; ba.nw[j] = nw[j]; ba.out[j] = out[j];
  }
  g1.cls = 1;
  g2.cls = 1;
  static const int ctl_mode = getenv("XIK_CTL_FUSED") ? atoi(getenv("XIK_CTL_FUSED")) : 3;  // default 3 (T == 1 only; APPROXIMATE: exp/inv tanh, K-split order of the down GEMV differs by rounding); XIK_CTL_FUSED=0 restores the SYCL controller chain  // 0 off, 1 fused tail, 2 tail + compare, 3 fully fused (pairnorm + down + tail), 4 fully fused + compare
  static const int ctl_tv = getenv("XIK_CTL_TANH") ? atoi(getenv("XIK_CTL_TANH")) : 0;
  // XIK_CTL_T=1: T > 1 calls run the T == 1 fused arithmetic token by token (k_ctl_fusedT), so verify passes match plain decoding bit for bit
  static const bool ctl_t_on = !getenv("XIK_CTL_T") || atoi(getenv("XIK_CTL_T")) != 0;  // default on (2: multi-row DPAS)
  if (ctl_t_on && exact_mode() && ctl_mode >= 3 && ctl_mode != 4 && T > 1 && n <= 3) {
    bool ok = true;
    for (int j = 0; j < n; j++) ok = ok && g_fp8_scale.count(lw.ctl_gain[cid[j]]) && g_fp8_scale.count(lw.ctl_forget[cid[j]]) && g_fp8_scale.count(lw.ctl_down[cid[j]]);
    if (ok) {
      thread_local uint32_t *barT = nullptr, *errT = nullptr; thread_local float *vbT = nullptr, *hpT = nullptr; thread_local uint32_t expT = 0;
      constexpr int TTC = 16;
      if (!barT) {
        barT = sycl::malloc_device<uint32_t>(64, c->q.q); errT = barT + 32; c->q.memset(barT, 0, 256).wait();
        vbT = sycl::malloc_device<float>((size_t)3 * TTC * D, c->q.q); hpT = sycl::malloc_device<float>((size_t)3 * TTC * 1024, c->q.q);
      }
      static const int ctl_tv2 = getenv("XIK_CTL_TANH") ? atoi(getenv("XIK_CTL_TANH")) : 0;
      static const int ctl_t_mode = getenv("XIK_CTL_T") ? atoi(getenv("XIK_CTL_T")) : 2;
      const int chunk = ctl_t_mode >= 2 ? (T <= 4 ? 4 : T <= 8 ? 8 : 16) : 8;
      for (int t0 = 0; t0 < T; t0 += chunk) {
        const int nt = std::min(chunk, T - t0);
        CtlFArgs fa{};
        for (int j = 0; j < n; j++) {
          fa.wg[j] = reinterpret_cast<const uint32_t *>(lw.ctl_gain[cid[j]]); fa.wf[j] = reinterpret_cast<const uint32_t *>(lw.ctl_forget[cid[j]]);
          fa.wd[j] = reinterpret_cast<const uint32_t *>(lw.ctl_down[cid[j]]);
          fa.sg[j] = g_fp8_scale[lw.ctl_gain[cid[j]]]; fa.sf[j] = g_fp8_scale[lw.ctl_forget[cid[j]]]; fa.sd[j] = g_fp8_scale[lw.ctl_down[cid[j]]];
          fa.dest[j] = dest[j] + (size_t)t0 * D; fa.msg[j] = msg[j] + (size_t)t0 * D; fa.nw[j] = nw[j]; fa.out[j] = out[j] + (size_t)t0 * D;
          fa.vbuf[j] = vbT + (size_t)j * TTC * D; fa.hp[j] = hpT + (size_t)j * TTC * 1024;
        }
        fa.bar = barT; fa.err = errT; fa.dbg = 0; fa.ts = nullptr;
        fa.base = expT; expT += 2u * (uint32_t)n * 9;
        if (ctl_t_mode >= 2) {
          if (ctl_tv2 == 2) { if (chunk == 4) k_ctl_fusedT<2, 4, true>(c, fa, n, nt); else if (chunk == 8) k_ctl_fusedT<2, 8, true>(c, fa, n, nt); else k_ctl_fusedT<2, 16, true>(c, fa, n, nt); }
          else { if (chunk == 4) k_ctl_fusedT<0, 4, true>(c, fa, n, nt); else if (chunk == 8) k_ctl_fusedT<0, 8, true>(c, fa, n, nt); else k_ctl_fusedT<0, 16, true>(c, fa, n, nt); }
        } else { if (ctl_tv2 == 2) k_ctl_fusedT<2, 8>(c, fa, n, nt); else k_ctl_fusedT<0, 8>(c, fa, n, nt); }
      }
      return;
    }
  }
  const bool fused = ctl_mode && T == 1 && n <= 3;
  const bool full = fused && ctl_mode >= 3;
  if (!full) {
    k_pairnorm(c, pa, T);
    gemv_multi(c, g1, T);
  }
  if (fused) {
    thread_local uint32_t *bar = nullptr, *err = nullptr; thread_local float *vb = nullptr, *chk = nullptr, *hpb = nullptr, *hchk = nullptr; thread_local uint32_t expected = 0;
    if (!bar) {
      bar = sycl::malloc_device<uint32_t>(64, c->q.q); err = bar + 32; c->q.memset(bar, 0, 256).wait();
      vb = sycl::malloc_device<float>(3 * D, c->q.q); chk = sycl::malloc_device<float>(3 * D, c->q.q);
      hpb = sycl::malloc_device<float>(3 * 128 * 16, c->q.q); hchk = sycl::malloc_device<float>(3 * 64, c->q.q);
    }
    const bool check = ctl_mode == 2 || ctl_mode == 4;
    if (check) {  // reference result (and hid) from the unfused chain
      if (full) { k_pairnorm(c, pa, T); gemv_multi(c, g1, T); }
      gemv_multi(c, g2, T); k_blend(c, ba, T);
    }
    CtlFArgs fa{};
    for (int j = 0; j < n; j++) {
      fa.wg[j] = reinterpret_cast<const uint32_t *>(lw.ctl_gain[cid[j]]); fa.wf[j] = reinterpret_cast<const uint32_t *>(lw.ctl_forget[cid[j]]);
      fa.wd[j] = reinterpret_cast<const uint32_t *>(lw.ctl_down[cid[j]]);
      auto look = [&](const void *w) -> const float * { auto fi = g_fp8_scale.find(w); return fi == g_fp8_scale.end() ? nullptr : fi->second; };
      fa.sg[j] = look(lw.ctl_gain[cid[j]]); fa.sf[j] = look(lw.ctl_forget[cid[j]]); fa.sd[j] = look(lw.ctl_down[cid[j]]);
      fa.hid[j] = c->hid3[j]; fa.dest[j] = dest[j]; fa.msg[j] = msg[j]; fa.nw[j] = nw[j]; fa.out[j] = check ? chk + (size_t)j * D : out[j]; fa.vbuf[j] = vb + (size_t)j * D;
      fa.hp[j] = hpb + (size_t)j * 128 * 16; fa.hdbg[j] = (full && check) ? hchk + j * 64 : nullptr;
    }
    thread_local uint64_t *tsb = nullptr; thread_local int tscall = 0; static const bool ts_on = getenv("XIK_CTL_TS") && atoi(getenv("XIK_CTL_TS"));
    thread_local std::vector<int> ts_n;
    fa.ts = nullptr; fa.tsidx = 0;
    if (ts_on && full) {
      if (!tsb) { tsb = sycl::malloc_device<uint64_t>(256 * 54 * 8, c->q.q); c->q.memset(tsb, 0, 256 * 54 * 8 * 8).wait(); }
      if (tscall < 256) { fa.ts = tsb; fa.tsidx = tscall; ts_n.push_back(n); tscall++; }
      if (tscall == 256) {
        tscall++;
        c->q.wait();
        std::vector<uint64_t> h(256 * 54 * 8); c->q.memcpy(h.data(), tsb, h.size() * 8).wait();
        for (int kind = 1; kind <= 3; kind += 2) {
          double sum[6] = {0, 0, 0, 0, 0, 0}, skew_start = 0, skew_end = 0, wait1 = 0, wait2 = 0; int cnt = 0;
          for (int ci = 0; ci < 256; ci++) {
            if (ts_n[ci] != kind) continue;
            const int nw = kind * 9; uint64_t t0 = ~0ull, mx_s = 0, mn_e = ~0ull, mx_e = 0;
            for (int w = 0; w < nw; w++) { const uint64_t *r = &h[((size_t)ci * 54 + w) * 8]; t0 = std::min(t0, r[0]); mx_s = std::max(mx_s, r[0]); mn_e = std::min(mn_e, r[5]); mx_e = std::max(mx_e, r[5]); }
            skew_start += (double)(mx_s - t0); skew_end += (double)(mx_e - mn_e);
            for (int w = 0; w < nw; w++) { const uint64_t *r = &h[((size_t)ci * 54 + w) * 8];
              for (int q = 1; q < 6; q++) sum[q] += (double)(r[q] - r[q - 1]); wait1 += (double)(r[6] - r[2]); wait2 += (double)(r[7] - r[6]); }
            cnt += nw;
          }
          if (cnt) { const double tick = 1.0 / 2400.0;  // us per rdtsc tick (about 2.4 GHz)
            int ncalls = 0; for (int ci = 0; ci < 256; ci++) ncalls += ts_n[ci] == kind;
            fprintf(stderr, "ctl timeline [%d stream(s), %d calls, per work-group mean, us]: phase0 (pairnorm+down partials) %.2f | wait barrier1 %.2f | hid sum + gain/forget/blend %.2f | wait barrier2 %.2f | norm + store %.2f | total %.2f ; launch skew (last start - first start) %.2f, finish skew %.2f\n",
              kind, ncalls, sum[1] * tick / cnt, sum[2] * tick / cnt, sum[3] * tick / cnt, sum[4] * tick / cnt, sum[5] * tick / cnt, (sum[1] + sum[2] + sum[3] + sum[4] + sum[5]) * tick / cnt, skew_start * tick / ncalls, skew_end * tick / ncalls);
            fprintf(stderr, "   of which: hid partial sums + A packing %.2f | gain/forget GEMV + tanh + blend, unit 0 %.2f | unit 1 %.2f\n", wait1 * tick / cnt, wait2 * tick / cnt, (sum[3] - wait1 - wait2) * tick / cnt); }
        }
      }
    }
    fa.bar = bar; fa.err = err; fa.dbg = getenv("XIK_CTL_DBG") ? atoi(getenv("XIK_CTL_DBG")) : 0;
    fa.base = expected; expected += (uint32_t)(full ? 2 : 1) * n * 9;  // the counter is shared by every call: targets are running totals of work-groups
    if (full) { if (ctl_tv == 2) k_ctl_fused<2, true>(c, fa, n); else k_ctl_fused<0, true>(c, fa, n); }
    else { if (ctl_tv == 2) k_ctl_fused<2>(c, fa, n); else k_ctl_fused<0>(c, fa, n); }
    if (check) {
      c->q.wait();
      std::vector<float> a_(n * D), b_(n * D), ha(n * 64), hb(n * 64); uint32_t e_ = 0;
      for (int j = 0; j < n; j++) {
        c->q.memcpy(a_.data() + (size_t)j * D, out[j], D * 4); c->q.memcpy(b_.data() + (size_t)j * D, chk + (size_t)j * D, D * 4);
        c->q.memcpy(ha.data() + j * 64, c->hid3[j], 256); if (full) c->q.memcpy(hb.data() + j * 64, hchk + j * 64, 256);
      }
      c->q.memcpy(&e_, err, 4); c->q.wait();
      thread_local double hn = 0, hm = 0;
      if (full) for (int i = 0; i < n * 64; i++) {
        hn++; const bool bad = sycl::bit_cast<uint32_t>(ha[i]) != sycl::bit_cast<uint32_t>(hb[i]); hm += bad;
        thread_local int shown = 0;
        if (bad && shown < 12) { shown++; fprintf(stderr, "hid mismatch call %ld stream %d row %d: ref %.9g (0x%08x) fused %.9g (0x%08x)\n", g_chk.calls, i / 64, i % 64, ha[i], sycl::bit_cast<uint32_t>(ha[i]), hb[i], sycl::bit_cast<uint32_t>(hb[i])); }
      }
      for (int i = 0; i < n * D; i++) {
        g_chk.n++;
        uint32_t ua = sycl::bit_cast<uint32_t>(a_[i]), ub = sycl::bit_cast<uint32_t>(b_[i]);
        if (ua != ub) { g_chk.mism++; double d = std::fabs((double)a_[i] - (double)b_[i]); g_chk.maxabs = std::max(g_chk.maxabs, d);
          long du = std::labs((long)(ua >> 16) - (long)(ub >> 16)); g_chk.maxulp = std::max(g_chk.maxulp, (double)du); }
      }
      if (++g_chk.calls % 480 == 0)
        fprintf(stderr, "ctl-check [mode %d, tanh variant %d]: %ld calls, %.0f outputs, mismatching %.4f%%, max |diff| %.3e, max diff %.0f bf16-ulp, hid mismatches %.0f / %.0f, barrier timeouts %u\n", ctl_mode, ctl_tv, g_chk.calls, g_chk.n, 100.0 * g_chk.mism / g_chk.n, g_chk.maxabs, g_chk.maxulp, hm, hn, e_);
    }
    return;
  }
  gemv_multi(c, g2, T);
  k_blend(c, ba, T);
}

// two-GPU exchange of the w2 output rows after a split expert layer: this device computed the pairs of slots [4 role, 4 role + 4), the partner the others.
// One work-group of 36 threads (64 floats each): write own rows (L1 / L2 uncached, straight to host memory), system fence, flag; wait for the partner's flag
// (atomic add of 0, hard budget: on timeout the rows are left as they are and a counter is incremented); read the partner's rows.
static void k_mg_xchg(xik_ctx *c) {
  MgBox *b = c->mg; const int role = c->mg_role; const uint32_t seq = ++c->mg_seq;
  const int32_t *desc = c->desc; float *yp = c->yp_part;
  constexpr int NTT = D / 64;
  c->q.parallel_for(nd_range<1>(NTT, NTT), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    const int t = (int)it.get_local_id(0), par = (int)(seq & 1u);
    float *mine = b->data + (size_t)(par * 2 + role) * TOPK * D, *theirs = b->data + (size_t)(par * 2 + (1 - role)) * TOPK * D;
#pragma unroll
    for (int k = 0; k < 4; k++) {
      const int p = desc[(4 * role + k) * 16 + 2];
      simd<float, 64> v = block_load<float, 64>(yp + (size_t)p * D + t * 64);
      block_store<float, 64>(mine + (size_t)p * D + t * 64, v, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::uncached>});
    }
    fence<memory_kind::global, fence_flush_op::none, fence_scope::system>();
    barrier();
    if (t == 0) {
      simd<uint32_t, 16> f = seq;
      block_store<uint32_t, 16>(b->flag + role * 16, f, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::uncached>});
      uint32_t left = 400000;
      while (left && atomic_update<atomic_op::add, uint32_t, 1>(b->flag + (1 - role) * 16, simd<uint32_t, 1>(0), simd<uint32_t, 1>(0))[0] < seq) left--;
      if (!left) atomic_update<atomic_op::inc, uint32_t, 1>(b->flag + 48 + role, simd<uint32_t, 1>(0));
    }
    barrier();
#pragma unroll
    for (int k = 0; k < 4; k++) {
      const int p = desc[(4 * (1 - role) + k) * 16 + 2];
      simd<float, 64> v = block_load<float, 64>(theirs + (size_t)p * D + t * 64, properties{cache_hint_L1<cache_hint::uncached>, cache_hint_L2<cache_hint::uncached>});
      v.copy_to(yp + (size_t)p * D + t * 64);
    }
  });
}
static void ensure_ablk(xik_ctx *c) {
  if (g_ablk_built) return;
  g_ablk_built = true;
  c->q.wait();
  size_t tot_all = 0;
  for (int l = 0; l < NLAYER; l++) {
    const LayerW &lw = c->L[l];
    const void *keys[9] = {lw.wq, lw.wr, lw.sink, lw.gate_attn, lw.wk, lw.wv, lw.k_dynw, lw.v_dynw, lw.wo};
    auto al = [](size_t x) { return (x + 255) & ~(size_t)255; };
    size_t tot = 0, wo_off = 0;
    for (int i = 0; i < 9; i++) { auto it = g_w4alt.find(keys[i]); if (it == g_w4alt.end()) continue; if (i == 8) wo_off = tot; tot += al(it->second.wb) + al(it->second.sb); }
    if (!tot) continue;
    uint8_t *blk = (uint8_t *)sycl::aligned_alloc_device(4096, tot + 4096, c->q.q);
    size_t off = 0;
    for (int i = 0; i < 9; i++) {
      auto it = g_w4alt.find(keys[i]); if (it == g_w4alt.end()) continue;
      W4Alt &w = it->second;
      uint8_t *nw = blk + off; c->q.q.memcpy(nw, w.w, w.wb).wait(); off += al(w.wb);
      uint8_t *ns = blk + off; c->q.q.memcpy(ns, w.sz, w.sb).wait(); off += al(w.sb);
      sycl::free((void *)w.w, c->q.q); sycl::free((void *)w.sz, c->q.q);
      w.w = (const uint32_t *)nw; w.sz = (const uint32_t *)ns;
    }
    g_ablk[l] = AttnBlk{blk, tot, wo_off};
    tot_all += tot;
  }
  fprintf(stderr, "PFX: attention weights relocated into per-layer blocks, %.1f MB total (%.2f MB per layer)\n", tot_all / 1e6, tot_all / 24e6);
}
static size_t pfx_kb(const char *name) { const char *v = getenv(name); return v ? (size_t)atoi(v) * 1024 : 0; }
static void pf_set(const AttnBlk &b, size_t off, size_t n) { if (!b.base || off >= b.bytes) { g_pf = PfSlot{}; return; } g_pf = PfSlot{b.base + off, std::min(n, b.bytes - off)}; }
void run_layer(xik_ctx *c, Fwd &f, int layer, int pass, int T, int pos0, bool have_msg) {
  static const bool pfx = getenv("XIK_PFX") && atoi(getenv("XIK_PFX")) != 0;
  static const size_t pf_kv = pfx_kb("XIK_PF_KV"), pf_at = pfx_kb("XIK_PF_ATTN"), pf_ro = pfx_kb("XIK_PF_ROUTER"), pf_aq = pfx_kb("XIK_PF_ACTQ"), pf_co = pfx_kb("XIK_PF_COMB");
  const bool pfon = pfx && T == 1;
  if (pfon) ensure_ablk(c);
  const int pf_nl = (layer == CORE1 - 1 && pass < NPASS - 1) ? CORE0 : (layer + 1 < NLAYER ? layer + 1 : -1);
  const LayerW &lw = c->L[layer];
  const int slot = slot_of(layer, pass);
  const bool local = is_local(layer);
  const bool boundary = layer % BLK == 0;
  const int par = c->cpar[slot];
  float *st_old = c->convst[slot][par], *st_new = c->defer ? nullptr : c->convst[slot][1 - par];
  float *inp[3];
  float *kb0 = c->kb, *vb0 = c->vb, *ao0 = c->ao2, *mo0 = c->moe_o;
  if (c->defer) { c->kb = c->sv_k[slot]; c->vb = c->sv_v[slot]; c->ao2 = c->sv_a[slot]; c->moe_o = c->sv_m[slot]; }

  // ---- attention inputs via attention-residual mix
  const float *attn_src[3];
  bool chained_norm = false;
  if (layer > 0) {
    int nq = local ? 1 : 3;
    MixArgs a{};
    for (int b = 0; b < f.nb; b++) a.st[b] = f.blk[b];
    a.st[f.nb] = f.cur;
    a.ns = f.nb + 1;
    a.nq = nq;
    const float *qp = c->attnres_q[layer - 1];
    for (int j = 0; j < nq; j++) { a.qry[j] = qp + (size_t)j * D; a.out[j] = c->mix[j]; }
    for (int j = 0; j < 3; j++) attn_src[j] = c->mix[local ? 0 : j];
    bool done = false;
    if (T == 1 && !have_msg && (chain_mask() & 1) && !(abl_mask() & 256)) {  // fused mix + norm (one launch)
      NormArgs na{};
      na.n = nq;
      const uint16_t *nw3[3] = {local ? lw.attn_norm : lw.q_norm, lw.k_norm, lw.v_norm};
      for (int j = 0; j < nq; j++) { na.x[j] = attn_src[j]; na.w[j] = nw3[j]; na.out[j] = c->in[j]; }
      done = chained_norm = k_chain(c, nullptr, a, &na);
    }
    if (!done && !(abl_mask() & 256)) k_mix(c, a, T);
  } else {
    for (int j = 0; j < 3; j++) attn_src[j] = f.cur;
  }
  phase(c, P_MIX);

  if (have_msg) {
    int cid[3] = {0, 1, 2};
    const float *dest[3] = {attn_src[0], attn_src[1], attn_src[2]}, *msg[3] = {c->msg[0], c->msg[1], c->msg[2]};
    const uint16_t *nw[3];
    float *out[3] = {c->in[0], c->in[1], c->in[2]};
    for (int j = 0; j < 3; j++) nw[j] = local ? lw.attn_norm : (j == 0 ? lw.q_norm : j == 1 ? lw.k_norm : lw.v_norm);
    run_ctl(c, lw, cid, 3, dest, msg, nw, out, T);
    for (int j = 0; j < 3; j++) inp[j] = c->in[j];
    phase(c, P_LOOP);
  } else if (chained_norm) {
    for (int j = 0; j < 3; j++) inp[j] = local ? c->in[0] : c->in[j];
    phase(c, P_NORM);
  } else if (local) {
    NormArgs na{};
    na.n = 1; na.x[0] = attn_src[0]; na.w[0] = lw.attn_norm; na.out[0] = c->in[0];
    k_wnorm(c, na, T);
    inp[0] = inp[1] = inp[2] = c->in[0];
    phase(c, P_NORM);
  } else {
    NormArgs na{};
    na.n = 3;
    const uint16_t *nw[3] = {lw.q_norm, lw.k_norm, lw.v_norm};
    for (int j = 0; j < 3; j++) { na.x[j] = attn_src[j]; na.w[j] = nw[j]; na.out[j] = c->in[j]; inp[j] = c->in[j]; }
    k_wnorm(c, na, T);
    phase(c, P_NORM);
  }

  if (as_on()) { as_rec(c, layer, 0, inp[0], D, T); if (!local) { as_rec(c, layer, 1, inp[1], D, T); as_rec(c, layer, 2, inp[2], D, T); } }
  // ---- projections: one launch
  {
    GArgs g;
    g.add(lw.wq, inp[0], D, c->qb, QD, QD, D, false);
    g.add(lw.wr, inp[0], D, c->rb, RD, RD, D, false);
    g.add(lw.sink, inp[0], D, c->sinkb, NH, NH, D, false);
    g.add(lw.gate_attn, inp[0], D, c->gateb, QD, QD, D, false);
    g.add(lw.wk, inp[1], D, c->kb, KVD, KVD, D, true);
    g.add(lw.wv, inp[2], D, c->vb, KVD, KVD, D, true);
    if (!local) {
      g.add(lw.k_dynw, inp[1], D, c->dynk, 32, 32, D, false);
      g.add(lw.v_dynw, inp[2], D, c->dynv, 32, 32, D, false);
    }
    gemv_multi(c, g, T);
  }
  phase(c, P_GEMV_ATTN);
  { static const bool f3 = !getenv("XIK_FUSE3") || atoi(getenv("XIK_FUSE3")) != 0; if (!f3 || (abl_mask() & 64)) k_qr_clip(c, lw, T); }
  static const bool fkva = getenv("XIK_FUSE_KVA") && atoi(getenv("XIK_FUSE_KVA")) != 0;  // default off: no measurable gain, not bit-identical
  static const int atp_k = getenv("XIK_ATTNP") ? atoi(getenv("XIK_ATTNP")) : 4;
  static const bool f3_k = !getenv("XIK_FUSE3") || atoi(getenv("XIK_FUSE3")) != 0;
  if (fkva && T == 1 && atp_k == 4 && f3_k && !(abl_mask() & 64)) { k_attn_kv<4>(c, lw, slot, local); phase(c, P_KV); }
  else {
  if (pfon) pf_set(g_ablk[layer], g_ablk[layer].wo_off, pf_kv);
  k_kv(c, lw, slot, local, T, pos0);
  phase(c, P_KV);
  if (pfon) pf_set(g_ablk[layer], g_ablk[layer].wo_off + pf_kv, pf_at);
  k_attn(c, lw, slot, local, T, pos0);
  }
  phase(c, P_ATTN);
  if (as_on()) as_rec(c, layer, 3, c->attn_o, QD, T);
  static const int ksd_wo = getenv("XIK_KSD_WO") ? atoi(getenv("XIK_KSD_WO")) : 32;
  gemv_bf16(c, lw.wo, c->attn_o, QD, c->ao2, D, D, QD, T, true, ksd_wo, 2);
  phase(c, P_WO);

  // ---- attn short conv, residual / block bookkeeping
  ConvArgs ca_pending{}; bool have_ca = false;
  {
    float *dst;
    const float *addto = nullptr;
    if (boundary) {
      f.blk[f.nb++] = f.cur;
      f.cur = f.pop();
      dst = f.cur;
    } else {
      dst = f.cur;
      addto = f.cur;
    }
    ConvArgs a{c->ao2, st_old + 6 * KVD, st_new ? st_new + 6 * KVD : nullptr, dst, addto, D, T, lw.attn_conv, nullptr, nullptr, 0, 2.2360679775f};
    if (T == 1 && (chain_mask() & 2) && !abl_mask()) { ca_pending = a; have_ca = true; } else k_conv(c, a);
  }
  phase(c, P_CONV);

  // ---- MLP input mix
  bool chained2 = false;
  {
    MixArgs a{};
    for (int b = 0; b < f.nb; b++) a.st[b] = f.blk[b];
    a.st[f.nb] = f.cur;
    a.ns = f.nb + 1;
    a.nq = 1;
    a.qry[0] = c->attnres_mlp[layer];
    a.out[0] = c->mix[0];
    if (have_ca) {
      NormArgs na{};
      na.n = 1; na.x[0] = c->mix[0]; na.w[0] = lw.mlp_norm; na.out[0] = c->in[0];
      if (k_chain(c, &ca_pending, a, have_msg ? nullptr : &na)) chained2 = !have_msg;
      else { k_conv(c, ca_pending); if (!(abl_mask() & 512)) k_mix(c, a, T); }
    } else if (!(abl_mask() & 512)) k_mix(c, a, T);
  }
  phase(c, P_MIX);
  if (chained2) {
    phase(c, P_NORM);
  } else if (have_msg) {
    int cid[1] = {3};
    const float *dest[1] = {c->mix[0]}, *msg[1] = {c->msg[3]};
    const uint16_t *nw[1] = {lw.mlp_norm};
    float *out[1] = {c->in[0]};
    run_ctl(c, lw, cid, 1, dest, msg, nw, out, T);
    phase(c, P_LOOP);
  } else {
    NormArgs na{};
    na.n = 1; na.x[0] = c->mix[0]; na.w[0] = lw.mlp_norm; na.out[0] = c->in[0];
    k_wnorm(c, na, T);
    phase(c, P_NORM);
  }

  // ---- MoE
  static const bool rfuse = !getenv("XIK_RFUSE") || atoi(getenv("XIK_RFUSE")) != 0;
  const bool fr = fuse_route() && T == 1 && !use_int8() && !getenv("XIK_OLD_FP8");
  static const bool rr_active = getenv("XIK_ROUTE_REPLAY") || (getenv("XIK_ROUTE_REC") && atoi(getenv("XIK_ROUTE_REC")));
  static const bool rgrp = !getenv("XIK_RGRP") || atoi(getenv("XIK_RGRP")) != 0;  // router launch also converts the MLP input and builds the expert groups
  const bool fused_grp = rfuse && rgrp && T == 1 && !fr && !rr_active && !abl_mask();
  if (rfuse && T == 1 && !fr && !rr_active && !abl_mask()) { if (pfon && pf_nl >= 0) pf_set(g_ablk[pf_nl], 0, pf_ro); router_fused(c, lw, fused_grp, (fused_grp && lw.w3p) ? p3_bufs(c).aq1 : nullptr); }
  else {
    static const bool rtr_t = !getenv("XIK_RTR_T") || atoi(getenv("XIK_RTR_T")) != 0;  // default on  // T > 1 logits with the router_fused arithmetic (bit-identical to T == 1)
    if (rtr_t && exact_mode() && rfuse && T > 1 && !fr && !rr_active && !abl_mask()) router_logits_T(c, lw, T);
    else gemv_bf16_old(c, lw.router, c->in[0], D, c->tmp1, NE, NE, D, T, false);
    if (fr) k_route_fused1(c, lw); else k_router(c, lw, T);
  }
  phase(c, P_MOE_ROUTE);
  {
    if (be_min() >= 0 && pos0 >= be_min()) {  // XIK_BYTES_EST (diagnostic, host sync)
      be_size(c);
      std::vector<int32_t> r((size_t)T * TOPK); c->q.wait(); c->q.memcpy(r.data(), c->ridx, r.size() * 4).wait();
      bool u[NE] = {false}; int dist = 0; for (int v : r) if (v >= 0 && v < NE && !u[v]) { u[v] = true; dist++; }
      const double kvrow = (double)KVD * ((c->kbf16 ? 2 : 4) + 4);
      const long seen = is_local(layer) ? std::min<long>(pos0 + T, WIN) : (long)pos0 + T;
      g_be.exp += dist * g_eb[layer]; g_be.dense += g_db[layer]; g_be.attn += g_ab[layer]; g_be.kv += seen * kvrow; g_be.moe++; g_be.dist += dist;
      if (g_ppos >= 0 && (int)g_pcum.size() == T) {
        bool w[NE] = {false}; int dd = 0;
        for (int t = 0; t < T; t++) { for (int k = 0; k < TOPK; k++) { int v = r[t * TOPK + k]; if (v >= 0 && v < NE && !w[v]) { w[v] = true; dd++; } } g_pcum[t] += dd * g_eb[layer]; }
        g_pfix += g_db[layer] + seen * kvrow;
      }
    }
    static const bool droute = getenv("XIK_DIAG_ROUTE") != nullptr;  // diagnostic only: host copy of the chosen experts of every token (host sync per layer)
    if (droute) {
      std::vector<int32_t> r((size_t)T * TOPK); c->q.wait(); c->q.memcpy(r.data(), c->ridx, r.size() * 4).wait();
      for (int t = 0; t < T; t++) { std::array<int32_t, TOPK> a; for (int k = 0; k < TOPK; k++) a[k] = r[t * TOPK + k]; g_diag_route[{layer, pass, pos0 + t}] = a; }
    }
  }
  {
    static const bool rstat = getenv("XIK_ROUTE_STATS") != nullptr;  // diagnostic: distinct experts / tokens per expert of every MoE call with T > 1 (host sync per call)
    if (rstat && T > 1) {
      thread_local long calls = 0, sumdist = 0, sumpairs = 0, hist[17] = {0}; thread_local int tcur = 0;
      c->q.wait();
      std::vector<int32_t> r((size_t)T * TOPK); c->q.memcpy(r.data(), c->ridx, r.size() * 4).wait();
      int cnt[NE] = {0}; for (int v : r) cnt[v]++;
      int dist = 0; for (int e = 0; e < NE; e++) if (cnt[e]) { dist++; hist[std::min(cnt[e], 16)]++; }
      calls++; sumdist += dist; sumpairs += (long)T * TOPK; tcur = T;
      if (calls % 400 == 0) {
        fprintf(stderr, "route-stats T=%d: %ld calls, distinct experts/call %.1f, tokens per used expert %.2f, expert-count histogram (1..16+):", tcur, calls, (double)sumdist / calls, (double)sumpairs / std::max(1L, sumdist));
        for (int k = 1; k <= 16; k++) fprintf(stderr, " %ld", hist[k]);
        fprintf(stderr, "\n");
      }
    }
  }
  int np = T * TOPK;
  int nks = 1;
  if (is_mxfp8(layer)) {
    if (use_int8()) {
      int slots = std::min(NE, np);
      k_group(c, np, T);
      k_quant_act16(c, c->in[0], D, D, T, c->ahi, c->alo, c->asx);
      moe_i8g(c, lw.w13, lw.w13_s, c->ahi, c->alo, c->asx, D, true, T, slots, 2 * FI, D, c->gu_part, 2 * FI);
      phase(c, P_MOE_W13);
      nks = 1;
      k_act(c, np, 1);
      k_quant_act16(c, c->act, FI, FI, np, c->ahi, c->alo, c->asx);
      moe_i8g(c, lw.w2, lw.w2_s, c->ahi, c->alo, c->asx, FI, false, T, slots, D, FI, c->yp_part, D);
    } else if (getenv("XIK_OLD_FP8")) {
      expert_fp8<true>(c, lw, c->in[0], D, c->gu_part, 2 * FI, c->ridx, np, 2 * FI, D);
      phase(c, P_MOE_W13);
      k_act(c, np, 1);
      expert_fp8<false>(c, lw, c->act, FI, c->yp_part, D, c->ridx, np, D, FI);
    } else {
      if (!fr && !fused_grp) { if (fuse2_mask() & 1 && !(abl_mask())) k_cvt_group(c, c->in[0], c->x16_in, (size_t)T * D, np, T); else { k_cvt_f16(c, c->in[0], c->x16_in, (size_t)T * D);
      k_group(c, np, T); } }
      int slots = std::min(NE, np);
      nks = fp8_ks();
      moe_fp8g(c, lw.w13, lw.w13_s, c->x16_in, D, true, T, slots, 2 * FI, D, c->gu_part, 2 * FI, (size_t)np * 2 * FI);
      phase(c, P_MOE_W13);
      k_act(c, np, nks);
      moe_fp8g(c, lw.w2, lw.w2_s, c->x16_act, FI, false, T, slots, D, FI, c->yp_part, D, (size_t)np * D);
    }
  } else {
    int mcfg = (c->moe_cfg >= 0) ? c->moe_cfg : 1;  // one K split for every T: results must not depend on the verify width
    nks = MOE_CFGS[mcfg].ks;
    if (!fr && !fused_grp) { if (fuse2_mask() & 1 && !(abl_mask())) k_cvt_group(c, c->in[0], c->x16_in, (size_t)T * D, np, T); else { k_cvt_f16(c, c->in[0], c->x16_in, (size_t)T * D);
    k_group(c, np, T); } }
    int slots = std::min(NE, np);
    if (lw.w3p && nks == 1) {  // planar INT3 experts on native u2 x s8 DPAS
      P3Bufs &pb = p3_bufs(c);
      if (!(fused_grp && T == 1)) k_aq(c, c->in[0], D, T, D, pb.aq1, pb.as1, pb.sm1, false, true);
      static const bool mchain = getenv("XIK_MOECHAIN") && atoi(getenv("XIK_MOECHAIN")) != 0;
      // GPU-to-GPU exchange through shared host memory: the first full-model run with it took the host down (2026-11-30); never on by default
      static const bool msplit = getenv("XIK_MGPU_SPLIT_UNSAFE") && atoi(getenv("XIK_MGPU_SPLIT_UNSAFE")) != 0;
      if (c->mg && msplit && T == 1 && fused_grp && np == TOPK) {  // two-GPU mode: 4 of the 8 expert slots on each device, w2 rows exchanged
        moe_p3g(c, lw.w13, lw.w13_s, pb.aq1, pb.as1, pb.sm1, true, T, 4, 2 * FI, D, c->gu_part, (size_t)np * 2 * FI, 2 * FI, 4 * c->mg_role);
        k_act_q(c, np, pb.aq2);
        moe_p3g(c, lw.w2, lw.w2_s, pb.aq2, pb.as2, pb.sm2, false, T, 4, D, FI, c->yp_part, (size_t)np * D, D, 4 * c->mg_role);
        k_mg_xchg(c);
      } else
      if (mchain && T == 1 && fused_grp) moe_chain(c, lw, np);
      else {
      moe_p3g(c, lw.w13, lw.w13_s, pb.aq1, pb.as1, pb.sm1, true, T, slots, 2 * FI, D, c->gu_part, (size_t)np * 2 * FI, 2 * FI);
      phase(c, P_MOE_W13);
      if (pfon && pf_nl >= 0) pf_set(g_ablk[pf_nl], pf_ro, pf_aq);
      k_act_q(c, np, pb.aq2);
      moe_p3g(c, lw.w2, lw.w2_s, pb.aq2, pb.as2, pb.sm2, false, T, slots, D, FI, c->yp_part, (size_t)np * D, D);
      }
    } else {
    if (lw.w3_13) moe_w3g(c, lw.w13, lw.w13_s, c->x16_in, D, true, T, slots, 2 * FI, D, c->gu_part, (size_t)np * 2 * FI, 2 * FI);
    else moe_fp4g(c, mcfg, lw.w13, lw.w13_s, c->x16_in, D, true, lw.w13_amax, lw.w13_den, T, slots, 2 * FI, D, c->gu_part,
             (size_t)np * 2 * FI, 2 * FI);
    phase(c, P_MOE_W13);
    k_act(c, np, nks);
    if (lw.w3_2) moe_w3g(c, lw.w2, lw.w2_s, c->x16_act, FI, false, T, slots, D, FI, c->yp_part, (size_t)np * D, D);
    else moe_fp4g(c, mcfg, lw.w2, lw.w2_s, c->x16_act, FI, false, lw.w2_amax, lw.w2_den, T, slots, D, FI, c->yp_part,
             (size_t)np * D, D);
    }
  }
  {
    ConvArgs a{c->moe_o, st_old + 6 * KVD + 3 * D, st_new ? st_new + 6 * KVD + 3 * D : nullptr, f.cur, f.cur, D, T, lw.mlp_conv, nullptr, nullptr, 0, 2.2360679775f};
    if (T == 1 && (fuse2_mask() & 2) && !abl_mask()) { if (pfon && pf_nl >= 0) pf_set(g_ablk[pf_nl], pf_ro + pf_aq, pf_co); k_combine_conv(c, nks, a); phase(c, P_MOE_W2); }
    else { k_moe_combine(c, T, nks); phase(c, P_MOE_W2); k_conv(c, a); }
  }
  if (!c->defer) c->cpar[slot] = 1 - par;
  c->kb = kb0; c->vb = vb0; c->ao2 = ao0; c->moe_o = mo0;
  phase(c, P_CONV);
  {
    static const int awpf = getenv("XIK_AWPF") ? atoi(getenv("XIK_AWPF")) : 0;  // 1: prefetch kernel in the main queue, 2: in a second queue
    if (awpf && T <= 16 && getenv("XIK_AWPF_KB")) ensure_ablk(c);
    if (awpf && T <= 16) { const int nl = (layer == CORE1 - 1 && pass < NPASS - 1) ? CORE0 : layer + 1; w4_prefetch_layer(c, nl, awpf == 2); }
  }
}


// ---- XIK_MGPU token-split experiment (not used by the engine): the MoE sub-layer of a layer for T > 1 rows, exactly the router + expert + combine launches of
// run_layer (copied for T > 1: no T == 1 fusions, no diagnostics), reading c->in[0] (T x D) and writing c->moe_o (T x D, before the short conv).
static void moe_block_T(xik_ctx *c, int layer, int T) {
  const LayerW &lw = c->L[layer];
  static const bool rfuse = !getenv("XIK_RFUSE") || atoi(getenv("XIK_RFUSE")) != 0;
  static const bool rr_active = getenv("XIK_ROUTE_REPLAY") || (getenv("XIK_ROUTE_REC") && atoi(getenv("XIK_ROUTE_REC")));
  const bool fr = false, fused_grp = false;
  {
    static const bool rtr_t = !getenv("XIK_RTR_T") || atoi(getenv("XIK_RTR_T")) != 0;
    if (rtr_t && exact_mode() && rfuse && T > 1 && !fr && !rr_active && !abl_mask()) router_logits_T(c, lw, T);
    else gemv_bf16_old(c, lw.router, c->in[0], D, c->tmp1, NE, NE, D, T, false);
    k_router(c, lw, T);
  }
  const bool pfon = false; const int pf_nl = -1; const size_t pf_ro = 0, pf_aq = 0, pf_co = 0; (void)pfon; (void)pf_nl; (void)pf_ro; (void)pf_aq; (void)pf_co;
  int np = T * TOPK;
  int nks = 1;
  if (is_mxfp8(layer)) {
    if (use_int8()) {
      int slots = std::min(NE, np);
      k_group(c, np, T);
      k_quant_act16(c, c->in[0], D, D, T, c->ahi, c->alo, c->asx);
      moe_i8g(c, lw.w13, lw.w13_s, c->ahi, c->alo, c->asx, D, true, T, slots, 2 * FI, D, c->gu_part, 2 * FI);
      phase(c, P_MOE_W13);
      nks = 1;
      k_act(c, np, 1);
      k_quant_act16(c, c->act, FI, FI, np, c->ahi, c->alo, c->asx);
      moe_i8g(c, lw.w2, lw.w2_s, c->ahi, c->alo, c->asx, FI, false, T, slots, D, FI, c->yp_part, D);
    } else if (getenv("XIK_OLD_FP8")) {
      expert_fp8<true>(c, lw, c->in[0], D, c->gu_part, 2 * FI, c->ridx, np, 2 * FI, D);
      phase(c, P_MOE_W13);
      k_act(c, np, 1);
      expert_fp8<false>(c, lw, c->act, FI, c->yp_part, D, c->ridx, np, D, FI);
    } else {
      if (!fr && !fused_grp) { if (fuse2_mask() & 1 && !(abl_mask())) k_cvt_group(c, c->in[0], c->x16_in, (size_t)T * D, np, T); else { k_cvt_f16(c, c->in[0], c->x16_in, (size_t)T * D);
      k_group(c, np, T); } }
      int slots = std::min(NE, np);
      nks = fp8_ks();
      moe_fp8g(c, lw.w13, lw.w13_s, c->x16_in, D, true, T, slots, 2 * FI, D, c->gu_part, 2 * FI, (size_t)np * 2 * FI);
      phase(c, P_MOE_W13);
      k_act(c, np, nks);
      moe_fp8g(c, lw.w2, lw.w2_s, c->x16_act, FI, false, T, slots, D, FI, c->yp_part, D, (size_t)np * D);
    }
  } else {
    int mcfg = (c->moe_cfg >= 0) ? c->moe_cfg : 1;  // one K split for every T: results must not depend on the verify width
    nks = MOE_CFGS[mcfg].ks;
    if (!fr && !fused_grp) { if (fuse2_mask() & 1 && !(abl_mask())) k_cvt_group(c, c->in[0], c->x16_in, (size_t)T * D, np, T); else { k_cvt_f16(c, c->in[0], c->x16_in, (size_t)T * D);
    k_group(c, np, T); } }
    int slots = std::min(NE, np);
    if (lw.w3p && nks == 1) {  // planar INT3 experts on native u2 x s8 DPAS
      P3Bufs &pb = p3_bufs(c);
      if (!(fused_grp && T == 1)) k_aq(c, c->in[0], D, T, D, pb.aq1, pb.as1, pb.sm1, false, true);
      static const bool mchain = getenv("XIK_MOECHAIN") && atoi(getenv("XIK_MOECHAIN")) != 0;
      // GPU-to-GPU exchange through shared host memory: the first full-model run with it took the host down (2026-11-30); never on by default
      static const bool msplit = getenv("XIK_MGPU_SPLIT_UNSAFE") && atoi(getenv("XIK_MGPU_SPLIT_UNSAFE")) != 0;
      if (c->mg && msplit && T == 1 && fused_grp && np == TOPK) {  // two-GPU mode: 4 of the 8 expert slots on each device, w2 rows exchanged
        moe_p3g(c, lw.w13, lw.w13_s, pb.aq1, pb.as1, pb.sm1, true, T, 4, 2 * FI, D, c->gu_part, (size_t)np * 2 * FI, 2 * FI, 4 * c->mg_role);
        k_act_q(c, np, pb.aq2);
        moe_p3g(c, lw.w2, lw.w2_s, pb.aq2, pb.as2, pb.sm2, false, T, 4, D, FI, c->yp_part, (size_t)np * D, D, 4 * c->mg_role);
        k_mg_xchg(c);
      } else
      if (mchain && T == 1 && fused_grp) moe_chain(c, lw, np);
      else {
      moe_p3g(c, lw.w13, lw.w13_s, pb.aq1, pb.as1, pb.sm1, true, T, slots, 2 * FI, D, c->gu_part, (size_t)np * 2 * FI, 2 * FI);
      phase(c, P_MOE_W13);
      if (pfon && pf_nl >= 0) pf_set(g_ablk[pf_nl], pf_ro, pf_aq);
      k_act_q(c, np, pb.aq2);
      moe_p3g(c, lw.w2, lw.w2_s, pb.aq2, pb.as2, pb.sm2, false, T, slots, D, FI, c->yp_part, (size_t)np * D, D);
      }
    } else {
    if (lw.w3_13) moe_w3g(c, lw.w13, lw.w13_s, c->x16_in, D, true, T, slots, 2 * FI, D, c->gu_part, (size_t)np * 2 * FI, 2 * FI);
    else moe_fp4g(c, mcfg, lw.w13, lw.w13_s, c->x16_in, D, true, lw.w13_amax, lw.w13_den, T, slots, 2 * FI, D, c->gu_part,
             (size_t)np * 2 * FI, 2 * FI);
    phase(c, P_MOE_W13);
    k_act(c, np, nks);
    if (lw.w3_2) moe_w3g(c, lw.w2, lw.w2_s, c->x16_act, FI, false, T, slots, D, FI, c->yp_part, (size_t)np * D, D);
    else moe_fp4g(c, mcfg, lw.w2, lw.w2_s, c->x16_act, FI, false, lw.w2_amax, lw.w2_den, T, slots, D, FI, c->yp_part,
             (size_t)np * D, D);
    }
  }
  k_moe_combine(c, T, nks);
}

}  // namespace

// near-tie diagnostics / fallback (XIK_TOP2=1): largest and second largest softcapped logit of every row (ties -> both equal), after k_softcap_argmax
static bool g_top2_req = false;  // xik_set_top2: the hybrid scheduler reads the top-1 / top-2 margin of every row (target confidence)
static bool top2_on() { static const bool on = getenv("XIK_TOP2") && atoi(getenv("XIK_TOP2")); return on || g_top2_req; }
extern "C" void xik_set_top2(xik_ctx *, int on) { g_top2_req = on != 0; }
static void k_top2(xik_ctx *c, int rows) {
  if (!g_top2) g_top2 = sycl::malloc_device<float>((size_t)2 * c->max_tokens, c->q.q);
  const float *lg = c->logits; float *o = g_top2;
  c->q.parallel_for(nd_range<1>((size_t)rows * 1024, 1024), [=](nd_item<1> it) {
    int r = it.get_group(0), l = it.get_local_id(0);
    auto g = it.get_group();
    float b1 = -3.0e38f, b2 = -3.0e38f;
    for (int i = l; i < VOCAB_U; i += 1024) { float v = lg[(size_t)r * VOCAB + i]; if (v > b1) { b2 = b1; b1 = v; } else if (v > b2) b2 = v; }
    float m1 = reduce_over_group(g, b1, maximum<float>());
    int nm = reduce_over_group(g, b1 == m1 ? 1 : 0, plus<int>());
    float m2 = reduce_over_group(g, b1 == m1 ? b2 : b1, maximum<float>());
    if (l == 0) { o[2 * r] = m1; o[2 * r + 1] = nm > 1 ? m1 : m2; }
  });
}
static void enqueue_body(xik_ctx *c, int T, int rows, bool out_argmax, int pos0) {
    Fwd f;
    for (int i = 9; i >= 0; i--) f.freel.push_back(c->pool[i]);
    f.cur = f.pop();
    {
      float *keep = c->stream;
      c->stream = f.cur;
      k_embed(c, T);
      c->stream = keep;
    }
    int vi = 0;
    auto trace = [&]() {
      if (c->trace_host) c->q.memcpy(c->trace_dev + (size_t)vi * T * D, f.cur, (size_t)T * D * 4);
      vi++;
    };
    auto capv = [&]() { if (vi == 5) k_capture(c, f.cur, 0, T); else if (vi == 23) k_capture(c, f.cur, 1, T); else if (vi == 41) k_capture(c, f.cur, 2, T); };
    for (int l = 0; l < CORE0; l++) { capv(); run_layer(c, f, l, 0, T, pos0, false); trace(); }
    static const int npass_use = getenv("XIK_PASSES") ? std::max(1, std::min(NPASS, atoi(getenv("XIK_PASSES")))) : NPASS;  // APPROXIMATE mode: fewer loop passes
    static const char *skip_env = getenv("XIK_SKIP_LAYERS");  // e.g. "17,16": layers (6..17) skipped in pass XIK_SKIP_PASS (default 2)
    static const int skip_pass = getenv("XIK_SKIP_PASS") ? atoi(getenv("XIK_SKIP_PASS")) : 2;
    static const unsigned skip_mask = [] { unsigned m = 0; if (const char *e = getenv("XIK_SKIP_LAYERS")) { for (const char *q = e; *q;) { int v = atoi(q); if (v >= CORE0 && v < CORE1) m |= 1u << (v - CORE0); while (*q && *q != ',') q++; if (*q) q++; } } return m; }();
    const bool skip_on = skip_env && skip_mask;
    for (int p = 0; p < npass_use; p++) {
      if (p > 0) {
        if (p > 1) { f.freel.push_back(f.bank[0]); f.freel.push_back(f.bank[1]); }
        // bank = [blocks[2], stream]; reset to the prelude state (blocks[0..1])
        f.bank[0] = f.blk[2];
        f.bank[1] = f.cur;
        f.blk[2] = nullptr;
        float *s5 = f.blk[1];
        f.cur = f.pop();
        c->q.memcpy(f.cur, s5, (size_t)T * D * 4);
        f.freel.push_back(s5);
        f.blk[1] = nullptr;
        f.nb = 1;  // blocks = [emb]; layer 6 (a boundary) re-appends the prelude stream
      }
      for (int l = CORE0; l < CORE1; l++) {
        if (skip_on && p == skip_pass && ((skip_mask >> (l - CORE0)) & 1)) {  // APPROXIMATE mode: layer skipped in this pass
          if (l % BLK == 0) {  // block boundary: keep the block bookkeeping, new stream starts as a copy of the old one
            f.blk[f.nb++] = f.cur;
            float *nc = f.pop();
            c->q.memcpy(nc, f.cur, (size_t)T * D * 4);
            f.cur = nc;
          }
          capv();
          trace();
          continue;
        }
        if (p > 0) {
          int ci = l - CORE0;
          MixArgs a{};
          a.st[0] = f.bank[0]; a.st[1] = f.bank[1]; a.ns = 2; a.nq = 4;
          a.qry[0] = c->xpass_q + (size_t)(2 * ci) * D;       a.out[0] = c->msg[0];  // attn
          a.qry[1] = c->xpass_kvq + (size_t)(2 * ci) * D;     a.out[1] = c->msg[1];  // k
          a.qry[2] = c->xpass_kvq + (size_t)(2 * ci + 1) * D; a.out[2] = c->msg[2];  // v
          a.qry[3] = c->xpass_q + (size_t)(2 * ci + 1) * D;   a.out[3] = c->msg[3];  // mlp
          if (!(abl_mask() & 1024)) k_mix(c, a, T);
          phase(c, P_LOOP);
        }
        capv();
        run_layer(c, f, l, p, T, pos0, p > 0);
        trace();
      }
    }
    for (int l = CORE1; l < NLAYER; l++) { capv(); run_layer(c, f, l, 0, T, pos0, false); trace(); }

    // ---- head: output mix, norm, unembed
    {
      MixArgs a{};
      for (int b = 0; b < f.nb; b++) a.st[b] = f.blk[b];
      a.st[f.nb] = f.cur;
      a.ns = f.nb + 1; a.nq = 1; a.qry[0] = c->attnres_out; a.out[0] = c->mix[0];
      if (!(abl_mask() & 4096)) k_mix(c, a, T);
      NormArgs na{};
      na.n = 1; na.x[0] = c->mix[0]; na.w[0] = c->final_norm; na.out[0] = c->in[0];
      k_wnorm(c, na, T);
      k_capture(c, c->in[0], 3, T);
    }
    const float *hx = out_argmax ? c->in[0] : c->in[0] + (size_t)(T - 1) * D;
    static const int ksd_head = getenv("XIK_KSD_HEAD") ? atoi(getenv("XIK_KSD_HEAD")) : KSD_DEFAULT;
    if (as_on()) as_rec(c, 0, 4, hx, D, rows);
    head_gemv(c, hx, D, c->logits, rows, false, ksd_head, 3);
    k_softcap_argmax(c, rows);
    if (top2_on()) k_top2(c, rows);
    phase(c, P_HEAD);
}

static int do_forward(xik_ctx *c, const int32_t *ids, int T, float *logits_last, int32_t *out_argmax, bool defer) {
  if (be_min() >= 0 && c->pos >= be_min()) {  // XIK_BYTES_EST
    be_size(c); g_be.passes++; g_be.rows += T; if (logits_last || out_argmax) g_be.head += g_headb;
    be_flush(); g_ppos = c->pos; g_pcum.assign(T, 0.0); g_pfix = (logits_last || out_argmax) ? g_headb : 0;
  }
  try {
    c->defer = defer;
    g_mode = defer ? XMode::Verify : (T == 1 ? XMode::Decode : XMode::Prefill);
    if (T < 1 || T > c->max_tokens) throw std::runtime_error("bad T");
    if (c->pos + T > c->max_ctx) throw std::runtime_error("context overflow");
    if (c->pos + T > 8192) throw std::runtime_error("log-scaling beyond 8192 tokens not implemented yet");
    const int pos0 = c->pos;
    auto t_fwd0 = std::chrono::steady_clock::now();
    if (c->prof) { c->q.wait(); c->tprev = std::chrono::steady_clock::now(); }
    int rows = out_argmax ? T : 1;
    c->q.memcpy(c->ids_d, ids, (size_t)T * 4);
    if (c->cap_pos + T - c->ing_pos > CAPR) throw std::runtime_error("drafter hidden-state backlog overflow (ingest more often)");
    int hdr[2] = {pos0, c->cap_pos};
    c->q.memcpy(c->dparams, hdr, 8);
    static const bool want_graph = getenv("XIK_GRAPH") != nullptr;
    bool use_graph = want_graph && out_argmax && !c->prof && !c->trace_host && T <= 8 && !c->graph_failed;
    if (use_graph)
      for (int sl = 1; sl < NSLOT; sl++) if (c->cpar[sl] != c->cpar[0]) use_graph = false;
    if (use_graph) {
      namespace gx = sycl::ext::oneapi::experimental;
      std::array<int, 4> key{T, rows, defer ? 1 : 0, c->cpar[0]};
      auto it = c->graphs.find(key);
      try {
        if (it == c->graphs.end()) {
          int saved[NSLOT];
          memcpy(saved, c->cpar, sizeof(saved));
          gx::command_graph<gx::graph_state::modifiable> g(c->q.q.get_context(), c->q.q.get_device());
          g.begin_recording(c->q.q);
          enqueue_body(c, T, rows, out_argmax != nullptr, pos0);
          g.end_recording();
          memcpy(c->cpar, saved, sizeof(saved));
          auto ge = std::make_shared<gx::command_graph<gx::graph_state::executable>>(g.finalize());
          it = c->graphs.emplace(key, ge).first;
        }
        c->q.q.ext_oneapi_graph(*it->second);
        if (!defer) for (int sl = 0; sl < NSLOT; sl++) c->cpar[sl] ^= 1;
      } catch (std::exception &ex) {
        fprintf(stderr, "xik: graph path disabled (%s)\n", ex.what());
        c->graph_failed = true;
        c->q.wait();
        throw;
      }
    } else {
      enqueue_body(c, T, rows, out_argmax != nullptr, pos0);
    }
    if (out_argmax) c->q.memcpy(out_argmax, c->am_d, (size_t)T * 4);
    if (logits_last) c->q.memcpy(logits_last, c->logits + (size_t)(rows - 1) * VOCAB, (size_t)VOCAB_U * 4);
    if (c->trace_host) c->q.memcpy(c->trace_host, c->trace_dev, (size_t)NSLOT * T * D * 4);
    static const bool timing = getenv("XIK_TIMING") != nullptr;
    auto t_sub = std::chrono::steady_clock::now();
    c->q.wait();
    if (timing) {
      auto t_end = std::chrono::steady_clock::now();
      c->prof_us[14] += std::chrono::duration<double, std::micro>(t_sub - t_fwd0).count();
      c->prof_us[15] += std::chrono::duration<double, std::micro>(t_end - t_fwd0).count();
    }
    if (defer) c->pend_T = T; else { c->pos += T; c->cap_pos += T; if (!c->has_dr) c->ing_pos = c->cap_pos; }
    c->defer = false;
    return 0;
  } catch (std::exception &e) {
    c->defer = false;
    g_err = e.what();
    return 1;
  }
}

static int xik_forward_impl(xik_ctx *c, const int32_t *ids, int T, float *logits_last, int32_t *out_argmax) {
  { thread_local bool once = false; if (!once) { once = true;if (getenv("XIK_ARGSZ")) fprintf(stderr, "kernel argument structs (bytes): W4Args %zu DArgs %zu GArgs %zu CtlFArgs %zu MixArgs %zu NormArgs %zu ConvArgs %zu PairArgs %zu BlendArgs %zu\n", sizeof(W4Args), sizeof(DArgs), sizeof(GArgs), sizeof(CtlFArgs), sizeof(MixArgs), sizeof(NormArgs), sizeof(ConvArgs), sizeof(PairArgs), sizeof(BlendArgs)); } }
  return do_forward(c, ids, T, logits_last, out_argmax, false);
}

// Speculative verification: runs T tokens without committing recurrent state; xik_commit(n) keeps the first n.
static int xik_verify_impl(xik_ctx *c, const int32_t *ids, int T, int32_t *out_argmax) {
  return do_forward(c, ids, T, nullptr, out_argmax, true);
}

static int xik_commit_impl(xik_ctx *c, int n) {
  try {
    if (n < 0 || n > c->pend_T) throw std::runtime_error("bad commit count");  // n == 0: drop the whole verify (conv state copied unchanged)
    for (int sl = 0; sl < NSLOT; sl++) k_commit_slot(c, sl, n);
    c->q.wait();
    c->pos += n;
    c->cap_pos += n;
    if (!c->has_dr) c->ing_pos = c->cap_pos;
    c->pend_T = 0;
    return 0;
  } catch (std::exception &e) {
    g_err = e.what();
    return 1;
  }
}

// Feed the next pending hidden-state rows (in order) into the drafter's context. Rows are kept in a ring, so plain
// target steps can run without touching the drafter and the backlog is ingested in one batch before drafting.
static void ingest_chunk(xik_ctx *c, int start, int n) {
  if (be_min() >= 0 && c->pos >= be_min()) { be_size(c); g_be.ingests++; g_be.ingest += DNL * g_ingb; be_flush(); if (be_log()) fprintf(g_plog, "I %.0f\n", DNL * g_ingb); }  // XIK_BYTES_EST
  const float *cap = c->cap + (size_t)start * 4 * D;
  for (int i = 0; i < DNL; i++) {
    auto &d = c->dl[i];
    d_mix(c, cap, n, c->d_alpha + i * 4, d.dfl, c->dctxn);
    GArgs g;
    g.add(d.kpc, c->dctxn, D, c->dkctx, KVD, KVD, D, true);
    g.add(d.vpc, c->dctxn, D, c->dvctx, KVD, KVD, D, true);
    gemv_multi(c, g, n);
    d_head_prep(c, c->dkctx, NKV, d.knc, true, c->dpos, n, c->dkc[i], d_local(i) ? RING : 0, true);
    d_head_prep(c, c->dvctx, NKV, nullptr, false, c->dpos, n, c->dvc[i], d_local(i) ? RING : 0, true);
  }
  // f_rnn: mix of the last context hidden with the markov head's row/norm
  d_mix(c, cap + (size_t)(n - 1) * 4 * D, 1, c->d_alpha + 12, c->mk_dfl, c->dfrnn);
  c->dpos += n;
  c->ing_pos += n;
}
extern "C" int xik_pending(xik_ctx *c) { return c->cap_pos - c->ing_pos; }
// Drop pending hidden states without feeding them to the drafter (its context then has a gap: only valid when the
// drafter will not be used again for this sequence).
static void xik_discard_pending_impl(xik_ctx *c) { c->ing_pos = c->cap_pos; }
static int xik_ingest_pending_impl(xik_ctx *c) {
  try {
    if (!c->has_dr) throw std::runtime_error("no drafter loaded");
    while (c->cap_pos > c->ing_pos) {
      int start = c->ing_pos % CAPR;
      int n = std::min({c->cap_pos - c->ing_pos, c->max_tokens, CAPR - start});
      ingest_chunk(c, start, n);
    }
    return 0;
  } catch (std::exception &e) {
    g_err = e.what();
    return 1;
  }
}

// Draft 7 tokens after `anchor` (the token the target has not processed yet).
static int xik_draft_impl(xik_ctx *c, int32_t anchor, int32_t *out7, float *conf7 = nullptr) {
  try {
    if (!c->has_dr) throw std::runtime_error("no drafter loaded");
    const int R = DB;
    if (be_min() >= 0 && c->pos >= be_min()) { be_size(c); g_be.drafts++; g_be.draft += g_mtpb; be_flush(); if (be_log()) fprintf(g_plog, "D %.0f\n", g_mtpb); }  // XIK_BYTES_EST
    c->q.memcpy(c->ids_d, &anchor, 4);
    c->q.memcpy(c->dtok + DCNT, &anchor, 4);
    {
      float *keep = c->stream;
      c->stream = c->dx;
      k_embed(c, 1);
      c->stream = keep;
    }
    d_mask_rows(c);
    for (int i = 0; i < DNL; i++) {
      auto &d = c->dl[i];
      d_addres(c, c->dx, c->dres, c->dsum, i == 0, (size_t)R * D);
      NormArgs na{};
      na.n = 1; na.x[0] = c->dsum; na.w[0] = d.inln; na.out[0] = c->dnorm;
      k_wnorm(c, na, R);
      GArgs g;
      g.add(d.qp, c->dnorm, D, c->dq, QD, QD, D, true);
      g.add(d.kp, c->dnorm, D, c->dk, KVD, KVD, D, true);
      g.add(d.vp, c->dnorm, D, c->dv, KVD, KVD, D, true);
      gemv_multi(c, g, R);
      d_head_prep(c, c->dq, NH, d.qn, true, c->dpos, R, c->dq, 0, false);   // in place (per-head, same group)
      d_head_prep(c, c->dk, NKV, d.kn, true, c->dpos, R, c->dk, 0, false);
      d_attn(c, i, c->dq, c->dk, c->dv, c->dat);
      gemv_bf16(c, d.op, c->dat, QD, c->dtmp, D, D, QD, R, true);
      d_addres(c, c->dtmp, c->dres, c->dsum, false, (size_t)R * D);
      NormArgs nb{};
      nb.n = 1; nb.x[0] = c->dsum; nb.w[0] = d.postln; nb.out[0] = c->dnorm;
      k_wnorm(c, nb, R);
      GArgs g2;
      g2.add(d.gp, c->dnorm, D, c->dg, DFF, DFF, D, true);
      g2.add(d.up, c->dnorm, D, c->du, DFF, DFF, D, true);
      gemv_multi(c, g2, R);
      d_silu_mul(c, c->dg, c->du, c->dact, (size_t)R * DFF);
      gemv_bf16(c, d.dp, c->dact, DFF, c->dx, D, D, DFF, R, true);
    }
    d_addres(c, c->dx, c->dres, c->dsum, false, (size_t)R * D);
    {
      NormArgs nf{};
      nf.n = 1; nf.x[0] = c->dsum; nf.w[0] = c->d_norm; nf.out[0] = c->dxf;
      k_wnorm(c, nf, R);
    }
    head_gemv(c, c->dxf + D, D, c->dbase, DCNT, true, KSD_DEFAULT, 0);
    d_mk_in(c);
    {
      GArgs g;
      g.add(c->mk_rw + 2 * DRANK, c->dmkin, 2 * D, c->dmkctx, 768, 768, 2 * D, false, 5120);
      gemv_multi(c, g, DCNT);
    }
    c->q.memset(c->dmkst, 0, DRANK * 4);
    for (int i = 0; i < DCNT; i++) {
      d_mk_state(c, i, 0);
      if (mkq_on()) { d_mk_logits8(c, i); d_argmax2(c, i); } else { d_mk_logits(c, i); d_argmax(c, i); }
    }
    if (conf7) {
      if (mkq_on()) c->q.memcpy(conf7, c->dconf, DCNT * 4);
      else for (int i = 0; i < DCNT; i++) conf7[i] = -1.f;
    }
    c->q.memcpy(out7, c->dtok, DCNT * 4).wait();
    return 0;
  } catch (std::exception &e) {
    g_err = e.what();
    return 1;
  }
}

// Device memory report (bytes): [0] weights (llm), [1] drafter weights+fold, [2] target KV, [3] drafter KV,
// [4] conv state + saved chunk inputs, [5] all allocations made by this library, [6] driver free, [7] driver total
extern "C" void xik_mem(xik_ctx *c, uint64_t *o) {
  uint64_t w = 0, d = 0;
  for (auto &kv : c->tensors) (kv.first.rfind("mtp.", 0) == 0 ? d : w) += kv.second.bytes;
  d += c->foldW ? (uint64_t)VOCAB * DRANK * 2 + (uint64_t)VOCAB * 2 : 0;
  uint64_t kvb = 0, dkv = 0, cs = 0;
  for (int s = 0; s < NSLOT; s++) {
    int layer = s < NLAYER ? s : CORE0 + (s - NLAYER) % NCORE;
    size_t cap = is_local(layer) ? RING : (size_t)c->max_ctx;
    kvb += cap * KVD * 4 * 2;
    cs += 2ull * 3 * (2 * KVD + 2 * D) * 4 + (uint64_t)c->max_tokens * (2 * KVD + 2 * D) * 4;
  }
  if (c->has_dr)
    for (int i = 0; i < DNL; i++) dkv += (d_local(i) ? (size_t)RING : (size_t)c->max_ctx) * KVD * 4 * 2;
  o[0] = w; o[1] = d; o[2] = kvb; o[3] = dkv; o[4] = cs; o[5] = g_alloc_total;
  auto dev = c->q.get_device();
  o[6] = dev.has(sycl::aspect::ext_intel_free_memory) ? dev.get_info<sycl::ext::intel::info::device::free_memory>() : 0;
  o[7] = dev.get_info<sycl::info::device::global_mem_size>();
}

extern "C" void xik_set_moe_cfg(xik_ctx *c, int cfg) { c->moe_cfg = cfg; }

// Micro-benchmark of one NVFP4 expert kernel run back to back: kind 0 = w13, 1 = w2; T tokens, 8 experts each
// (distinct per token). Returns average microseconds per call and the bytes of expert weights it touches.

// ---------------------------------------------------------------- NVFP4 micro-benchmark variants (benchmark only, not used in inference)
// Same thread mapping / memory layout / NB=2 software pipeline as moe_fp4g_t<1,2> at T=1, w13 shape (1152 threads, 36 supertiles x 4 DPAS).
// No stage / timestamp / descriptor branches.  VAR 0: DPAS only (one tile loaded before the loop, B perturbed by the loop index so the DPAS
// cannot be hoisted); 1: loads (W,S,x) + DPAS on the raw dwords; 2: loads + FP4 unpack + DPAS; 3: loads + unpack + scale + DPAS (= lean production).
// NA independent accumulators (the DPAS result of every 16-K block goes to acc[(u*4+b)%NA]).
template <int VAR, int NA, int PW, bool DESC>
ESIMD_INLINE void fp4v_body(const uint8_t *Wp, const uint8_t *Sp, const sycl::half *X16, float *Y, uint32_t gid, const int32_t *desc,
                            const float *amax, const float *den) {
  {
    using namespace es;
    const int NB = 2, per = 36, nrb = 144;
    uint32_t rb = gid % 144u, j = gid / 144u;
    int e = (int)((j * 7 + 3) % 128);
    float gsc = 1.f;
    if (DESC) {  // as production: expert id comes from a descriptor load, weight/scale addresses depend on it
      simd<int32_t, 16> d = block_load<int32_t, 16>(desc + j * 16);
      if (d[1] <= 0) return;
      e = d[0];
      gsc = amax[e] / den[0] * 16384.0f;
    }
    const uint32_t *wp = reinterpret_cast<const uint32_t *>(Wp) + (((size_t)e * nrb + rb) * 36) * 128;
    const uint32_t *sp = reinterpret_cast<const uint32_t *>(Sp) + (((size_t)e * nrb + rb) * 36) * 16;
    const uint32_t *xr = reinterpret_cast<const uint32_t *>(X16);
    simd<float, 16> acc[NA];
#pragma unroll
    for (int i = 0; i < NA; i++) acc[i] = 0.f;
    simd<uint32_t, 16> fold = 0;
    simd<uint32_t, 128> wb[NB];
    simd<uint32_t, 16> sb[NB];
    simd<uint32_t, 32> xb[NB];
    auto load = [&](int u, int s) {
      simd<uint32_t, 64> t0 = ldp<PW, 64>(wp + (size_t)s * 128);
      simd<uint32_t, 64> t1 = ldp<PW, 64>(wp + (size_t)s * 128 + 64);
      wb[u].template select<64, 1>(0) = t0;
      wb[u].template select<64, 1>(64) = t1;
      sb[u] = block_load<uint32_t, 16>(sp + (size_t)s * 16);
      xb[u] = block_load<uint32_t, 32>(xr + (size_t)s * 32);
    };
    if (VAR == 0) {
      load(0, 0);
      wb[1] = wb[0];
      xb[1] = xb[0];
    } else {
#pragma unroll
      for (int u = 0; u < NB; u++) load(u, u);
    }
    for (int s0 = 0; s0 < per; s0 += NB) {
#pragma unroll
      for (int u = 0; u < NB; u++) {
        int s = s0 + u;
        simd<uint8_t, 64> s8 = sb[u].template bit_cast_view<uint8_t>();
        if (VAR == 1) fold ^= sb[u];
#pragma unroll
        for (int b = 0; b < 4; b++) {
          simd<int32_t, 128> Bi;
          if (VAR == 0 || VAR == 1) {
            Bi = wb[u].template bit_cast_view<int32_t>();
            if (VAR == 0) Bi.template select<16, 1>(0) += (int32_t)s;
          } else {
            simd<uint32_t, 16> R0 = wb[u].template select<16, 1>(32 * b), R1 = wb[u].template select<16, 1>(32 * b + 16);
            simd<uint32_t, 128> B;
#pragma unroll
            for (int r = 0; r < 4; r++) {
              B.template select<16, 1>(16 * r) = fp4_pair(R0 >> (4 * r));
              B.template select<16, 1>(16 * (r + 4)) = fp4_pair(R1 >> (4 * r));
            }
            Bi = B.template bit_cast_view<int32_t>();
          }
          simd<int32_t, 8> a = xb[u].template select<8, 1>(8 * b).template bit_cast_view<int32_t>();
          simd<float, 16> z = 0.f;
          simd<float, 16> res = xmx::dpas<8, 1, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16,
                                          xmx::dpas_argument_type::fp16>(z, Bi, a);
          if (VAR == 3) {
            simd<uint8_t, 16> sc8 = s8.template select<16, 1>(16 * b);
            simd<uint32_t, 16> sw = convert<uint32_t>(sc8);
            simd<uint32_t, 16> sbits = (sw & 0x7Fu) << 20;
            simd<float, 16> sc = sbits.template bit_cast_view<float>() * 1.329227995784916e36f;
            acc[(u * 4 + b) % NA] += res * sc;
          } else {
            acc[(u * 4 + b) % NA] += res;
          }
        }
        if (VAR == 2) fold ^= sb[u];
        if (VAR != 0 && s + NB < per) load(u, s + NB);
      }
    }
    simd<float, 16> o = acc[0];
#pragma unroll
    for (int i = 1; i < NA; i++) o += acc[i];
    o += fold.template bit_cast_view<float>();
    o *= gsc;
    o.copy_to(Y + (size_t)gid * 16);
  }
}

template <int VAR, int NA, int PW = 0, bool DESC = false>
void fp4v_t(xik_ctx *c, const uint8_t *Wp, const uint8_t *Sp, const sycl::half *X16, float *Y, const int32_t *desc = nullptr,
            const float *amax = nullptr, const float *den = nullptr) {
  c->q.parallel_for(nd_range<1>(1152, 16), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    fp4v_body<VAR, NA, PW, DESC>(Wp, Sp, X16, Y, (uint32_t)it.get_global_id(0), desc, amax, den);
  });
}

extern "C" int xik_bench_fp4var(xik_ctx *c, int var, int na, int rot, int iters, double *out_us, double *out_dur) {
  try {
    int it = 0;
    thread_local int32_t *fdesc = nullptr;
    if (!fdesc) {
      fdesc = sycl::malloc_device<int32_t>(8 * 16, c->q.q);
      std::vector<int32_t> h(8 * 16, 0);
      for (int j = 0; j < 8; j++) { h[j * 16] = (j * 7 + 3) % 128; h[j * 16 + 1] = 1; h[j * 16 + 2] = j * 8; }
      c->q.memcpy(fdesc, h.data(), sizeof(int32_t) * h.size()).wait();
    }
    auto run = [&]() {
      const LayerW &lq = c->L[(it++ % rot) % 20];
      // 4: lean D + descriptor/amax/den loads; 5: + weights L1-streaming/L2-uncached; 6: arithmetic expert id + st.uc; 7: B (load+dpas) + st.uc; 8: C + st.uc
      if (na == 1 && var == 4) { fp4v_t<3, 1, 0, true>(c, lq.w13, lq.w13_s, c->x16_in, c->gu_part, fdesc, lq.w13_amax, lq.w13_den); return; }
      if (na == 1 && var == 5) { fp4v_t<3, 1, 5, true>(c, lq.w13, lq.w13_s, c->x16_in, c->gu_part, fdesc, lq.w13_amax, lq.w13_den); return; }
      if (na == 1 && var == 6) { fp4v_t<3, 1, 5, false>(c, lq.w13, lq.w13_s, c->x16_in, c->gu_part); return; }
      if (na == 1 && var == 7) { fp4v_t<1, 1, 5, false>(c, lq.w13, lq.w13_s, c->x16_in, c->gu_part); return; }
      if (na == 1 && var == 8) { fp4v_t<2, 1, 5, false>(c, lq.w13, lq.w13_s, c->x16_in, c->gu_part); return; }
#define FV(V, N) if (var == V && na == N) { fp4v_t<V, N>(c, lq.w13, lq.w13_s, c->x16_in, c->gu_part); return; }
#define FVN(V) FV(V, 1) FV(V, 2) FV(V, 4) FV(V, 8)
      FVN(0) FVN(1) FVN(2) FVN(3)
#undef FVN
#undef FV
    };
    for (int i = 0; i < 20; i++) run();
    c->q.wait();
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < iters; i++) run();
    c->q.wait();
    *out_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / iters;
    c->q.wait();
    c->q.evs.clear(); c->q.names.clear(); c->q.rec = true; c->q.tag = 0;
    for (int i = 0; i < 100; i++) run();
    c->q.wait();
    c->q.rec = false;
    double sd = 0; int n = 0;
    for (auto &p : c->q.evs) { sd += (p.second.get_profiling_info<sycl::info::event_profiling::command_end>() - p.second.get_profiling_info<sycl::info::event_profiling::command_start>()) * 1e-3; n++; }
    c->q.evs.clear(); c->q.names.clear();
    *out_dur = n ? sd / n : 0;
    return 0;
  } catch (std::exception &ex) { g_err = ex.what(); return 1; }
}

extern "C" int xik_bench_moe(xik_ctx *c, int layer, int kind, int cfg, int T, int iters, double *out_us, double *out_bytes) {
  try {
    if (getenv("XIK_BENCH_LAYER")) layer = atoi(getenv("XIK_BENCH_LAYER"));
    const bool fp8l = is_mxfp8(layer);
    const LayerW &lw = c->L[layer];
    int np = T * TOPK;
    std::vector<int32_t> r(np);
    for (int p = 0; p < np; p++) r[p] = (p * 7 + 3 + (p / 8) * 11) % NE;
    if (const char *pe = getenv("XIK_BENCH_EXP")) {  // expert placement experiment (T=1 pattern, later tokens offset)
      int mode = atoi(pe);
      for (int p = 0; p < np; p++) {
        int k = p % 8, tk = p / 8;
        if (mode == 1) r[p] = (k + 8 * tk) % NE;                 // C: 8 contiguous experts
        else if (mode == 2) r[p] = (k * 16 + 1 + tk) % NE;       // D: widest spread, stride 16
        else if (mode == 3) r[p] = (k * 2 + tk) % NE;            // stride 2
      }
    }
    if (const char *pd = getenv("XIK_BENCH_DIST")) {  // n distinct experts (duplicates across the T*8 picks): fixed-vs-slope fit
      int n = std::max(1, std::min(atoi(pd), np));
      for (int p = 0; p < np; p++) r[p] = ((p % n) * 7 + 3) % NE;
    }
    c->q.memcpy(c->ridx, r.data(), np * 4).wait();
    k_group(c, np, T);
    c->q.wait();
    int slots = std::min(NE, np);
    int nks = MOE_CFGS[cfg].ks;
    std::vector<char> seen(NE, 0);
    int distinct = 0;
    for (int e : r) if (!seen[e]) { seen[e] = 1; distinct++; }
    int it = 0;
    auto run = [&]() {
      if (fp8l) {
        const LayerW &lq = c->L[20 + (it++ % 4)];  // 4 MXFP8 layers x ~1 GB: cold weights every call
        if (kind == 0) moe_fp8g(c, lq.w13, lq.w13_s, c->x16_in, D, true, T, slots, 2 * FI, D, c->gu_part, 2 * FI, (size_t)np * 2 * FI);
        else moe_fp8g(c, lq.w2, lq.w2_s, c->x16_act, FI, false, T, slots, D, FI, c->yp_part, D, (size_t)np * D);
        return;
      }
      static const int nrot = getenv("XIK_BENCH_ROT") ? atoi(getenv("XIK_BENCH_ROT")) : 20;  // 20 = cold; 1 = same layer every call (TLB warm)
      const LayerW &lq = c->L[(layer + (it++ % nrot)) % 20];  // rotate over layers: weights are cold every call
      if (kind >= 2 && lq.w3p) {  // planar INT3 experts (the T = 1 production path): 2 = w13, 3 = w2
        P3Bufs &pb = p3_bufs(c);
        if (kind == 2) moe_p3g(c, lq.w13, lq.w13_s, pb.aq1, pb.as1, pb.sm1, true, T, slots, 2 * FI, D, c->gu_part, (size_t)np * 2 * FI, 2 * FI);
        else moe_p3g(c, lq.w2, lq.w2_s, pb.aq2, pb.as2, pb.sm2, false, T, slots, D, FI, c->yp_part, (size_t)np * D, D);
        return;
      }
      if (kind == 0) {
        if (lq.w3_13) moe_w3g(c, lq.w13, lq.w13_s, c->x16_in, D, true, T, slots, 2 * FI, D, c->gu_part, (size_t)np * 2 * FI, 2 * FI);
        else moe_fp4g(c, cfg, lq.w13, lq.w13_s, c->x16_in, D, true, lq.w13_amax, lq.w13_den, T, slots, 2 * FI, D, c->gu_part, (size_t)np * 2 * FI, 2 * FI);
      } else {
        if (lq.w3_2) moe_w3g(c, lq.w2, lq.w2_s, c->x16_act, FI, false, T, slots, D, FI, c->yp_part, (size_t)np * D, D);
        else moe_fp4g(c, cfg, lq.w2, lq.w2_s, c->x16_act, FI, false, lq.w2_amax, lq.w2_den, T, slots, D, FI, c->yp_part, (size_t)np * D, D);
      }
    };
    (void)nks;
    for (int i = 0; i < 20; i++) run();
    c->q.wait();
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < iters; i++) run();
    c->q.wait();
    double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / iters;
    *out_us = us;
    if (getenv("XIK_BENCH_PROF")) {  // GPU-timestamp decomposition: kernel duration vs start-to-start period vs idle gap
      c->q.wait();
      c->q.evs.clear(); c->q.names.clear(); c->q.rec = true; c->q.tag = 0;
      for (int i = 0; i < 100; i++) run();
      c->q.wait();
      c->q.rec = false;
      std::vector<std::pair<double, double>> k;
      for (auto &p : c->q.evs) k.push_back({p.second.get_profiling_info<sycl::info::event_profiling::command_start>() * 1e-3,
                                            p.second.get_profiling_info<sycl::info::event_profiling::command_end>() * 1e-3});
      c->q.evs.clear(); c->q.names.clear();
      std::sort(k.begin(), k.end());
      double sd = 0, sp = 0, sg = 0; int n = 0; double mind = 1e30, minp = 1e30;
      for (size_t i = 1; i + 1 < k.size(); i++) {
        double d = k[i].second - k[i].first, per = k[i + 1].first - k[i].first, gap = k[i + 1].first - k[i].second;
        sd += d; sp += per; sg += gap; n++; mind = std::min(mind, d); minp = std::min(minp, per);
      }
      fprintf(stderr, "PROF kind=%d T=%d kernels=%zu dur=%.2f (min %.2f) period=%.2f (min %.2f) gap=%.2f us\n", kind, T, k.size(), sd / n, mind, sp / n, minp, sg / n);
    }
    if (getenv("XIK_BENCH_FIRST") && !fp8l && kind == 0 && T == 1) {  // first-load latency of a fresh kernel (rdtsc start -> data arrived)
      uint64_t *buf = sycl::malloc_device<uint64_t>(2 * 1152, c->q.q);
      std::vector<uint64_t> h(2 * 1152);
      const int32_t *hot = c->desc;
      auto probe = [&](int mode, const char *name) {
        for (int rep = 0; rep < 3; rep++) {
          const uint8_t *cold = c->L[(layer + rep * 3) % 20].w13;
          c->q.memset(buf, 0, 2 * 1152 * 8).wait();
          if (mode == 1) c->q.single_task([=]() { ((volatile int32_t *)hot)[0] = 1; });          // write the line in the preceding kernel
          c->q.parallel_for(nd_range<1>(1152, 16), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
            using namespace es;
            size_t g = it.get_global_id(0);
            uint64_t t0 = es::rdtsc();
            simd<int32_t, 16> v;
            if (mode == 2) v = block_load<int32_t, 16>(reinterpret_cast<const int32_t *>(cold) + g * 16384);  // distinct 64 KB apart
            else v = block_load<int32_t, 16>(hot);
            uint64_t t1 = t0;
            if (v[0] != 0x7fc12345) t1 = es::rdtsc();
            simd<uint64_t, 2> o; o[0] = t0; o[1] = t1;
            o.copy_to(buf + 2 * g);
          });
          c->q.wait();
          c->q.memcpy(h.data(), buf, 2 * 1152 * 8).wait();
          uint64_t b = ~0ull; for (int i = 0; i < 1152; i++) b = std::min(b, h[2 * i]);
          std::vector<double> lat; for (int i = 0; i < 1152; i++) lat.push_back((h[2 * i + 1] - h[2 * i]) / 2400.0);
          std::sort(lat.begin(), lat.end());
          fprintf(stderr, "FIRST %-34s first-load latency us p10/p50/p90/max = %.2f/%.2f/%.2f/%.2f\n", name, lat[115], lat[576], lat[1036], lat[1151]);
        }
      };
      // instruction-fetch probe: NI straight-line ALU instructions (dependent on t0, cannot be folded) before the hot load
      auto probe_code = [&](auto NIc, const char *name) {
        constexpr int NI = decltype(NIc)::value;
        for (int rep = 0; rep < 3; rep++) {
          c->q.memset(buf, 0, 2 * 1152 * 8).wait();
          c->q.parallel_for(nd_range<1>(1152, 16), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
            using namespace es;
            size_t g = it.get_global_id(0);
            uint64_t t0 = es::rdtsc();
            simd<int32_t, 16> x = (int32_t)(t0 & 0xff) + simd<int32_t, 16>(0, 1);
#pragma unroll
            for (int i = 0; i < NI; i++) x = x * (2 * i + 3) + (i ^ 0x55);
            simd<int32_t, 16> v = block_load<int32_t, 16>(hot);
            v ^= x;
            uint64_t t1 = t0;
            if (v[0] != 0x7fc12345) t1 = es::rdtsc();
            simd<uint64_t, 2> o; o[0] = t0; o[1] = t1;
            o.copy_to(buf + 2 * g);
          });
          c->q.wait();
          c->q.memcpy(h.data(), buf, 2 * 1152 * 8).wait();
          std::vector<double> lat; for (int i = 0; i < 1152; i++) lat.push_back((h[2 * i + 1] - h[2 * i]) / 2400.0);
          std::sort(lat.begin(), lat.end());
          fprintf(stderr, "FIRST %-34s  start->load-arrived us p10/p50/p90/max = %.2f/%.2f/%.2f/%.2f\n", name, lat[115], lat[576], lat[1036], lat[1151]);
        }
      };
      probe_code(std::integral_constant<int, 16>{}, "16 ALU instr before load");
      probe_code(std::integral_constant<int, 256>{}, "256 ALU instr before load");
      probe_code(std::integral_constant<int, 1024>{}, "1024 ALU instr before load");
      probe_code(std::integral_constant<int, 4096>{}, "4096 ALU instr before load");
      probe(0, "hot buffer, no write before");
      probe(1, "hot buffer written by prev kernel");
      probe(2, "distinct cold weight lines (64KB apart)");
      sycl::free(buf, c->q.q);
    }
    if (getenv("XIK_BENCH_TS") && !fp8l) {  // per-thread start/end timeline of one cold kernel
      size_t nth = (size_t)slots * (kind == 0 ? 2 * FI : D) / 16 * nks;
      uint64_t *buf = sycl::malloc_device<uint64_t>(8 * nth, c->q.q);
      std::vector<uint64_t> h(8 * nth);
      for (int rep = 0; rep < 3; rep++) {
        c->q.memset(buf, 0, 8 * nth * 8).wait();
        g_ts = buf;
        run();
        c->q.wait();
        g_ts = nullptr;
        c->q.memcpy(h.data(), buf, 8 * nth * 8).wait();
        uint64_t t0 = ~0ull, t1 = 0;
        std::vector<std::pair<uint64_t, uint64_t>> th;
        for (size_t i = 0; i < nth; i++) if (h[8 * i]) { th.push_back({h[8 * i], h[8 * i + 1]}); t0 = std::min(t0, h[8 * i]); t1 = std::max(t1, h[8 * i + 1]); }
        if (th.empty()) continue;
        if (const char *dp = getenv("XIK_BENCH_TSDUMP")) {
          char fn[512]; snprintf(fn, sizeof fn, "%s.k%d.T%d.n%zu.r%d", dp, kind, T, nth, rep);
          if (FILE *f = fopen(fn, "wb")) { fwrite(h.data(), 8, 8 * nth, f); fclose(f); }
        }
        std::sort(th.begin(), th.end());
        std::vector<uint64_t> en; for (auto &x : th) en.push_back(x.second);
        std::sort(en.begin(), en.end());
        auto q = [&](std::vector<uint64_t> &v, double f) { return (double)(v[(size_t)(f * (v.size() - 1))] - t0); };
        std::vector<uint64_t> st; for (auto &x : th) st.push_back(x.first);
        std::vector<uint64_t> dur; for (auto &x : th) dur.push_back(x.second - x.first);
        std::sort(dur.begin(), dur.end());
        fprintf(stderr, "TS kind=%d T=%d threads=%zu span=%llu ticks | start p0/50/90/100=%.0f/%.0f/%.0f/%.0f | end p0/10/50/90/100=%.0f/%.0f/%.0f/%.0f/%.0f | dur p0/50/100=%llu/%llu/%llu\n",
                kind, T, th.size(), (unsigned long long)(t1 - t0), q(st, 0), q(st, .5), q(st, .9), q(st, 1), q(en, 0), q(en, .1), q(en, .5), q(en, .9), q(en, 1),
                (unsigned long long)dur[0], (unsigned long long)dur[dur.size() / 2], (unsigned long long)dur.back());
      }
      sycl::free(buf, c->q.q);
    }
    if (fp8l) *out_bytes = (double)distinct * (kind == 0 ? (2.0 * FI * D * (1 + 1.0 / 32)) : ((double)D * FI * (1 + 1.0 / 32)));
    else *out_bytes = (double)distinct * (kind == 0 ? (2.0 * FI * D / 2 + 2.0 * FI * D / 16) : ((double)D * FI / 2 + (double)D * FI / 16));
    if (!fp8l && kind >= 2) *out_bytes = (double)distinct * (kind == 2 ? 2.0 * FI * D : (double)D * FI) * (3.0 / 8 + 1.0 / 32);  // planar INT3: 3 bits + fp16 scale per 64
    return 0;
  } catch (std::exception &e) {
    g_err = e.what();
    return 1;
  }
}

// Fixed cost of one in-order kernel: n back-to-back tiny kernels (kind 0: 1-WG rmsnorm, 1: empty 1-item kernel).

// ---- controller re-implementation groundwork: which ESIMD math / reduction orders reproduce the SYCL kernels bit for bit?
extern "C" int xik_test_ctl(xik_ctx *c) {
  try {
    std::mt19937 rng(12345);
    // (1) math functions: sycl::tanh / sycl::rsqrt (as used by k_blend / k_pairnorm) against ESIMD versions
    const int N = 1 << 20;
    std::vector<float> hx(N), hr(N);
    std::uniform_real_distribution<float> ux(-6.f, 6.f), ur(1e-4f, 50.f);
    for (int i = 0; i < N; i++) { hx[i] = ux(rng); hr[i] = ur(rng); }
    float *dx = sycl::malloc_device<float>(N, c->q.q), *dr = sycl::malloc_device<float>(N, c->q.q);
    float *o_th = sycl::malloc_device<float>(N, c->q.q), *o_rs = sycl::malloc_device<float>(N, c->q.q);
    float *e_th = sycl::malloc_device<float>(N, c->q.q), *e_rs = sycl::malloc_device<float>(N, c->q.q), *e_th_s = sycl::malloc_device<float>(N, c->q.q);
    c->q.memcpy(dx, hx.data(), N * 4); c->q.memcpy(dr, hr.data(), N * 4); c->q.wait();
    float *i0 = sycl::malloc_device<float>(N, c->q.q), *i1 = sycl::malloc_device<float>(N, c->q.q), *i2 = sycl::malloc_device<float>(N, c->q.q), *i3 = sycl::malloc_device<float>(N, c->q.q);
    c->q.parallel_for(range<1>(N), [=](id<1> i) { o_th[i] = sycl::tanh(dx[i]); o_rs[i] = sycl::rsqrt(dr[i]);
      i0[i] = sycl::ext::intel::math::__imf_tanhf(dx[i]); i1[i] = sycl::ext::intel::math::__imf_tanhf_ha(dx[i]); i2[i] = sycl::ext::intel::math::__imf_tanhf_la(dx[i]); i3[i] = sycl::ext::intel::math::__imf_tanhf_ep(dx[i]); }).wait();
    {
      std::vector<float> ref(N), v0(N), v1(N), v2(N), v3(N);
      c->q.memcpy(ref.data(), o_th, N * 4); c->q.memcpy(v0.data(), i0, N * 4); c->q.memcpy(v1.data(), i1, N * 4); c->q.memcpy(v2.data(), i2, N * 4); c->q.memcpy(v3.data(), i3, N * 4); c->q.wait();
      size_t k0 = 0, k1 = 0, k2 = 0, k3 = 0;
      for (int i = 0; i < N; i++) { k0 += ref[i] != v0[i]; k1 += ref[i] != v1[i]; k2 += ref[i] != v2[i]; k3 += ref[i] != v3[i]; }
      fprintf(stderr, "math  sycl::tanh vs __imf_tanhf / _ha / _la / _ep mismatches: %zu / %zu / %zu / %zu of %d\n", k0, k1, k2, k3, N);
    }
    c->q.parallel_for(range<1>(N / 16), [=](id<1> i) SYCL_ESIMD_KERNEL {
      using namespace es;
      simd<float, 16> x, r;
      x.copy_from(dx + i[0] * 16); r.copy_from(dr + i[0] * 16);
      simd<float, 16> ex = es::exp(x * 2.0f);
      simd<float, 16> t = (ex - 1.0f) / (ex + 1.0f);  // ESIMD vector tanh from exp (no esimd::tanh exists)
      t.copy_to(e_th + i[0] * 16);
      simd<float, 16> rr = es::rsqrt(r);
      rr.copy_to(e_rs + i[0] * 16);
      simd<float, 16> ts;  // variant 2: 1 - 2/(exp(2x)+1)
      ts = 1.0f - 2.0f / (ex + 1.0f);
      ts.copy_to(e_th_s + i[0] * 16);
    }).wait();
    std::vector<float> a(N), b(N), cc(N), d(N), e(N);
    c->q.memcpy(a.data(), o_th, N * 4); c->q.memcpy(b.data(), e_th, N * 4); c->q.memcpy(cc.data(), e_th_s, N * 4);
    c->q.memcpy(d.data(), o_rs, N * 4); c->q.memcpy(e.data(), e_rs, N * 4); c->q.wait();
    size_t m1 = 0, m2 = 0, m3 = 0;
    for (int i = 0; i < N; i++) { m1 += a[i] != b[i]; m2 += a[i] != cc[i]; m3 += d[i] != e[i]; }
    fprintf(stderr, "math  tanh: SYCL tanh vs ESIMD (e-1)/(e+1) mismatches %zu / %d | SYCL tanh vs ESIMD 1-2/(e+1) %zu / %d | rsqrt: SYCL vs es::rsqrt %zu / %d\n", m1, N, m2, N, m3, N);
    {  // ESIMD tanh candidates against the SYCL reference, split by |x| range
      constexpr int NV = 6;
      float *ov[NV]; for (int v = 0; v < NV; v++) ov[v] = sycl::malloc_device<float>(N, c->q.q);
      c->q.parallel_for(range<1>(N / 16), [=](id<1> i) SYCL_ESIMD_KERNEL {
        using namespace es;
        simd<float, 16> x; x.copy_from(dx + i[0] * 16);
        simd<float, 16> ax = es::abs(x), sg = x / ax;   // sign via division is fine for the test (x != 0)
        simd<float, 16> em = es::exp(ax * -2.0f), ep = es::exp(ax * 2.0f);
        simd<float, 16> t[NV];
        t[0] = (1.0f - em) / (1.0f + em);
        t[1] = 1.0f - 2.0f / (ep + 1.0f);
        t[2] = 1.0f - 2.0f * es::inv(ep + 1.0f);
        t[3] = (ep - 1.0f) / (ep + 1.0f);
        t[4] = (1.0f - em) * es::inv(1.0f + em);
        t[5] = 2.0f / (1.0f + em) - 1.0f;
        for (int v = 0; v < NV; v++) { simd<float, 16> r = t[v] * sg; r.copy_to(ov[v] + i[0] * 16); }
      }).wait();
      std::vector<float> ref(N), cv(N); c->q.memcpy(ref.data(), o_th, N * 4).wait();
      for (int v = 0; v < NV; v++) {
        c->q.memcpy(cv.data(), ov[v], N * 4).wait();
        size_t mm[3] = {0, 0, 0}, tot[3] = {0, 0, 0};
        for (int i = 0; i < N; i++) { float ax = std::fabs(hx[i]); int r = ax < 0.5f ? 0 : ax < 2.0f ? 1 : 2; tot[r]++; mm[r] += ref[i] != cv[i]; }
        fprintf(stderr, "tanh variant %d: mismatches |x|<0.5: %zu/%zu, 0.5..2: %zu/%zu, >2: %zu/%zu\n", v, mm[0], tot[0], mm[1], tot[1], mm[2], tot[2]);
      }
    }
    {  // pairnorm: SYCL k_pairnorm against the ESIMD recomputation (norm_inv + rbf) on random "residual-like" vectors
      const int NV = 512;
      std::vector<float> hv((size_t)NV * 2 * D);
      std::normal_distribution<float> nd(0.f, 1.f);
      for (int v = 0; v < NV; v++) { float sc = std::exp(nd(rng) * 1.5f); for (int i = 0; i < 2 * D; i++) hv[(size_t)v * 2 * D + i] = nd(rng) * sc; }
      float *dv = sycl::malloc_device<float>(hv.size(), c->q.q), *pr = sycl::malloc_device<float>(hv.size(), c->q.q), *pe = sycl::malloc_device<float>(hv.size(), c->q.q);
      c->q.memcpy(dv, hv.data(), hv.size() * 4).wait();
      size_t bad = 0, badv = 0, tot = 0;
      for (int v = 0; v < NV; v++) {
        PairArgs pa{}; pa.n = 1; pa.dest[0] = dv + (size_t)v * 2 * D; pa.msg[0] = dv + (size_t)v * 2 * D + D; pa.pair[0] = pr + (size_t)v * 2 * D;
        k_pairnorm(c, pa, 1);
      }
      c->q.wait();
      std::vector<float> a1(hv.size()), a2(hv.size());
      c->q.memcpy(a1.data(), pr, hv.size() * 4).wait();
      auto run_dv = [&](auto tag) {
        constexpr int DVv = decltype(tag)::value;
        c->q.parallel_for(nd_range<1>((size_t)NV * 2, 1), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
          using namespace es;
          int g = (int)it.get_group(0); const float *x = dv + (size_t)g * D;
          float inv = ctlx::norm_inv<DVv>(x, false);
          for (int i = 0; i < D / 16; i++) { simd<float, 16> xv; xv.copy_from(x + i * 16); simd<float, 16> o = ctlx::rbf16(xv * inv); o.copy_to(pe + (size_t)g * D + i * 16); }
        }).wait();
        c->q.memcpy(a2.data(), pe, hv.size() * 4).wait();
        bad = badv = tot = 0;
        for (int v = 0; v < NV; v++) { size_t bv = 0; for (int i = 0; i < 2 * D; i++) bv += a1[(size_t)v * 2 * D + i] != a2[(size_t)v * 2 * D + i]; bad += bv; badv += bv > 0; tot += 2 * D; }
        fprintf(stderr, "pairnorm: SYCL vs ESIMD recomputation, ss/D variant %d: %zu / %zu outputs differ, %zu / %d vectors have a difference\n", DVv, bad, tot, badv, NV);
      };
      run_dv(std::integral_constant<int, 0>{}); run_dv(std::integral_constant<int, 1>{}); run_dv(std::integral_constant<int, 2>{}); run_dv(std::integral_constant<int, 3>{});
    }
    // (2) reduce_over_group(plus) over 256 work-items: find the summation order
    const int NT = 4096;
    std::vector<float> hp((size_t)NT * 256); std::uniform_real_distribution<float> up(0.f, 4.f);
    for (auto &v : hp) v = up(rng) * up(rng);
    float *dp = sycl::malloc_device<float>(hp.size(), c->q.q), *dres = sycl::malloc_device<float>(NT, c->q.q);
    c->q.memcpy(dp, hp.data(), hp.size() * 4).wait();
    c->q.parallel_for(nd_range<1>((size_t)NT * 256, 256), [=](nd_item<1> it) {
      float v = dp[it.get_global_id(0)];
      float r = reduce_over_group(it.get_group(), v, plus<float>());
      if (it.get_local_id(0) == 0) dres[it.get_group(0)] = r;
    }).wait();
    std::vector<float> gres(NT); c->q.memcpy(gres.data(), dres, NT * 4).wait();
    // candidate orders (host, IEEE fp32)
    auto cand = [&](int S, int intra, int inter, const float *p) {
      std::vector<float> sg(256 / S);
      for (int g = 0; g < 256 / S; g++) {
        float v[64]; for (int l = 0; l < S; l++) v[l] = p[g * S + l];
        if (intra == 0) { for (int off = S / 2; off >= 1; off >>= 1) for (int l = 0; l < off; l++) v[l] = v[l] + v[l + off]; sg[g] = v[0]; }          // halving tree
        else if (intra == 1) { for (int off = 1; off < S; off <<= 1) for (int l = 0; l + off < S; l += 2 * off) v[l] = v[l] + v[l + off]; sg[g] = v[0]; }  // adjacent pairs first
        else { float s = v[0]; for (int l = 1; l < S; l++) s = s + v[l]; sg[g] = s; }                                                                      // sequential
      }
      float r;
      if (inter == 0) { r = sg[0]; for (size_t g = 1; g < sg.size(); g++) r = r + sg[g]; }                                                                 // sequential over sub-groups
      else if (inter == 1) { std::vector<float> w = sg; for (size_t off = w.size() / 2; off >= 1; off >>= 1) for (size_t g = 0; g < off; g++) w[g] = w[g] + w[g + off]; r = w[0]; }
      else { std::vector<float> w = sg; for (size_t off = 1; off < w.size(); off <<= 1) for (size_t g = 0; g + off < w.size(); g += 2 * off) w[g] = w[g] + w[g + off]; r = w[0]; }
      return r;
    };
    const char *in_n[3] = {"halving", "adjacent", "sequential"}, *out_n[3] = {"sequential", "halving", "adjacent"};
    int bestm = -1; std::string bestn;
    for (int S : {16, 32})
      for (int intra = 0; intra < 3; intra++)
        for (int inter = 0; inter < 3; inter++) {
          int match = 0;
          for (int t = 0; t < NT; t++) match += cand(S, intra, inter, hp.data() + (size_t)t * 256) == gres[t];
          if (match > bestm) { bestm = match; bestn = "subgroup " + std::to_string(S) + ", intra " + in_n[intra] + ", inter " + out_n[inter]; }
          if (match == NT) fprintf(stderr, "reduce: EXACT match subgroup %d intra %s inter %s (%d / %d)\n", S, in_n[intra], out_n[inter], match, NT);
        }
    fprintf(stderr, "reduce: best candidate %s matches %d / %d groups\n", bestn.c_str(), bestm, NT);
    return 0;
  } catch (std::exception &ex) { g_err = ex.what(); return 1; }
}

// ---------------------------------------------------------------------------------------------------------------------------------
// W4A16 dense GEMV feasibility kernel (benchmark): int4 weights (nibble - 8) x fp16 activations on the fp16 DPAS, per-(row, 64-K group) fp16 scale applied to the
// group partial sum.  Layout per 16-row block and 32 K: 256 B = 64 dwords [q][n] (q = 0..3, n = row): dword (q,n) holds K = 8q..8q+7 of row n with nibble j of the
// K-chunk at bit 4*(j/2) (j even) or 16 + 4*(j/2) (j odd), so that ((x >> 4p) & 0x000F000F) | 0x64006400 is the half2 (1024 + k_{2p}, 1024 + k_{2p+1}): one
// shift, one and, one or per output dword, then one half subtraction (-1032) turns it into (nibble - 8) exactly.  Scales: [row block][64-K group][16 rows] fp16.
template <int KSD>
void w4_gemv(xik_ctx *c, const uint32_t *W, const uint16_t *S, const float *X, float *Y, int rows, int K) {
  const int nrb = rows / 16, ngrp = K / 64, per = ngrp / KSD;  // groups per thread (K split over KSD threads)
  c->q.parallel_for(nd_range<1>((size_t)nrb * KSD, KSD), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    slm_init<KSD * 16 * 4>();
    const int rb = (int)it.get_group(0), tid = (int)it.get_local_id(0);
    const int g0 = tid * per;
    const uint32_t *wp = W + ((size_t)rb * (K / 32) + (size_t)g0 * 2) * 64;
    const uint16_t *sp = S + ((size_t)rb * ngrp + g0) * 16;
    simd<float, 16> acc = 0.f;
    simd<uint32_t, 128> cur, nxt;
    cur.template select<64, 1>(0) = block_load<uint32_t, 64>(wp);
    cur.template select<64, 1>(64) = block_load<uint32_t, 64>(wp + 64);
    simd<uint16_t, 16> scur = block_load<uint16_t, 16>(sp);
    for (int g = 0; g < per; g++) {
      simd<uint16_t, 16> snx;
      if (g + 1 < per) {
        nxt.template select<64, 1>(0) = block_load<uint32_t, 64>(wp + (size_t)(g + 1) * 128);
        nxt.template select<64, 1>(64) = block_load<uint32_t, 64>(wp + (size_t)(g + 1) * 128 + 64);
        snx = block_load<uint16_t, 16>(sp + (size_t)(g + 1) * 16);
      }
      simd<float, 16> ag = 0.f;
#pragma unroll
      for (int t = 0; t < 4; t++) {  // four 16-K tiles of this group
        simd<uint32_t, 128> B;
#pragma unroll
        for (int h = 0; h < 2; h++) {
          simd<uint32_t, 16> x = cur.template select<16, 1>(64 * (t / 2) + 16 * (2 * (t % 2) + h));
#pragma unroll
          for (int pp = 0; pp < 4; pp++) {
            simd<uint32_t, 16> v = (pp == 0 ? x : (x >> (4 * pp))) & 0x000F000Fu;
            B.template select<16, 1>(16 * (4 * h + pp)) = v | 0x64006400u;
          }
        }
        simd<sycl::half, 256> bh = B.template bit_cast_view<sycl::half>();
        bh -= (sycl::half)1032.0f;
        simd<int32_t, 128> bi = bh.template bit_cast_view<int32_t>();
        simd<float, 16> xv; xv.copy_from(X + (size_t)(g0 + g) * 64 + t * 16);
        simd<sycl::half, 16> xh = xv;
        simd<int32_t, 8> a8 = xh.template bit_cast_view<int32_t>();
        simd<float, 16> z = 0.f;
        ag = xmx::dpas<8, 1, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(t == 0 ? z : ag, bi, a8);
      }
      simd<sycl::half, 16> sh = scur.template bit_cast_view<sycl::half>();
      simd<float, 16> sf = sh;
      acc += ag * sf;
      if (g + 1 < per) { cur = nxt; scur = snx; }
    }
    slm_block_store<float, 16>(tid * 64, acc);
    barrier();
    if (tid == 0) {
      simd<float, 16> sum = slm_block_load<float, 16>(0);
      for (int j = 1; j < KSD; j++) sum += slm_block_load<float, 16>(j * 64);
      sum.copy_to(Y + rb * 16);
    }
  });
}
// ---------------------------------------------------------------------------------------------------------------------------------
// W3A16 formats (benchmark).  A super-tile is 16 rows x 128 K = 768 B = 3 x 256 B, dword (d, n) d = 0..11, lane n = row.  Each group of 32 K uses 3 dwords (a, b, c) = (d, d+1, d+2), d = 3g,
// and produces 16 fp16-pair registers (pair rho = K 2*rho, 2*rho+1 in the low / high half), 2 DPAS B operands.  Code q = 0..7 stands for (q - 4).
//   FMT 0 plain      : element e at bit 3e of the 96-bit group stream (elements straddle dwords)
//   FMT 1 split 2+1  : a, b = 2-bit planes (8 pairs each, pair q at bit 2q / 16 + 2q), c = 1-bit plane (pair rho at bit rho / 16 + rho)
//   FMT 2 bitplanes  : a, b, c = bit 0, 1, 2 of the code, pair rho at bit rho / 16 + rho
//   FMT 3 pre-permuted: pair rho = 5*i + j sits at bits 3j..3j+2 (low half) and 16 + 3j.. (high half) of dword i, i = 0..2 (15 pairs); pair 15 uses bits 15 / 31 of a, b, c
namespace w3 {
using namespace es;
ESIMD_INLINE simd<uint32_t, 16> plain_elem(int e, const simd<uint32_t, 16> &a, const simd<uint32_t, 16> &b, const simd<uint32_t, 16> &c) {
  const int bit = 3 * e, w = bit / 32, o = bit % 32;
  const simd<uint32_t, 16> &d0 = w == 0 ? a : w == 1 ? b : c;
  if (o <= 29) return (o == 0 ? d0 : (d0 >> o)) & 7u;
  const simd<uint32_t, 16> &d1 = w == 0 ? b : c;
  return ((d0 >> o) | (d1 << (32 - o))) & 7u;
}
template <int FMT>
ESIMD_INLINE simd<uint32_t, 16> pair_reg(int rho, const simd<uint32_t, 16> &a, const simd<uint32_t, 16> &b, const simd<uint32_t, 16> &c) {
  const uint32_t M = 0x64006400u;
  if constexpr (FMT == 3) {
    if (rho < 15) { const int i = rho / 5, j = rho % 5; const simd<uint32_t, 16> &d = i == 0 ? a : i == 1 ? b : c; return ((j == 0 ? d : (d >> (3 * j))) & 0x00070007u) | M; }
    return (((a >> 15) & 0x00010001u) | ((b >> 14) & 0x00020002u) | ((c >> 13) & 0x00040004u)) | M;
  } else if constexpr (FMT == 2) {
    simd<uint32_t, 16> x = (rho == 0 ? a : (a >> rho)) & 0x00010001u;
    x |= rho >= 1 ? ((b >> (rho - 1)) & 0x00020002u) : ((b << 1) & 0x00020002u);
    x |= rho >= 2 ? ((c >> (rho - 2)) & 0x00040004u) : ((c << (2 - rho)) & 0x00040004u);
    return x | M;
  } else if constexpr (FMT == 1) {
    const simd<uint32_t, 16> &l = rho < 8 ? a : b; const int q = rho & 7;
    simd<uint32_t, 16> x = ((q == 0 ? l : (l >> (2 * q))) & 0x00030003u);
    x |= rho >= 2 ? ((c >> (rho - 2)) & 0x00040004u) : ((c << (2 - rho)) & 0x00040004u);
    return x | M;
  } else {  // plain stream
    return (plain_elem(2 * rho, a, b, c) | (plain_elem(2 * rho + 1, a, b, c) << 16)) | M;
  }
}
}
template <int FMT, int KSD, int GS>
static void w3_gemv(xik_ctx *c, const uint32_t *W, const uint16_t *S, const sycl::half *X, float *Y, int rows, int K) {
  const int nrb = rows / 16, ntile = K / 128, per = ntile / KSD, gpt = 128 / GS;  // scale groups per tile
  c->q.parallel_for(nd_range<1>((size_t)nrb * KSD, KSD), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
    using namespace es;
    slm_init<KSD * 16 * 4>();
    const int rb = (int)it.get_group(0), tid = (int)it.get_local_id(0);
    const int t0 = tid * per;
    const uint32_t *wp = W + ((size_t)rb * ntile + t0) * 192;
    const uint16_t *sp = S + ((size_t)rb * (K / GS) + (size_t)t0 * gpt) * 16;
    const sycl::half *xp = X + (size_t)t0 * 128;
    simd<float, 16> acc = 0.f;
    simd<uint32_t, 192> cur, nxt;
#define W3LD(d, t) do { (d).template select<64, 1>(0) = block_load<uint32_t, 64>(wp + (size_t)(t) * 192); (d).template select<64, 1>(64) = block_load<uint32_t, 64>(wp + (size_t)(t) * 192 + 64); (d).template select<64, 1>(128) = block_load<uint32_t, 64>(wp + (size_t)(t) * 192 + 128); } while (0)
    W3LD(cur, 0);
    for (int t = 0; t < per; t++) {
      if (t + 1 < per) W3LD(nxt, t + 1);
      simd<uint16_t, 16 * 4> sc4;  // up to 4 scale groups per tile (GS >= 32)
#pragma unroll
      for (int q = 0; q < gpt; q++) sc4.template select<16, 1>(16 * q) = block_load<uint16_t, 16>(sp + ((size_t)t * gpt + q) * 16);
      simd<float, 16> ag = 0.f;
#pragma unroll
      for (int g = 0; g < 4; g++) {
        simd<uint32_t, 16> a = cur.template select<16, 1>(48 * g), b = cur.template select<16, 1>(48 * g + 16), cc = cur.template select<16, 1>(48 * g + 32);
        simd<uint32_t, 256> B;
#pragma unroll
        for (int rho = 0; rho < 16; rho++) B.template select<16, 1>(16 * rho) = w3::pair_reg<FMT>(rho, a, b, cc);
        simd<sycl::half, 512> bh = B.template bit_cast_view<sycl::half>();
        bh -= (sycl::half)1028.0f;
        simd<int32_t, 256> bi = bh.template bit_cast_view<int32_t>();
#pragma unroll
        for (int s2 = 0; s2 < 2; s2++) {
          simd<int32_t, 8> av = block_load<int32_t, 8>(reinterpret_cast<const int32_t *>(xp + (size_t)t * 128 + g * 32 + s2 * 16));
          simd<float, 16> z = 0.f;
          ag = xmx::dpas<8, 1, float, float, int32_t, int32_t, xmx::dpas_argument_type::fp16, xmx::dpas_argument_type::fp16>(((g * 2 + s2) % (GS / 16)) == 0 ? z : ag, simd<int32_t, 128>(bi.template select<128, 1>(128 * s2)), av);
        }
        if ((g + 1) * 32 % GS == 0) {
          simd<sycl::half, 16> sh = sc4.template select<16, 1>(16 * ((g * 32) / GS)).template bit_cast_view<sycl::half>();
          simd<float, 16> sf = sh;
          acc += ag * sf;
        }
      }
      if (t + 1 < per) cur = nxt;
    }
    slm_block_store<float, 16>(tid * 64, acc);
    barrier();
    if (tid == 0) {
      simd<float, 16> sum = slm_block_load<float, 16>(0);
      for (int j = 1; j < KSD; j++) sum += slm_block_load<float, 16>(j * 64);
      sum.copy_to(Y + rb * 16);
    }
  });
}
extern "C" int xik_bench_w3(xik_ctx *c, int rows, int K, int fmt, int ksd, int gs, int iters, int check, double *out_us, double *out_err) {
  try {
    const int nrb = rows / 16, ntile = K / 128, ngrp = K / gs;
    std::mt19937 rng(11);
    std::vector<uint8_t> q((size_t)rows * K);
    for (auto &v : q) v = rng() & 7;
    std::vector<uint32_t> hw((size_t)nrb * ntile * 192);
    for (int rb = 0; rb < nrb; rb++)
      for (int tt = 0; tt < ntile; tt++)
        for (int n = 0; n < 16; n++) {
          uint32_t d[12] = {0};
          for (int g = 0; g < 4; g++) {
            const uint8_t *e = &q[(size_t)(rb * 16 + n) * K + tt * 128 + g * 32];
            uint32_t *w = d + 3 * g;
            if (fmt == 0) {
              for (int i = 0; i < 32; i++) { int bit = 3 * i; for (int b = 0; b < 3; b++) if ((e[i] >> b) & 1) w[(bit + b) / 32] |= 1u << ((bit + b) % 32); }
            } else if (fmt == 1) {
              for (int rho = 0; rho < 16; rho++) for (int h = 0; h < 2; h++) {
                uint32_t v = e[2 * rho + h]; int qq = rho & 7; uint32_t *l = rho < 8 ? &w[0] : &w[1];
                *l |= (v & 3) << (2 * qq + 16 * h); w[2] |= ((v >> 2) & 1) << (rho + 16 * h);
              }
            } else if (fmt == 2) {
              for (int rho = 0; rho < 16; rho++) for (int h = 0; h < 2; h++) { uint32_t v = e[2 * rho + h]; for (int b = 0; b < 3; b++) w[b] |= ((v >> b) & 1) << (rho + 16 * h); }
            } else {
              for (int rho = 0; rho < 16; rho++) for (int h = 0; h < 2; h++) {
                uint32_t v = e[2 * rho + h];
                if (rho < 15) w[rho / 5] |= v << (3 * (rho % 5) + 16 * h);
                else for (int b = 0; b < 3; b++) w[b] |= ((v >> b) & 1) << (15 + 16 * h);
              }
            }
          }
          for (int dd = 0; dd < 12; dd++) hw[((size_t)rb * ntile + tt) * 192 + dd * 16 + n] = d[dd];
        }
    std::vector<uint16_t> hs((size_t)nrb * ngrp * 16); std::vector<float> sf(hs.size());
    for (size_t i = 0; i < hs.size(); i++) { sycl::half h = (sycl::half)(0.01f + 0.0001f * (float)(rng() % 100)); hs[i] = sycl::bit_cast<uint16_t>(h); sf[i] = (float)h; }
    std::vector<sycl::half> hx(K); for (auto &v : hx) v = (sycl::half)(((int)(rng() % 2001) - 1000) / 1000.f);
    uint32_t *dw = sycl::aligned_alloc_device<uint32_t>(256, hw.size(), c->q.q); uint16_t *ds = sycl::aligned_alloc_device<uint16_t>(256, hs.size(), c->q.q);
    sycl::half *dx = sycl::aligned_alloc_device<sycl::half>(256, K, c->q.q); float *dy = sycl::aligned_alloc_device<float>(256, rows, c->q.q);
    c->q.memcpy(dw, hw.data(), hw.size() * 4); c->q.memcpy(ds, hs.data(), hs.size() * 2); c->q.memcpy(dx, hx.data(), K * 2); c->q.wait();
#define W3CALL(W) do { \
      if (fmt == 0) { if (gs == 64) { if (ksd == 9) w3_gemv<0, 9, 64>(c, W, ds, dx, dy, rows, K); else w3_gemv<0, 3, 64>(c, W, ds, dx, dy, rows, K); } else { if (ksd == 9) w3_gemv<0, 9, 128>(c, W, ds, dx, dy, rows, K); else w3_gemv<0, 3, 128>(c, W, ds, dx, dy, rows, K); } } \
      else if (fmt == 1) { if (gs == 64) { if (ksd == 9) w3_gemv<1, 9, 64>(c, W, ds, dx, dy, rows, K); else w3_gemv<1, 3, 64>(c, W, ds, dx, dy, rows, K); } else { if (ksd == 9) w3_gemv<1, 9, 128>(c, W, ds, dx, dy, rows, K); else w3_gemv<1, 3, 128>(c, W, ds, dx, dy, rows, K); } } \
      else if (fmt == 2) { if (gs == 64) { if (ksd == 9) w3_gemv<2, 9, 64>(c, W, ds, dx, dy, rows, K); else w3_gemv<2, 3, 64>(c, W, ds, dx, dy, rows, K); } else { if (ksd == 9) w3_gemv<2, 9, 128>(c, W, ds, dx, dy, rows, K); else w3_gemv<2, 3, 128>(c, W, ds, dx, dy, rows, K); } } \
      else { if (gs == 64) { if (ksd == 9) w3_gemv<3, 9, 64>(c, W, ds, dx, dy, rows, K); else w3_gemv<3, 3, 64>(c, W, ds, dx, dy, rows, K); } else { if (ksd == 9) w3_gemv<3, 9, 128>(c, W, ds, dx, dy, rows, K); else w3_gemv<3, 3, 128>(c, W, ds, dx, dy, rows, K); } } } while (0)
    W3CALL(dw); c->q.wait();
    *out_err = 0;
    if (check) {
      std::vector<float> hy(rows); c->q.memcpy(hy.data(), dy, rows * 4).wait();
      double me = 0, mr = 0;
      for (int r = 0; r < rows; r += 7) {
        double ref = 0;
        for (int g = 0; g < ngrp; g++) { double gs2 = 0; for (int k = 0; k < gs; k++) gs2 += ((double)q[(size_t)r * K + g * gs + k] - 4.0) * (double)(float)hx[g * gs + k]; ref += gs2 * sf[((size_t)(r / 16) * ngrp + g) * 16 + r % 16]; }
        me = std::max(me, std::fabs(ref - hy[r])); mr = std::max(mr, std::fabs(ref));
      }
      *out_err = me / (mr + 1e-30);
    }
    const int NC = (int)std::max<size_t>(6, (size_t)(80u << 20) / (hw.size() * 4) + 1); std::vector<uint32_t *> cw(NC); cw[0] = dw;
    for (int i = 1; i < NC; i++) { cw[i] = sycl::aligned_alloc_device<uint32_t>(256, hw.size(), c->q.q); c->q.memcpy(cw[i], hw.data(), hw.size() * 4); }
    c->q.wait();
    for (int i = 0; i < 20; i++) { uint32_t *w = cw[i % NC]; W3CALL(w); }
    c->q.wait();
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < iters; i++) { uint32_t *w = cw[i % NC]; W3CALL(w); }
    c->q.wait();
    *out_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / iters;
    return 0;
  } catch (std::exception &e) { g_err = e.what(); return 1; }
}
extern "C" int xik_bench_w4(xik_ctx *c, int rows, int K, int ksd, int iters, int check, double *out_us, double *out_err) {
  try {
    const int nrb = rows / 16, ngrp = K / 64;
    std::mt19937 rng(7);
    std::vector<uint8_t> nib((size_t)rows * K);
    for (auto &v : nib) v = rng() & 15;
    std::vector<uint32_t> hw((size_t)nrb * (K / 32) * 64);
    // pack: block b (32 K) of row block rb: dword (q, n) holds K = 8q..8q+7 of row n, nibble j at bit 4*(j/2) (even j) or 16 + 4*(j/2) (odd j)
    for (int rb = 0; rb < nrb; rb++)
      for (int b = 0; b < K / 32; b++)
        for (int q = 0; q < 4; q++)
          for (int n = 0; n < 16; n++) {
            uint32_t d = 0;
            for (int j = 0; j < 8; j++) {
              uint32_t v = nib[(size_t)(rb * 16 + n) * K + b * 32 + 8 * q + j];
              d |= (j & 1) ? (v << (16 + 4 * (j / 2))) : (v << (4 * (j / 2)));
            }
            hw[((size_t)rb * (K / 32) + b) * 64 + q * 16 + n] = d;
          }
    std::vector<uint16_t> hs((size_t)nrb * ngrp * 16); std::vector<float> sf(hs.size());
    for (size_t i = 0; i < hs.size(); i++) { sycl::half h = (sycl::half)(0.01f + 0.0001f * (float)(rng() % 100)); hs[i] = sycl::bit_cast<uint16_t>(h); sf[i] = (float)h; }
    std::vector<float> hx(K); for (auto &v : hx) v = ((int)(rng() % 2001) - 1000) / 1000.f;
    uint32_t *dw = sycl::aligned_alloc_device<uint32_t>(256, hw.size(), c->q.q); uint16_t *ds = sycl::aligned_alloc_device<uint16_t>(256, hs.size(), c->q.q);
    float *dx = sycl::aligned_alloc_device<float>(256, K, c->q.q), *dy = sycl::aligned_alloc_device<float>(256, rows, c->q.q);
    c->q.memcpy(dw, hw.data(), hw.size() * 4); c->q.memcpy(ds, hs.data(), hs.size() * 2); c->q.memcpy(dx, hx.data(), K * 4); c->q.wait();
    auto run = [&]() { if (ksd == 12) w4_gemv<12>(c, dw, ds, dx, dy, rows, K); else if (ksd == 16) w4_gemv<16>(c, dw, ds, dx, dy, rows, K); else if (ksd == 9) w4_gemv<9>(c, dw, ds, dx, dy, rows, K); else if (ksd == 6) w4_gemv<6>(c, dw, ds, dx, dy, rows, K); else if (ksd == 4) w4_gemv<4>(c, dw, ds, dx, dy, rows, K); else w4_gemv<8>(c, dw, ds, dx, dy, rows, K); };
    run(); c->q.wait();
    *out_err = 0;
    if (check) {
      std::vector<float> hy(rows); c->q.memcpy(hy.data(), dy, rows * 4).wait();
      double me = 0, mr = 0;
      for (int r = 0; r < rows; r += 7) {
        double ref = 0;
        for (int g = 0; g < ngrp; g++) { double gs = 0; for (int k = 0; k < 64; k++) gs += ((double)nib[(size_t)r * K + g * 64 + k] - 8.0) * (double)(float)(sycl::half)hx[g * 64 + k]; ref += gs * sf[((size_t)(r / 16) * ngrp + g) * 16 + (r % 16)]; }
        me = std::max(me, std::fabs(ref - hy[r])); mr = std::max(mr, std::fabs(ref));
      }
      *out_err = me / (mr + 1e-30);
    }
    // cold weights: rotate over several copies so the weights are not L2-resident
    const int NC = (int)std::max<size_t>(6, (size_t)(80u << 20) / (hw.size() * 4) + 1); std::vector<uint32_t *> cw(NC); cw[0] = dw;
    for (int i = 1; i < NC; i++) { cw[i] = sycl::aligned_alloc_device<uint32_t>(256, hw.size(), c->q.q); c->q.memcpy(cw[i], hw.data(), hw.size() * 4); }
    c->q.wait();
    auto run2 = [&](int i) { uint32_t *w = cw[i % NC]; if (ksd == 12) w4_gemv<12>(c, w, ds, dx, dy, rows, K); else if (ksd == 16) w4_gemv<16>(c, w, ds, dx, dy, rows, K); else if (ksd == 9) w4_gemv<9>(c, w, ds, dx, dy, rows, K); else if (ksd == 6) w4_gemv<6>(c, w, ds, dx, dy, rows, K); else if (ksd == 4) w4_gemv<4>(c, w, ds, dx, dy, rows, K); else w4_gemv<8>(c, w, ds, dx, dy, rows, K); };
    for (int i = 0; i < 20; i++) run2(i);
    c->q.wait();
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < iters; i++) run2(i);
    c->q.wait();
    *out_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / iters;
    return 0;
  } catch (std::exception &e) { g_err = e.what(); return 1; }
}

// ---- native integer DPAS semantics probe: which (src1, src2) precisions exist on this device and how many K elements one instruction consumes
template <sycl::ext::intel::esimd::xmx::dpas_argument_type PB, sycl::ext::intel::esimd::xmx::dpas_argument_type PA, int KB, int KA>  // KB / KA: elements per dword of B / A
static void probe_dpas(xik_ctx *c, const char *name, int kexp, std::mt19937 &rng) {
  try {
    // B: 8 dwords x 16 lanes, A: 8 dwords (R = 1).  Fill with small random bytes; the host reference assumes the K dimension runs over the elements of the 8 dwords of
    // lane n (B) and of A in order, element e of dword d = K index d * KB + e (B) / d * KA + e (A) when KB == KA.
    std::vector<uint32_t> hb(128), ha(8);
    for (auto &v : hb) v = rng(); for (auto &v : ha) v = rng();
    uint32_t *db = sycl::malloc_device<uint32_t>(128, c->q.q), *da = sycl::malloc_device<uint32_t>(8, c->q.q); int32_t *dr = sycl::malloc_device<int32_t>(16, c->q.q);
    c->q.memcpy(db, hb.data(), 512); c->q.memcpy(da, ha.data(), 32); c->q.memset(dr, 0, 64).wait();
    c->q.parallel_for(nd_range<1>(1, 1), [=](nd_item<1> it) SYCL_ESIMD_KERNEL {
      using namespace es;
      simd<int32_t, 128> b; simd<int32_t, 8> a; simd<int32_t, 16> z = 0;
      b.copy_from(reinterpret_cast<const int32_t *>(db)); a.copy_from(reinterpret_cast<const int32_t *>(da));
      simd<int32_t, 16> r = sycl::ext::intel::esimd::xmx::dpas<8, 1, int32_t, int32_t, int32_t, int32_t, PB, PA>(z, b, a);
      r.copy_to(dr);
    }).wait();
    std::vector<int32_t> r(16); c->q.memcpy(r.data(), dr, 64).wait();
    fprintf(stderr, "dpas %-8s compiled and ran, result[0..3] = %d %d %d %d (expected K per instruction %d)\n", name, r[0], r[1], r[2], r[3], kexp);
    (void)KB; (void)KA;
  } catch (std::exception &e) { fprintf(stderr, "dpas %s: %s\n", name, e.what()); }
}
extern "C" int xik_probe_dpas(xik_ctx *c) {
  std::mt19937 rng(3);
  probe_dpas<sycl::ext::intel::esimd::xmx::dpas_argument_type::s8, sycl::ext::intel::esimd::xmx::dpas_argument_type::s8, 4, 4>(c, "s8 x s8", 32, rng);
  probe_dpas<sycl::ext::intel::esimd::xmx::dpas_argument_type::s4, sycl::ext::intel::esimd::xmx::dpas_argument_type::s4, 8, 8>(c, "s4 x s4", 64, rng);
  probe_dpas<sycl::ext::intel::esimd::xmx::dpas_argument_type::u4, sycl::ext::intel::esimd::xmx::dpas_argument_type::u4, 8, 8>(c, "u4 x u4", 64, rng);
  probe_dpas<sycl::ext::intel::esimd::xmx::dpas_argument_type::u8, sycl::ext::intel::esimd::xmx::dpas_argument_type::s8, 4, 4>(c, "u8 x s8", 32, rng);
  return 0;
}

extern "C" double xik_bench_launch(xik_ctx *c, int n, int kind) {
  const uint16_t *w = c->final_norm;
  NormArgs na{};
  na.n = 1; na.x[0] = c->stream; na.w[0] = w; na.out[0] = c->in[0];
  auto one = [&]() {
    if (kind == 0) k_wnorm(c, na, 1);
    else c->q.single_task([=]() {});
  };
  for (int i = 0; i < 50; i++) one();
  c->q.wait();
  auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < n; i++) one();
  c->q.wait();
  return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / n;
}

// ---- GPU-timestamp profiling by phase segments (all kernels of a segment are recorded with their events)
extern "C" void xik_prof_rec(xik_ctx *c, int on) {
  c->q.wait();
  c->q.rec = on != 0;
  c->q.evs.clear(); c->q.names.clear();
  c->seg_tag.clear();
  c->q.tag = -1;
}
extern "C" void xik_prof_tag(xik_ctx *c, int tag) {
  c->seg_tag.push_back(tag);
  c->q.tag = (int)c->seg_tag.size() - 1;
}
// out: 6 doubles per segment: tag, kernel count, sum of kernel durations (us), GPU span first start..last end (us),
// start (us since the first recorded kernel), end (us).  Returns the number of segments.
extern "C" int xik_prof_segments(xik_ctx *c, double *out, int max_seg) {
  c->q.wait();
  if (const char *tl = getenv("XIK_TL_DUMP")) {  // per-kernel timeline: tag, start_us, end_us, name (one line per recorded kernel)
    FILE *f = fopen(tl, "w");
    if (f) {
      double t0 = 1e30;
      for (auto &p : c->q.evs) t0 = std::min(t0, (double)p.second.get_profiling_info<sycl::info::event_profiling::command_start>() * 1e-3);
      for (size_t i = 0; i < c->q.evs.size(); i++) {
        auto &p = c->q.evs[i];
        fprintf(f, "%d\t%.3f\t%.3f\t%s\n", p.first, p.second.get_profiling_info<sycl::info::event_profiling::command_start>() * 1e-3 - t0,
                p.second.get_profiling_info<sycl::info::event_profiling::command_end>() * 1e-3 - t0, i < c->q.names.size() ? c->q.names[i] : "?");
      }
      fclose(f);
    }
  }
  int n = (int)c->seg_tag.size();
  if (n > max_seg) n = max_seg;
  std::vector<double> cnt(n, 0), sum(n, 0), st(n, 1e30), en(n, 0);
  double t0 = 1e30;
  for (auto &p : c->q.evs) {
    double a = p.second.get_profiling_info<sycl::info::event_profiling::command_start>() * 1e-3;
    t0 = std::min(t0, a);
  }
  for (auto &p : c->q.evs) {
    int sg = p.first;
    if (sg < 0 || sg >= n) continue;
    double a = p.second.get_profiling_info<sycl::info::event_profiling::command_start>() * 1e-3 - t0;
    double b = p.second.get_profiling_info<sycl::info::event_profiling::command_end>() * 1e-3 - t0;
    cnt[sg] += 1;
    sum[sg] += b - a;
    st[sg] = std::min(st[sg], a);
    en[sg] = std::max(en[sg], b);
  }
  for (int i = 0; i < n; i++) {
    out[i * 6 + 0] = c->seg_tag[i];
    out[i * 6 + 1] = cnt[i];
    out[i * 6 + 2] = sum[i];
    out[i * 6 + 3] = cnt[i] > 0 ? en[i] - st[i] : 0;
    out[i * 6 + 4] = cnt[i] > 0 ? st[i] : 0;
    out[i * 6 + 5] = en[i];
  }
  return n;
}

// Per-projection micro-benchmark (cold: rotates over the 24 layers).  which: 0 q, 1 k, 2 v, 3 r, 4 gate, 5 wo,
// 6 head, 7 the fused launch used by the engine (q,r,sink,gate,k,v).  Returns us/call and logical bytes/call.
extern "C" int xik_bench_dense(xik_ctx *c, int which, int T, int iters, double *out_us, double *out_bytes, int *out_fp8) {
  try {
    if (getenv("XIK_BENCH_W4Z")) {  // replay of the engine's int4 attention launches (gemv_multi / gemv_bf16 -> w4z_run) on real layer weights and buffers
      tl_w4z_abl = getenv("XIK_BENCH_W4Z_ABL") ? atoi(getenv("XIK_BENCH_W4Z_ABL")) : 0;
      int it = 0; double by = 0;
      auto run = [&]() {
        const int l = it++ % NLAYER; const LayerW &lw = c->L[l]; const bool local = is_local(l);
        if (which == 5) { gemv_bf16(c, lw.wo, c->attn_o, QD, c->ao2, D, D, QD, T, true, 32, 2); return; }
        GArgs g;
        g.add(lw.wq, c->in[0], D, c->qb, QD, QD, D, false); g.add(lw.wr, c->in[0], D, c->rb, RD, RD, D, false); g.add(lw.sink, c->in[0], D, c->sinkb, NH, NH, D, false);
        g.add(lw.gate_attn, c->in[0], D, c->gateb, QD, QD, D, false); g.add(lw.wk, c->in[1], D, c->kb, KVD, KVD, D, true); g.add(lw.wv, c->in[2], D, c->vb, KVD, KVD, D, true);
        if (!local) { g.add(lw.k_dynw, c->in[1], D, c->dynk, 32, 32, D, false); g.add(lw.v_dynw, c->in[2], D, c->dynv, 32, 32, D, false); }
        gemv_multi(c, g, T);
      };
      { const LayerW &l0 = c->L[0]; const void *ks[9] = {l0.wq, l0.wr, l0.sink, l0.gate_attn, l0.wk, l0.wv, l0.k_dynw, l0.v_dynw, l0.wo};
        for (int i = 0; i < 9; i++) { if ((which == 5) != (i == 8)) continue; auto f = g_w4alt.find(ks[i]); if (f != g_w4alt.end()) by += (double)(f->second.wb + f->second.sb); } }
      for (int i = 0; i < 24; i++) run();
      c->q.wait();
      auto t0 = std::chrono::steady_clock::now();
      for (int i = 0; i < iters; i++) run();
      c->q.wait();
      *out_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / iters;
      *out_bytes = by; *out_fp8 = 0; tl_w4z_abl = 0;
      return 0;
    }
    int it = 0;
    auto isfp8 = [&](const void *w) { return g_fp8_scale.count(w) > 0; };
    struct M { int rows, K; };
    M dims[8] = {{QD, D}, {KVD, D}, {KVD, D}, {RD, D}, {QD, D}, {D, QD}, {VOCAB, D}, {0, 0}};
    auto wsel = [&](const LayerW &lw) -> const uint16_t * {
      switch (which) { case 0: return lw.wq; case 1: return lw.wk; case 2: return lw.wv; case 3: return lw.wr; case 4: return lw.gate_attn; default: return lw.wo; }
    };
    const LayerW &l0 = c->L[0];
    bool fp8 = isfp8(which == 6 ? (const void *)c->unembed : which == 7 ? (const void *)l0.wq : (const void *)wsel(l0));
    *out_fp8 = fp8;
    auto bytes_of = [&](int rows, int K) { return (double)rows * K * (fp8 ? 1.0 : 2.0) + (fp8 ? rows * 4.0 : 0.0); };
    double by = 0;
    if (which == 7) by = bytes_of(QD, D) * 2 + bytes_of(RD, D) + bytes_of(KVD, D) * 2 + bytes_of(32, D);
    else by = bytes_of(dims[which].rows, dims[which].K);
    auto run = [&]() {
      const LayerW &lw = c->L[it++ % NLAYER];
      DArgs d;
      if (which == 7) {
        d.add(lw.wq, c->in[0], D, c->qb, QD, QD, D, false);
        d.add(lw.wr, c->in[0], D, c->rb, RD, RD, D, false);
        d.add(lw.sink, c->in[0], D, c->sinkb, NH, NH, D, false);
        d.add(lw.gate_attn, c->in[0], D, c->gateb, QD, QD, D, false);
        d.add(lw.wk, c->in[0], D, c->kb, KVD, KVD, D, true);
        d.add(lw.wv, c->in[0], D, c->vb, KVD, KVD, D, true);
        d.ksd = 16;
      } else if (which == 6) {
        d.add(c->unembed, c->in[0], D, c->logits, VOCAB, VOCAB, D, false);
      } else {
        d.add(wsel(lw), which == 5 ? c->attn_o : c->in[0], which == 5 ? QD : D, which == 5 ? c->ao2 : c->qb, which == 5 ? D : dims[which].rows,
              dims[which].rows, dims[which].K, false);
        d.ksd = which == 5 ? 32 : 16;
      }
      dgemm(c, d, T);
    };
    for (int i = 0; i < 24; i++) run();
    c->q.wait();
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < iters; i++) run();
    c->q.wait();
    *out_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / iters;
    *out_bytes = by;
    return 0;
  } catch (std::exception &e) {
    g_err = e.what();
    return 1;
  }
}

// Layout report: real device addresses of every SEND stream an expert kernel issues.  For each stream the report enumerates every load
// address of one launch (all experts, row blocks and supertiles) and gives: load count, logical bytes per load, the largest power of two
// that divides ALL addresses (the alignment that can be promised), and how the addresses spread over mod-64/128/256 (so a 64 B scale load
// is not mistaken for a 256 B weight load).  Memory alignment (this report) is not the DPAS GRF operand alignment (see docs/isa).
extern "C" void xik_layout_report(xik_ctx *c, int layer) {
  const LayerW &lw = c->L[layer];
  auto m = [](const void *p, size_t a) { return (size_t)((uintptr_t)p % a); };
  struct St { const char *name; const void *base; size_t off0, pitch_e, pitch_rb, pitch_s; size_t bytes; int nE, nRB, nS; };
  auto stat = [&](const St &t) {
    size_t n = 0; uintptr_t orall = 0; size_t h256[4] = {0, 0, 0, 0}; size_t h64[4] = {0, 0, 0, 0}; size_t h128[2] = {0, 0}; size_t m16 = 0;
    for (int e = 0; e < t.nE; e++)
      for (int rb = 0; rb < t.nRB; rb++)
        for (int st = 0; st < t.nS; st++) {
          uintptr_t a = (uintptr_t)t.base + t.off0 + e * t.pitch_e + rb * t.pitch_rb + st * t.pitch_s;
          orall |= a; n++; h256[(a % 256) / 64]++; h128[(a % 128) / 64]++; h64[(a % 64) / 16]++; if (a % 16) m16++;
        }
    size_t al = orall ? (size_t)(orall & (~orall + 1)) : (size_t)1 << 20;  // lowest set bit of the OR of all addresses = common alignment
    fprintf(stderr, "    %-22s base %p (mod 16/64/128/256/4096 = %zu/%zu/%zu/%zu/%zu) | %zu loads x %zu B | common alignment %zu B | addr mod256 in {0,64,128,192}: %zu/%zu/%zu/%zu | mod128 in {0,64}: %zu/%zu | not 16B aligned: %zu\n",
            t.name, t.base, m(t.base, 16), m(t.base, 64), m(t.base, 128), m(t.base, 256), m(t.base, 4096), n, t.bytes, al, h256[0], h256[1], h256[2], h256[3], h128[0], h128[1], m16);
  };
  fprintf(stderr, "layer %d (%s)\n", layer, is_mxfp8(layer) ? "MXFP8" : "NVFP4");
  for (int k = 0; k < 2; k++) {
    int rows = k ? D : 2 * FI, K = k ? FI : D, nrb = rows / 16, nst = K / 64;
    const char *kn = k ? "w2 " : "w13";
    const void *W = k ? lw.w2 : lw.w13, *S = k ? lw.w2_s : lw.w13_s;
    if (!is_mxfp8(layer)) {
      size_t te = (size_t)nrb * nst;
      St ws[] = {{"weights tile[0:256)", W, 0, te * 512, (size_t)nst * 512, 512, 256, NE, nrb, nst},
                 {"weights tile[256:512)", W, 256, te * 512, (size_t)nst * 512, 512, 256, NE, nrb, nst},
                 {"scales (64 B/supertile)", S, 0, te * 64, (size_t)nst * 64, 64, 64, NE, nrb, nst}};
      fprintf(stderr, "  NVFP4 %s (rows %d, K %d, %d row blocks x %d supertiles), per-thread streams:\n", kn, rows, K, nrb, nst);
      for (auto &t : ws) stat(t);
    } else {
      size_t te = (size_t)nrb * nst;
      St ws[] = {{"weights 4x256 B", W, 0, te * 1024, (size_t)nst * 1024, 1024, 256, NE, nrb, nst},
                 {"weights +64 dw (h=1)", W, 256, te * 1024, (size_t)nst * 1024, 1024, 256, NE, nrb, nst},
                 {"weights +128 dw (h=2)", W, 512, te * 1024, (size_t)nst * 1024, 1024, 256, NE, nrb, nst},
                 {"weights +192 dw (h=3)", W, 768, te * 1024, (size_t)nst * 1024, 1024, 256, NE, nrb, nst},
                 {"scales (32 B/supertile)", S, 0, te * 32, (size_t)nst * 32, 32, 32, NE, nrb, nst}};
      fprintf(stderr, "  MXFP8 %s (rows %d, K %d), per-thread streams:\n", kn, rows, K);
      for (auto &t : ws) stat(t);
    }
    // activation stream: row r of x (ldx halves), 128 B per supertile (K=64 halves)
    const void *X = k ? (const void *)c->x16_act : (const void *)c->x16_in;
    size_t ldx = k ? FI : D;
    St xs = {k ? "x16_act row stream" : "x16_in row stream", X, 0, 0, ldx * 2, 128, 128, 1, TOPK * (k ? 1 : 1), nst};
    stat(xs);
  }
  fprintf(stderr, "  outputs: gu_part %p mod256 %zu | yp_part %p mod256 %zu | amax/den %p/%p\n", c->gu_part, m(c->gu_part, 256), c->yp_part, m(c->yp_part, 256), lw.w13_amax, lw.w13_den);
  fprintf(stderr, "  dense: wq tiles %p mod256 %zu | wo %p mod256 %zu | unembed %p mod256 %zu\n", lw.wq, m(lw.wq, 256), lw.wo, m(lw.wo, 256), c->unembed, m(c->unembed, 256));
}


// ---- two-GPU mode: worker thread for the second device and the mirrored C API
struct MgWorker {
  std::thread th; std::mutex m; std::condition_variable cv; std::function<int()> fn; bool has = false, done = false; int ret = 0; std::string err;
  void start() {
    th = std::thread([this] {
      tl_dev = 1;
      for (;;) {
        std::function<int()> f;
        { std::unique_lock<std::mutex> lk(m); cv.wait(lk, [&] { return has; }); f = fn; has = false; }
        g_err.clear(); int r = f();
        { std::lock_guard<std::mutex> lk(m); ret = r; err = g_err; done = true; }
        cv.notify_all();
      }
    });
    th.detach();
  }
  void post(std::function<int()> f) { { std::lock_guard<std::mutex> lk(m); fn = std::move(f); has = true; done = false; } cv.notify_all(); }
  int wait() { std::unique_lock<std::mutex> lk(m); cv.wait(lk, [&] { return done; }); return ret; }
};
static MgWorker *g_mgw = nullptr;
template <class F> static int mg_run(xik_ctx *c, F f) {
  if (!c->peer) return f(c);
  xik_ctx *p = c->peer;
  g_mgw->post([=]() { return f(p); });
  const int r1 = f(c), r2 = g_mgw->wait();
  if (!r1 && r2) g_err = "device 1: " + g_mgw->err;
  return r1 ? r1 : r2;
}
extern "C" {
xik_ctx *xik_create(int max_ctx, int max_tokens) {
  xik_ctx *c = xik_create_impl(max_ctx, max_tokens);
  if (!c || !mgpu_on()) return c;
  g_mgw = new MgWorker(); g_mgw->start();
  xik_ctx *c2 = nullptr;
  g_mgw->post([&]() { c2 = xik_create_impl(max_ctx, max_tokens); return c2 ? 0 : 1; });
  if (g_mgw->wait() || !c2) { g_err = "two-GPU mode: second context failed: " + g_mgw->err; return nullptr; }
  c->peer = c2; c->mg_role = 0; c2->mg_role = 1;
  MgBox *b = new MgBox();
  b->flag = sycl::malloc_host<uint32_t>(64, mg_ctx()); memset(b->flag, 0, 256);
  b->data = sycl::malloc_host<float>((size_t)4 * TOPK * D + 64, mg_ctx());
  c->mg = c2->mg = b;
  fprintf(stderr, "two-GPU mode: %s + %s\n", mg_devs()[0].get_info<sycl::info::device::name>().c_str(), mg_devs()[1].get_info<sycl::info::device::name>().c_str());
  return c;
}
int xik_upload(xik_ctx *c, const char *name, int dtype, const void *src, size_t bytes) { return mg_run(c, [=](xik_ctx *x) { return xik_upload_impl(x, name, dtype, src, bytes); }); }
int xik_finalize(xik_ctx *c) { return mg_run(c, [=](xik_ctx *x) { return xik_finalize_impl(x); }); }
void xik_reset(xik_ctx *c) { mg_run(c, [=](xik_ctx *x) { xik_reset_impl(x); return 0; }); }
int xik_forward(xik_ctx *c, const int32_t *ids, int T, float *logits_last, int32_t *out_argmax) {
  if (!c->peer) return xik_forward_impl(c, ids, T, logits_last, out_argmax);
  thread_local std::vector<float> sl; thread_local std::vector<int32_t> sa;  // the mirror writes its outputs to scratch (same work, no shared host buffer)
  return mg_run(c, [=](xik_ctx *x) {
    if (x == c) return xik_forward_impl(x, ids, T, logits_last, out_argmax);
    thread_local std::vector<float> l2(VOCAB_U); thread_local std::vector<int32_t> a2(1024);
    if ((int)a2.size() < T) a2.resize(T);
    return xik_forward_impl(x, ids, T, logits_last ? l2.data() : nullptr, out_argmax ? a2.data() : nullptr);
  });
}
int xik_verify(xik_ctx *c, const int32_t *ids, int T, int32_t *out_argmax) {
  return mg_run(c, [=](xik_ctx *x) { thread_local std::vector<int32_t> a2(1024); if ((int)a2.size() < T) a2.resize(T); return xik_verify_impl(x, ids, T, x == c ? out_argmax : (out_argmax ? a2.data() : nullptr)); });
}
int xik_commit(xik_ctx *c, int n) { return mg_run(c, [=](xik_ctx *x) { return xik_commit_impl(x, n); }); }
int xik_ingest_pending(xik_ctx *c) { return mg_run(c, [=](xik_ctx *x) { return xik_ingest_pending_impl(x); }); }
void xik_discard_pending(xik_ctx *c) { mg_run(c, [=](xik_ctx *x) { xik_discard_pending_impl(x); return 0; }); }
int xik_draft(xik_ctx *c, int32_t anchor, int32_t *out7) { return mg_run(c, [=](xik_ctx *x) { thread_local int32_t o2[8]; return xik_draft_impl(x, anchor, x == c ? out7 : o2); }); }
// xik_draft plus the drafter's top-1 softmax probability of every proposed token (-1 when XIK_MKQ=0)
int xik_draft_conf(xik_ctx *c, int32_t anchor, int32_t *out7, float *conf7) { return mg_run(c, [=](xik_ctx *x) { thread_local int32_t o2[8]; thread_local float f2[8]; return xik_draft_impl(x, anchor, x == c ? out7 : o2, x == c ? conf7 : f2); }); }
}

// ---- XIK_MGPU=1 experiment: one MoE sub-layer of `layer` for T rows, token-split over the two B60 (GPU 1 = helper for the last h rows).  Everything goes through host
// memory with Level Zero copies (SYCL memcpy on separate in-order queues), tiled; the host only polls event status with a timeout (no GPU polling of host memory).
// Reports medians (us) of: out[0] one GPU, all T rows; out[1] split wall (rows out -> helper MoE -> rows back, GPU 0 computes T-h rows meanwhile); out[2] GPU 0 alone T-h rows;
// out[3] GPU 1 alone h rows; out[4] relay of h rows to GPU 1; out[5] relay of h rows back; *mism = number of floats of the split result that differ bitwise from the one-GPU result.
static bool qev_wait(sycl::event e, int ms) {
  const auto t0 = std::chrono::steady_clock::now();
  while (e.get_info<sycl::info::event::command_execution_status>() != sycl::info::event_command_status::complete) {
    if (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() > ms) return false;
    std::this_thread::yield();
  }
  return true;
}
static void qdrain(sycl::queue &q, int ms = 20000) { if (!qev_wait(q.ext_oneapi_submit_barrier(), ms)) throw std::runtime_error("GPU wait timeout (bounded)"); }
extern "C" int xik_moe_split_bench(xik_ctx *c, int layer, int T, int h, int reps, int tile, double *out, long *mism) {
  try {
    if (!c->peer || !g_mgw) { g_err = "needs XIK_MGPU=1"; return 1; }
    if (h < 1 || h >= T || T > 256) { g_err = "bad T / h"; return 1; }
    xik_ctx *p = c->peer;
    auto med = [](std::vector<double> v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; };
    auto now_us = [] { return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    // deterministic input rows (same on both devices after the relay), spread so that every expert gets used
    std::vector<float> x((size_t)T * D); { uint32_t r = 12345; for (auto &v : x) { r = r * 1664525u + 1013904223u; v = ((int)(r >> 9) - (1 << 22)) * (1.0f / (1 << 22)) * 2.0f; } }
    c->q.memcpy(c->in[0], x.data(), x.size() * 4).wait();
    // reference: one GPU, all rows
    std::vector<float> ref((size_t)T * D), got((size_t)T * D);
    std::vector<double> tf;
    for (int i = -3; i < reps; i++) { double t0 = now_us(); moe_block_T(c, layer, T); qdrain(c->q); if (i >= 0) tf.push_back(now_us() - t0); }
    c->q.memcpy(ref.data(), c->moe_o, ref.size() * 4).wait();
    out[0] = med(tf);
    const size_t tail = (size_t)(T - h) * D, rowb = (size_t)D * 4;
    float *Hin = sycl::malloc_host<float>((size_t)h * D, mg_ctx()), *Hout = sycl::malloc_host<float>((size_t)h * D, mg_ctx());
    sycl::queue cq0(mg_ctx(), mg_devs()[0], sycl::property::queue::in_order{});
    sycl::queue *cq1 = nullptr;
    int nt = (h + tile - 1) / tile;
    std::vector<double> ts, ta, tb, tr_in, tr_out;
    std::vector<sycl::event> ein(nt);
    for (int i = -3; i < reps; i++) {
      // (a) GPU 0 alone, T-h rows (own in[0] rows [0, T-h))
      { double t0 = now_us(); moe_block_T(c, layer, T - h); qdrain(c->q); if (i >= 0) ta.push_back(now_us() - t0); }
      // (b) GPU 1 alone, h rows (its in[0] holds the last relay, or zeros before the first one: the kernels are data independent in time)
      { double t0 = 0; g_mgw->post([&] { t0 = now_us(); moe_block_T(p, layer, h); qdrain(p->q); tb.push_back(now_us() - t0); return 0; }); g_mgw->wait(); if (i < 0) tb.pop_back(); }
      // (c) the split
      double t0 = now_us();
      for (int k = 0; k < nt; k++) { size_t o = (size_t)k * tile * D, n = std::min((size_t)tile, (size_t)h - (size_t)k * tile) * D; ein[k] = cq0.memcpy(Hin + o, c->in[0] + tail + o, n * 4); }
      double t_in_done = 0, t_out_done = 0;
      g_mgw->post([&] {
        if (!cq1) cq1 = new sycl::queue(mg_ctx(), mg_devs()[1], sycl::property::queue::in_order{});
        for (int k = 0; k < nt; k++) {
          if (!qev_wait(ein[k], 5000)) throw std::runtime_error("relay in timeout");
          size_t o = (size_t)k * tile * D, n = std::min((size_t)tile, (size_t)h - (size_t)k * tile) * D; cq1->memcpy(p->in[0] + o, Hin + o, n * 4);
        }
        qdrain(*cq1); t_in_done = now_us();
        moe_block_T(p, layer, h); qdrain(p->q);
        cq1->memcpy(Hout, p->moe_o, (size_t)h * D * 4); qdrain(*cq1); t_out_done = now_us();
        return 0;
      });
      moe_block_T(c, layer, T - h); qdrain(c->q);
      if (g_mgw->wait()) throw std::runtime_error("helper failed");
      cq0.memcpy(c->moe_o + tail, Hout, (size_t)h * D * 4); qdrain(cq0);
      double t1 = now_us();
      if (i >= 0) { ts.push_back(t1 - t0); tr_in.push_back(t_in_done - t0); tr_out.push_back(t1 - t_out_done); }
    }
    c->q.memcpy(got.data(), c->moe_o, got.size() * 4).wait();
    long bad = 0; for (size_t i = 0; i < got.size(); i++) if (memcmp(&got[i], &ref[i], 4)) bad++;
    *mism = bad;
    out[1] = med(ts); out[2] = med(ta); out[3] = med(tb); out[4] = med(tr_in); out[5] = med(tr_out);
    sycl::free(Hin, mg_ctx()); sycl::free(Hout, mg_ctx());
    return 0;
  } catch (std::exception &e) { g_err = e.what(); return 1; }
}
