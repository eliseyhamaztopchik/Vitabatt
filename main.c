#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/sysmodule.h>
#include <psp2/power.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <stddef.h>

#define HTTP_PORT 45454
#define NET_MEM_SIZE (256 * 1024)

static volatile int g_run = 0;
static SceUID g_thread = -1;
static int g_srv = -1;
static int g_net_inited = 0;
static int g_ctl_inited = 0;
static unsigned char g_net_mem[NET_MEM_SIZE];

void *memcpy(void *dst, const void *src, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  for (size_t i = 0; i < n; i++) {
    d[i] = s[i];
  }
  return dst;
}

void *memset(void *dst, int c, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  for (size_t i = 0; i < n; i++) {
    d[i] = (unsigned char)c;
  }
  return dst;
}

static int append_str(char *dst, int i, const char *s) {
  while (*s) {
    dst[i++] = *s++;
  }
  return i;
}

static int append_uint(char *dst, int i, int v) {
  if (v < 0) {
    v = 0;
  }
  if (v > 100) {
    v = 100;
  }
  if (v >= 100) {
    dst[i++] = '1';
    dst[i++] = '0';
    dst[i++] = '0';
  } else if (v >= 10) {
    dst[i++] = (char)('0' + (v / 10));
    dst[i++] = (char)('0' + (v % 10));
  } else {
    dst[i++] = (char)('0' + v);
  }
  return i;
}

static int build_response(char *out) {
  char body[48];
  int blen = 0;
  int pct = scePowerGetBatteryLifePercent();
  int chg = scePowerIsBatteryCharging() ? 1 : 0;
  blen = append_str(body, blen, "{\"vita\":");
  blen = append_uint(body, blen, pct);
  blen = append_str(body, blen, ",\"charging\":");
  blen = append_uint(body, blen, chg);
  blen = append_str(body, blen, "}");

  int i = 0;
  i = append_str(out, i, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: ");
  i = append_uint(out, i, blen);
  i = append_str(out, i, "\r\n\r\n");
  for (int k = 0; k < blen; k++) {
    out[i++] = body[k];
  }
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

static int worker_thread(SceSize args, void *argp) {
  (void)args;
  (void)argp;
  while (g_run) {
    if (!ensure_net()) {
      if (g_srv >= 0) {
        sceNetSocketClose(g_srv);
        g_srv = -1;
      }
      sceKernelDelayThread(2000000);
      continue;
    }
    if (g_srv < 0) {
      g_srv = sceNetSocket("vitabatt_http", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, SCE_NET_IPPROTO_TCP);
      if (g_srv < 0) {
        sceKernelDelayThread(2000000);
        continue;
      }
      int yes = 1;
      sceNetSetsockopt(g_srv, SCE_NET_SOL_SOCKET, SCE_NET_SO_REUSEADDR, &yes, sizeof(yes));
      SceNetSockaddrIn addr;
      memset(&addr, 0, sizeof(addr));
      addr.sin_len = sizeof(addr);
      addr.sin_family = SCE_NET_AF_INET;
      addr.sin_port = sceNetHtons(HTTP_PORT);
      addr.sin_addr.s_addr = SCE_NET_INADDR_ANY;
      if (sceNetBind(g_srv, (SceNetSockaddr *)&addr, sizeof(addr)) < 0 || sceNetListen(g_srv, 4) < 0) {
        sceNetSocketClose(g_srv);
        g_srv = -1;
        sceKernelDelayThread(2000000);
        continue;
      }
    }
    SceNetSockaddrIn cli;
    unsigned int clen = sizeof(cli);
    int cfd = sceNetAccept(g_srv, (SceNetSockaddr *)&cli, &clen);
    if (cfd < 0) {
      sceKernelDelayThread(500000);
      continue;
    }
    char req[128];
    sceNetRecv(cfd, req, sizeof(req), 0);
    char resp[192];
    int rlen = build_response(resp);
    sceNetSend(cfd, resp, rlen, 0);
    sceNetSocketClose(cfd);
  }
  return 0;
}

int _start(SceSize argc, const void *args) __attribute__((weak, alias("module_start")));

int module_start(SceSize argc, const void *args) {
  (void)argc;
  (void)args;
  g_run = 1;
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
  if (g_srv >= 0) {
    sceNetSocketClose(g_srv);
    g_srv = -1;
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
