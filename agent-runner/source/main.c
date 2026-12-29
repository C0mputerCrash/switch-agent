#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <switch.h>

#define RUNNER_PORT         28281
#define RUNNER_DIR          "sdmc:/switch/agent-runner"
#define PENDING_LAUNCH_PATH "sdmc:/switch/agent-runner/pending.launch"
#define PENDING_NRO_PATH    "sdmc:/switch/agent-runner/pending.nro"
#define PENDING_ARGV_PATH   "sdmc:/switch/agent-runner/pending.argv"
#define TARGET_NRO_PATH     "sdmc:/switch/agent-runner/target.nro"
#define LAST_LAUNCH_PATH    "sdmc:/switch/agent-runner/last.launch"

static bool file_exists(const char* path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

static void mkdir_parents(const char* full_path)
{
    char tmp[384];
    snprintf(tmp, sizeof(tmp), "%s", full_path);
    char* p = strchr(tmp, '/');
    if (!p)
        return;
    for (++p; *p; ++p)
    {
        if (*p == '/')
        {
            *p = '\0';
            (void)mkdir(tmp, 0755);
            *p = '/';
        }
    }
}

static bool is_safe_nro_path(const char* path)
{
    if (!path || strstr(path, "..") != NULL)
        return false;
    return strncmp(path, "sdmc:/switch/", 13) == 0 ||
           strncmp(path, "/switch/", 8) == 0;
}

static void normalize_sdmc_path(const char* in, char* out, size_t cap)
{
    if (strncmp(in, "sdmc:", 5) == 0)
        snprintf(out, cap, "%s", in);
    else if (in[0] == '/')
        snprintf(out, cap, "sdmc:%s", in);
    else
        snprintf(out, cap, "sdmc:/switch/%s", in);
}

static bool launch_nro_at(const char* nro_path, const char* extra_argv)
{
    if (!envHasNextLoad())
    {
        printf("[ERR] envHasNextLoad() is false! Launch via hbmenu or an NSP forwarder.\n");
        consoleUpdate(NULL);
        return false;
    }

    char norm_path[384];
    normalize_sdmc_path(nro_path, norm_path, sizeof(norm_path));

    if (!file_exists(norm_path))
    {
        printf("[ERR] NRO not found: %s\n", norm_path);
        consoleUpdate(NULL);
        return false;
    }

    /* Set CWD to the NRO's own directory so recomp games find relative assets/ROMs cleanly! */
    char dir_buf[384];
    snprintf(dir_buf, sizeof(dir_buf), "%s", norm_path);
    char* last_slash = strrchr(dir_buf, '/');
    if (last_slash)
    {
        *last_slash = '\0';
        (void)chdir(dir_buf);
    }

    /* Persist last launched path for manual (A) re-run */
    FILE* lfp = fopen(LAST_LAUNCH_PATH, "wb");
    if (lfp)
    {
        fprintf(lfp, "%s\n%s\n", norm_path, extra_argv ? extra_argv : "");
        fclose(lfp);
    }

    char full_argv[1280];
    if (extra_argv && extra_argv[0] != '\0')
        snprintf(full_argv, sizeof(full_argv), "\"%s\" %s", norm_path, extra_argv);
    else
        snprintf(full_argv, sizeof(full_argv), "\"%s\"", norm_path);

    Result rc = envSetNextLoad(norm_path, full_argv);
    if (R_FAILED(rc))
    {
        printf("[ERR] envSetNextLoad failed: 0x%x\n", rc);
        consoleUpdate(NULL);
        return false;
    }

    printf("[OK] Launching %s\n", norm_path);
    consoleUpdate(NULL);
    return true;
}

static void strip_eol(char* s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
}

/* Check pending.launch (custom game dir NRO!) or legacy pending.nro */
static bool try_launch_pending(void)
{
    if (file_exists(PENDING_LAUNCH_PATH))
    {
        char nro_path[384] = {0};
        char extra_argv[768] = {0};
        FILE* fp = fopen(PENDING_LAUNCH_PATH, "rb");
        if (fp)
        {
            if (fgets(nro_path, sizeof(nro_path), fp))
                strip_eol(nro_path);
            if (fgets(extra_argv, sizeof(extra_argv), fp))
                strip_eol(extra_argv);
            fclose(fp);
        }
        unlink(PENDING_LAUNCH_PATH);

        if (nro_path[0] != '\0' && is_safe_nro_path(nro_path))
            return launch_nro_at(nro_path, extra_argv);
    }

    if (file_exists(PENDING_NRO_PATH))
    {
        char extra_argv[768] = {0};
        FILE* afp = fopen(PENDING_ARGV_PATH, "rb");
        if (afp)
        {
            size_t n = fread(extra_argv, 1, sizeof(extra_argv) - 1, afp);
            fclose(afp);
            extra_argv[n] = '\0';
            strip_eol(extra_argv);
            unlink(PENDING_ARGV_PATH);
        }

        unlink(TARGET_NRO_PATH);
        if (rename(PENDING_NRO_PATH, TARGET_NRO_PATH) != 0)
        {
            printf("[ERR] Failed to move pending.nro -> target.nro (%d)\n", errno);
            consoleUpdate(NULL);
            return false;
        }

        return launch_nro_at(TARGET_NRO_PATH, extra_argv);
    }

    return false;
}

static bool try_launch_last(void)
{
    if (file_exists(LAST_LAUNCH_PATH))
    {
        char nro_path[384] = {0};
        char extra_argv[768] = {0};
        FILE* fp = fopen(LAST_LAUNCH_PATH, "rb");
        if (fp)
        {
            if (fgets(nro_path, sizeof(nro_path), fp))
                strip_eol(nro_path);
            if (fgets(extra_argv, sizeof(extra_argv), fp))
                strip_eol(extra_argv);
            fclose(fp);
        }
        if (nro_path[0] != '\0' && file_exists(nro_path))
            return launch_nro_at(nro_path, extra_argv);
    }
    if (file_exists(TARGET_NRO_PATH))
        return launch_nro_at(TARGET_NRO_PATH, NULL);
    return false;
}

static bool recv_exact(int fd, void* dst, size_t len)
{
    u8* p = (u8*)dst;
    while (len > 0)
    {
        ssize_t n = recv(fd, p, len, 0);
        if (n <= 0)
        {
            if (n < 0 && errno == EINTR)
                continue;
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static u32 read_le32(const u8 b[4])
{
    return (u32)b[0] | ((u32)b[1] << 8) | ((u32)b[2] << 16) | ((u32)b[3] << 24);
}

/* Binary push protocols:
 *   "NRO1": [magic 4][nro_size 4][argv_len 4][argv][nro] -> writes to default target.nro
 *   "NRO2": [magic 4][nro_size 4][argv_len 4][path_len 4][path][argv][nro]
 *           -> if nro_size > 0, writes straight to `path` (e.g. /switch/gamexy/gamexy.nro),
 *              keeping all sibling game assets intact; if nro_size == 0, launches existing `path`!
 */
static bool handle_tcp_push(int client_fd, const struct sockaddr_in* peer)
{
    int flags = fcntl(client_fd, F_GETFL, 0);
    if (flags >= 0 && (flags & O_NONBLOCK))
        (void)fcntl(client_fd, F_SETFL, flags & ~O_NONBLOCK);

    struct timeval tv = { .tv_sec = 60, .tv_usec = 0 };
    (void)setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    u8 hdr[12];
    if (!recv_exact(client_fd, hdr, sizeof(hdr)))
        return false;

    bool is_v2 = (memcmp(hdr, "NRO2", 4) == 0);
    bool is_v1 = (memcmp(hdr, "NRO1", 4) == 0);
    if (!is_v1 && !is_v2)
    {
        const char* err = "ERR bad magic\n";
        (void)send(client_fd, err, strlen(err), 0);
        return false;
    }

    u32 nro_size = read_le32(hdr + 4);
    u32 argv_len = read_le32(hdr + 8);
    u32 path_len = 0;

    if (is_v2)
    {
        u8 plen_buf[4];
        if (!recv_exact(client_fd, plen_buf, 4))
            return false;
        path_len = read_le32(plen_buf);
    }

    if (nro_size > (256U * 1024U * 1024U) || argv_len > 768 || path_len > 300 || (is_v1 && nro_size == 0))
    {
        const char* err = "ERR invalid size\n";
        (void)send(client_fd, err, strlen(err), 0);
        return false;
    }

    char raw_path[320] = TARGET_NRO_PATH;
    if (is_v2 && path_len > 0)
    {
        if (!recv_exact(client_fd, raw_path, path_len))
            return false;
        raw_path[path_len] = '\0';
        if (!is_safe_nro_path(raw_path))
        {
            const char* err = "ERR unsafe path\n";
            (void)send(client_fd, err, strlen(err), 0);
            return false;
        }
    }

    char target_path[384];
    normalize_sdmc_path(raw_path, target_path, sizeof(target_path));

    char extra_argv[896] = {0};
    if (argv_len > 0)
    {
        if (!recv_exact(client_fd, extra_argv, argv_len))
            return false;
        extra_argv[argv_len] = '\0';
    }

    if (strstr(extra_argv, "_NXLINK_") == NULL && peer != NULL)
    {
        const char* ip = inet_ntoa(peer->sin_addr);
        size_t cur = strlen(extra_argv);
        snprintf(extra_argv + cur, sizeof(extra_argv) - cur, "%s%s_NXLINK_",
                 cur > 0 ? " " : "", ip);
    }

    if (nro_size > 0)
    {
        printf("[NET] Receiving NRO (%u bytes) -> %s\n", nro_size, target_path);
        consoleUpdate(NULL);

        mkdir_parents(target_path);

        char tmp_path[400];
        snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", target_path);
        FILE* fp = fopen(tmp_path, "wb");
        if (!fp)
        {
            const char* err = "ERR fopen failed\n";
            (void)send(client_fd, err, strlen(err), 0);
            return false;
        }

        u8* buf = (u8*)malloc(0x10000);
        if (!buf)
        {
            fclose(fp);
            unlink(tmp_path);
            return false;
        }

        u32 rem = nro_size;
        bool ok = true;
        while (rem > 0)
        {
            size_t chunk = rem > 0x10000 ? 0x10000 : rem;
            ssize_t n = recv(client_fd, buf, chunk, 0);
            if (n <= 0)
            {
                if (n < 0 && errno == EINTR)
                    continue;
                ok = false;
                break;
            }
            if (fwrite(buf, 1, (size_t)n, fp) != (size_t)n)
            {
                ok = false;
                break;
            }
            rem -= (u32)n;
        }

        free(buf);
        if (fclose(fp) != 0)
            ok = false;

        if (!ok)
        {
            unlink(tmp_path);
            const char* err = "ERR transfer failed\n";
            (void)send(client_fd, err, strlen(err), 0);
            printf("[ERR] Transfer failed\n");
            consoleUpdate(NULL);
            return false;
        }

        unlink(target_path);
        if (rename(tmp_path, target_path) != 0)
        {
            unlink(tmp_path);
            const char* err = "ERR rename failed\n";
            (void)send(client_fd, err, strlen(err), 0);
            return false;
        }
    }
    else
    {
        printf("[NET] Launch existing NRO: %s\n", target_path);
        consoleUpdate(NULL);
    }

    const char* reply = "OK\n";
    (void)send(client_fd, reply, strlen(reply), 0);
    return launch_nro_at(target_path, extra_argv);
}

static int open_listen_socket(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    int yes = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(fd, 2) != 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    mkdir("sdmc:/switch", 0755);
    mkdir(RUNNER_DIR, 0755);

    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    if (try_launch_pending())
    {
        consoleExit(NULL);
        return 0;
    }

    socketInitializeDefault();
    nifmInitialize(NifmServiceType_User);

    u32 ip_val = 0;
    struct in_addr ip_addr = {0};
    if (R_SUCCEEDED(nifmGetCurrentIpAddress(&ip_val)))
        ip_addr.s_addr = ip_val;

    AppletType at = appletGetAppletType();
    bool full_ram = (at == AppletType_Application || at == AppletType_SystemApplication);

    printf("==============================================\n");
    printf("   Switch Agent Runner v1.2.0\n");
    printf("==============================================\n\n");
    printf("  Mode      : %s\n", full_ram ? "Full-RAM Application (3.2 GB)" : "Applet Mode (limited RAM)");
    printf("  Switch IP : %s\n", ip_val ? inet_ntoa(ip_addr) : "(no Wi-Fi)");
    printf("  TCP Port  : %d (NRO1/NRO2 up to 256 MiB)\n", RUNNER_PORT);
    printf("  Auto-drop : %s\n", PENDING_LAUNCH_PATH);
    printf("  Last RC   : 0x%x\n\n", envGetLastLoadResult());
    printf("  Waiting for AI agent deployment...\n");
    printf("  Press (+) to exit, (A) to re-run last NRO\n\n");
    consoleUpdate(NULL);

    int listen_fd = open_listen_socket(RUNNER_PORT);
    if (listen_fd < 0)
    {
        printf("[WARN] Could not bind port %d; polling SD pending.launch only.\n", RUNNER_PORT);
        consoleUpdate(NULL);
    }

    u64 last_sd_check = armGetSystemTick();

    while (appletMainLoop())
    {
        padUpdate(&pad);
        u64 kdown = padGetButtonsDown(&pad);
        if (kdown & HidNpadButton_Plus)
            break;
        if (kdown & HidNpadButton_A)
        {
            if (try_launch_last())
                break;
        }

        if (listen_fd >= 0)
        {
            struct pollfd pfd = { .fd = listen_fd, .events = POLLIN, .revents = 0 };
            int rc = poll(&pfd, 1, 50);
            if (rc > 0 && (pfd.revents & POLLIN))
            {
                struct sockaddr_in peer;
                socklen_t plen = sizeof(peer);
                int cfd = accept(listen_fd, (struct sockaddr*)&peer, &plen);
                if (cfd >= 0)
                {
                    bool launched = handle_tcp_push(cfd, &peer);
                    (void)shutdown(cfd, SHUT_WR);
                    close(cfd);
                    if (launched)
                        break;
                }
            }
        }
        else
        {
            svcSleepThread(50000000ULL);
        }

        u64 now = armGetSystemTick();
        if (armTicksToNs(now - last_sd_check) >= 300000000ULL)
        {
            last_sd_check = now;
            if (try_launch_pending())
                break;
        }
    }

    if (listen_fd >= 0)
        close(listen_fd);
    nifmExit();
    socketExit();
    consoleExit(NULL);
    return 0;
}
