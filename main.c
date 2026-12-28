#include <psp2/io/stat.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/power.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/sysmodule.h>
#include <stddef.h>

#define HTTP_PORT 45454
#define NET_MEMORY_SIZE (1024 * 1024)

static volatile int g_run = 0;
static volatile int g_srv = -1;
static SceUID g_thread = -1;
static unsigned char g_net_memory[NET_MEMORY_SIZE] __attribute__((aligned(4096)));
static int g_net_ready = 0;

void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = dst;
    const unsigned char *s = src;
    size_t i;
    for (i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    unsigned char *d = dst;
    size_t i;
    for (i = 0; i < n; i++) d[i] = (unsigned char)c;
    return dst;
}

static int append_str(char *dst, int pos, const char *src) {
    while (*src) dst[pos++] = *src++;
    return pos;
}

static int append_uint(char *dst, int pos, int value) {
    char tmp[12];
    int count = 0;

    if (value < 0) value = 0;

    do {
        tmp[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value > 0 && count < (int)sizeof(tmp));

    while (count > 0) dst[pos++] = tmp[--count];
    return pos;
}

static int append_hex(char *dst, int pos, unsigned int value) {
    static const char hex[] = "0123456789ABCDEF";
    int shift;

    dst[pos++] = '0';
    dst[pos++] = 'x';

    for (shift = 28; shift >= 0; shift -= 4)
        dst[pos++] = hex[(value >> shift) & 0xF];

    return pos;
}

static void log_to(const char *path, const char *tag, int code) {
    SceUID fd = sceIoOpen(
        path,
        SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND,
        0777
    );

    if (fd < 0) return;

    char line[96];
    int pos = 0;

    pos = append_str(line, pos, tag);
    pos = append_str(line, pos, "=");
    pos = append_hex(line, pos, (unsigned int)code);
    line[pos++] = '\n';

    sceIoWrite(fd, line, pos);
    sceIoClose(fd);
}

static void log_code(const char *tag, int code) {
    sceIoMkdir("ur0:data", 0777);
    log_to("ur0:data/vitabatt.log", tag, code);
}

static int init_network(void) {
    int rc;
    int state = 0;
    SceNetInitParam param;

    rc = sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    log_code("load_net", rc);

    if (rc < 0 && sceSysmoduleIsLoaded(SCE_SYSMODULE_NET) < 0)
        return rc;

    rc = sceNetShowNetstat();

    if (rc == SCE_NET_ERROR_ENOTINIT) {
        param.memory = g_net_memory;
        param.size = sizeof(g_net_memory);
        param.flags = 0;

        rc = sceNetInit(&param);
        log_code("net_init", rc);

        if (rc < 0) return rc;
    } else if (rc < 0) {
        log_code("net_status", rc);
        return rc;
    } else {
        log_code("net_already_ready", rc);
    }

    rc = sceNetCtlInit();
    log_code("netctl_init", rc);

    if (rc < 0) {
        int state_rc = sceNetCtlInetGetState(&state);
        log_code("netctl_state_check", state_rc);
        if (state_rc < 0) return rc;
    }

    g_net_ready = 1;
    return 0;
}

static int build_response(char *out, int capacity) {
    char body[48];
    int body_len = 0;
    int pos = 0;
    int percent = scePowerGetBatteryLifePercent();
    int charging = scePowerIsBatteryCharging() ? 1 : 0;

    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;

    body_len = append_str(body, body_len, "{\"vita\":");
    body_len = append_uint(body, body_len, percent);
    body_len = append_str(body, body_len, ",\"charging\":");
    body_len = append_uint(body, body_len, charging);
    body_len = append_str(body, body_len, "}");

    pos = append_str(out, pos,
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/json\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n"
        "Content-Length: ");

    pos = append_uint(out, pos, body_len);
    pos = append_str(out, pos, "\r\n\r\n");

    if (pos + body_len > capacity) return -1;

    {
        int i;
        for (i = 0; i < body_len; i++)
            out[pos++] = body[i];
    }

    return pos;
}

static int send_all(int socket, const char *data, int length) {
    int sent = 0;

    while (sent < length) {
        int rc = sceNetSend(socket, data + sent, length - sent, 0);
        if (rc <= 0) return rc;
        sent += rc;
    }

    return sent;
}

static void handle_client(int client) {
    char request[256];
    char response[192];

    int received = sceNetRecv(client, request, sizeof(request), 0);

    if (received > 0) {
        int response_len = build_response(response, sizeof(response));

        if (response_len > 0)
            send_all(client, response, response_len);
    }

    sceNetSocketClose(client);
}

static int create_server_socket(void) {
    int socket;
    int yes = 1;
    int rc;
    SceNetSockaddrIn address;

    socket = sceNetSocket(
        "vitabatt_http",
        SCE_NET_AF_INET,
        SCE_NET_SOCK_STREAM,
        SCE_NET_IPPROTO_TCP
    );

    log_code("socket", socket);
    if (socket < 0) return socket;

    sceNetSetsockopt(
        socket,
        SCE_NET_SOL_SOCKET,
        SCE_NET_SO_REUSEADDR,
        &yes,
        sizeof(yes)
    );

    memset(&address, 0, sizeof(address));
    address.sin_len = sizeof(address);
    address.sin_family = SCE_NET_AF_INET;
    address.sin_port = sceNetHtons(HTTP_PORT);
    address.sin_addr.s_addr = sceNetHtonl(SCE_NET_INADDR_ANY);

    rc = sceNetBind(
        socket,
        (SceNetSockaddr *)&address,
        sizeof(address)
    );

    log_code("bind", rc);

    if (rc < 0) {
        sceNetSocketClose(socket);
        return rc;
    }

    rc = sceNetListen(socket, 4);
    log_code("listen", rc);

    if (rc < 0) {
        sceNetSocketClose(socket);
        return rc;
    }

    return socket;
}

static int worker_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;

    sceKernelDelayThread(2000000);
    log_code("thread_started", 1);

    while (g_run) {
        int state = 0;
        int rc;

        if (!g_net_ready) {
            rc = init_network();

            if (rc < 0) {
                log_code("network_retry", rc);
                sceKernelDelayThread(3000000);
                continue;
            }
        }

        rc = sceNetCtlInetGetState(&state);

        if (rc < 0 || state != SCE_NETCTL_STATE_CONNECTED) {
            log_code("wifi_state", rc < 0 ? rc : state);
            sceKernelDelayThread(2000000);
            continue;
        }

        if (g_srv < 0) {
            g_srv = create_server_socket();

            if (g_srv < 0) {
                log_code("server_retry", g_srv);
                g_srv = -1;
                sceKernelDelayThread(3000000);
                continue;
            }

            log_code("server_ready", HTTP_PORT);
        }

        {
            SceNetSockaddrIn client_address;
            unsigned int address_length = sizeof(client_address);

            int client = sceNetAccept(
                g_srv,
                (SceNetSockaddr *)&client_address,
                &address_length
            );

            if (client < 0) {
                if (!g_run) break;

                log_code("accept", client);
                sceKernelDelayThread(250000);
                continue;
            }

            handle_client(client);
        }
    }

    log_code("thread_exit", 1);
    return 0;
}

int module_start(SceSize argc, const void *args) {
    (void)argc;
    (void)args;

    log_code("mod_start", 1);
    g_run = 1;

    g_thread = sceKernelCreateThread(
        "vitabatt_thr",
        worker_thread,
        0x10000100,
        0x10000,
        0,
        0,
        NULL
    );

    log_code("thr_create", g_thread);

    if (g_thread < 0) {
        g_run = 0;
        return SCE_KERNEL_START_SUCCESS;
    }

    {
        int rc = sceKernelStartThread(g_thread, 0, NULL);
        log_code("thr_start", rc);
    }

    return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize argc, const void *args) {
    int listener;

    (void)argc;
    (void)args;

    g_run = 0;

    listener = g_srv;
    g_srv = -1;

    if (listener >= 0) {
        sceNetSocketAbort(
            listener,
            SCE_NET_SOCKET_ABORT_FLAG_RCV_PRESERVATION
        );
        sceNetSocketClose(listener);
    }

    if (g_thread >= 0) {
        sceKernelWaitThreadEnd(g_thread, NULL, NULL);
        sceKernelDeleteThread(g_thread);
        g_thread = -1;
    }

    log_code("mod_stop", 1);

    return SCE_KERNEL_STOP_SUCCESS;
}
