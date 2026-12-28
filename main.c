#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/sysmodule.h>
#include <psp2/power.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <stddef.h>

#define HTTP_PORT 45454
#define NET_MEM_SIZE (256 * 1024)
#define LOG_PATH "ux0:data/vitabatt.log"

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

static int append_hex(char *dst, int i, unsigned int v) {
  static const char hex[] = "0123456789ABCDEF";
  dst[i++] = '0';
  dst[i++] = 'x';
  for (int s = 28; s >= 0; s -= 4) {
    dst[i++] = hex[(v >> s) & 0xF];
  }
  return i;
}

static void log_code(const char *tag, int code) {
  SceUID fd = sceIoOpen(LOG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
  if (fd < 0) {
    return;
  }
  char line[96];
  int i = 0;
  i = append_str(line, i, tag);
  i = append_str(line, i, "=");
  i = append_hex(line, i, (unsigned int)code);
  line[i++] = '\n';
  sceIoWrite(fd, line, i);
  sceIoClose(fd);
}

static int append_uint(char *dst, int i, int v) {
  if (v < 0) {
    v = 0;
  }
  char tmp[12];
  int n = 0;
  if (v == 0) {
    tmp[n++] = '0';
  } else {
    while (v > 0 && n < 11) {
      tmp[n++] = (char)('0' + (v % 10));
      v /= 10;
    }
  }
  while (n > 0) {
    dst[i++] = tmp[--n];
  }
  return i;
}

static int build_response(char *out) {
  char body[48];
  int blen = 0;
  int pct = scePowerGetBatteryLifePercent();
  if (pct < 0) {
    pct = 0;
  }
  if (pct > 100) {
    pct = 100;
  }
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
    int rc = sceNetInit(&param);
    log_code("net_init", rc);
    if (rc >= 0) {
      g_net_inited = 1;
    }
  }
  if (!g_ctl_inited) {
    int rc = sceNetCtlInit();
    log_code("ctl_init", rc);
    if (rc >= 0) {
      g_ctl_inited = 1;
    }
  }
  int state = 0;
  int src = sceNetCtlInetGetState(&state);
  if (src < 0 || state != SCE_NETCTL_STATE_CONNECTED) {
    log_code("wifi_state", src < 0 ? src : state);
    return 0;
  }
  return 1;
}

static int worker_thread(SceSize args, void *argp) {
  (void)args;
  (void)argp;
  log_code("thr_start", 1);
  sceKernelDelayThread(3000000);
  while (g_run) {
    if (!ensure_net()) {
      if (g_srv >= 0) {
        sceNetSocketClose(g_srv);
        g_srv = -1;
      }
      sceKernelDelayThread(3000000);
      continue;
    }
    if (g_srv < 0) {
      g_srv = sceNetSocket("vitabatt_http", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, SCE_NET_IPPROTO_TCP);
      log_code("socket", g_srv);
      if (g_srv < 0) {
        sceKernelDelayThread(3000000);
        continue;
      }
      int yes = 1;
      sceNetSetsockopt(g_srv, SCE_NET_SOL_SOCKET, SCE_NET_SO_REUSEADDR, &yes, sizeof(yes));
      SceNetSockaddrIn addr;
      memset(&addr, 0, sizeof(addr));
      addr.sin_len = sizeof(addr);
      addr.sin_family = SCE_NET_AF_INET;
      addr.sin_port = sceNetHtons(HTTP_PORT);
      addr.sin_addr.s_addr = sceNetHtonl(SCE_NET_INADDR_ANY);
      int brc = sceNetBind(g_srv, (SceNetSockaddr *)&addr, sizeof(addr));
      log_code("bind", brc);
      int lrc = sceNetListen(g_srv, 4);
      log_code("listen", lrc);
      if (brc < 0 || lrc < 0) {
        sceNetSocketClose(g_srv);
        g_srv = -1;
        sceKernelDelayThread(3000000);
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
  log_code("mod_start", 1);
  g_run = 1;
  g_thread = sceKernelCreateThread("vitabatt_thr", worker_thread, 0x10000100, 0x10000, 0, 0, NULL);
  log_code("thr_create", g_thread);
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
