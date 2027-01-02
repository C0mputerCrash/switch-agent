#include "server.h"
#include "input.h"
#include "oc.h"
#include "proc.h"
#include "screen.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define STREAM_CHUNK_SIZE 0x10000 /* 64 KiB streaming I/O buffer */
#define DEFAULT_WATCHDOG_TIMEOUT_S 900 /* 15 minutes inactivity dead-man's switch */

static int g_listen_fd = -1;
static time_t g_start_time = 0;

/* Cooperative inter-agent lock state */
static char g_lock_owner[64] = "";
static time_t g_lock_expires_at = 0;

/* Inactivity watchdog (dead-man's switch for abandoned agent runs) */
static u32  g_watchdog_timeout_s = DEFAULT_WATCHDOG_TIMEOUT_S;
static bool g_watchdog_reset_oc = true;
static bool g_watchdog_cfg_loaded = false;
static bool g_watchdog_armed = false;
static u64  g_watchdog_last_tick = 0;
static u64  g_watchdog_tid = 0;
static u32  g_watchdog_triggers = 0;

static void watchdog_load_config(void)
{
    if (g_watchdog_cfg_loaded)
        return;
    g_watchdog_cfg_loaded = true;

    FILE* fp = fopen("/config/sys-agent/watchdog.txt", "r");
    if (!fp)
        return;

    char buf[64] = {0};
    if (fgets(buf, sizeof(buf), fp))
    {
        int val = atoi(buf);
        if (val == 0)
            g_watchdog_timeout_s = 0;
        else if (val >= 30 && val <= 86400)
            g_watchdog_timeout_s = (u32)val;
    }
    fclose(fp);
}

static void watchdog_arm(u64 tid)
{
    if (g_watchdog_timeout_s == 0)
        return;

    g_watchdog_armed = true;
    g_watchdog_last_tick = armGetSystemTick();
    if (tid != 0)
    {
        g_watchdog_tid = tid;
    }
    else if (g_watchdog_tid == 0)
    {
        u64 cur_tid = 0;
        if (agent_proc_get_active(NULL, &cur_tid) && cur_tid != 0)
            g_watchdog_tid = cur_tid;
    }
}

static void watchdog_touch(void)
{
    if (g_watchdog_armed)
        g_watchdog_last_tick = armGetSystemTick();
}

static void watchdog_disarm(void)
{
    g_watchdog_armed = false;
    g_watchdog_last_tick = 0;
    g_watchdog_tid = 0;
}

static u64 watchdog_remaining_s(void)
{
    if (!g_watchdog_armed || g_watchdog_timeout_s == 0 || g_watchdog_last_tick == 0)
        return 0;

    u64 elapsed_s = armTicksToNs(armGetSystemTick() - g_watchdog_last_tick) / 1000000000ULL;
    if (elapsed_s >= g_watchdog_timeout_s)
        return 0;
    return (u64)g_watchdog_timeout_s - elapsed_s;
}

static void watchdog_poll(void)
{
    if (!g_watchdog_armed || g_watchdog_timeout_s == 0 || g_watchdog_last_tick == 0)
        return;

    /* Protect manual gaming: latch TID once app starts; disarm if user switched to a different title */
    u64 cur_pid = 0, cur_tid = 0;
    bool running = agent_proc_get_active(&cur_pid, &cur_tid);
    if (running && cur_tid != 0)
    {
        if (g_watchdog_tid == 0)
        {
            g_watchdog_tid = cur_tid;
        }
        else if (cur_tid != g_watchdog_tid)
        {
            watchdog_disarm();
            return;
        }
    }

    u64 elapsed_s = armTicksToNs(armGetSystemTick() - g_watchdog_last_tick) / 1000000000ULL;
    if (elapsed_s < g_watchdog_timeout_s)
        return;

    /* Dead-man's switch fired: disarm, close abandoned test app cleanly, detach controller, reset OC */
    watchdog_disarm();

    if (running)
        (void)agent_proc_close_graceful(8000, false, NULL, NULL, NULL);

    agent_input_detach();

    if (g_watchdog_reset_oc)
        agent_oc_reset(true, NULL);

    /* Release any stale lock left by the stalled agent */
    g_lock_owner[0] = '\0';
    g_lock_expires_at = 0;
    ++g_watchdog_triggers;
}

static void lock_refresh(void)
{
    if (g_lock_owner[0] != '\0' && time(NULL) >= g_lock_expires_at)
    {
        g_lock_owner[0] = '\0';
        g_lock_expires_at = 0;
    }
}

static long long lock_remaining_s(void)
{
    lock_refresh();
    if (g_lock_owner[0] == '\0')
        return 0;
    long long rem = (long long)(g_lock_expires_at - time(NULL));
    return rem > 0 ? rem : 0;
}

static void set_socket_timeouts(int fd, int sec)
{
    /* Horizon bsd:u (FreeBSD) inherits O_NONBLOCK from listen_fd; clear it so SO_RCVTIMEO works cleanly */
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0 && (flags & O_NONBLOCK))
        (void)fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);

    struct timeval tv;
    tv.tv_sec = sec;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int yes = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
}

static bool send_all(int fd, const void* data, size_t len)
{
    const u8* p = (const u8*)data;
    while (len > 0)
    {
        ssize_t n = send(fd, p, len, 0);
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

static void send_http(int fd, int status, const char* status_text, const char* content_type,
                      const void* body, size_t body_len)
{
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 %d %s\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        status, status_text, content_type, body_len);
    if (hlen > 0)
        (void)send_all(fd, hdr, (size_t)hlen);
    if (body && body_len > 0)
        (void)send_all(fd, body, body_len);
}

static void send_json(int fd, int status, const char* status_text, const char* json)
{
    send_http(fd, status, status_text, "application/json", json, strlen(json));
}

/* Escape a string for JSON into out (returns written bytes excluding NUL) */
static size_t json_escape(const char* src, char* out, size_t out_cap)
{
    size_t pos = 0;
    if (!src || out_cap == 0)
        return 0;
    for (; *src && pos + 2 < out_cap; ++src)
    {
        unsigned char c = (unsigned char)*src;
        if (c == '"' || c == '\\')
        {
            out[pos++] = '\\';
            out[pos++] = (char)c;
        }
        else if (c < 0x20)
        {
            out[pos++] = ' ';
        }
        else
        {
            out[pos++] = (char)c;
        }
    }
    out[pos] = '\0';
    return pos;
}

/* Chunked HTTP/1.1 streaming helper for unbounded JSON lists (zero large heap allocs) */
static bool send_chunked_header(int fd, const char* content_type)
{
    char hdr[256];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Type: %s\r\n"
                        "Transfer-Encoding: chunked\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        content_type);
    return hlen > 0 && send_all(fd, hdr, (size_t)hlen);
}

static bool send_chunk(int fd, const void* data, size_t len)
{
    if (len == 0)
        return true;
    char prefix[32];
    int plen = snprintf(prefix, sizeof(prefix), "%zx\r\n", len);
    if (plen <= 0)
        return false;
    return send_all(fd, prefix, (size_t)plen) &&
           send_all(fd, data, len) &&
           send_all(fd, "\r\n", 2);
}

static bool send_chunk_str(int fd, const char* s)
{
    return send_chunk(fd, s, strlen(s));
}

static void send_chunk_end(int fd)
{
    (void)send_all(fd, "0\r\n\r\n", 5);
}

static bool send_locked_423(int fd, const char* reason)
{
    char esc_owner[140];
    json_escape(g_lock_owner, esc_owner, sizeof(esc_owner));
    char resp[384];
    snprintf(resp, sizeof(resp),
             "{\"ok\":false,\"error\":\"%s\",\"lock_owner\":\"%s\",\"lock_remaining_s\":%lld}",
             reason, esc_owner, lock_remaining_s());
    send_json(fd, 423, "Locked", resp);
    return false;
}

static bool check_lock_owner(int fd, const char* req_owner)
{
    lock_refresh();
    if (g_lock_owner[0] == '\0')
        return true;
    if (req_owner && strcmp(req_owner, g_lock_owner) == 0)
        return true;
    return send_locked_423(fd, "Switch is locked by another agent");
}

/* Extract HTTP header value (case-insensitive header name) from NUL-terminated header block */
static bool extract_header(const char* headers, const char* name, char* out, size_t out_cap)
{
    if (!headers || !name || !out || out_cap == 0)
        return false;
    out[0] = '\0';
    size_t nlen = strlen(name);
    const char* p = headers;
    while ((p = strchr(p, '\n')) != NULL)
    {
        ++p;
        if (strncasecmp(p, name, nlen) == 0 && p[nlen] == ':')
        {
            p += nlen + 1;
            while (*p == ' ' || *p == '\t')
                ++p;
            size_t n = 0;
            while (*p && *p != '\r' && *p != '\n' && n < out_cap - 1)
                out[n++] = *p++;
            while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t'))
                --n;
            out[n] = '\0';
            return true;
        }
    }
    return false;
}

/* Extract a value for `key` from either form-encoded (key=val&...) OR flat JSON ("key":"val" / "key":123) */
static bool extract_param(const char* src, const char* key, char* out, size_t out_cap)
{
    if (!src || !key || !out || out_cap == 0)
        return false;

    size_t klen = strlen(key);
    out[0] = '\0';

    /* 1. Try JSON style: "key" : ... */
    char jpat[96];
    snprintf(jpat, sizeof(jpat), "\"%s\"", key);
    const char* jp = strstr(src, jpat);
    if (jp)
    {
        jp += strlen(jpat);
        while (*jp && (isspace((unsigned char)*jp) || *jp == ':'))
            ++jp;
        if (*jp == '"')
        {
            ++jp;
            size_t n = 0;
            while (*jp && *jp != '"' && n < out_cap - 1)
            {
                if (*jp == '\\' && jp[1])
                    ++jp;
                out[n++] = *jp++;
            }
            out[n] = '\0';
            return true;
        }
        else if (*jp)
        {
            size_t n = 0;
            while (*jp && *jp != ',' && *jp != '}' && *jp != ']' && !isspace((unsigned char)*jp) && n < out_cap - 1)
                out[n++] = *jp++;
            out[n] = '\0';
            return n > 0;
        }
    }

    /* 2. Try query/form style: key=value&... */
    const char* p = src;
    while (*p)
    {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=')
        {
            p += klen + 1;
            size_t n = 0;
            while (*p && *p != '&' && *p != '\r' && *p != '\n' && n < out_cap - 1)
            {
                if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2]))
                {
                    char hx[3] = { p[1], p[2], '\0' };
                    out[n++] = (char)strtol(hx, NULL, 16);
                    p += 3;
                }
                else
                {
                    out[n++] = *p++;
                }
            }
            out[n] = '\0';
            return true;
        }
        p = strchr(p, '&');
        if (!p)
            break;
        ++p;
    }

    return false;
}

static s32 extract_int(const char* src, const char* key, s32 defval)
{
    char buf[32];
    if (!extract_param(src, key, buf, sizeof(buf)))
        return defval;
    return (s32)strtol(buf, NULL, 10);
}

static int64_t extract_i64(const char* src, const char* key, int64_t defval)
{
    char buf[48];
    if (!extract_param(src, key, buf, sizeof(buf)))
        return defval;
    return (int64_t)strtoll(buf, NULL, 10);
}

static bool extract_bool(const char* src, const char* key, bool defval)
{
    char buf[16];
    if (!extract_param(src, key, buf, sizeof(buf)))
        return defval;
    if (strcmp(buf, "1") == 0 || strcasecmp(buf, "true") == 0)
        return true;
    if (strcmp(buf, "0") == 0 || strcasecmp(buf, "false") == 0)
        return false;
    return defval;
}

static void mkdir_parents(const char* path)
{
    char tmp[384];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char* p = tmp + 1; *p; ++p)
    {
        if (*p == '/')
        {
            *p = '\0';
            (void)mkdir(tmp, 0755);
            *p = '/';
        }
    }
}

static bool is_safe_upload_path(const char* path)
{
    if (!path || path[0] != '/' || strstr(path, "..") != NULL)
        return false;
    return strncmp(path, "/switch/", 8) == 0 ||
           strncmp(path, "/config/sys-agent/", 18) == 0;
}

static bool is_safe_read_path(const char* path)
{
    if (!path || path[0] != '/' || strstr(path, "..") != NULL)
        return false;
    return strcmp(path, "/switch") == 0 ||
           strncmp(path, "/switch/", 8) == 0 ||
           strcmp(path, "/atmosphere/crash_reports") == 0 ||
           strncmp(path, "/atmosphere/crash_reports/", 26) == 0 ||
           strcmp(path, "/atmosphere/fatal_reports") == 0 ||
           strncmp(path, "/atmosphere/fatal_reports/", 26) == 0 ||
           strcmp(path, "/config/sys-agent") == 0 ||
           strncmp(path, "/config/sys-agent/", 18) == 0;
}

/* Stream a regular file in 64 KiB chunks (supports 64-bit offsets, negative tail offset,
 * and returns HTTP 423 Locked when the file is currently locked by a running game). */
static void stream_file_response(int fd, const char* path, int64_t offset, int64_t length,
                                 const char* content_type, const char* extra_hdr_name, const char* extra_hdr_val)
{
    FILE* fp = fopen(path, "rb");
    if (!fp)
    {
        int err = errno;
        Result fs_rc = fsdevGetLastResult();
        if (err == ENOENT || R_VALUE(fs_rc) == 0x202)
        {
            send_json(fd, 404, "Not Found", "{\"ok\":false,\"error\":\"File not found\"}");
        }
        else if (R_VALUE(fs_rc) == 0xE02 || err == EBUSY || err == EACCES || err == EPERM || err == EAGAIN || err == EWOULDBLOCK)
        {
            char resp[256];
            snprintf(resp, sizeof(resp),
                     "{\"ok\":false,\"error\":\"File is locked or in use\",\"errno\":%d,\"fs_rc\":\"0x%x\"}",
                     err, fs_rc);
            send_json(fd, 423, "Locked", resp);
        }
        else
        {
            char resp[256];
            snprintf(resp, sizeof(resp),
                     "{\"ok\":false,\"error\":\"Failed to open file\",\"errno\":%d,\"fs_rc\":\"0x%x\"}",
                     err, fs_rc);
            send_json(fd, 500, "Internal Server Error", resp);
        }
        return;
    }

    struct stat st;
    if (fstat(fileno(fp), &st) != 0)
    {
        int err = errno;
        fclose(fp);
        char resp[192];
        snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"fstat failed\",\"errno\":%d}", err);
        send_json(fd, 500, "Internal Server Error", resp);
        return;
    }

    if (!S_ISREG(st.st_mode))
    {
        fclose(fp);
        send_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"Path is not a regular file\"}");
        return;
    }

    int64_t file_size = (int64_t)st.st_size;
    int64_t start = 0;
    if (offset < 0)
    {
        start = file_size + offset;
        if (start < 0) start = 0;
    }
    else
    {
        start = offset;
        if (start > file_size) start = file_size;
    }

    int64_t avail = file_size - start;
    int64_t to_send = (length > 0 && length < avail) ? length : avail;

    if (start > 0 && fseeko(fp, (off_t)start, SEEK_SET) != 0)
    {
        int err = errno;
        fclose(fp);
        char resp[192];
        snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"fseeko failed\",\"errno\":%d}", err);
        send_json(fd, 500, "Internal Server Error", resp);
        return;
    }

    u8* io_buf = (u8*)malloc(STREAM_CHUNK_SIZE);
    if (!io_buf)
    {
        fclose(fp);
        send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"Out of memory\"}");
        return;
    }

    /* Generous send timeout for large multi-MB downloads */
    set_socket_timeouts(fd, 60);

    char hdr[640];
    int hlen;
    if (extra_hdr_name && extra_hdr_val)
    {
        hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %" PRId64 "\r\n"
                        "X-File-Size: %" PRId64 "\r\n"
                        "X-File-Offset: %" PRId64 "\r\n"
                        "%s: %s\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        content_type, to_send, file_size, start, extra_hdr_name, extra_hdr_val);
    }
    else
    {
        hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %" PRId64 "\r\n"
                        "X-File-Size: %" PRId64 "\r\n"
                        "X-File-Offset: %" PRId64 "\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        content_type, to_send, file_size, start);
    }

    bool ok = (hlen > 0) && send_all(fd, hdr, (size_t)hlen);
    int64_t rem = to_send;

    while (ok && rem > 0)
    {
        size_t want = (rem > STREAM_CHUNK_SIZE) ? STREAM_CHUNK_SIZE : (size_t)rem;
        size_t rd = fread(io_buf, 1, want, fp);
        if (rd == 0)
            break;
        if (!send_all(fd, io_buf, rd))
        {
            ok = false;
            break;
        }
        rem -= (int64_t)rd;
    }

    free(io_buf);
    fclose(fp);
}

static void handle_file_download(int fd, const char* query)
{
    char path[384] = "";
    if (!extract_param(query, "path", path, sizeof(path)) || !is_safe_read_path(path))
    {
        send_json(fd, 400, "Bad Request",
                  "{\"ok\":false,\"error\":\"Path must be under /switch/, /atmosphere/crash_reports/, or /atmosphere/fatal_reports/\"}");
        return;
    }

    int64_t offset = extract_i64(query, "offset", 0);
    int64_t length = extract_i64(query, "length", 0);
    stream_file_response(fd, path, offset, length, "application/octet-stream", NULL, NULL);
}

static void handle_list_dir(int fd, const char* query)
{
    char path[384] = "";
    if (!extract_param(query, "path", path, sizeof(path)) || !is_safe_read_path(path))
    {
        send_json(fd, 400, "Bad Request",
                  "{\"ok\":false,\"error\":\"Path must be under /switch/, /atmosphere/crash_reports/, or /atmosphere/fatal_reports/\"}");
        return;
    }

    /* Strip trailing slash unless root */
    size_t plen = strlen(path);
    while (plen > 1 && path[plen - 1] == '/')
        path[--plen] = '\0';

    DIR* dp = opendir(path);
    if (!dp)
    {
        int err = errno;
        if (err == ENOENT)
            send_json(fd, 404, "Not Found", "{\"ok\":false,\"error\":\"Directory not found\"}");
        else
            send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"Failed to open directory\"}");
        return;
    }

    if (!send_chunked_header(fd, "application/json"))
    {
        closedir(dp);
        return;
    }

    char esc_path[512];
    json_escape(path, esc_path, sizeof(esc_path));

    char head[640];
    snprintf(head, sizeof(head), "{\"ok\":true,\"path\":\"%s\",\"entries\":[", esc_path);
    bool ok = send_chunk_str(fd, head);
    bool first = true;

    struct dirent* ent;
    char full[512];
    char esc_name[384];
    char item[640];

    while (ok && (ent = readdir(dp)) != NULL)
    {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;

        int rc = snprintf(full, sizeof(full), "%s/%s", path, ent->d_name);
        if (rc < 0 || (size_t)rc >= sizeof(full))
            continue;

        struct stat st;
        memset(&st, 0, sizeof(st));
        bool is_dir = (ent->d_type == DT_DIR);
        int64_t size = 0;
        long long mtime = 0;

        if (stat(full, &st) == 0)
        {
            is_dir = S_ISDIR(st.st_mode);
            size = is_dir ? 0 : (int64_t)st.st_size;
            mtime = (long long)st.st_mtime;
        }

        json_escape(ent->d_name, esc_name, sizeof(esc_name));
        int ilen = snprintf(item, sizeof(item),
                            "%s{\"name\":\"%s\",\"is_dir\":%s,\"size\":%" PRId64 ",\"mtime\":%lld}",
                            first ? "" : ",", esc_name, is_dir ? "true" : "false", size, mtime);
        if (ilen > 0)
            ok = send_chunk(fd, item, (size_t)ilen);
        first = false;
    }

    closedir(dp);
    if (ok)
        (void)send_chunk_str(fd, "]}");
    send_chunk_end(fd);
}

static void handle_upload(int fd, const char* query, const u8* prebuf, size_t prelen, size_t content_len)
{
    char path[256] = "/switch/agent-runner/pending.nro";
    (void)extract_param(query, "path", path, sizeof(path));

    if (!is_safe_upload_path(path))
    {
        send_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"Path must be under /switch/ or /config/sys-agent/\"}");
        return;
    }

    /* Generous timeout for large 150-256 MiB NRO uploads */
    set_socket_timeouts(fd, 60);

    mkdir_parents(path);

    char tmp_path[280];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    FILE* fp = fopen(tmp_path, "wb");
    if (!fp)
    {
        send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"Failed to open target file\"}");
        return;
    }

    u8* io_buf = (u8*)malloc(STREAM_CHUNK_SIZE);
    if (!io_buf)
    {
        fclose(fp);
        unlink(tmp_path);
        send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"Out of memory\"}");
        return;
    }

    size_t written_total = 0;
    bool ok = true;

    if (prelen > 0)
    {
        size_t to_write = (content_len > 0 && prelen > content_len) ? content_len : prelen;
        if (fwrite(prebuf, 1, to_write, fp) != to_write)
            ok = false;
        else
            written_total += to_write;
    }

    while (ok && written_total < content_len)
    {
        size_t want = content_len - written_total;
        if (want > STREAM_CHUNK_SIZE)
            want = STREAM_CHUNK_SIZE;
        ssize_t n = recv(fd, io_buf, want, 0);
        if (n <= 0)
        {
            if (n < 0 && errno == EINTR)
                continue;
            ok = false;
            break;
        }
        if (fwrite(io_buf, 1, (size_t)n, fp) != (size_t)n)
        {
            ok = false;
            break;
        }
        written_total += (size_t)n;
    }

    free(io_buf);
    if (fclose(fp) != 0)
        ok = false;

    if (!ok)
    {
        unlink(tmp_path);
        send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"Upload interrupted or write failed\"}");
        return;
    }

    unlink(path);
    if (rename(tmp_path, path) != 0)
    {
        unlink(tmp_path);
        send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"Failed to finalize uploaded file\"}");
        return;
    }

    /* Optional argv companion file / launch descriptor for agent-runner.nro */
    char argv_val[512] = "";
    (void)extract_param(query, "argv", argv_val, sizeof(argv_val));

    if (extract_bool(query, "launch", false))
    {
        mkdir_parents("/switch/agent-runner/pending.launch");
        FILE* lfp = fopen("/switch/agent-runner/pending.launch", "wb");
        if (lfp)
        {
            fprintf(lfp, "sdmc:%s\n%s\n", path, argv_val);
            fclose(lfp);
        }
    }
    else if (argv_val[0] != '\0')
    {
        mkdir_parents("/switch/agent-runner/pending.argv");
        FILE* afp = fopen("/switch/agent-runner/pending.argv", "wb");
        if (afp)
        {
            fwrite(argv_val, 1, strlen(argv_val), afp);
            fclose(afp);
        }
    }

    char resp[384];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"path\":\"%s\",\"bytes\":%zu}", path, written_total);
    send_json(fd, 200, "OK", resp);
}

static void handle_crashes_list(int fd)
{
    static const char* dirs[] = { "/atmosphere/crash_reports", "/atmosphere/fatal_reports" };

    if (!send_chunked_header(fd, "application/json"))
        return;

    bool ok = send_chunk_str(fd, "{\"ok\":true,\"reports\":[");
    bool first = true;

    char full[384];
    char esc_path[512];
    char esc_name[256];
    char item[896];

    for (size_t d = 0; d < 2 && ok; ++d)
    {
        DIR* dp = opendir(dirs[d]);
        if (!dp)
            continue;
        struct dirent* ent;
        while (ok && (ent = readdir(dp)) != NULL)
        {
            size_t nlen = strlen(ent->d_name);
            if (nlen < 5 || strcmp(ent->d_name + nlen - 4, ".log") != 0)
                continue;

            int rc = snprintf(full, sizeof(full), "%s/%s", dirs[d], ent->d_name);
            if (rc < 0 || (size_t)rc >= sizeof(full))
                continue;

            struct stat st;
            int64_t size = 0;
            long long mtime = 0;
            if (stat(full, &st) == 0)
            {
                size = (int64_t)st.st_size;
                mtime = (long long)st.st_mtime;
            }

            json_escape(full, esc_path, sizeof(esc_path));
            json_escape(ent->d_name, esc_name, sizeof(esc_name));
            int ilen = snprintf(item, sizeof(item),
                                "%s{\"path\":\"%s\",\"name\":\"%s\",\"size\":%" PRId64 ",\"mtime\":%lld}",
                                first ? "" : ",", esc_path, esc_name, size, mtime);
            if (ilen > 0)
                ok = send_chunk(fd, item, (size_t)ilen);
            first = false;
        }
        closedir(dp);
    }

    if (ok)
        (void)send_chunk_str(fd, "]}");
    send_chunk_end(fd);
}

static void handle_crash_latest(int fd)
{
    char path[384];
    time_t mtime = 0;
    if (!agent_proc_find_latest_crash(path, sizeof(path), &mtime))
    {
        send_json(fd, 404, "Not Found", "{\"ok\":false,\"error\":\"No crash or fatal reports found\"}");
        return;
    }

    /* Stream the complete crash log in 64 KiB chunks with no size limit */
    stream_file_response(fd, path, 0, 0, "text/plain; charset=utf-8", "X-Crash-Path", path);
}

static void handle_client(int fd)
{
    set_socket_timeouts(fd, 15);

    u8 req_buf[8192];
    size_t req_len = 0;
    char* hdr_end = NULL;

    /* Read HTTP headers */
    while (req_len < sizeof(req_buf) - 1)
    {
        ssize_t n = recv(fd, req_buf + req_len, sizeof(req_buf) - 1 - req_len, 0);
        if (n <= 0)
        {
            if (n < 0 && errno == EINTR)
                continue;
            return;
        }
        req_len += (size_t)n;
        req_buf[req_len] = '\0';
        hdr_end = strstr((char*)req_buf, "\r\n\r\n");
        if (hdr_end)
            break;
    }

    if (!hdr_end)
    {
        send_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"Malformed HTTP header\"}");
        return;
    }

    size_t hdr_size = (size_t)((hdr_end + 4) - (char*)req_buf);
    *hdr_end = '\0'; /* Null-terminate header section for parsing */

    char method[16] = {0};
    char raw_target[512] = {0};
    if (sscanf((char*)req_buf, "%15s %511s", method, raw_target) != 2)
    {
        send_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"Invalid request line\"}");
        return;
    }

    char* query = strchr(raw_target, '?');
    if (query)
        *query++ = '\0';
    else
        query = "";

    /* Extract Content-Length and X-Agent-Owner headers */
    size_t content_len = 0;
    char cl_buf[32] = "";
    if (extract_header((const char*)req_buf, "Content-Length", cl_buf, sizeof(cl_buf)))
        content_len = (size_t)strtoull(cl_buf, NULL, 10);

    char req_owner[64] = "";
    (void)extract_header((const char*)req_buf, "X-Agent-Owner", req_owner, sizeof(req_owner));

    u8* body_ptr = req_buf + hdr_size;
    size_t body_have = req_len - hdr_size;

    /* Streaming upload endpoint (enforce lock BEFORE reading multi-MB body!) */
    if (strcasecmp(method, "POST") == 0 && strcmp(raw_target, "/upload") == 0)
    {
        if (!check_lock_owner(fd, req_owner))
            return;
        watchdog_touch();
        handle_upload(fd, query, body_ptr, body_have, content_len);
        if (extract_bool(query, "launch", false) || strstr(query, ".nro") != NULL)
            watchdog_arm(0);
        return;
    }

    /* For normal JSON/form endpoints, read remaining body into req_buf (max ~6 KiB) */
    if (content_len > 0)
    {
        size_t max_body = sizeof(req_buf) - 1 - hdr_size;
        if (content_len > max_body)
        {
            send_json(fd, 413, "Payload Too Large", "{\"ok\":false,\"error\":\"Request body too large\"}");
            return;
        }
        while (body_have < content_len)
        {
            ssize_t n = recv(fd, body_ptr + body_have, content_len - body_have, 0);
            if (n <= 0)
            {
                if (n < 0 && errno == EINTR)
                    continue;
                return;
            }
            body_have += (size_t)n;
        }
    }
    body_ptr[body_have] = '\0';
    const char* params = (body_have > 0) ? (const char*)body_ptr : query;

    /* Any agent request other than /health refreshes an already-armed watchdog */
    if (strcmp(raw_target, "/health") != 0)
        watchdog_touch();

    /* Read-only & lock management routes */
    if (strcasecmp(method, "GET") == 0 && strcmp(raw_target, "/health") == 0)
    {
        send_json(fd, 200, "OK", "{\"ok\":true,\"name\":\"sys-agent\",\"version\":\"1.3.1\"}");
    }
    else if (strcasecmp(method, "GET") == 0 && strcmp(raw_target, "/status") == 0)
    {
        u64 pid = 0, tid = 0;
        bool running = agent_proc_get_active(&pid, &tid);
        char crash_path[256] = "";
        time_t crash_mtime = 0;
        (void)agent_proc_find_latest_crash(crash_path, sizeof(crash_path), &crash_mtime);

        lock_refresh();
        char esc_owner[140];
        json_escape(g_lock_owner, esc_owner, sizeof(esc_owner));

        char json[1280];
        snprintf(json, sizeof(json),
                 "{\"ok\":true,\"version\":\"1.3.1\",\"uptime_s\":%lld,"
                 "\"app_running\":%s,\"pid\":%" PRIu64 ",\"program_id\":\"0x%016" PRIX64 "\","
                 "\"hiddbg_ok\":%s,\"capssc_ok\":%s,\"pm_ok\":%s,"
                 "\"controller_attached\":%s,\"latest_crash\":\"%s\","
                 "\"lock_owner\":\"%s\",\"lock_remaining_s\":%lld,"
                 "\"watchdog_armed\":%s,\"watchdog_timeout_s\":%u,"
                 "\"watchdog_remaining_s\":%" PRIu64 ",\"watchdog_reset_oc\":%s,"
                 "\"watchdog_triggers\":%u}",
                 (long long)(time(NULL) - g_start_time),
                 running ? "true" : "false", pid, tid,
                 agent_input_is_ready() ? "true" : "false",
                 agent_screen_is_ready() ? "true" : "false",
                 agent_proc_is_ready() ? "true" : "false",
                 agent_input_is_attached() ? "true" : "false",
                 crash_path,
                 esc_owner, lock_remaining_s(),
                 g_watchdog_armed ? "true" : "false",
                 g_watchdog_timeout_s,
                 watchdog_remaining_s(),
                 g_watchdog_reset_oc ? "true" : "false",
                 g_watchdog_triggers);
        send_json(fd, 200, "OK", json);
    }
    else if (strcasecmp(method, "POST") == 0 && strcmp(raw_target, "/watchdog") == 0)
    {
        if (!check_lock_owner(fd, req_owner)) return;

        char val[32] = "";
        if (extract_param(params, "timeout_s", val, sizeof(val)) && val[0] != '\0')
        {
            s32 t = atoi(val);
            if (t <= 0)
            {
                g_watchdog_timeout_s = 0;
                watchdog_disarm();
            }
            else
            {
                if (t < 30) t = 30;
                if (t > 86400) t = 86400;
                g_watchdog_timeout_s = (u32)t;
            }
            if (extract_bool(params, "persist", false))
            {
                mkdir_parents("/config/sys-agent/watchdog.txt");
                FILE* wfp = fopen("/config/sys-agent/watchdog.txt", "wb");
                if (wfp)
                {
                    fprintf(wfp, "%u\n", g_watchdog_timeout_s);
                    fclose(wfp);
                }
            }
        }

        if (extract_param(params, "reset_oc", val, sizeof(val)) && val[0] != '\0')
            g_watchdog_reset_oc = extract_bool(params, "reset_oc", true);

        if (extract_param(params, "arm", val, sizeof(val)) && val[0] != '\0')
        {
            if (extract_bool(params, "arm", false))
                watchdog_arm(0);
            else
                watchdog_disarm();
        }
        else if (g_watchdog_armed)
        {
            watchdog_touch();
        }

        char resp[320];
        snprintf(resp, sizeof(resp),
                 "{\"ok\":true,\"watchdog_armed\":%s,\"watchdog_timeout_s\":%u,"
                 "\"watchdog_remaining_s\":%" PRIu64 ",\"watchdog_reset_oc\":%s,"
                 "\"watchdog_triggers\":%u}",
                 g_watchdog_armed ? "true" : "false",
                 g_watchdog_timeout_s,
                 watchdog_remaining_s(),
                 g_watchdog_reset_oc ? "true" : "false",
                 g_watchdog_triggers);
        send_json(fd, 200, "OK", resp);
    }
    else if (strcasecmp(method, "POST") == 0 && strcmp(raw_target, "/oc/reset") == 0)
    {
        if (!check_lock_owner(fd, req_owner)) return;
        bool check_home = extract_bool(params, "check_home", true);
        AgentOcResetResult oc;
        agent_oc_reset(check_home, &oc);
        char resp[256];
        snprintf(resp, sizeof(resp),
                 "{\"ok\":true,\"sysclk_running\":%s,\"api_version\":%u,"
                 "\"overrides_cleared\":%s,\"home_oc_detected\":%s,\"sysclk_disabled\":%s}",
                 oc.sysclk_running ? "true" : "false",
                 oc.api_version,
                 oc.overrides_cleared ? "true" : "false",
                 oc.home_oc_detected ? "true" : "false",
                 oc.sysclk_disabled ? "true" : "false");
        send_json(fd, 200, "OK", resp);
    }
    else if (strcasecmp(method, "POST") == 0 && strcmp(raw_target, "/lock") == 0)
    {
        char owner[64] = "";
        if (!extract_param(params, "owner", owner, sizeof(owner)) || owner[0] == '\0')
        {
            if (req_owner[0] != '\0')
                snprintf(owner, sizeof(owner), "%s", req_owner);
        }
        if (owner[0] == '\0')
        {
            send_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"Missing owner\"}");
            return;
        }

        s32 ttl_s = extract_int(params, "ttl_s", 1800);
        if (ttl_s <= 0) ttl_s = 1800;
        if (ttl_s > 86400) ttl_s = 86400;

        lock_refresh();
        if (g_lock_owner[0] != '\0' && strcmp(g_lock_owner, owner) != 0)
        {
            (void)send_locked_423(fd, "Switch is already locked by another agent");
            return;
        }

        snprintf(g_lock_owner, sizeof(g_lock_owner), "%s", owner);
        g_lock_expires_at = time(NULL) + (time_t)ttl_s;
        watchdog_arm(0);

        char esc_owner[140];
        json_escape(g_lock_owner, esc_owner, sizeof(esc_owner));
        char resp[256];
        snprintf(resp, sizeof(resp),
                 "{\"ok\":true,\"lock_owner\":\"%s\",\"lock_remaining_s\":%lld}",
                 esc_owner, lock_remaining_s());
        send_json(fd, 200, "OK", resp);
    }
    else if (strcasecmp(method, "POST") == 0 && strcmp(raw_target, "/unlock") == 0)
    {
        char owner[64] = "";
        if (!extract_param(params, "owner", owner, sizeof(owner)) || owner[0] == '\0')
        {
            if (req_owner[0] != '\0')
                snprintf(owner, sizeof(owner), "%s", req_owner);
        }
        bool force = extract_bool(params, "force", false);

        lock_refresh();
        if (g_lock_owner[0] != '\0' && !force && strcmp(g_lock_owner, owner) != 0)
        {
            (void)send_locked_423(fd, "Cannot unlock: held by another agent");
            return;
        }

        g_lock_owner[0] = '\0';
        g_lock_expires_at = 0;
        /* Only disarm watchdog on unlock if no test app was left running */
        if (!agent_proc_get_active(NULL, NULL))
            watchdog_disarm();
        send_json(fd, 200, "OK", "{\"ok\":true,\"lock_owner\":\"\",\"lock_remaining_s\":0}");
    }
    else if (strcasecmp(method, "GET") == 0 && strcmp(raw_target, "/screenshot") == 0)
    {
        char layer[32] = "";
        (void)extract_param(query, "layer", layer, sizeof(layer));
        u8* jpeg = NULL;
        size_t jpeg_size = 0;
        Result rc = agent_screen_capture_jpeg(layer, &jpeg, &jpeg_size);
        if (R_FAILED(rc) || !jpeg)
        {
            char err[128];
            snprintf(err, sizeof(err), "{\"ok\":false,\"rc\":\"0x%x\"}", rc);
            send_json(fd, 500, "Internal Server Error", err);
            return;
        }
        send_http(fd, 200, "OK", "image/jpeg", jpeg, jpeg_size);
        free(jpeg);
    }
    else if (strcasecmp(method, "GET") == 0 && strcmp(raw_target, "/file") == 0)
    {
        handle_file_download(fd, query);
    }
    else if (strcasecmp(method, "GET") == 0 && strcmp(raw_target, "/list") == 0)
    {
        handle_list_dir(fd, query);
    }
    else if (strcasecmp(method, "GET") == 0 && strcmp(raw_target, "/crashes") == 0)
    {
        handle_crashes_list(fd);
    }
    else if (strcasecmp(method, "GET") == 0 && strcmp(raw_target, "/crash/latest") == 0)
    {
        handle_crash_latest(fd);
    }
    /* Mutating endpoints: all require lock ownership when locked */
    else if (strcasecmp(method, "POST") == 0 && strcmp(raw_target, "/controller/attach") == 0)
    {
        if (!check_lock_owner(fd, req_owner)) return;
        Result rc = agent_input_attach();
        char resp[128];
        snprintf(resp, sizeof(resp), "{\"ok\":%s,\"rc\":\"0x%x\"}", R_SUCCEEDED(rc) ? "true" : "false", rc);
        send_json(fd, R_SUCCEEDED(rc) ? 200 : 500, R_SUCCEEDED(rc) ? "OK" : "Internal Server Error", resp);
    }
    else if (strcasecmp(method, "POST") == 0 && strcmp(raw_target, "/controller/detach") == 0)
    {
        if (!check_lock_owner(fd, req_owner)) return;
        agent_input_detach();
        send_json(fd, 200, "OK", "{\"ok\":true}");
    }
    else if (strcasecmp(method, "POST") == 0 && strcmp(raw_target, "/input/click") == 0)
    {
        if (!check_lock_owner(fd, req_owner)) return;
        char buttons_str[128] = "";
        (void)extract_param(params, "buttons", buttons_str, sizeof(buttons_str));
        u32 hold_ms = (u32)extract_int(params, "hold_ms", 100);
        u32 wait_ms = (u32)extract_int(params, "wait_ms", 150);
        u64 mask = agent_input_parse_buttons(buttons_str);
        Result rc = agent_input_click(mask, hold_ms, wait_ms);
        if (R_SUCCEEDED(rc))
            watchdog_arm(0);
        char resp[160];
        snprintf(resp, sizeof(resp), "{\"ok\":%s,\"buttons\":\"%s\",\"rc\":\"0x%x\"}",
                 R_SUCCEEDED(rc) ? "true" : "false", buttons_str, rc);
        send_json(fd, R_SUCCEEDED(rc) ? 200 : 500, R_SUCCEEDED(rc) ? "OK" : "Internal Server Error", resp);
    }
    else if (strcasecmp(method, "POST") == 0 && strcmp(raw_target, "/input/state") == 0)
    {
        if (!check_lock_owner(fd, req_owner)) return;
        char buttons_str[128] = "";
        (void)extract_param(params, "buttons", buttons_str, sizeof(buttons_str));
        s32 lx = extract_int(params, "lx", 0);
        s32 ly = extract_int(params, "ly", 0);
        s32 rx = extract_int(params, "rx", 0);
        s32 ry = extract_int(params, "ry", 0);
        u32 hold_ms = (u32)extract_int(params, "hold_ms", 0);
        u32 wait_ms = (u32)extract_int(params, "wait_ms", 0);
        u64 mask = agent_input_parse_buttons(buttons_str);
        Result rc = agent_input_set_state(mask, lx, ly, rx, ry, hold_ms, wait_ms);
        if (R_SUCCEEDED(rc))
            watchdog_arm(0);
        char resp[128];
        snprintf(resp, sizeof(resp), "{\"ok\":%s,\"rc\":\"0x%x\"}", R_SUCCEEDED(rc) ? "true" : "false", rc);
        send_json(fd, R_SUCCEEDED(rc) ? 200 : 500, R_SUCCEEDED(rc) ? "OK" : "Internal Server Error", resp);
    }
    else if (strcasecmp(method, "POST") == 0 && strcmp(raw_target, "/input/touch") == 0)
    {
        if (!check_lock_owner(fd, req_owner)) return;
        s32 x = extract_int(params, "x", 640);
        s32 y = extract_int(params, "y", 360);
        u32 hold_ms = (u32)extract_int(params, "hold_ms", 100);
        u32 wait_ms = (u32)extract_int(params, "wait_ms", 150);
        Result rc = agent_input_touch((u32)(x < 0 ? 0 : x), (u32)(y < 0 ? 0 : y), hold_ms, wait_ms);
        if (R_SUCCEEDED(rc))
            watchdog_arm(0);
        char resp[128];
        snprintf(resp, sizeof(resp), "{\"ok\":%s,\"x\":%d,\"y\":%d,\"rc\":\"0x%x\"}",
                 R_SUCCEEDED(rc) ? "true" : "false", x, y, rc);
        send_json(fd, R_SUCCEEDED(rc) ? 200 : 500, R_SUCCEEDED(rc) ? "OK" : "Internal Server Error", resp);
    }
    else if (strcasecmp(method, "POST") == 0 && strcmp(raw_target, "/input/sequence") == 0)
    {
        if (!check_lock_owner(fd, req_owner)) return;
        int steps = agent_input_run_sequence((const char*)body_ptr);
        if (steps > 0)
            watchdog_arm(0);
        char resp[128];
        snprintf(resp, sizeof(resp), "{\"ok\":%s,\"steps\":%d}", steps >= 0 ? "true" : "false", steps);
        send_json(fd, steps >= 0 ? 200 : 500, steps >= 0 ? "OK" : "Internal Server Error", resp);
    }
    else if (strcasecmp(method, "POST") == 0 && strcmp(raw_target, "/app/kill") == 0)
    {
        if (!check_lock_owner(fd, req_owner)) return;
        bool dismiss = extract_bool(params, "dismiss", true);
        u64 killed_pid = 0;
        bool was_running = false;
        Result rc = agent_proc_kill_active(&killed_pid, &was_running, dismiss, false);
        if (R_SUCCEEDED(rc))
        {
            watchdog_disarm();
            if (extract_bool(params, "reset_oc", false))
                agent_oc_reset(true, NULL);
        }
        char resp[192];
        snprintf(resp, sizeof(resp),
                 "{\"ok\":%s,\"was_running\":%s,\"killed_pid\":%" PRIu64 ",\"dismissed\":%s,\"rc\":\"0x%x\"}",
                 R_SUCCEEDED(rc) ? "true" : "false",
                 was_running ? "true" : "false", killed_pid,
                 (was_running && dismiss) ? "true" : "false", rc);
        send_json(fd, R_SUCCEEDED(rc) ? 200 : 500, R_SUCCEEDED(rc) ? "OK" : "Internal Server Error", resp);
    }
    else if (strcasecmp(method, "POST") == 0 && strcmp(raw_target, "/app/close") == 0)
    {
        if (!check_lock_owner(fd, req_owner)) return;
        u32 timeout_ms = (u32)extract_int(params, "timeout_ms", 8000);
        u64 closed_pid = 0;
        bool was_running = false;
        bool used_force = false;
        Result rc = agent_proc_close_graceful(timeout_ms, false, &closed_pid, &was_running, &used_force);
        if (R_SUCCEEDED(rc))
        {
            watchdog_disarm();
            if (extract_bool(params, "reset_oc", false))
                agent_oc_reset(true, NULL);
        }
        const char* close_method = !was_running ? "none" : (used_force ? "force_kill" : "home_close");
        char resp[256];
        snprintf(resp, sizeof(resp),
                 "{\"ok\":%s,\"was_running\":%s,\"closed_pid\":%" PRIu64 ",\"method\":\"%s\",\"rc\":\"0x%x\"}",
                 R_SUCCEEDED(rc) ? "true" : "false",
                 was_running ? "true" : "false", closed_pid, close_method, rc);
        send_json(fd, R_SUCCEEDED(rc) ? 200 : 500, R_SUCCEEDED(rc) ? "OK" : "Internal Server Error", resp);
    }
    else if (strcasecmp(method, "POST") == 0 && strcmp(raw_target, "/app/relaunch") == 0)
    {
        if (!check_lock_owner(fd, req_owner)) return;
        bool user_select = extract_bool(params, "user_select", true);
        bool force_kill = extract_bool(params, "force_kill", false);
        u32 wait_ms = (u32)extract_int(params, "wait_ms", 5000);
        u64 pid = 0, tid = 0;
        Result rc = agent_proc_relaunch(user_select, wait_ms, force_kill, &pid, &tid);
        if (R_SUCCEEDED(rc))
            watchdog_arm(tid);
        char resp[256];
        snprintf(resp, sizeof(resp),
                 "{\"ok\":%s,\"app_running\":%s,\"pid\":%" PRIu64 ",\"program_id\":\"0x%016" PRIX64 "\",\"rc\":\"0x%x\"}",
                 R_SUCCEEDED(rc) ? "true" : "false",
                 pid != 0 ? "true" : "false", pid, tid, rc);
        send_json(fd, R_SUCCEEDED(rc) ? 200 : 500, R_SUCCEEDED(rc) ? "OK" : "Internal Server Error", resp);
    }
    else if (strcasecmp(method, "POST") == 0 && strcmp(raw_target, "/app/launch") == 0)
    {
        if (!check_lock_owner(fd, req_owner)) return;
        char path[256] = "";
        char argv_val[512] = "";
        (void)extract_param(params, "path", path, sizeof(path));
        (void)extract_param(params, "argv", argv_val, sizeof(argv_val));
        if (!is_safe_upload_path(path))
        {
            send_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"Path must be under /switch/\"}");
            return;
        }
        mkdir_parents("/switch/agent-runner/pending.launch");
        FILE* lfp = fopen("/switch/agent-runner/pending.launch", "wb");
        if (!lfp)
        {
            send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"Failed to write pending.launch\"}");
            return;
        }
        fprintf(lfp, "sdmc:%s\n%s\n", path, argv_val);
        fclose(lfp);

        bool user_select = extract_bool(params, "user_select", true);
        bool force_kill = extract_bool(params, "force_kill", false);
        u32 wait_ms = (u32)extract_int(params, "wait_ms", 5000);
        u64 pid = 0, tid = 0;
        Result rc = agent_proc_relaunch(user_select, wait_ms, force_kill, &pid, &tid);
        if (R_SUCCEEDED(rc))
            watchdog_arm(tid);
        char resp[384];
        snprintf(resp, sizeof(resp),
                 "{\"ok\":%s,\"path\":\"%s\",\"app_running\":%s,\"pid\":%" PRIu64 ",\"program_id\":\"0x%016" PRIX64 "\",\"rc\":\"0x%x\"}",
                 R_SUCCEEDED(rc) ? "true" : "false", path,
                 pid != 0 ? "true" : "false", pid, tid, rc);
        send_json(fd, R_SUCCEEDED(rc) ? 200 : 500, R_SUCCEEDED(rc) ? "OK" : "Internal Server Error", resp);
    }
    else
    {
        send_json(fd, 404, "Not Found", "{\"ok\":false,\"error\":\"Unknown endpoint\"}");
    }
}

int agent_server_init(uint16_t port)
{
    if (g_start_time == 0)
        g_start_time = time(NULL);
    watchdog_load_config();

    g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_listen_fd < 0)
        return -1;

    int yes = 1;
    (void)setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    int flags = fcntl(g_listen_fd, F_GETFL, 0);
    if (flags >= 0)
        (void)fcntl(g_listen_fd, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(g_listen_fd, (struct sockaddr*)&addr, sizeof(addr)) != 0)
    {
        close(g_listen_fd);
        g_listen_fd = -1;
        return -1;
    }

    if (listen(g_listen_fd, 4) != 0)
    {
        close(g_listen_fd);
        g_listen_fd = -1;
        return -1;
    }

    return 0;
}

void agent_server_exit(void)
{
    if (g_listen_fd >= 0)
    {
        close(g_listen_fd);
        g_listen_fd = -1;
    }
}

bool agent_server_poll(void)
{
    if (g_listen_fd < 0)
        return false;

    struct pollfd pfd;
    pfd.fd = g_listen_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    int rc = poll(&pfd, 1, 200);
    if (rc < 0)
    {
        if (errno == EINTR)
            return true;
        return false;
    }

    if (rc == 0)
    {
        agent_input_poll_idle();
        watchdog_poll();
        return true;
    }

    if (pfd.revents & (POLLERR | POLLNVAL))
        return false;

    if (pfd.revents & POLLIN)
    {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int client_fd = accept(g_listen_fd, (struct sockaddr*)&peer, &peer_len);
        if (client_fd >= 0)
        {
            handle_client(client_fd);
            (void)shutdown(client_fd, SHUT_WR);
            close(client_fd);
        }
    }

    agent_input_poll_idle();
    watchdog_poll();
    return true;
}
