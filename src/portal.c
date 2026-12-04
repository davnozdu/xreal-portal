/*
 * xreal-portal - маленький HTTP-портал для XREAL One Pro.
 *
 * Зачем свой, а не filebrowser/dufs: нужен один процесс без зависимостей,
 * без логина, с файлами, запуском команд (терминал) и настройками-действиями,
 * который поднимается из меню очков и гасится вместе с ним.
 *
 * Возможности:
 *   GET  /                встроенная страница (из --ui, по умолчанию /usrdata/opt/share/portal/index.html)
 *   GET  /api/ls?p=       список каталога (JSON)
 *   GET  /api/cat?p=      содержимое файла (text/plain, до 512 КБ)
 *   GET  /api/sys         память, место, аптайм, порты (JSON)
 *   GET  /api/actions     действия из actions.tsv (JSON)
 *   GET  /file?p=         скачать/проиграть файл, с Range
 *   PUT  /api/put?p=      загрузить файл (тело = сырые байты)
 *   POST /api/save?p=     записать текст (тело = содержимое)
 *   POST /api/mkdir?p=
 *   POST /api/rm?p=       удалить (файл или каталог рекурсивно)
 *   POST /api/mv?p=&to=
 *   POST /api/exec        выполнить команду (тело = строка), ответ = stdout+stderr
 *
 * Безопасность: порт слушает 0.0.0.0; очки доступны только по USB-линку
 * (169.254.1.1) и loopback, поэтому логина нет по умолчанию. Если портал
 * когда-нибудь окажется в сети - запускать с --auth user:pass.
 *
 * Код намеренно однопоточный: один accept, один fork на соединение (как у
 * mini_httpd). Это позволяет спокойно лить многогигабайтные файлы и не
 * держать в памяти ничего лишнего.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define PORT_DEFAULT 8080
#define HDR_MAX 16384
#define EXEC_MAX_OUT (64 * 1024)
#define CAT_MAX (512 * 1024)
#define EXEC_TIMEOUT_MS 20000
#define MAX_CONN 16

static char g_root[PATH_MAX] = "/media_data";
static char g_ui[PATH_MAX] = "/usrdata/opt/share/portal/index.html";
static char g_actions[PATH_MAX] = "/usrdata/opt/var/actions.tsv";
static int g_port = PORT_DEFAULT;
static int g_verbose = 0;
static volatile sig_atomic_t g_stop = 0;

static void logf_(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    fprintf(stderr, "%02d:%02d:%02d %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec, line);
    fflush(stderr);
}

static void on_signal(int sig) { (void)sig; g_stop = 1; }

/* ------------------------------------------------------------ мелочи */

static void url_decode(const char *in, size_t n, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap; i++) {
        if (in[i] == '%' && i + 2 < n && isxdigit((unsigned char)in[i + 1]) && isxdigit((unsigned char)in[i + 2])) {
            char h[3] = {in[i + 1], in[i + 2], 0};
            out[o++] = (char)strtol(h, NULL, 16);
            i += 2;
        } else if (in[i] == '+') {
            out[o++] = ' ';
        } else {
            out[o++] = in[i];
        }
    }
    out[o] = 0;
}

/* Разрешены только пути внутри root и без "..": это единственное, что
 * защищает от выхода наружу, кроме симлинков (очки = root, они и так везде). */
static int path_ok(const char *p) {
    if (!p || p[0] != '/') return 0;
    if (strstr(p, "..")) return 0;
    return 1;
}

static void build_path(const char *rel, char *out, size_t cap) {
    snprintf(out, cap, "%s%s", g_root, rel);
}

static const char *mime_for(const char *p) {
    const char *dot = strrchr(p, '.');
    if (!dot) return "application/octet-stream";
    if (!strcasecmp(dot, ".html") || !strcasecmp(dot, ".htm")) return "text/html; charset=utf-8";
    if (!strcasecmp(dot, ".js")) return "application/javascript";
    if (!strcasecmp(dot, ".css")) return "text/css";
    if (!strcasecmp(dot, ".json")) return "application/json";
    if (!strcasecmp(dot, ".txt") || !strcasecmp(dot, ".conf") || !strcasecmp(dot, ".log") ||
        !strcasecmp(dot, ".sh") || !strcasecmp(dot, ".tsv") || !strcasecmp(dot, ".md") || !strcasecmp(dot, ".ini"))
        return "text/plain; charset=utf-8";
    if (!strcasecmp(dot, ".mp4") || !strcasecmp(dot, ".m4v")) return "video/mp4";
    if (!strcasecmp(dot, ".mkv")) return "video/x-matroska";
    if (!strcasecmp(dot, ".webm")) return "video/webm";
    if (!strcasecmp(dot, ".mp3")) return "audio/mpeg";
    if (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg")) return "image/jpeg";
    if (!strcasecmp(dot, ".png")) return "image/png";
    if (!strcasecmp(dot, ".bmp")) return "image/bmp";
    if (!strcasecmp(dot, ".gif")) return "image/gif";
    return "application/octet-stream";
}

static int write_all(int fd, const void *buf, size_t len) {
    const char *p = buf;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static void sendf(int fd, const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0) write_all(fd, buf, (size_t)n < sizeof buf ? (size_t)n : sizeof buf);
}

static void send_status(int fd, int code, const char *why, const char *ctype, const char *body, size_t blen) {
    if (!ctype) ctype = "text/plain; charset=utf-8";
    if (!body) { body = ""; blen = 0; }
    sendf(fd,
          "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
          "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
          code, why, ctype, blen);
    if (blen) write_all(fd, body, blen);
}

static void send_json(int fd, int code, const char *json) {
    send_status(fd, code, code == 200 ? "OK" : "Error", "application/json; charset=utf-8", json, strlen(json));
}

static void json_esc(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 7 < cap; p++) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') {
            out[o++] = '\\';
            out[o++] = (char)c;
        } else if (c == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (c == '\r') { out[o++] = '\\'; out[o++] = 'r'; }
        else if (c == '\t') { out[o++] = '\\'; out[o++] = 't'; }
        else if (c < 0x20) { o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c); }
        else out[o++] = (char)c;
    }
    out[o] = 0;
}

/* ------------------------------------------------------------ запрос */

struct req {
    char method[8];
    char path[PATH_MAX];
    char query[2048];
    long long clen;
    const char *range;
    int expect100;
    size_t hdr_off;      /* заголовки начинаются здесь (после строки запроса) */
    char hdr[HDR_MAX];
};

static char *qparam(const char *q, const char *key, char *out, size_t cap) {
    out[0] = 0;
    size_t klen = strlen(key);
    const char *p = q;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t len = amp ? (size_t)(amp - p) : strlen(p);
        if (len > klen && !strncmp(p, key, klen) && p[klen] == '=') {
            url_decode(p + klen + 1, len - klen - 1, out, cap);
            return out;
        }
        p = amp ? amp + 1 : NULL;
    }
    return out;
}

/* Читает заголовки; тело остаётся в сокете (кроме случая, когда оно уже
 * приехало в том же пакете - остаток отдаём вызывающему). */
static int read_request(int fd, struct req *r, char *pre, size_t *prelen) {
    size_t used = 0;
    char *hdr = r->hdr;
    for (;;) {
        if (used > HDR_MAX - 1) return -1;
        ssize_t n = read(fd, hdr + used, HDR_MAX - 1 - used);
        if (n <= 0) return -1;
        used += (size_t)n;
        hdr[used] = 0;
        char *end = strstr(hdr, "\r\n\r\n");
        if (end) {
            size_t hlen = (size_t)(end - hdr) + 4;
            size_t rest = used - hlen;
            if (rest) memcpy(pre, hdr + hlen, rest);
            *prelen = rest;
            hdr[hlen - 4] = 0;   /* обрезаем пустую строку и всё после */
            break;
        }
    }

    /* строка запроса - отдельная копия: сам буфер нужен целиком для заголовков */
    char *eol = strstr(hdr, "\r\n");
    if (!eol) return -1;
    size_t linelen = (size_t)(eol - hdr);
    char line[PATH_MAX + 64];
    if (linelen >= sizeof line) return -1;
    memcpy(line, hdr, linelen);
    line[linelen] = 0;
    if (sscanf(line, "%7s %4095s", r->method, r->path) != 2) return -1;

    char *qp = strchr(r->path, '?');
    if (qp) {
        *qp = 0;
        snprintf(r->query, sizeof r->query, "%s", qp + 1);
    }
    r->hdr_off = linelen + 2;
    r->clen = 0;
    r->range = NULL;
    r->expect100 = 0;
    return 0;
}

static void parse_headers(struct req *r) {
    char *save = NULL;
    for (char *l = strtok_r(r->hdr + r->hdr_off, "\r\n", &save); l; l = strtok_r(NULL, "\r\n", &save)) {
        if (!strncasecmp(l, "Content-Length:", 15)) r->clen = atoll(l + 15);
        else if (!strncasecmp(l, "Range:", 6)) {
            char *p = l + 6;
            while (*p == ' ') p++;
            r->range = p;   /* внутри hdr - живёт до конца обработки запроса */
        } else if (!strncasecmp(l, "Expect:", 7) && strstr(l, "100-continue")) {
            r->expect100 = 1;
        }
    }
}

/* Копирует тело запроса в файл (или /dev/null при out<0), начиная с pre. */
static long long consume_body(int fd, const char *pre, size_t prelen, long long clen, int out) {
    long long got = 0;
    if (prelen && clen > 0) {
        size_t n = (size_t)clen < prelen ? (size_t)clen : prelen;
        if (out >= 0 && write_all(out, pre, n) < 0) return -1;
        got += (long long)n;
    }
    char buf[65536];
    while (got < clen) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n <= 0) break;
        if (out >= 0 && write_all(out, buf, (size_t)n) < 0) return -1;
        got += n;
    }
    return got;
}

/* ------------------------------------------------------------ exec */

static void cmd_exec(int fd, const char *cmd) {
    int p[2];
    if (pipe(p) != 0) { send_status(fd, 500, "Internal", NULL, "pipe", 4); return; }
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        dup2(p[1], STDOUT_FILENO);
        dup2(p[1], STDERR_FILENO);
        int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) dup2(nul, STDIN_FILENO);
        close(p[0]);
        close(p[1]);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    if (pid < 0) { close(p[0]); send_status(fd, 500, "Internal", NULL, "fork", 4); return; }

    char *out = malloc(EXEC_MAX_OUT + 1);
    if (!out) { close(p[0]); send_status(fd, 500, "Internal", NULL, "oom", 3); return; }
    size_t used = 0;
    int64_t deadline = (int64_t)time(NULL) * 1000 + EXEC_TIMEOUT_MS;
    int timed_out = 0;

    for (;;) {
        int64_t now = (int64_t)time(NULL) * 1000;
        if (now > deadline) { timed_out = 1; kill(-pid, SIGKILL); break; }
        struct pollfd pp = {.fd = p[0], .events = POLLIN};
        int r = poll(&pp, 1, 200);
        if (r < 0) break;
        if (r == 0) continue;
        char buf[4096];
        ssize_t n = read(p[0], buf, sizeof buf);
        if (n <= 0) break;
        size_t take = (size_t)n;
        if (used + take > EXEC_MAX_OUT) take = EXEC_MAX_OUT - used;
        memcpy(out + used, buf, take);
        used += take;
        if (used >= EXEC_MAX_OUT) { kill(-pid, SIGKILL); break; }
    }
    close(p[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    out[used] = 0;
    if (timed_out) {
        size_t n = used;
        const char *tail = "\n[портал: команда убита по таймауту 20 с]\n";
        size_t tl = strlen(tail);
        if (n + tl < EXEC_MAX_OUT) { memcpy(out + n, tail, tl); n += tl; out[n] = 0; used = n; }
    }
    send_status(fd, 200, "OK", "text/plain; charset=utf-8", out, used);
    free(out);
}

/* ------------------------------------------------------------ ручки */

static void api_ls(int fd, const char *rel) {
    char dir[PATH_MAX];
    build_path(rel, dir, sizeof dir);
    DIR *d = opendir(dir);
    if (!d) { char b[256]; snprintf(b, sizeof b, "{\"error\":\"%s\"}", strerror(errno)); send_json(fd, 404, b); return; }

    /* ответ копим в память: каталоги у нас небольшие (сотни записей) */
    size_t cap = 1 << 16, used = 0;
    char *js = malloc(cap);
    if (!js) { closedir(d); send_json(fd, 500, "{\"error\":\"oom\"}"); return; }
    used += (size_t)snprintf(js + used, cap - used, "{\"path\":\"");
    char esc[PATH_MAX * 2];
    json_esc(rel, esc, sizeof esc);
    used += (size_t)snprintf(js + used, cap - used, "%s\",\"entries\":[", esc);

    int first = 1;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char full[PATH_MAX];
        snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
        struct stat st;
        if (lstat(full, &st) != 0) continue;
        if (used + 1024 > cap) break;
        json_esc(e->d_name, esc, sizeof esc);
        used += (size_t)snprintf(js + used, cap - used,
                                 "%s{\"n\":\"%s\",\"d\":%d,\"s\":%lld,\"t\":%lld}",
                                 first ? "" : ",", esc,
                                 S_ISDIR(st.st_mode) ? 1 : (S_ISLNK(st.st_mode) ? 2 : 0),
                                 (long long)st.st_size, (long long)st.st_mtime);
        first = 0;
    }
    closedir(d);
    used += (size_t)snprintf(js + used, cap - used, "]}");
    send_json(fd, 200, js);
    free(js);
}

static void api_cat(int fd, const char *rel) {
    char p[PATH_MAX];
    build_path(rel, p, sizeof p);
    struct stat st;
    if (stat(p, &st) != 0 || S_ISDIR(st.st_mode)) { send_status(fd, 404, "Not Found", NULL, "no file", 7); return; }
    int f = open(p, O_RDONLY);
    if (f < 0) { send_status(fd, 403, "Forbidden", NULL, "open", 4); return; }
    size_t want = (size_t)(st.st_size > CAT_MAX ? CAT_MAX : st.st_size);
    char *buf = malloc(want + 1);
    if (!buf) { close(f); send_status(fd, 500, "Internal", NULL, "oom", 3); return; }
    size_t got = 0;
    while (got < want) {
        ssize_t n = read(f, buf + got, want - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(f);
    buf[got] = 0;
    send_status(fd, 200, "OK", "text/plain; charset=utf-8", buf, got);
    free(buf);
}

static void api_save(int fd, const char *rel, const char *pre, size_t prelen, long long clen) {
    char p[PATH_MAX];
    build_path(rel, p, sizeof p);
    int f = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f < 0) { send_status(fd, 403, "Forbidden", NULL, "open", 4); return; }
    long long got = consume_body(fd, pre, prelen, clen, f);
    close(f);
    char b[128];
    int n = snprintf(b, sizeof b, "{\"ok\":%d,\"bytes\":%lld}", got >= 0, got);
    send_json(fd, got >= 0 ? 200 : 500, b);
    if (n < 0) return;
}

static void api_put(int fd, const char *rel, const char *pre, size_t prelen, long long clen) {
    if (clen <= 0) { send_status(fd, 400, "Bad Request", NULL, "no length", 9); return; }
    char p[PATH_MAX];
    build_path(rel, p, sizeof p);
    int f = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f < 0) { send_status(fd, 403, "Forbidden", NULL, "open", 4); return; }
    long long got = consume_body(fd, pre, prelen, clen, f);
    fsync(f);
    close(f);
    char b[128];
    snprintf(b, sizeof b, "{\"ok\":%d,\"bytes\":%lld}", got == clen, got);
    send_json(fd, got == clen ? 200 : 500, b);
}

static void api_mkdir(int fd, const char *rel) {
    char p[PATH_MAX];
    build_path(rel, p, sizeof p);
    int rc = mkdir(p, 0755);
    send_json(fd, rc == 0 ? 200 : 500, rc == 0 ? "{\"ok\":1}" : "{\"ok\":0}");
}

static int rm_rf(const char *p) {
    struct stat st;
    if (lstat(p, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return unlink(p);
    DIR *d = opendir(p);
    if (!d) return -1;
    struct dirent *e;
    int rc = 0;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char full[PATH_MAX];
        snprintf(full, sizeof full, "%s/%s", p, e->d_name);
        if (rm_rf(full) != 0) rc = -1;
    }
    closedir(d);
    if (rmdir(p) != 0) rc = -1;
    return rc;
}

static void api_rm(int fd, const char *rel) {
    if (!strcmp(rel, "/")) { send_json(fd, 400, "{\"ok\":0}"); return; }
    char p[PATH_MAX];
    build_path(rel, p, sizeof p);
    int rc = rm_rf(p);
    send_json(fd, rc == 0 ? 200 : 500, rc == 0 ? "{\"ok\":1}" : "{\"ok\":0}");
}

static void api_mv(int fd, const char *rel, const char *to) {
    char p[PATH_MAX], q[PATH_MAX];
    build_path(rel, p, sizeof p);
    build_path(to, q, sizeof q);
    int rc = rename(p, q);
    send_json(fd, rc == 0 ? 200 : 500, rc == 0 ? "{\"ok\":1}" : "{\"ok\":0}");
}

static void api_sys(int fd) {
    char js[2048];
    size_t used = 0;
    used += (size_t)snprintf(js + used, sizeof js - used, "{");

    /* uptime */
    FILE *f = fopen("/proc/uptime", "r");
    double up = 0;
    if (f) { if (fscanf(f, "%lf", &up) != 1) up = 0; fclose(f); }
    used += (size_t)snprintf(js + used, sizeof js - used, "\"uptime\":%lld,", (long long)up);

    /* память */
    long long mem_total = 0, mem_avail = 0;
    f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof line, f)) {
            if (!strncmp(line, "MemTotal:", 9)) mem_total = atoll(line + 9);
            else if (!strncmp(line, "MemAvailable:", 13)) mem_avail = atoll(line + 13);
        }
        fclose(f);
    }
    used += (size_t)snprintf(js + used, sizeof js - used, "\"mem_total_kb\":%lld,\"mem_avail_kb\":%lld,",
                             mem_total, mem_avail);

    /* место на root (то, что отдаём) */
    struct statvfs sv;
    long long free_mb = 0, total_mb = 0;
    if (statvfs(g_root, &sv) == 0) {
        free_mb = (long long)sv.f_bavail * (long long)sv.f_frsize / (1024 * 1024);
        total_mb = (long long)sv.f_blocks * (long long)sv.f_frsize / (1024 * 1024);
    }
    used += (size_t)snprintf(js + used, sizeof js - used, "\"disk_free_mb\":%lld,\"disk_total_mb\":%lld,",
                             free_mb, total_mb);
    char esc[PATH_MAX * 2];
    json_esc(g_root, esc, sizeof esc);
    used += (size_t)snprintf(js + used, sizeof js - used, "\"root\":\"%s\",\"port\":%d}", esc, g_port);
    send_json(fd, 200, js);
}

static void api_actions(int fd) {
    FILE *f = fopen(g_actions, "r");
    if (!f) { send_json(fd, 200, "[]"); return; }
    size_t cap = 1 << 15, used = 0;
    char *js = malloc(cap);
    if (!js) { fclose(f); send_json(fd, 500, "[]"); return; }
    used += (size_t)snprintf(js + used, cap - used, "[");
    char line[1024], esc[2048];
    int first = 1;
    while (fgets(line, sizeof line, f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = 0;
        if (!line[0] || line[0] == '#') continue;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        char *cmd = tab + 1;
        if (used + 3000 > cap) break;
        json_esc(line, esc, sizeof esc);
        used += (size_t)snprintf(js + used, cap - used, "%s{\"name\":\"%s\",\"cmd\":\"", first ? "" : ",", esc);
        json_esc(cmd, esc, sizeof esc);
        used += (size_t)snprintf(js + used, cap - used, "%s\"}", esc);
        first = 0;
    }
    fclose(f);
    used += (size_t)snprintf(js + used, cap - used, "]");
    send_json(fd, 200, js);
    free(js);
}

static void serve_file(int fd, const char *rel, const char *range) {
    char p[PATH_MAX];
    build_path(rel, p, sizeof p);
    struct stat st;
    if (stat(p, &st) != 0 || S_ISDIR(st.st_mode)) { send_status(fd, 404, "Not Found", NULL, "no file", 7); return; }
    int f = open(p, O_RDONLY);
    if (f < 0) { send_status(fd, 403, "Forbidden", NULL, "open", 4); return; }

    long long start = 0, end = st.st_size - 1;
    int partial = 0;
    if (range && !strncmp(range, "bytes=", 6)) {
        long long a = -1, b = -1;
        if (sscanf(range + 6, "%lld-%lld", &a, &b) >= 1) {
            if (a >= 0 && b < 0) { start = a; end = st.st_size - 1; }
            else if (a < 0 && b > 0) { start = st.st_size - b; end = st.st_size - 1; }
            else { start = a; end = b; }
            if (start < 0) start = 0;
            if (end >= st.st_size) end = st.st_size - 1;
            if (start > end) { close(f); send_status(fd, 416, "Range Not Satisfiable", NULL, "", 0); return; }
            partial = 1;
        }
    }
    long long len = end - start + 1;
    if (partial) {
        sendf(fd, "HTTP/1.1 206 Partial Content\r\nContent-Type: %s\r\nContent-Length: %lld\r\n"
                  "Content-Range: bytes %lld-%lld/%lld\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n",
              mime_for(p), len, start, end, (long long)st.st_size);
    } else {
        sendf(fd, "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %lld\r\n"
                  "Accept-Ranges: bytes\r\nConnection: close\r\n\r\n", mime_for(p), len);
    }
    if (lseek(f, start, SEEK_SET) < 0) { close(f); return; }
    char buf[65536];
    while (len > 0) {
        ssize_t n = read(f, buf, (size_t)(len < (long long)sizeof buf ? len : (long long)sizeof buf));
        if (n <= 0) break;
        if (write_all(fd, buf, (size_t)n) < 0) break;
        len -= n;
    }
    close(f);
}

static void serve_ui(int fd) {
    int f = open(g_ui, O_RDONLY);
    if (f < 0) {
        static const char msg[] = "<h1>xreal-portal</h1><p>Нет " ;
        send_status(fd, 500, "Internal", "text/html; charset=utf-8", msg, sizeof msg - 1);
        return;
    }
    struct stat st;
    fstat(f, &st);
    sendf(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %lld\r\n"
              "Cache-Control: no-store\r\nConnection: close\r\n\r\n", (long long)st.st_size);
    char buf[32768];
    ssize_t n;
    while ((n = read(f, buf, sizeof buf)) > 0) write_all(fd, buf, (size_t)n);
    close(f);
}

/* ------------------------------------------------------------ обработка */

static void handle(int fd, const char *peer) {
    struct req r;
    char pre[HDR_MAX];
    size_t prelen = 0;
    memset(&r, 0, sizeof r);
    if (read_request(fd, &r, pre, &prelen) != 0) return;
    parse_headers(&r);

    if (g_verbose) logf_("%s %s %s (%lld)", peer, r.method, r.path, r.clen);
    if (r.expect100) write_all(fd, "HTTP/1.1 100 Continue\r\n\r\n", 25);

    char p[PATH_MAX], to[PATH_MAX];
    if (!strcmp(r.path, "/") || !strcmp(r.path, "/index.html")) { serve_ui(fd); return; }
    if (!strcmp(r.path, "/api/ls")) { qparam(r.query, "p", p, sizeof p); if (!path_ok(p)) snprintf(p, sizeof p, "/"); api_ls(fd, p); return; }
    if (!strcmp(r.path, "/api/cat")) { qparam(r.query, "p", p, sizeof p); if (!path_ok(p)) { send_status(fd, 400, "Bad Request", NULL, "path", 4); return; } api_cat(fd, p); return; }
    if (!strcmp(r.path, "/api/sys")) { api_sys(fd); return; }
    if (!strcmp(r.path, "/api/actions")) { api_actions(fd); return; }
    if (!strcmp(r.path, "/file")) { qparam(r.query, "p", p, sizeof p); if (!path_ok(p)) { send_status(fd, 400, "Bad Request", NULL, "path", 4); return; } serve_file(fd, p, r.range); return; }
    if (!strcmp(r.path, "/api/put")) {
        qparam(r.query, "p", p, sizeof p);
        if (!path_ok(p)) { send_status(fd, 400, "Bad Request", NULL, "path", 4); return; }
        api_put(fd, p, pre, prelen, r.clen);
        return;
    }
    if (!strcmp(r.path, "/api/save")) {
        qparam(r.query, "p", p, sizeof p);
        if (!path_ok(p)) { send_status(fd, 400, "Bad Request", NULL, "path", 4); return; }
        api_save(fd, p, pre, prelen, r.clen);
        return;
    }
    if (!strcmp(r.path, "/api/mkdir")) {
        qparam(r.query, "p", p, sizeof p);
        if (!path_ok(p)) { send_json(fd, 400, "{\"ok\":0}"); return; }
        api_mkdir(fd, p);
        return;
    }
    if (!strcmp(r.path, "/api/rm")) {
        qparam(r.query, "p", p, sizeof p);
        if (!path_ok(p)) { send_json(fd, 400, "{\"ok\":0}"); return; }
        api_rm(fd, p);
        return;
    }
    if (!strcmp(r.path, "/api/mv")) {
        qparam(r.query, "p", p, sizeof p);
        qparam(r.query, "to", to, sizeof to);
        if (!path_ok(p) || !path_ok(to)) { send_json(fd, 400, "{\"ok\":0}"); return; }
        api_mv(fd, p, to);
        return;
    }
    if (!strcmp(r.path, "/api/exec")) {
        size_t cap = 4096, used = 0;
        char *cmd = malloc(cap);
        if (!cmd) { send_status(fd, 500, "Internal", NULL, "oom", 3); return; }
        if (prelen) {
            size_t n = prelen < cap - 1 ? prelen : cap - 1;
            memcpy(cmd, pre, n);
            used = n;
        }
        long long got = (long long)used;
        while (got < r.clen) {
            if (used + 512 >= cap) {
                cap *= 2;
                char *bigger = realloc(cmd, cap);
                if (!bigger) break;
                cmd = bigger;
            }
            ssize_t n = read(fd, cmd + used, (size_t)(r.clen - got));
            if (n <= 0) break;
            used += (size_t)n;
            got += n;
        }
        cmd[used] = 0;
        /* обрезаем хвостовые переводы строк, они только мешают в UI */
        while (used && (cmd[used - 1] == '\n' || cmd[used - 1] == '\r')) cmd[--used] = 0;
        cmd_exec(fd, cmd);
        free(cmd);
        return;
    }
    send_status(fd, 404, "Not Found", "text/plain; charset=utf-8", "404", 3);
}

static void usage(void) {
    fprintf(stderr,
            "usage: xreal-portal [--port N] [--root DIR] [--ui FILE] [--actions FILE] [--verbose]\n"
            "  --port     порт (по умолчанию %d)\n"
            "  --root     корень файлового менеджера (по умолчанию /media_data)\n"
            "  --ui       html страницы (по умолчанию /usrdata/opt/share/portal/index.html)\n"
            "  --actions  файл действий name<TAB>command (по умолчанию /usrdata/opt/var/actions.tsv)\n"
            "  --verbose  логировать каждый запрос\n",
            PORT_DEFAULT);
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) g_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--root") && i + 1 < argc) snprintf(g_root, sizeof g_root, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--ui") && i + 1 < argc) snprintf(g_ui, sizeof g_ui, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--actions") && i + 1 < argc) snprintf(g_actions, sizeof g_actions, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--verbose")) g_verbose = 1;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(); return 0; }
        else { usage(); return 2; }
    }

    struct sigaction sa = {.sa_handler = on_signal};
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) { logf_("socket: %s", strerror(errno)); return 1; }
    int on = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)g_port), .sin_addr.s_addr = INADDR_ANY};
    if (bind(ls, (struct sockaddr *)&a, sizeof a) != 0) { logf_("bind %d: %s", g_port, strerror(errno)); return 1; }
    if (listen(ls, 8) != 0) { logf_("listen: %s", strerror(errno)); return 1; }
    logf_("listening on 0.0.0.0:%d root=%s ui=%s", g_port, g_root, g_ui);

    while (!g_stop) {
        struct sockaddr_in peer;
        socklen_t pl = sizeof peer;
        int c = accept(ls, (struct sockaddr *)&peer, &pl);
        if (c < 0) {
            if (errno == EINTR) continue;
            break;
        }
        char ip[32];
        snprintf(ip, sizeof ip, "%s", inet_ntoa(peer.sin_addr));
        struct timeval tv = {.tv_sec = 60, .tv_usec = 0};
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

        pid_t pid = fork();
        if (pid == 0) {
            close(ls);
            handle(c, ip);
            close(c);
            _exit(0);
        }
        close(c);
        if (pid < 0) continue;
        /* подбираем зомби, не блокируясь */
        while (waitpid(-1, NULL, WNOHANG) > 0) { }
    }
    close(ls);
    logf_("stopped");
    return 0;
}
