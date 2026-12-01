// gpustat: read-only per-GPU monitor via Level Zero Sysman (no work submitted, no settings changed).
// Every <ms> milliseconds for <seconds>: per device PCI address, UUID, VRAM used (zesMemoryGetState), engine-group activity
// (zesEngineGetActivity deltas, % of wall; needs perf privileges, -1 otherwise), GT frequency, card power (hwmon energy1); plus the xe driver's GT idle (C6) residency from sysfs.
// usage: gpustat <ms> <seconds>      build: cc -O2 gpustat.c -o gpustat -lze_loader
#include <level_zero/zes_api.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define MAXD 4
#define MAXH 32
static double now() { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
#include <glob.h>
static long rd(const char *p);
static long rdglob(const char *sysdev) {  // card energy (hwmon energy1_input, microjoules)
  char pat[300]; snprintf(pat, sizeof pat, "%s/hwmon/hwmon*/energy1_input", sysdev); glob_t g; long v = -1;
  if (!glob(pat, 0, NULL, &g) && g.gl_pathc) v = rd(g.gl_pathv[0]); globfree(&g); return v;
}
static long rd(const char *p) { FILE *f = fopen(p, "r"); long v = -1; if (f) { if (fscanf(f, "%ld", &v) != 1) v = -1; fclose(f); } return v; }
int main(int argc, char **argv) {
  int ms = argc > 1 ? atoi(argv[1]) : 200; double secs = argc > 2 ? atof(argv[2]) : 10;
  if (zesInit(0)) { fprintf(stderr, "zesInit failed\n"); return 1; }
  uint32_t nd = 1; zes_driver_handle_t drv; if (zesDriverGet(&nd, &drv) || !nd) return 1;
  uint32_t ndev = MAXD; zes_device_handle_t dev[MAXD]; zesDeviceGet(drv, &ndev, dev);
  zes_mem_handle_t mem[MAXD][MAXH]; uint32_t nmem[MAXD]; zes_engine_handle_t eng[MAXD][MAXH]; uint32_t neng[MAXD]; zes_freq_handle_t fq[MAXD][4]; uint32_t nfq[MAXD];
  zes_pwr_handle_t pw[MAXD]; uint32_t npw[MAXD];
  zes_engine_stats_t prev[MAXD][MAXH]; char sys[MAXD][128]; long pidle[MAXD]; double t0 = now(), tp = t0;
  for (uint32_t d = 0; d < ndev; d++) {
    zes_device_properties_t p = {ZES_STRUCTURE_TYPE_DEVICE_PROPERTIES}; zesDeviceGetProperties(dev[d], &p);
    zes_pci_properties_t pp = {ZES_STRUCTURE_TYPE_PCI_PROPERTIES}; zesDevicePciGetProperties(dev[d], &pp);
    char u[40]; int o = 0; for (int k = 0; k < ZE_MAX_DEVICE_UUID_SIZE; k++) o += snprintf(u + o, sizeof u - o, "%02x", p.core.uuid.id[k]);
    printf("# dev%u %s deviceId=0x%04x pci=%04x:%02x:%02x.%x uuid=%s\n", d, p.modelName, p.core.deviceId, pp.address.domain, pp.address.bus, pp.address.device, pp.address.function, u);
    snprintf(sys[d], sizeof sys[d], "/sys/bus/pci/devices/%04x:%02x:%02x.%x", pp.address.domain, pp.address.bus, pp.address.device, pp.address.function);
#define ENUM(fn, n, h, cap) do { n = 0; if (fn(dev[d], &n, NULL) || !n) { n = 0; break; } if (n > cap) n = cap; if (fn(dev[d], &n, h)) n = 0; } while (0)
    ENUM(zesDeviceEnumMemoryModules, nmem[d], mem[d], MAXH);
    ENUM(zesDeviceEnumEngineGroups, neng[d], eng[d], MAXH);
    ENUM(zesDeviceEnumFrequencyDomains, nfq[d], fq[d], 4);
    ENUM(zesDeviceEnumPowerDomains, npw[d], &pw[d], 1);
    printf("#   sysman handles: memory %u, engine groups %u, power %u\n", nmem[d], neng[d], npw[d]);
    for (uint32_t e = 0; e < neng[d]; e++) {
      zes_engine_properties_t ep = {ZES_STRUCTURE_TYPE_ENGINE_PROPERTIES}; zesEngineGetProperties(eng[d][e], &ep);
      ze_result_t r = zesEngineGetActivity(eng[d][e], &prev[d][e]);
      printf("#   engine group %u type %d %s\n", e, ep.type, r ? "(activity unavailable)" : "");
    }
    char q[256]; snprintf(q, sizeof q, "%s/tile0/gt0/gtidle/idle_residency_ms", sys[d]); pidle[d] = rd(q);
  }
  printf("# columns per device: vram_used_MiB  compute_busy%%(sysman ENGINE_GROUP_COMPUTE_ALL or ALL)  gt0_busy%%(1 - C6 residency)  act_MHz  power_W\n");

  long pej[MAXD]; for (uint32_t d = 0; d < ndev; d++) pej[d] = rdglob(sys[d]);
  while (now() - t0 < secs) {
    usleep(ms * 1000); double t = now();
    printf("%8.3f", t - t0);
    for (uint32_t d = 0; d < ndev; d++) {
      uint64_t used = 0; for (uint32_t m = 0; m < nmem[d]; m++) { zes_mem_state_t s = {ZES_STRUCTURE_TYPE_MEM_STATE}; if (!zesMemoryGetState(mem[d][m], &s)) used += s.size - s.free; }
      double busy = -1, best = -1;
      for (uint32_t e = 0; e < neng[d]; e++) {
        zes_engine_properties_t ep = {ZES_STRUCTURE_TYPE_ENGINE_PROPERTIES}; zesEngineGetProperties(eng[d][e], &ep);
        zes_engine_stats_t s; if (zesEngineGetActivity(eng[d][e], &s)) continue;
        double b = s.timestamp > prev[d][e].timestamp ? 100.0 * (double)(s.activeTime - prev[d][e].activeTime) / (double)(s.timestamp - prev[d][e].timestamp) : -1;
        prev[d][e] = s;
        if (ep.type == ZES_ENGINE_GROUP_COMPUTE_ALL) busy = b; if (ep.type == ZES_ENGINE_GROUP_ALL) best = b;
      }
      if (busy < 0) busy = best;
      char q[256]; snprintf(q, sizeof q, "%s/tile0/gt0/gtidle/idle_residency_ms", sys[d]); long id = rd(q);
      double gb = (pidle[d] >= 0 && id >= 0) ? 100.0 * (1.0 - (double)(id - pidle[d]) / ((t - tp) * 1e3)) : -1; pidle[d] = id;
      snprintf(q, sizeof q, "%s/tile0/gt0/freq0/act_freq", sys[d]); long f = rd(q);
      double w = -1; { char hp[300]; snprintf(hp, sizeof hp, "%s/hwmon", sys[d]); char cmd[400]; snprintf(cmd, sizeof cmd, "%s", hp); (void)cmd; }
      { long e = rdglob(sys[d]); if (e >= 0 && pej[d] >= 0) w = (double)(e - pej[d]) / ((t - tp) * 1e6); pej[d] = e; }
      printf(" | dev%u %7.0f %6.1f %6.1f %5ld %6.1f", d, used / 1048576.0, busy, (pidle[d] < 0) ? -1 : (gb < 0 ? 0 : gb > 100 ? 100 : gb), f, w);
    }
    printf("\n"); fflush(stdout); tp = t;
  }
  return 0;
}
