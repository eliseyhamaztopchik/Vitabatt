#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/sysmodule.h>
#include <psp2/power.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <string.h>

#define BCAST_PORT 45454
#define INTERVAL_SEC 60
#define NET_MEM_SIZE (256 * 1024)
#define INI_PATH "ux0:data/vitabatt.ini"

static volatile int g_run = 0;
static volatile int g_dirty = 1;
static SceUID g_thread = -1;
static SceUID g_cb = -1;
static int g_sock = -1;
static int g_net_inited = 0;
static int g_ctl_inited = 0;
static unsigned char g_net_mem[NET_MEM_SIZE];
static unsigned short g_port = BCAST_PORT;
static unsigned int g_interval = INTERVAL_SEC;

static int starts_with(const char *s, const char *prefix) {
  while (*prefix) {
    if (*s++ != *prefix++) {
      return 0;
    }
  }
  return 1;
}

static int parse_uint(const char *s, unsigned int *out) {
  unsigned int v = 0;
  int any = 0;
  while (*s == ' ' || *s == '\t' || *s == '=') {
    s++;
  }
  while (*s >= '0' && *s <= '9') {
    v = v * 10u + (unsigned int)(*s - '0');
    s++;
    any = 1;
  }
  if (!any) {
    return 0;
  }
  *out = v;
  return 1;
}

static void load_ini(void) {
  SceUID fd = sceIoOpen(INI_PATH, SCE_O_RDONLY, 0);
  if (fd < 0) {
    return;
  }
  char buf[256];
  int n = sceIoRead(fd, buf, sizeof(buf) - 1);
  sceIoClose(fd);
  if (n <= 0) {
    return;
  }
  buf[n] = '\0';
  char *p = buf;
  while (*p) {
    unsigned int val = 0;
    if (starts_with(p, "port") && parse_uint(p + 4, &val) && val > 0 && val <= 65535) {
      g_port = (unsigned short)val;
    } else if (starts_with(p, "interval") && parse_uint(p + 8, &val) && val >= 5 && val <= 3600) {
      g_interval = val;
    }
    while (*p && *p != '\n') {
      p++;
    }
    if (*p == '\n') {
      p++;
    }
  }
}

static int format_payload(char *dst, int pct, int chg) {
  static const char p1[] = "vita=";
  static const char p2[] = ";charging=";
  int i = 0;
  for (int k = 0; p1[k]; k++) {
    dst[i++] = p1[k];
  }
  if (pct < 0) {
    pct = 0;
  }
  if (pct > 100) {
    pct = 100;
  }
  if (pct >= 100) {
    dst[i++] = '1';
    dst[i++] = '0';
    dst[i++] = '0';
  } else if (pct >= 10) {
    dst[i++] = (char)('0' + (pct / 10));
    dst[i++] = (char)('0' + (pct % 10));
  } else {
    dst[i++] = (char)('0' + pct);
  }
  for (int k = 0; p2[k]; k++) {
    dst[i++] = p2[k];
  }
  dst[i++] = chg ? '1' : '0';
  dst[i] = '\0';
  return i;
}

static int ensure_net(void) {
  sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
  if (!g_net_inited) {
    SceNetInitParam param;
    param.memory = g_net_mem;
    param.size = sizeof(g_net_mem);
    param.flags = 0;
    if (sceNetInit(&param) >= 0) {
      g_net_inited = 1;
    }
  }
  if (!g_ctl_inited) {
    if (sceNetCtlInit() >= 0) {
      g_ctl_inited = 1;
    }
  }
  int state = 0;
  if (sceNetCtlInetGetState(&state) < 0 || state != SCE_NETCTL_STATE_CONNECTED) {
    return 0;
  }
  return 1;
}

static void send_packet(int pct, int chg) {
  if (!ensure_net()) {
    return;
  }
  if (g_sock < 0) {
    g_sock = sceNetSocket("vitabatt", SCE_NET_AF_INET, SCE_NET_SOCK_DGRAM, SCE_NET_IPPROTO_UDP);
    if (g_sock < 0) {
      return;
    }
    int yes = 1;
    sceNetSetsockopt(g_sock, SCE_NET_SOL_SOCKET, SCE_NET_SO_BROADCAST, &yes, sizeof(yes));
  }
  SceNetSockaddrIn addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_len = sizeof(addr);
  addr.sin_family = SCE_NET_AF_INET;
  addr.sin_port = sceNetHtons(g_port);
  addr.sin_addr.s_addr = SCE_NET_INADDR_BROADCAST;
  char payload[32];
  int len = format_payload(payload, pct, chg);
  if (sceNetSendto(g_sock, payload, len, 0, (SceNetSockaddr *)&addr, sizeof(addr)) < 0) {
    sceNetSocketClose(g_sock);
    g_sock = -1;
  }
}

static int power_cb(int notifyId, int notifyCount, int powerInfo, void *common) {
  (void)notifyId;
  (void)notifyCount;
  (void)powerInfo;
  (void)common;
  g_dirty = 1;
  return 0;
}

static int worker_thread(SceSize args, void *argp) {
  (void)args;
  (void)argp;
  g_cb = sceKernelCreateCallback("vitabatt_cb", 0, power_cb, NULL);
  if (g_cb >= 0) {
    scePowerRegisterCallback(g_cb);
  }
  int last_pct = -1;
  int last_chg = -1;
  unsigned int elapsed = g_interval;
  while (g_run) {
    int pct = scePowerGetBatteryLifePercent();
    int chg = scePowerIsBatteryCharging() ? 1 : 0;
    if (g_dirty || pct != last_pct || chg != last_chg || elapsed >= g_interval) {
      g_dirty = 0;
      last_pct = pct;
      last_chg = chg;
      elapsed = 0;
      send_packet(pct, chg);
    }
    sceKernelDelayThreadCB(1000000);
    elapsed++;
  }
  if (g_cb >= 0) {
    scePowerUnregisterCallback(g_cb);
    sceKernelDeleteCallback(g_cb);
    g_cb = -1;
  }
  return 0;
}

int _start(SceSize argc, const void *args) __attribute__((weak, alias("module_start")));

int module_start(SceSize argc, const void *args) {
  (void)argc;
  (void)args;
  load_ini();
  g_run = 1;
  g_dirty = 1;
  g_thread = sceKernelCreateThread("vitabatt_thr", worker_thread, 0x10000100, 0x10000, 0, 0, NULL);
  if (g_thread >= 0) {
    sceKernelStartThread(g_thread, 0, NULL);
  }
  return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize argc, const void *args) {
  (void)argc;
  (void)args;
  g_run = 0;
  if (g_sock >= 0) {
    sceNetSocketClose(g_sock);
    g_sock = -1;
  }
  if (g_thread >= 0) {
    sceKernelWaitThreadEnd(g_thread, NULL, NULL);
    sceKernelDeleteThread(g_thread);
    g_thread = -1;
  }
  if (g_ctl_inited) {
    sceNetCtlTerm();
    g_ctl_inited = 0;
  }
  if (g_net_inited) {
    sceNetTerm();
    g_net_inited = 0;
  }
  return SCE_KERNEL_STOP_SUCCESS;
}
