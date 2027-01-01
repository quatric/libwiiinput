/*
 * Printing test, driven from a PC by tools/print_harness.py:
 *   boot.dol <log-ip> <log-port> <printer-ip[:port]|find> <query|mono|color|both> [pwg|urf|pcl]
 * It logs over TCP, prints, and returns to the Homebrew Channel by itself.
 * Without arguments it only looks for printers; nothing is printed.
 */
#include <errno.h>
#include <gccore.h>
#include <network.h>
#include <ogc/lwp_watchdog.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "input_printer.h"
#include "testpage.h"

static int log_sock = -1;

static void say(const char *fmt, ...)
{
    char b[256];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof(b) - 1, fmt, a);
    va_end(a);
    strcat(b, "\n");
    printf("%s", b);
    if (log_sock >= 0) net_send(log_sock, b, strlen(b), 0);
}

static void video(void)
{
    VIDEO_Init();
    GXRModeObj *m = VIDEO_GetPreferredMode(NULL);
    void *fb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(m));
    CON_Init(fb, 20, 20, m->fbWidth, m->xfbHeight, m->fbWidth * VI_DISPLAY_PIX_SZ);
    VIDEO_Configure(m);
    VIDEO_SetNextFramebuffer(fb);
    VIDEO_SetBlack(FALSE);
    VIDEO_Flush();
    VIDEO_WaitVSync();
}

/* a hung socket must not leave the Wii needing a button press */
static void *watchdog(void *arg)
{
    (void)arg;
    sleep(240);
    exit(3);
    return NULL;
}

static void connect_log(const char *ip, int port)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_len = 8;
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = inet_addr(ip);
    log_sock = net_socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (log_sock >= 0 && net_connect(log_sock, (struct sockaddr *)&a, sizeof(a)) < 0) {
        net_close(log_sock);
        log_sock = -1;
    }
}

static int run(int argc, char **argv)
{
    PRN_Printer p[4];
    const char *target = argc > 3 ? argv[3] : "find";
    const char *mode = argc > 4 ? argv[4] : "query";
    const char *f = argc > 5 ? argv[5] : "";
    int n = 1, rc, failed = 0;

    if (!strcmp(target, "find")) {
        n = PRN_Discover(p, 4, 5000);
        say("discovery: %d", n);
        for (int i = 0; i < n; i++)
            say("  %s %s:%u/%s", p[i].name, p[i].ip, p[i].port, p[i].path);
        if (n <= 0) return 1;
    } else {
        char ip[32];
        snprintf(ip, sizeof(ip), "%s", target);
        char *colon = strchr(ip, ':');
        if (colon) *colon = 0;
        PRN_Init(&p[0], ip);
        if (colon) p[0].port = atoi(colon + 1);
    }
    rc = PRN_Query(&p[0]);
    say("query %d status %d: %s color=%d dpi=%d formats=%d", rc, PRN_LastStatus(), p[0].name, p[0].color, p[0].dpi,
        p[0].formats);
    if (!strcmp(mode, "query")) return rc != 0;

    for (int color = 0; color < 2; color++) {
        if (strcmp(mode, "both") && strcmp(mode, color ? "color" : "mono")) continue;
        PRN_Options o = {.color = color};
        o.format = !strcmp(f, "pwg")   ? PRN_FMT_PWG
                   : !strcmp(f, "urf") ? PRN_FMT_URF
                   : !strcmp(f, "pcl") ? PRN_FMT_PCL
                                       : PRN_FMT_AUTO;
        testpage_t t = {.color = color && (p[0].color || !p[0].formats)};
        PRN_PageSize(&p[0], &o, &t.w, &t.h);
        say("printing %s %dx%d", color ? "color" : "mono", t.w, t.h);
        u64 start = gettime();
        /* 0x0507: busy with the job before; give it a while */
        for (int try = 0;
             (rc = PRN_Print(&p[0], &o, testpage_row, &t)) == PRN_ERR_REFUSED && PRN_LastStatus() == 0x0507 && try < 12;
             try ++)
            sleep(5);
        say("print %d status %d in %u ms", rc, PRN_LastStatus(), (unsigned)ticks_to_millisecs(gettime() - start));
        failed |= rc != 0;
    }
    return failed;
}

int main(int argc, char **argv)
{
    lwp_t dog;
    int rc, tries = 0;
#ifdef PRINTTEST_ARGS
    /* for emulators and launchers that cannot pass arguments */
    static char *built_in[] = {PRINTTEST_ARGS};
    if (argc < 3) {
        argv = built_in;
        argc = sizeof(built_in) / sizeof(built_in[0]);
    }
#endif
    video();
    LWP_CreateThread(&dog, watchdog, NULL, NULL, 0, 80);
    printf("\nprinttest: starting the network\n");
    while ((rc = net_init()) == -EAGAIN && ++tries < 200)
        usleep(100000);
    if (rc < 0) {
        printf("net_init failed %d\n", rc);
        sleep(5);
        return 1;
    }
    if (argc > 2) connect_log(argv[1], atoi(argv[2]));
    say("printtest up");
    rc = run(argc, argv);
    say("DONE %d", rc);
    if (log_sock >= 0) net_close(log_sock);
    sleep(3);
    return rc;
}
