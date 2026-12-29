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
static int g_fm_port = 8082;      /* dufs на 127.0.0.1, отдаётся как /fm/ */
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


/* ---------------------------------------------------- MD5 / md5-crypt ($1$)
 * Пароль портала совпадает с root: хеш читаем из /etc/passwd (на этих очках
 * shadow нет, root там в формате $1$=MD5-crypt). Своя реализация вместо
 * libcrypt: бинарник статический musl, а crypt() на устройстве -
 * отдельная libcrypt.so, которую в статику не прицепить. */

typedef struct { uint32_t h[4]; uint64_t len; unsigned char buf[64]; size_t n; } md5_t;

static const uint32_t md5_k[64] = {
    0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
    0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
    0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
    0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
    0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
    0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
    0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
    0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391
};
static const int md5_r[64] = {
    7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
    5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
    4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
    6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
};

static uint32_t rol32(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

static void md5_block(md5_t *c, const unsigned char *p) {
    uint32_t m[16];
    for (int i = 0; i < 16; i++)
        m[i] = (uint32_t)p[i*4] | ((uint32_t)p[i*4+1] << 8) | ((uint32_t)p[i*4+2] << 16) | ((uint32_t)p[i*4+3] << 24);
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f; int g;
        if (i < 16) { f = (b & cc) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & cc); g = (5*i + 1) & 15; }
        else if (i < 48) { f = b ^ cc ^ d; g = (3*i + 5) & 15; }
        else { f = cc ^ (b | ~d); g = (7*i) & 15; }
        uint32_t tmp = d;
        d = cc;
        cc = b;
        b = b + rol32(a + f + md5_k[i] + m[g], md5_r[i]);
        a = tmp;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
}

static void md5_init(md5_t *c) {
    c->h[0] = 0x67452301; c->h[1] = 0xefcdab89; c->h[2] = 0x98badcfe; c->h[3] = 0x10325476;
    c->len = 0; c->n = 0;
}

static void md5_update(md5_t *c, const void *data, size_t len) {
    const unsigned char *p = data;
    c->len += len;
    while (len) {
        size_t take = 64 - c->n;
        if (take > len) take = len;
        memcpy(c->buf + c->n, p, take);
        c->n += take; p += take; len -= take;
        if (c->n == 64) { md5_block(c, c->buf); c->n = 0; }
    }
}

static void md5_final(md5_t *c, unsigned char out[16]) {
    uint64_t bits = c->len * 8;
    unsigned char pad[72];
    size_t pn = 0;
    pad[pn++] = 0x80;
    size_t rem = (c->n + 1) % 64;
    size_t zero = (rem <= 56) ? (56 - rem) : (120 - rem);
    memset(pad + pn, 0, zero); pn += zero;
    for (int i = 0; i < 8; i++) pad[pn++] = (unsigned char)((bits >> (8*i)) & 0xff);
    md5_update(c, pad, pn);
    for (int i = 0; i < 4; i++) {
        out[i*4]   = (unsigned char)(c->h[i] & 0xff);
        out[i*4+1] = (unsigned char)((c->h[i] >> 8) & 0xff);
        out[i*4+2] = (unsigned char)((c->h[i] >> 16) & 0xff);
        out[i*4+3] = (unsigned char)((c->h[i] >> 24) & 0xff);
    }
}

static const char b64_crypt[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

static void to64(char *out, uint32_t v, int n) {
    while (n--) { *out++ = b64_crypt[v & 0x3f]; v >>= 6; }
}

/* md5-crypt: hash вида $1$<salt>$<22 символа> (как в /etc/passwd этих очков) */
static void md5crypt(const char *pass, const char *salt8, char out[35]) {
    char salt[9];
    size_t sl = strlen(salt8) > 8 ? 8 : strlen(salt8);
    memcpy(salt, salt8, sl); salt[sl] = 0;

    md5_t ctx, alt;
    md5_init(&ctx);
    md5_update(&ctx, pass, strlen(pass));
    md5_update(&ctx, "$1$", 3);
    md5_update(&ctx, salt, sl);

    md5_init(&alt);
    md5_update(&alt, pass, strlen(pass));
    md5_update(&alt, salt, sl);
    md5_update(&alt, pass, strlen(pass));
    unsigned char ad[16];
    md5_final(&alt, ad);

    /* столько байт MD5(pw,salt,pw), сколько байт в пароле (кусками по 16) */
    size_t plen = strlen(pass);
    for (size_t pl = plen; pl > 0; pl = (pl > 16 ? pl - 16 : 0))
        md5_update(&ctx, ad, pl > 16 ? 16 : pl);

    /* "then something really weird": по нулевому байту на каждый установленный бит длины,
     * иначе первый байт пароля (так в оригинале crypt-md5.c, final к этому месту обнулён) */
    unsigned char zero[16];
    memset(zero, 0, sizeof zero);
    for (size_t i = plen; i; i >>= 1)
        md5_update(&ctx, (i & 1) ? (const void *)zero : (const void *)pass, 1);
    unsigned char cur[16];
    md5_final(&ctx, cur);

    for (int i = 0; i < 1000; i++) {
        md5_t c2;
        md5_init(&c2);
        if (i & 1) md5_update(&c2, pass, strlen(pass)); else md5_update(&c2, cur, 16);
        if (i % 3) md5_update(&c2, salt, sl);
        if (i % 7) md5_update(&c2, pass, strlen(pass));
        if (i & 1) md5_update(&c2, cur, 16); else md5_update(&c2, pass, strlen(pass));
        md5_final(&c2, cur);
    }

    uint32_t l;
    char *o = out;
    l = ((uint32_t)cur[0] << 16) | ((uint32_t)cur[6] << 8) | cur[12]; to64(o, l, 4); o += 4;
    l = ((uint32_t)cur[1] << 16) | ((uint32_t)cur[7] << 8) | cur[13]; to64(o, l, 4); o += 4;
    l = ((uint32_t)cur[2] << 16) | ((uint32_t)cur[8] << 8) | cur[14]; to64(o, l, 4); o += 4;
    l = ((uint32_t)cur[3] << 16) | ((uint32_t)cur[9] << 8) | cur[15]; to64(o, l, 4); o += 4;
    l = ((uint32_t)cur[4] << 16) | ((uint32_t)cur[10] << 8) | cur[5]; to64(o, l, 4); o += 4;
    l = (uint32_t)cur[11]; to64(o, l, 2); o += 2;
    *o = 0;
}


static int write_all(int fd, const void *buf, size_t len);
static void send_json(int fd, int code, const char *json);

/* --------------------------------------------------------- пароль портала
 * Пароль задаётся при первом входе и лежит на очках в /usrdata/opt/var/portal.pass
 * в виде md5-crypt ($1$salt$hash) — plaintext на диск не пишется. Забыли?
 * Заходим по telnet (root + его пароль) и удаляем файл: следующий вход снова
 * попросит задать пароль. */

static char g_pwfile[PATH_MAX] = "/usrdata/opt/var/portal.pass";
static char g_hash[256] = "";       /* $1$salt$hash или пусто */
static int  g_auth = 0;             /* 1 = пароль задан и спрашивается */
static char g_ok_auth[512] = "";    /* кэш последнего верного заголовка */
static char g_token[64] = "";       /* bearer для /file (видео в новой вкладке) */
static time_t g_pw_mtime = 0;

static int b64val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static size_t b64_decode(const char *in, char *out, size_t cap) {
    uint32_t acc = 0;
    int bits = 0;
    size_t o = 0;
    for (; *in && *in != '='; in++) {
        int v = b64val((unsigned char)*in);
        if (v < 0) continue;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o + 1 < cap) out[o++] = (char)((acc >> bits) & 0xff);
        }
    }
    out[o] = 0;
    return o;
}

static void token_from_hash(void) {
    g_token[0] = 0;
    if (!g_hash[0]) return;
    unsigned char d[16];
    md5_t c;
    md5_init(&c);
    md5_update(&c, g_hash, strlen(g_hash));
    md5_final(&c, d);
    for (int i = 0; i < 12; i++) snprintf(g_token + i * 2, 3, "%02x", d[i]);
}

static void auth_load(void) {
    g_auth = 0;
    g_hash[0] = 0;
    FILE *f = fopen(g_pwfile, "r");
    if (f) {
        char line[300] = {0};
        if (fgets(line, sizeof line, f)) {
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl = 0;
            snprintf(g_hash, sizeof g_hash, "%s", line);
        }
        fclose(f);
    }
    if (strncmp(g_hash, "$1$", 3) != 0) g_hash[0] = 0;
    g_auth = g_hash[0] ? 1 : 0;
    struct stat st;
    g_pw_mtime = (stat(g_pwfile, &st) == 0) ? st.st_mtime : 0;
    token_from_hash();
    logf_("auth: %s (%s)", g_auth ? "пароль задан" : "первый вход: пароль не задан", g_pwfile);
}

static void auth_refresh(void) {
    struct stat st;
    time_t mt = (stat(g_pwfile, &st) == 0) ? st.st_mtime : 0;
    if (mt != g_pw_mtime) auth_load();
}

static int passwd_save(const char *pw) {
    char salt[9];
    static const char al[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    int fd = open("/dev/urandom", O_RDONLY);
    unsigned char raw[8];
    if (fd >= 0) {
        ssize_t got = read(fd, raw, sizeof raw);
        close(fd);
        if (got != (ssize_t)sizeof raw) memset(raw, 0x5a, sizeof raw);
    } else {
        memset(raw, 0x33, sizeof raw);
    }
    for (int i = 0; i < 8; i++) salt[i] = al[raw[i] % (sizeof al - 1)];
    salt[8] = 0;

    char calc[35];
    md5crypt(pw, salt, calc);
    char hash[64];
    snprintf(hash, sizeof hash, "$1$%s$%s", salt, calc);

    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_pwfile);
    int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out < 0) return -1;
    char line[80];
    int n = snprintf(line, sizeof line, "%s\n", hash);
    int ok = write_all(out, line, (size_t)n) == 0;
    fsync(out);
    close(out);
    if (!ok || rename(tmp, g_pwfile) != 0) { unlink(tmp); return -1; }
    snprintf(g_hash, sizeof g_hash, "%s", hash);
    g_auth = 1;
    g_ok_auth[0] = 0;
    token_from_hash();
    return 0;
}

static int passwd_check(const char *pass) {
    if (strncmp(g_hash, "$1$", 3) != 0) return 0;
    const char *salt = g_hash + 3;
    const char *dollar = strchr(salt, '$');
    if (!dollar) return 0;
    char salt8[9];
    size_t sl = (size_t)(dollar - salt);
    if (sl > 8) sl = 8;
    memcpy(salt8, salt, sl);
    salt8[sl] = 0;
    char calc[35];
    md5crypt(pass, salt8, calc);
    return strcmp(calc, dollar + 1) == 0;
}

static int auth_check(const char *header) {
    if (!g_auth) return 1;
    if (!header || strncmp(header, "Basic ", 6)) return 0;
    if (g_ok_auth[0] && !strcmp(header, g_ok_auth)) return 1;
    char dec[256];
    if (b64_decode(header + 6, dec, sizeof dec) == 0) return 0;
    char *colon = strchr(dec, ':');
    if (!colon) return 0;
    *colon = 0;
    if (strcmp(dec, "xreal")) return 0;       /* имя пользователя фиксированное */
    if (!passwd_check(colon + 1)) return 0;
    snprintf(g_ok_auth, sizeof g_ok_auth, "%s", header);
    return 1;
}

/* первый вход: принимаем новый пароль, пока он не задан */
static void api_setup(int fd, const char *pre, size_t prelen, long long clen) {
    if (g_auth) { send_json(fd, 403, "{\"ok\":0,\"error\":\"already set\"}"); return; }
    char pw[128];
    size_t n = 0;
    if (prelen) { n = prelen < sizeof pw - 1 ? prelen : sizeof pw - 1; memcpy(pw, pre, n); }
    long long got = (long long)n;
    while (got < clen && n + 1 < sizeof pw) {
        ssize_t r = read(fd, pw + n, (size_t)(clen - got));
        if (r <= 0) break;
        n += (size_t)r;
        got += r;
    }
    pw[n] = 0;
    while (n && (pw[n - 1] == '\n' || pw[n - 1] == '\r')) pw[--n] = 0;
    if (n < 4) { send_json(fd, 400, "{\"ok\":0,\"error\":\"too short\"}"); return; }
    if (passwd_save(pw) != 0) { send_json(fd, 500, "{\"ok\":0,\"error\":\"write\"}"); return; }
    logf_("auth: пароль задан при первом входе");
    send_json(fd, 200, "{\"ok\":1}");
}

/* смена пароля: только при уже пройденной аутентификации */
static void api_passwd(int fd, const char *pre, size_t prelen, long long clen) {
    char pw[128];
    size_t n = 0;
    if (prelen) { n = prelen < sizeof pw - 1 ? prelen : sizeof pw - 1; memcpy(pw, pre, n); }
    long long got = (long long)n;
    while (got < clen && n + 1 < sizeof pw) {
        ssize_t r = read(fd, pw + n, (size_t)(clen - got));
        if (r <= 0) break;
        n += (size_t)r;
        got += r;
    }
    pw[n] = 0;
    while (n && (pw[n - 1] == '\n' || pw[n - 1] == '\r')) pw[--n] = 0;
    if (n < 4) { send_json(fd, 400, "{\"ok\":0,\"error\":\"too short\"}"); return; }
    if (passwd_save(pw) != 0) { send_json(fd, 500, "{\"ok\":0,\"error\":\"write\"}"); return; }
    send_json(fd, 200, "{\"ok\":1}");
}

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

/* The root must be its own mounted file system before anything is written: /media_data
 * unmounted is an empty folder on the 248 MB root file system of the glasses. */
static int root_mounted(void) {
    struct stat a, b;
    char parent[PATH_MAX];
    snprintf(parent, sizeof parent, "%s/..", g_root);
    return stat(g_root, &a) == 0 && stat(parent, &b) == 0 && a.st_dev != b.st_dev;
}
static int refuse_unmounted(int fd);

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
    char method[16];   /* WebDAV: PROPFIND/PROPPATCH/UNLOCK - до 9 символов */
    const char *auth;   /* значение заголовка Authorization (Basic ...) */
    const char *cookie; /* значение заголовка Cookie (для iframe файлового менеджера) */
    int is_browser;     /* браузер шлёт Sec-Fetch-* / Referer, WebDAV-клиент - нет */
    char path[PATH_MAX];
    char query[2048];
    long long clen;
    const char *range;
    int expect100;
    size_t hdr_off;      /* заголовки начинаются здесь (после строки запроса) */
    size_t hdr_end;      /* здесь кончаются заголовки (тело не трогаем) */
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
            r->hdr_end = hlen - 4;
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
    if (sscanf(line, "%15s %4095s", r->method, r->path) != 2) return -1;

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
        } else if (!strncasecmp(l, "Sec-Fetch-", 10) || !strncasecmp(l, "Referer:", 8)) {
            r->is_browser = 1;
        } else if (!strncasecmp(l, "Cookie:", 7)) {
            char *p = l + 7;
            while (*p == ' ') p++;
            r->cookie = p;
        } else if (!strncasecmp(l, "Authorization:", 14)) {
            char *p = l + 14;
            while (*p == ' ') p++;
            r->auth = p;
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
    if (refuse_unmounted(fd)) return;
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

/* ------------------------------------------------------------ настройки очков
 * /api/conf?f=<имя> - чтение (GET) и запись (POST, тело = весь файл) конфигов очков
 * по белому списку. Файловые ручки выше привязаны к корню /media_data, а настройки
 * лежат в /usrdata, поэтому отдельная ручка: только эти файлы и ничего другого.
 * Запись атомарная (tmp + fsync + rename + sync): очки выключаются выдёргиванием кабеля. */
static const struct { const char *name, *path; } k_confs[] = {
    {"launcher", "/usrdata/xreal_launcher.conf"},
    {"glasses", "/usrdata/opt/var/glasses.conf"},
    {"airmouse", "/usrdata/opt/var/airmouse.conf"},
    {"dictation", "/usrdata/opt/var/dictation.conf"},
    {"portal", "/usrdata/opt/var/portal.conf"},
    {"files", "/usrdata/opt/var/files.conf"},
    {"cpufreq", "/usrdata/opt/cpufreq.conf"},
    {"youtube", "/usrdata/opt/var/youtube.conf"},
    {"torsher", "/usrdata/opt/var/torsher.conf"},
    {"nfs", "/usrdata/opt/var/nfs.conf"},
    {"iptv", "/usrdata/opt/var/iptv.conf"},
    {"plex", "/usrdata/opt/var/plex.conf"},
    {"ilook", "/media_data/ilook.txt"},          /* на общей памяти: файл правят и с компьютера */
    {"vocsc", "/usrdata/opt/var/vocsc"},
};
#define CONF_MAX (64 * 1024)

static const char *conf_path(const char *name) {
    for (size_t i = 0; i < sizeof k_confs / sizeof k_confs[0]; i++)
        if (!strcmp(k_confs[i].name, name)) return k_confs[i].path;
    return NULL;
}

static void api_conf(int fd, const char *name, int post, const char *pre, size_t prelen, long long clen) {
    const char *path = conf_path(name);
    if (!path) { send_status(fd, 404, "Not Found", NULL, "unknown conf", 12); return; }
    if (!post) {
        int f = open(path, O_RDONLY);
        if (f < 0) { send_status(fd, 200, "OK", "text/plain; charset=utf-8", "", 0); return; }   /* ещё нет - пусто */
        char *buf = malloc(CONF_MAX + 1);
        if (!buf) { close(f); send_status(fd, 500, "Internal", NULL, "oom", 3); return; }
        size_t got = 0;
        for (;;) {
            ssize_t n = read(f, buf + got, CONF_MAX - got);
            if (n <= 0) break;
            got += (size_t)n;
            if (got >= CONF_MAX) break;
        }
        close(f);
        send_status(fd, 200, "OK", "text/plain; charset=utf-8", buf, got);
        free(buf);
        return;
    }
    if (clen < 0 || clen > CONF_MAX) { send_status(fd, 413, "Too Large", NULL, "too large", 9); return; }
    struct stat media, root;
    if (!strncmp(path, "/media_data/", 12) &&
        (stat("/media_data", &media) != 0 || stat("/", &root) != 0 || media.st_dev == root.st_dev)) {
        send_json(fd, 507, "{\"ok\":0,\"error\":\"storage not mounted\"}");
        return;
    }
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s.portal-new", path);
    int f = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f < 0) { send_status(fd, 403, "Forbidden", NULL, "open", 4); return; }
    long long got = consume_body(fd, pre, prelen, clen, f);
    int ok = got == clen && fsync(f) == 0;
    close(f);
    if (ok) ok = rename(tmp, path) == 0;
    if (!ok) unlink(tmp);
    sync();
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":1}" : "{\"ok\":0}");
}

static void api_put(int fd, const char *rel, const char *pre, size_t prelen, long long clen) {
    if (clen <= 0) { send_status(fd, 400, "Bad Request", NULL, "no length", 9); return; }
    if (refuse_unmounted(fd)) return;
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
    if (refuse_unmounted(fd)) return;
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
    if (refuse_unmounted(fd)) return;
    char p[PATH_MAX];
    build_path(rel, p, sizeof p);
    int rc = rm_rf(p);
    send_json(fd, rc == 0 ? 200 : 500, rc == 0 ? "{\"ok\":1}" : "{\"ok\":0}");
}

static void api_mv(int fd, const char *rel, const char *to) {
    if (refuse_unmounted(fd)) return;
    char p[PATH_MAX], q[PATH_MAX];
    build_path(rel, p, sizeof p);
    build_path(to, q, sizeof q);
    int rc = rename(p, q);
    send_json(fd, rc == 0 ? 200 : 500, rc == 0 ? "{\"ok\":1}" : "{\"ok\":0}");
}


static int refuse_unmounted(int fd) {
    if (root_mounted()) return 0;
    send_json(fd, 507, "{\"ok\":0,\"error\":\"storage not mounted\"}");
    return 1;
}

/* занят ли порт (для статуса: портал и telnet живут в одном файле состояния) */
static int port_listening(int port) {
    FILE *f = fopen("/proc/net/tcp", "r");
    if (!f) return 0;
    char line[512], want[16];
    snprintf(want, sizeof want, ":%04X", port);
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        char local[64], rem[64], st[8];
        int sl, tx, rx, tr, tm, retr, uid, to, inode;
        if (sscanf(line, " %d: %63s %63s %7s %x:%x %x:%x %x %d %d %d",
                   &sl, local, rem, st, &tx, &rx, &tr, &tm, &retr, &uid, &to, &inode) < 4) continue;
        if (strstr(local, want) && !strcmp(st, "0A")) { found = 1; break; }
    }
    fclose(f);
    return found;
}

static void spawn_detached(const char *cmd) {
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, STDIN_FILENO); dup2(nul, STDOUT_FILENO); dup2(nul, STDERR_FILENO); }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    if (pid > 0) { int st; waitpid(pid, &st, 0); }
}

/* кнопка "включить отладку навсегда": пишет/убирает init.d-скрипт на очках */
static void api_debug(int fd, int on) {
    if (on < 0) { send_json(fd, 400, "{\"ok\":0}"); return; }
    char cmd[256];
    snprintf(cmd, sizeof cmd, "sleep 1; sh /usrdata/opt/bin/files.sh --boot %s", on ? "on" : "off");
    spawn_detached(cmd);
    char b[64];
    snprintf(b, sizeof b, "{\"ok\":1,\"debug\":%d}", on);
    send_json(fd, 200, b);
}

/* Выдаёт cookie с токеном: iframe файлового менеджера не может прислать
 * заголовок Authorization, а cookie браузер подставит сам. */
static void api_login_cookie(int fd) {
    if (!g_auth || !g_token[0]) {
        sendf(fd, "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
    sendf(fd, "HTTP/1.1 204 No Content\r\nSet-Cookie: xp=%s; Path=/; HttpOnly; SameSite=Lax\r\n"
              "Cache-Control: no-store\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
          g_token);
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
    used += (size_t)snprintf(js + used, sizeof js - used, "\"root\":\"%s\",\"port\":%d,", esc, g_port);
    used += (size_t)snprintf(js + used, sizeof js - used,
                             "\"auth\":%d,\"setup\":%d,\"token\":\"%s\",\"debug\":%d,\"telnet\":%d}",
                             g_auth, g_auth ? 0 : 1, g_token,
                             access("/etc/services/webportal", F_OK) == 0,
                             port_listening(2223));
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


/* ------------------------------------------------- прокси к файловому менеджеру */

/* Проверяет cookie xp=<token> - так iframe файлового менеджера авторизуется без
 * заголовка Authorization, который браузер в iframe не подставит. */
static int cookie_ok(const char *ck) {
    if (!ck || !g_auth || !g_token[0]) return 0;
    const char *p = ck;
    while (p && *p) {
        while (*p == ' ' || *p == ';') p++;
        if (!strncmp(p, "xp=", 3)) {
            const char *v = p + 3, *end = v;
            while (*end && *end != ';' && *end != ' ') end++;
            return (size_t)(end - v) == strlen(g_token) && !strncmp(v, g_token, (size_t)(end - v));
        }
        const char *semi = strchr(p, ';');
        if (!semi) break;
        p = semi + 1;
    }
    return 0;
}

static int connect_local(int port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(0x7f000001);
    if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) { close(s); return -1; }
    return s;
}

/* Отдаёт префикс /fm в dufs на localhost. Заголовки переписываем (без Authorization,
 * Host, Connection), тело тянем потоком, ответ отдаём как есть. */
static void proxy_fm(int cfd, struct req *r, const char *pre, size_t prelen) {
    int ufd = connect_local(g_fm_port);
    if (ufd < 0) {
        const char *b = "файловый менеджер не запущен";
        sendf(cfd, "HTTP/1.1 502 Bad Gateway\r\nContent-Type: text/plain; charset=utf-8\r\n"
                   "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(b), b);
        return;
    }
    char head[8192];
    size_t n = 0;
    n += (size_t)snprintf(head + n, sizeof head - n, "%s %s%s%s HTTP/1.1\r\n",
                          r->method, r->path, r->query[0] ? "?" : "", r->query);
    /* parse_headers уже разбил блок на строки, заменив \r на \0: идём по
     * заголовкам вручную, иначе переносится только первый */
    for (char *hp = r->hdr + r->hdr_off; hp < r->hdr + r->hdr_end;) {
        char *l = hp;
        hp += strlen(l) + 1;
        while (hp < r->hdr + r->hdr_end && (*hp == '\n' || *hp == '\r')) hp++;
        if (!strncasecmp(l, "Host:", 5) || !strncasecmp(l, "Authorization:", 14) ||
            !strncasecmp(l, "Cookie:", 7) || !strncasecmp(l, "Connection:", 11) ||
            !strncasecmp(l, "Expect:", 7) || !strncasecmp(l, "Keep-Alive:", 11)) continue;
        int k;
        /* WebDAV MOVE/COPY: dufs сверяет Destination со своим адресом, поэтому
         * подменяем схему и хост на localhost:порт dufs, путь оставляем как есть */
        if (!strncasecmp(l, "Destination:", 12)) {
            char *v = l + 12;
            while (*v == ' ') v++;
            char *slashes = strstr(v, "://");
            char *path = slashes ? strchr(slashes + 3, '/') : v;
            if (!path) path = "/";
            k = snprintf(head + n, sizeof head - n, "Destination: http://127.0.0.1:%d%s\r\n",
                         g_fm_port, path);
        } else {
            k = snprintf(head + n, sizeof head - n, "%s\r\n", l);
        }
        if (k < 0 || (size_t)k >= sizeof head - n) break;
        n += (size_t)k;
    }
    n += (size_t)snprintf(head + n, sizeof head - n,
                          "Host: 127.0.0.1:%d\r\nConnection: close\r\n\r\n", g_fm_port);
    if (write_all(ufd, head, n) < 0) { close(ufd); return; }

    long long sent = 0;
    char buf[65536];
    if (prelen && r->clen > 0) {
        size_t k = (size_t)r->clen < prelen ? (size_t)r->clen : prelen;
        if (write_all(ufd, pre, k) < 0) { close(ufd); return; }
        sent = (long long)k;
    }
    while (sent < r->clen) {
        size_t want = sizeof buf;
        if ((long long)want > r->clen - sent) want = (size_t)(r->clen - sent);
        ssize_t k = read(cfd, buf, want);
        if (k <= 0) break;
        if (write_all(ufd, buf, (size_t)k) < 0) break;
        sent += k;
    }
    for (;;) {
        ssize_t k = read(ufd, buf, sizeof buf);
        if (k <= 0) break;
        if (write_all(cfd, buf, (size_t)k) < 0) break;
    }
    close(ufd);
}

static void handle(int fd, const char *peer) {
    auth_refresh();
    struct req r;
    char pre[HDR_MAX];
    size_t prelen = 0;
    memset(&r, 0, sizeof r);
    if (read_request(fd, &r, pre, &prelen) != 0) return;
    parse_headers(&r);

    if (g_verbose) logf_("%s %s %s (%lld)", peer, r.method, r.path, r.clen);
    if (r.expect100) write_all(fd, "HTTP/1.1 100 Continue\r\n\r\n", 25);

    /* сама страница отдаётся всегда: иначе браузер не покажет форму входа */
    int open_path = (!strcmp(r.path, "/") || !strcmp(r.path, "/index.html"));
    if (!g_auth && (!strcmp(r.path, "/api/sys") || !strcmp(r.path, "/api/setup"))) open_path = 1;
    int token_ok = 0;
    if (g_auth && g_token[0]) {
        char tk[64];
        qparam(r.query, "t", tk, sizeof tk);
        token_ok = tk[0] && !strcmp(tk, g_token);
    }
    int cookie = cookie_ok(r.cookie);
    if (!open_path && !token_ok && !cookie && (!g_auth || !auth_check(r.auth))) {
        const char *body = "нужен пароль";
        char page[512];
        /* WebDAV-клиенты (Finder, Solid Explorer, rclone) без заголовка
         * WWW-Authenticate не понимают, что нужен пароль, и показывают "Отказ".
         * Браузеру его не даём: он показал бы свой модальный запрос и повесил
         * fetch, а форму входа рисуем мы сами. OPTIONS/PROPFIND/PUT и прочие
         * не-GET методы шлют только WebDAV-клиенты. */
        if (!r.is_browser) {
            sendf(fd, "HTTP/1.1 401 Unauthorized\r\nWWW-Authenticate: Basic realm=\"XREAL\"\r\n"
                      "Content-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        /* для менеджера файлов отдаём страницу-подсказку: в новой вкладке
         * cookie может ещё не быть, и голый текст сбивает с толку */
        if (!strncmp(r.path, "/fm", 3)) {
            snprintf(page, sizeof page,
                     "<!doctype html><meta charset=utf-8><title>XREAL</title>"
                     "<body style='font:16px system-ui;background:#0e1116;color:#dfe6ee;padding:24px'>"
                     "<p>Нужен пароль портала.</p><p><a style='color:#8fc7ff' href='/'>Открыть портал и войти</a></p>");
            sendf(fd, "HTTP/1.1 401 Unauthorized\r\nContent-Type: text/html; charset=utf-8\r\n"
                      "Content-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n%s",
                  strlen(page), page);
            return;
        }
        sendf(fd, "HTTP/1.1 401 Unauthorized\r\n"
                  "Content-Type: text/plain; charset=utf-8\r\nContent-Length: %zu\r\n"
                  "Cache-Control: no-store\r\nConnection: close\r\n\r\n%s",
              strlen(body), body);
        return;
    }

    char p[PATH_MAX], to[PATH_MAX];
    if (!strcmp(r.path, "/") || !strcmp(r.path, "/index.html")) { serve_ui(fd); return; }
    if (!strncmp(r.path, "/fm", 3)) { proxy_fm(fd, &r, pre, prelen); return; }
    if (!strcmp(r.path, "/api/ls")) { qparam(r.query, "p", p, sizeof p); if (!path_ok(p)) snprintf(p, sizeof p, "/"); api_ls(fd, p); return; }
    if (!strcmp(r.path, "/api/cat")) { qparam(r.query, "p", p, sizeof p); if (!path_ok(p)) { send_status(fd, 400, "Bad Request", NULL, "path", 4); return; } api_cat(fd, p); return; }
    if (!strcmp(r.path, "/api/setup")) { api_setup(fd, pre, prelen, r.clen); return; }
    if (!strcmp(r.path, "/api/passwd")) { api_passwd(fd, pre, prelen, r.clen); return; }
    if (!strcmp(r.path, "/api/sys")) { api_sys(fd); return; }
    if (!strcmp(r.path, "/api/login-cookie")) { api_login_cookie(fd); return; }
    if (!strcmp(r.path, "/api/actions")) { api_actions(fd); return; }
    if (!strcmp(r.path, "/api/debug")) {
        char v[8];
        qparam(r.query, "on", v, sizeof v);
        api_debug(fd, v[0] == '1' ? 1 : (v[0] == '0' ? 0 : -1));
        return;
    }
    if (!strcmp(r.path, "/file")) {
        qparam(r.query, "p", p, sizeof p); if (!path_ok(p)) { send_status(fd, 400, "Bad Request", NULL, "path", 4); return; } serve_file(fd, p, r.range); return; }
    if (!strcmp(r.path, "/api/conf")) {
        char nm[32] = "";
        qparam(r.query, "f", nm, sizeof nm);
        api_conf(fd, nm, r.clen > 0 || !strcmp(r.method, "POST"), pre, prelen, r.clen);
        return;
    }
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
        else if (!strcmp(argv[i], "--fm-port") && i + 1 < argc) g_fm_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--root") && i + 1 < argc) snprintf(g_root, sizeof g_root, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--ui") && i + 1 < argc) snprintf(g_ui, sizeof g_ui, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--actions") && i + 1 < argc) snprintf(g_actions, sizeof g_actions, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--verbose")) g_verbose = 1;
        else if (!strcmp(argv[i], "--pwfile") && i + 1 < argc) snprintf(g_pwfile, sizeof g_pwfile, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--verify") && i + 1 < argc) {
            const char *pass = argv[++i];
            auth_load();
            if (!g_auth) { printf("NO_PASS\n"); return 3; }
            int ok = passwd_check(pass);
            printf("%s\n", ok ? "OK" : "DENY");
            return ok ? 0 : 1;
        }
        else if (!strcmp(argv[i], "--setpass") && i + 1 < argc) {
            auth_load();
            if (passwd_save(argv[++i]) != 0) { fprintf(stderr, "cannot write %s\n", g_pwfile); return 1; }
            printf("OK\n");
            return 0;
        }
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(); return 0; }
        else { usage(); return 2; }
    }

    auth_load();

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