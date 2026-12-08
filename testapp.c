/*
 * testapp.c - classroom multiple-choice test CGI for Apache + SQLite
 *
 * Student pages (under the URL Apache maps to this program, e.g. /test):
 *   GET  /test           sign in with a 4-character session code + first/last name
 *   POST /test/start     create a new attempt, or resume an unsubmitted one
 *   GET  /test/take      the test: question order and answer order shuffled per student
 *   POST /test/save      autosave one answer (called by app.js)
 *   POST /test/submit    grade, lock the attempt, show the score
 * Teacher pages:
 *   /test/admin          sessions, scores (sorted by last name), CSV upload
 *
 * Command line (run on the server, not through Apache):
 *   testapp.cgi set-password            set the teacher admin password
 *   testapp.cgi import "Name" FILE.csv  load a question CSV
 *
 * CSV: column A = correct answer, B = question, C..E = wrong answers.
 * A header row whose column B starts with "Question" is skipped.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <crypt.h>
#include <errno.h>
#include <libgen.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <sqlite3.h>

#ifndef DEFAULT_DB
#define DEFAULT_DB "/var/lib/testapp/testapp.db"
#endif
#define APP_NAME        "Class Test"
#define MAX_BODY        (4L * 1024 * 1024)
#define ADMIN_TTL       (12 * 3600)
#define STUDENT_TTL     (8 * 3600)
#define MAX_NAME_BYTES  80
#define MAX_LABEL_BYTES 60
#define MAX_TEXT_BYTES  4000
#define MAX_OPTS        4
#define CODE_LEN        4
static const char CODE_ALPHABET[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";

static sqlite3 *db;
static const char *dbpath = DEFAULT_DB;
static const char *base = "";
static int cgi_mode = 0;
static int is_https = 0;
static int wide_main = 0; /* full-width layout (live grid) */
static char admin_csrf[65];

#define NORETURN __attribute__((noreturn))

/* ------------------------------------------------------------------ */
/* string buffer                                                       */
/* ------------------------------------------------------------------ */
typedef struct { char *p; size_t n, cap; } sb;

static void die(const char *msg) NORETURN;

static void sb_grow(sb *b, size_t add)
{
    if (b->p && b->n + add + 1 <= b->cap) return;
    size_t c = b->cap ? b->cap : 256;
    while (c < b->n + add + 1) c *= 2;
    char *q = realloc(b->p, c);
    if (!q) die("out of memory");
    b->p = q;
    b->cap = c;
}
static void sb_putn(sb *b, const char *s, size_t n)
{
    sb_grow(b, n);
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}
static void sb_puts(sb *b, const char *s) { if (s) sb_putn(b, s, strlen(s)); }
static void sb_vprintf(sb *b, const char *fmt, va_list ap) __attribute__((format(printf, 2, 0)));
static void sb_vprintf(sb *b, const char *fmt, va_list ap)
{
    va_list ap2;
    va_copy(ap2, ap);
    int k = vsnprintf(NULL, 0, fmt, ap);
    if (k > 0) {
        sb_grow(b, (size_t)k);
        vsnprintf(b->p + b->n, (size_t)k + 1, fmt, ap2);
        b->n += (size_t)k;
    }
    va_end(ap2);
}
static void sb_printf(sb *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_printf(sb *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    sb_vprintf(b, fmt, ap);
    va_end(ap);
}
/* HTML-escape text for element content and quoted attributes */
static void sb_html(sb *b, const char *s)
{
    for (; s && *s; s++) {
        switch (*s) {
        case '&': sb_puts(b, "&amp;"); break;
        case '<': sb_puts(b, "&lt;"); break;
        case '>': sb_puts(b, "&gt;"); break;
        case '"': sb_puts(b, "&quot;"); break;
        case '\'': sb_puts(b, "&#39;"); break;
        default: sb_putn(b, s, 1);
        }
    }
}
static char *sb_take(sb *b)
{
    char *p = b->p ? b->p : strdup("");
    if (!p) die("out of memory");
    b->p = NULL;
    b->n = b->cap = 0;
    return p;
}
static char *xstrdup(const char *s)
{
    char *p = strdup(s ? s : "");
    if (!p) die("out of memory");
    return p;
}

/* ------------------------------------------------------------------ */
/* output                                                              */
/* ------------------------------------------------------------------ */
static sb xhdr; /* extra response headers */

static void die(const char *msg)
{
    fprintf(stderr, "testapp: %s\n", msg);
    if (cgi_mode) {
        printf("Status: 500 Internal Server Error\r\nContent-Type: text/plain; charset=utf-8\r\n"
               "Cache-Control: no-store\r\n\r\nServer error. Ask your teacher for help.\n");
        fflush(stdout);
        exit(0);
    }
    exit(1);
}

static void add_header(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void add_header(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    sb_vprintf(&xhdr, fmt, ap);
    va_end(ap);
    sb_puts(&xhdr, "\r\n");
}

static const char *status_text(int s)
{
    switch (s) {
    case 200: return "OK";
    case 204: return "No Content";
    case 303: return "See Other";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    default: return "Internal Server Error";
    }
}

static void send_raw(int status, const char *ctype, const char *body, size_t len) NORETURN;
static void send_raw(int status, const char *ctype, const char *body, size_t len)
{
    printf("Status: %d %s\r\n", status, status_text(status));
    if (ctype) printf("Content-Type: %s\r\n", ctype);
    fputs("Cache-Control: no-store\r\n"
          "X-Content-Type-Options: nosniff\r\n"
          "X-Frame-Options: DENY\r\n"
          "Referrer-Policy: no-referrer\r\n"
          "Content-Security-Policy: default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
          "img-src 'self' data:; form-action 'self'; frame-ancestors 'none'; base-uri 'none'\r\n",
          stdout);
    if (xhdr.n) fwrite(xhdr.p, 1, xhdr.n, stdout);
    fputs("\r\n", stdout);
    if (body && len) fwrite(body, 1, len, stdout);
    fflush(stdout);
    if (db) sqlite3_close_v2(db);
    exit(0);
}
static void send_html(int status, sb *b) NORETURN;
static void send_html(int status, sb *b) { send_raw(status, "text/html; charset=utf-8", b->p, b->n); }

static void redirect_to(const char *path) NORETURN;
static void redirect_to(const char *path)
{
    add_header("Location: %s%s", base, path);
    send_raw(303, "text/plain; charset=utf-8", NULL, 0);
}

static void set_cookie(const char *name, const char *val, int maxage)
{
    add_header("Set-Cookie: %s=%s; Path=%s; HttpOnly; SameSite=Strict%s; Max-Age=%d",
               name, val, *base ? base : "/", is_https ? "; Secure" : "", maxage);
}

static char *get_cookie(const char *name)
{
    const char *c = getenv("HTTP_COOKIE");
    size_t nl = strlen(name);
    if (!c) return NULL;
    while (*c) {
        while (*c == ' ' || *c == ';') c++;
        if (!strncmp(c, name, nl) && c[nl] == '=') {
            const char *v = c + nl + 1;
            return strndup(v, strcspn(v, ";"));
        }
        c += strcspn(c, ";");
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* randomness                                                          */
/* ------------------------------------------------------------------ */
static void rand_bytes(void *buf, size_t n)
{
    unsigned char *p = buf;
    while (n > 0) {
        ssize_t k = getrandom(p, n, 0);
        if (k < 0) {
            if (errno == EINTR) continue;
            die("getrandom failed");
        }
        p += k;
        n -= (size_t)k;
    }
}
static uint32_t rand_below(uint32_t n)
{
    uint32_t x, lim = UINT32_MAX - (UINT32_MAX % n);
    do rand_bytes(&x, sizeof x); while (x >= lim);
    return x % n;
}
static void rand_hex(char *out, size_t nbytes) /* out needs 2*nbytes+1 */
{
    unsigned char b[64];
    if (nbytes > sizeof b) nbytes = sizeof b;
    rand_bytes(b, nbytes);
    for (size_t i = 0; i < nbytes; i++) sprintf(out + 2 * i, "%02x", b[i]);
    out[2 * nbytes] = 0;
}

/* ------------------------------------------------------------------ */
/* request parsing                                                     */
/* ------------------------------------------------------------------ */
typedef struct { char *k, *v; size_t vlen; } kv_t;
typedef struct { kv_t *a; int n, cap; } kvlist;

static void kv_add(kvlist *L, char *k, char *v, size_t vlen)
{
    if (L->n == L->cap) {
        int c = L->cap ? L->cap * 2 : 32;
        kv_t *a = realloc(L->a, (size_t)c * sizeof *a);
        if (!a) die("out of memory");
        L->a = a;
        L->cap = c;
    }
    L->a[L->n].k = k;
    L->a[L->n].v = v;
    L->a[L->n].vlen = vlen;
    L->n++;
}
static const char *kv_get(const kvlist *L, const char *k)
{
    for (int i = 0; i < L->n; i++)
        if (!strcmp(L->a[i].k, k)) return L->a[i].v;
    return NULL;
}
static const kv_t *kv_find(const kvlist *L, const char *k)
{
    for (int i = 0; i < L->n; i++)
        if (!strcmp(L->a[i].k, k)) return &L->a[i];
    return NULL;
}
static int hexv(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static char *url_decode(const char *s, size_t n, size_t *outlen)
{
    char *o = malloc(n + 1), *q = o;
    if (!o) die("out of memory");
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '+') *q++ = ' ';
        else if (s[i] == '%' && i + 2 < n && hexv(s[i + 1]) >= 0 && hexv(s[i + 2]) >= 0) {
            *q++ = (char)(hexv(s[i + 1]) * 16 + hexv(s[i + 2]));
            i += 2;
        } else *q++ = s[i];
    }
    *q = 0;
    if (outlen) *outlen = (size_t)(q - o);
    return o;
}
static void parse_urlenc(kvlist *L, const char *s, size_t len)
{
    const char *p = s, *end = s + len;
    if (!s) return;
    while (p < end) {
        const char *amp = memchr(p, '&', (size_t)(end - p));
        if (!amp) amp = end;
        if (amp > p) {
            const char *eq = memchr(p, '=', (size_t)(amp - p));
            const char *ke = eq ? eq : amp;
            size_t vl = 0;
            char *k = url_decode(p, (size_t)(ke - p), NULL);
            char *v = eq ? url_decode(eq + 1, (size_t)(amp - eq - 1), &vl) : xstrdup("");
            kv_add(L, k, v, vl);
        }
        p = amp + 1;
    }
}
static char *part_name(const char *hdrs)
{
    const char *p = hdrs;
    while ((p = strstr(p, "name=\"")) != NULL) {
        if (p >= hdrs + 4 && !strncasecmp(p - 4, "file", 4)) { p += 6; continue; }
        p += 6;
        const char *e = strchr(p, '"');
        if (!e) return NULL;
        return strndup(p, (size_t)(e - p));
    }
    return NULL;
}
static int parse_multipart(kvlist *L, char *body, size_t len, const char *ctype)
{
    const char *b = strstr(ctype, "boundary=");
    char bnd[201];
    size_t bl = 0;
    if (!b) return -1;
    b += 9;
    if (*b == '"') {
        b++;
        while (*b && *b != '"' && bl < 200) bnd[bl++] = *b++;
    } else {
        while (*b && *b != ';' && !isspace((unsigned char)*b) && bl < 200) bnd[bl++] = *b++;
    }
    bnd[bl] = 0;
    if (!bl) return -1;
    char delim[210], ndelim[214];
    int dl = snprintf(delim, sizeof delim, "--%s", bnd);
    int nl = snprintf(ndelim, sizeof ndelim, "\r\n--%s", bnd);
    char *end = body + len;
    char *p = memmem(body, len, delim, (size_t)dl);
    while (p) {
        p += dl;
        if (end - p >= 2 && p[0] == '-' && p[1] == '-') break;
        if (end - p >= 2 && p[0] == '\r' && p[1] == '\n') p += 2;
        else return -1;
        char *hend = memmem(p, (size_t)(end - p), "\r\n\r\n", 4);
        if (!hend) return -1;
        *hend = 0;
        char *content = hend + 4;
        char *next = memmem(content, (size_t)(end - content), ndelim, (size_t)nl);
        if (!next) return -1;
        size_t clen = (size_t)(next - content);
        char *name = part_name(p);
        if (name) {
            char *v = malloc(clen + 1);
            if (!v) die("out of memory");
            memcpy(v, content, clen);
            v[clen] = 0;
            kv_add(L, name, v, clen);
        }
        p = next + 2;
    }
    return 0;
}

static int to_long(const char *s, long *out)
{
    char *e;
    long v;
    if (!s || !*s) return 0;
    errno = 0;
    v = strtol(s, &e, 10);
    if (errno || *e) return 0;
    *out = v;
    return 1;
}

/* ------------------------------------------------------------------ */
/* database                                                            */
/* ------------------------------------------------------------------ */
static const char SCHEMA[] =
    "CREATE TABLE IF NOT EXISTS config(k TEXT PRIMARY KEY, v TEXT NOT NULL);"
    "CREATE TABLE IF NOT EXISTS admin_sessions(token TEXT PRIMARY KEY, csrf TEXT NOT NULL, expires INTEGER NOT NULL);"
    "CREATE TABLE IF NOT EXISTS tests(id INTEGER PRIMARY KEY, name TEXT NOT NULL, created INTEGER NOT NULL);"
    "CREATE TABLE IF NOT EXISTS questions(id INTEGER PRIMARY KEY,"
    " test_id INTEGER NOT NULL REFERENCES tests(id) ON DELETE CASCADE, seq INTEGER NOT NULL,"
    " prompt TEXT NOT NULL, opt0 TEXT NOT NULL, opt1 TEXT, opt2 TEXT, opt3 TEXT);"
    "CREATE INDEX IF NOT EXISTS questions_test ON questions(test_id, seq);"
    "CREATE TABLE IF NOT EXISTS sessions(id INTEGER PRIMARY KEY, code TEXT NOT NULL UNIQUE,"
    " label TEXT NOT NULL, test_id INTEGER NOT NULL REFERENCES tests(id),"
    " is_open INTEGER NOT NULL DEFAULT 1, created INTEGER NOT NULL);"
    "CREATE TABLE IF NOT EXISTS attempts(id INTEGER PRIMARY KEY,"
    " session_id INTEGER NOT NULL REFERENCES sessions(id) ON DELETE CASCADE,"
    " first TEXT NOT NULL, last TEXT NOT NULL, name_key TEXT NOT NULL, token TEXT NOT NULL UNIQUE,"
    " started INTEGER NOT NULL, submitted INTEGER, score INTEGER, total INTEGER,"
    " UNIQUE(session_id, name_key));"
    "CREATE TABLE IF NOT EXISTS answers(attempt_id INTEGER NOT NULL REFERENCES attempts(id) ON DELETE CASCADE,"
    " pos INTEGER NOT NULL, question_id INTEGER NOT NULL, perm TEXT NOT NULL, choice INTEGER,"
    " PRIMARY KEY(attempt_id, pos));";

static void exec_sql(const char *sql)
{
    char *e = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &e) != SQLITE_OK) die(e ? e : "sql error");
}
static sqlite3_stmt *prep(const char *sql)
{
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &s, NULL) != SQLITE_OK) die(sqlite3_errmsg(db));
    return s;
}
static void step_done(sqlite3_stmt *s)
{
    int rc = sqlite3_step(s);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) die(sqlite3_errmsg(db));
    sqlite3_finalize(s);
}
#define BT(s, i, v) sqlite3_bind_text((s), (i), (v), -1, SQLITE_TRANSIENT)
#define BI(s, i, v) sqlite3_bind_int64((s), (i), (sqlite3_int64)(v))
#define CI(s, i)    ((long long)sqlite3_column_int64((s), (i)))
static char *col_dup(sqlite3_stmt *s, int i)
{
    const unsigned char *t = sqlite3_column_text(s, i);
    return xstrdup(t ? (const char *)t : "");
}
static const char *col_str(sqlite3_stmt *s, int i)
{
    const unsigned char *t = sqlite3_column_text(s, i);
    return t ? (const char *)t : "";
}

static void db_open(void)
{
    const char *e = getenv("TESTAPP_DB");
    if (e && *e) dbpath = e;
    if (sqlite3_open_v2(dbpath, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK)
        die("cannot open database (check that the apache user can write its folder)");
    sqlite3_busy_timeout(db, 10000);
    exec_sql("PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA foreign_keys=ON;");
    exec_sql(SCHEMA);
}

static char *config_get(const char *k)
{
    sqlite3_stmt *s = prep("SELECT v FROM config WHERE k = ?");
    char *v = NULL;
    BT(s, 1, k);
    if (sqlite3_step(s) == SQLITE_ROW) v = col_dup(s, 0);
    sqlite3_finalize(s);
    return v;
}
static void config_set(const char *k, const char *v)
{
    sqlite3_stmt *s = prep("INSERT INTO config(k, v) VALUES (?, ?) ON CONFLICT(k) DO UPDATE SET v = excluded.v");
    BT(s, 1, k);
    BT(s, 2, v);
    step_done(s);
}

/* ------------------------------------------------------------------ */
/* text helpers                                                        */
/* ------------------------------------------------------------------ */
/* Trim, turn control chars into spaces, collapse whitespace, cap length on a UTF-8 boundary. */
static char *clean_text(const char *s, size_t maxbytes)
{
    sb o = {0};
    int pend = 0;
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 32 || c == 127 || c == ' ') { pend = 1; continue; }
        if ((c & 0xC0) != 0x80 && o.n + (size_t)(pend && o.n) + 1 > maxbytes) break;
        if (pend && o.n) sb_putn(&o, " ", 1);
        pend = 0;
        sb_putn(&o, (const char *)&c, 1);
    }
    return sb_take(&o);
}
static char *name_key(const char *first, const char *last)
{
    sb o = {0};
    sb_puts(&o, first);
    sb_putn(&o, "\x1f", 1);
    sb_puts(&o, last);
    for (size_t i = 0; i < o.n; i++) o.p[i] = (char)tolower((unsigned char)o.p[i]);
    return sb_take(&o);
}
static int norm_code(const char *in, char out[CODE_LEN + 1])
{
    size_t n = 0;
    for (; in && *in; in++) {
        unsigned char c = (unsigned char)*in;
        if (isspace(c) || c == '-') continue;
        c = (unsigned char)toupper(c);
        if (!strchr(CODE_ALPHABET, c) || n >= CODE_LEN) return 0;
        out[n++] = (char)c;
    }
    out[n] = 0;
    return n == CODE_LEN;
}
static const char *strip_qnum(const char *s)
{
    const char *p = s;
    if (!isdigit((unsigned char)*p)) return s;
    while (isdigit((unsigned char)*p)) p++;
    if ((*p == '.' || *p == ')') && p[1] == ' ') {
        p++;
        while (*p == ' ') p++;
        return *p ? p : s;
    }
    return s;
}
static const char *fmt_time(long long t, char *buf, size_t n, int iso)
{
    if (t <= 0) { snprintf(buf, n, "%s", iso ? "" : "-"); return buf; }
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    strftime(buf, n, iso ? "%Y-%m-%d %H:%M" : "%b %d, %I:%M %p", &tm);
    return buf;
}
static int pct(long long score, long long total)
{
    return total > 0 ? (int)((score * 100 + total / 2) / total) : 0;
}

/* ------------------------------------------------------------------ */
/* page chrome                                                         */
/* ------------------------------------------------------------------ */
static const char CSS[] =
    "body{font-family:system-ui,-apple-system,Segoe UI,Roboto,sans-serif;margin:0;background:#f4f5f7;color:#1d2330;font-size:17px;line-height:1.45}"
    "main{max-width:880px;margin:0 auto;padding:18px 20px 40px}"
    "h1{font-size:1.55em;margin:.3em 0 .6em}h2{font-size:1.2em;margin:1.5em 0 .5em}"
    "a{color:#1f5fbf}"
    ".card{background:#fff;border:1px solid #dde1e7;border-radius:10px;padding:16px 20px;margin:0 0 16px}"
    "label.f{display:block;font-weight:600;margin:12px 0 4px}"
    "input[type=text],input[type=password],select{font-size:1.05em;padding:9px 10px;border:1px solid #b9c0cb;border-radius:7px;width:100%;box-sizing:border-box;background:#fff}"
    "input.code{text-transform:uppercase;letter-spacing:.25em;font-family:ui-monospace,Menlo,Consolas,monospace;max-width:9em}"
    "input[type=file]{font-size:1em;margin-top:4px}"
    "button{font-size:1em;padding:9px 18px;border-radius:7px;border:1px solid #1f5fbf;background:#2a6fdb;color:#fff;cursor:pointer;margin-top:14px}"
    "button.sec{background:#fff;color:#1f5fbf}button.danger{background:#fff;color:#b3261e;border-color:#b3261e}"
    "button.small{padding:4px 10px;margin:0;font-size:.88em}"
    ".err{background:#fdecea;border:1px solid #f5c2bd;color:#8a1c14;padding:10px 14px;border-radius:7px;margin-bottom:14px}"
    ".ok{background:#e8f5ec;border:1px solid #b7e0c3;color:#1d5e31;padding:10px 14px;border-radius:7px;margin-bottom:14px}"
    "fieldset.q{background:#fff;border:1px solid #dde1e7;border-radius:10px;padding:12px 18px 10px;margin:0 0 14px}"
    "fieldset.q legend{font-weight:600;padding:0 6px;color:#5a6475;font-size:.88em}"
    ".prompt{margin:0 0 8px;font-weight:600}"
    "label.opt{display:flex;gap:10px;align-items:flex-start;padding:7px 10px;border-radius:7px;cursor:pointer}"
    "label.opt:hover{background:#f0f4fb}label.opt input{margin-top:.35em;transform:scale(1.2)}"
    ".letter{font-weight:600;min-width:1.3em}"
    "table{border-collapse:collapse;width:100%;background:#fff;border:1px solid #dde1e7}"
    "th,td{border-bottom:1px solid #e3e6eb;padding:7px 9px;text-align:left;vertical-align:middle}"
    "th{background:#eef1f5;font-size:.88em}td.num,th.num{text-align:right;font-variant-numeric:tabular-nums}"
    ".mono{font-family:ui-monospace,Menlo,Consolas,monospace;letter-spacing:.12em;font-weight:700}"
    ".bigcode{font-family:ui-monospace,Menlo,Consolas,monospace;font-size:3em;letter-spacing:.25em;font-weight:700;line-height:1.1}"
    ".muted{color:#5a6475;font-size:.92em}.warn{color:#b3261e;font-weight:600;font-size:.92em}"
    ".bar{position:sticky;top:0;background:#f4f5f7;padding:10px 0;z-index:2;display:flex;justify-content:space-between;align-items:center;gap:12px;border-bottom:1px solid #dde1e7;margin-bottom:12px}"
    ".score{font-size:2.6em;font-weight:700}.center{text-align:center}"
    "form.inline{display:inline;margin:0}.actions{display:flex;gap:10px;flex-wrap:wrap;align-items:center;margin-top:10px}"
    ".actions button{margin-top:0}"
    ".row{display:flex;gap:14px;flex-wrap:wrap}.row>div{flex:1;min-width:200px}"
    ".correct{color:#1d5e31;font-weight:600}ol.opts{margin:4px 0 0;padding-left:1.4em}"
    ".open{color:#1d5e31;font-weight:600}.closed{color:#8a1c14;font-weight:600}"
    /* live answer grid */
    "main.wide{max-width:none}"
    ".gridwrap{overflow:auto;max-height:78vh;border:1px solid #dde1e7;border-radius:8px;background:#fff}"
    "table.grid{border-collapse:separate;border-spacing:0;width:auto;border:0;font-size:.85em}"
    "table.grid th,table.grid td{border:0;border-bottom:1px solid #e3e6eb;border-right:1px solid #eef0f3;padding:3px 6px;text-align:center;white-space:nowrap}"
    "table.grid thead th{position:sticky;top:0;background:#eef1f5;z-index:2}"
    "table.grid .nm{position:sticky;left:0;background:#fff;text-align:left;z-index:1}"
    "table.grid thead .nm,table.grid tfoot .nm{background:#eef1f5;z-index:3}"
    "table.grid th.qn{min-width:22px;padding:3px 2px;font-size:.85em}"
    "table.grid td.q{min-width:22px;height:22px;padding:0 2px;font-size:.8em;color:#fff;font-weight:700}"
    "table.grid td.ok{background:#2e9e4f}table.grid td.no{background:#d93a3a}table.grid td.na{background:#f6f7f9}"
    "table.grid tfoot td,table.grid tfoot th{position:sticky;bottom:0;background:#eef1f5;font-size:.78em;color:#5a6475}"
    "table.grid td.st{font-size:.85em;color:#5a6475}table.grid tr.done th.nm{color:#5a6475;font-weight:400}"
    ".legend span{display:inline-block;width:14px;height:14px;border-radius:3px;vertical-align:-2px;margin:0 4px 0 10px}";

static void page_begin(sb *b, const char *title, int refresh)
{
    sb_puts(b, "<!DOCTYPE html>\n<html lang=\"en\"><head><meta charset=\"utf-8\">"
               "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">");
    if (refresh > 0) sb_printf(b, "<meta http-equiv=\"refresh\" content=\"%d\">", refresh);
    sb_puts(b, "<title>");
    sb_html(b, title);
    sb_puts(b, "</title><style>");
    sb_puts(b, CSS);
    sb_puts(b, wide_main ? "</style></head><body><main class=\"wide\">" : "</style></head><body><main>");
}
static void page_end(sb *b)
{
    sb_puts(b, "</main><script src=\"");
    sb_html(b, base);
    sb_puts(b, "/app.js\"></script></body></html>\n");
}
static void href(sb *b, const char *path) { sb_html(b, base); sb_html(b, path); }

static void msg_page(int status, const char *title, const char *msg, const char *link, const char *link_text) NORETURN;
static void msg_page(int status, const char *title, const char *msg, const char *link, const char *link_text)
{
    sb b = {0};
    page_begin(&b, title, 0);
    sb_puts(&b, "<div class=\"card\"><h1>");
    sb_html(&b, title);
    sb_puts(&b, "</h1><p>");
    sb_html(&b, msg);
    sb_puts(&b, "</p>");
    if (link) {
        sb_puts(&b, "<p><a href=\"");
        href(&b, link);
        sb_puts(&b, "\">");
        sb_html(&b, link_text);
        sb_puts(&b, "</a></p>");
    }
    sb_puts(&b, "</div>");
    page_end(&b);
    send_html(status, &b);
}

static const char APP_JS[] =
    "(function(){\n"
    "'use strict';\n"
    "document.addEventListener('submit',function(e){var f=e.target;var m=f.getAttribute&&f.getAttribute('data-confirm');"
    "if(m&&!window.confirm(m)){e.preventDefault();}},true);\n"
    "var fi=document.getElementById('csvfile'),nm=document.getElementById('testname');\n"
    "if(fi&&nm){fi.addEventListener('change',function(){if(!nm.value&&fi.files&&fi.files.length){"
    "nm.value=fi.files[0].name.replace(/\\.csv$/i,'');}});}\n"
    "var f=document.getElementById('testform');if(!f){return;}\n"
    "var url=f.getAttribute('data-save'),total=parseInt(f.getAttribute('data-total'),10)||0;\n"
    "var st=document.getElementById('savestatus'),cnt=document.getElementById('answered');\n"
    "var pending=0,failed=false;\n"
    "function count(){var n=f.querySelectorAll('input[type=radio]:checked').length;"
    "if(cnt){cnt.textContent=n+' of '+total+' answered';}return n;}\n"
    "function show(){if(!st){return;}if(pending>0){st.textContent='Saving\\u2026';st.className='muted';}"
    "else if(failed){st.textContent='Not saved \\u2014 check your connection';st.className='warn';}"
    "else{st.textContent='All answers saved';st.className='muted';}}\n"
    "f.addEventListener('change',function(e){var t=e.target;if(!t||t.type!=='radio'){return;}count();pending++;show();\n"
    "var body='pos='+encodeURIComponent(t.name.substring(1))+'&c='+encodeURIComponent(t.value);\n"
    "fetch(url,{method:'POST',credentials:'same-origin',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body})\n"
    ".then(function(r){pending--;failed=!r.ok;show();})\n"
    ".catch(function(){pending--;failed=true;show();});});\n"
    "f.addEventListener('submit',function(e){var n=count();"
    "var m=(n<total?('You answered '+n+' of '+total+' questions. '):'')+'Submit your test now? You cannot change answers after submitting.';"
    "if(!window.confirm(m)){e.preventDefault();}});\n"
    "count();\n"
    "})();\n";

/* ------------------------------------------------------------------ */
/* student side                                                        */
/* ------------------------------------------------------------------ */
static void student_login_page(int status, const char *err, const char *code, const char *first,
                               const char *last) NORETURN;
static void student_login_page(int status, const char *err, const char *code, const char *first,
                               const char *last)
{
    sb b = {0};
    page_begin(&b, APP_NAME, 0);
    sb_puts(&b, "<h1>Sign in to take your test</h1>");
    if (err) {
        sb_puts(&b, "<div class=\"err\">");
        sb_html(&b, err);
        sb_puts(&b, "</div>");
    }
    sb_puts(&b, "<form class=\"card\" method=\"post\" autocomplete=\"off\" action=\"");
    href(&b, "/start");
    sb_puts(&b, "\"><label class=\"f\" for=\"code\">Session code</label>"
                "<input type=\"text\" id=\"code\" name=\"code\" class=\"code\" maxlength=\"8\" required "
                "autocapitalize=\"characters\" spellcheck=\"false\" value=\"");
    sb_html(&b, code);
    sb_puts(&b, "\"><div class=\"row\"><div><label class=\"f\" for=\"first\">First name</label>"
                "<input type=\"text\" id=\"first\" name=\"first\" maxlength=\"60\" required value=\"");
    sb_html(&b, first);
    sb_puts(&b, "\"></div><div><label class=\"f\" for=\"last\">Last name</label>"
                "<input type=\"text\" id=\"last\" name=\"last\" maxlength=\"60\" required value=\"");
    sb_html(&b, last);
    sb_puts(&b, "\"></div></div><button type=\"submit\">Start test</button></form>"
                "<p class=\"muted\">Use your real first and last name. If your Chromebook closes or the page "
                "reloads, sign in again with the same code and name to continue where you left off.</p>");
    page_end(&b);
    send_html(status, &b);
}

typedef struct {
    long long id;
    char *first, *last, *label;
    int submitted, is_open;
    long long score, total;
} attempt_t;

static int load_attempt(attempt_t *A)
{
    memset(A, 0, sizeof *A);
    char *tok = get_cookie("tt");
    if (!tok || strlen(tok) != 64) { free(tok); return 0; }
    sqlite3_stmt *s = prep("SELECT a.id, a.first, a.last, s.label, a.submitted IS NOT NULL,"
                           " COALESCE(a.score,0), COALESCE(a.total,0), s.is_open"
                           " FROM attempts a JOIN sessions s ON s.id = a.session_id WHERE a.token = ?");
    BT(s, 1, tok);
    int ok = 0;
    if (sqlite3_step(s) == SQLITE_ROW) {
        A->id = CI(s, 0);
        A->first = col_dup(s, 1);
        A->last = col_dup(s, 2);
        A->label = col_dup(s, 3);
        A->submitted = (int)CI(s, 4);
        A->score = CI(s, 5);
        A->total = CI(s, 6);
        A->is_open = (int)CI(s, 7);
        ok = 1;
    }
    sqlite3_finalize(s);
    free(tok);
    return ok;
}

static void score_page(const attempt_t *A) NORETURN;
static void score_page(const attempt_t *A)
{
    sb b = {0};
    page_begin(&b, "Test submitted", 0);
    sb_puts(&b, "<div class=\"card center\"><h1>Test submitted</h1><p>Thank you, ");
    sb_html(&b, A->first);
    sb_puts(&b, ". Your score:</p>");
    sb_printf(&b, "<div class=\"score\">%lld / %lld</div><p><strong>%d%%</strong></p>", A->score, A->total,
              pct(A->score, A->total));
    sb_puts(&b, "<p class=\"muted\">You can close this tab now.</p></div>");
    page_end(&b);
    send_html(200, &b);
}

static void student_start(const kvlist *F) NORETURN;
static void student_start(const kvlist *F)
{
    const char *code_in = kv_get(F, "code");
    char *first = clean_text(kv_get(F, "first"), MAX_NAME_BYTES);
    char *last = clean_text(kv_get(F, "last"), MAX_NAME_BYTES);
    char code[CODE_LEN + 1];

    if (!*first || !*last)
        student_login_page(400, "Please enter both your first and last name.", code_in, first, last);
    if (!norm_code(code_in, code))
        student_login_page(400, "Session codes are 4 letters or numbers. Check the code with your teacher.",
                           code_in, first, last);

    sqlite3_stmt *s = prep("SELECT id, test_id, is_open FROM sessions WHERE code = ?");
    long long sid = 0, tid = 0;
    int open = 0;
    BT(s, 1, code);
    if (sqlite3_step(s) == SQLITE_ROW) {
        sid = CI(s, 0);
        tid = CI(s, 1);
        open = (int)CI(s, 2);
    }
    sqlite3_finalize(s);
    if (!sid || !open)
        student_login_page(403, "That session code isn't open right now. Check the code with your teacher.",
                           code, first, last);

    char *key = name_key(first, last);
    exec_sql("BEGIN IMMEDIATE");
    s = prep("SELECT token, submitted IS NOT NULL FROM attempts WHERE session_id = ? AND name_key = ?");
    BI(s, 1, sid);
    BT(s, 2, key);
    if (sqlite3_step(s) == SQLITE_ROW) {
        char *tok = col_dup(s, 0);
        int sub = (int)CI(s, 1);
        sqlite3_finalize(s);
        exec_sql("COMMIT");
        if (sub)
            msg_page(403, "Already submitted",
                     "A test has already been submitted under this name for this class. "
                     "If you need to take it again, ask your teacher to reset it.",
                     "/", "Back to sign-in");
        set_cookie("tt", tok, STUDENT_TTL);
        redirect_to("/take");
    }
    sqlite3_finalize(s);

    /* question ids and option counts */
    long long *qid = NULL;
    int *nopt = NULL, nq = 0, cap = 0;
    s = prep("SELECT id, 1 + (opt1 IS NOT NULL) + (opt2 IS NOT NULL) + (opt3 IS NOT NULL)"
             " FROM questions WHERE test_id = ? ORDER BY seq");
    BI(s, 1, tid);
    while (sqlite3_step(s) == SQLITE_ROW) {
        if (nq == cap) {
            cap = cap ? cap * 2 : 64;
            qid = realloc(qid, (size_t)cap * sizeof *qid);
            nopt = realloc(nopt, (size_t)cap * sizeof *nopt);
            if (!qid || !nopt) die("out of memory");
        }
        qid[nq] = CI(s, 0);
        nopt[nq] = (int)CI(s, 1);
        nq++;
    }
    sqlite3_finalize(s);
    if (nq == 0) {
        exec_sql("ROLLBACK");
        msg_page(500, "Test not ready", "This test has no questions. Tell your teacher.", "/", "Back to sign-in");
    }
    /* shuffle question order (Fisher-Yates) */
    for (int i = nq - 1; i > 0; i--) {
        int j = (int)rand_below((uint32_t)i + 1);
        long long tq = qid[i]; qid[i] = qid[j]; qid[j] = tq;
        int to = nopt[i]; nopt[i] = nopt[j]; nopt[j] = to;
    }

    char tok[65];
    rand_hex(tok, 32);
    s = prep("INSERT INTO attempts(session_id, first, last, name_key, token, started, total)"
             " VALUES (?, ?, ?, ?, ?, ?, ?)");
    BI(s, 1, sid);
    BT(s, 2, first);
    BT(s, 3, last);
    BT(s, 4, key);
    BT(s, 5, tok);
    BI(s, 6, time(NULL));
    BI(s, 7, nq);
    step_done(s);
    long long aid = sqlite3_last_insert_rowid(db);

    s = prep("INSERT INTO answers(attempt_id, pos, question_id, perm) VALUES (?, ?, ?, ?)");
    for (int i = 0; i < nq; i++) {
        char perm[MAX_OPTS + 1];
        int k = nopt[i] > MAX_OPTS ? MAX_OPTS : nopt[i];
        for (int j = 0; j < k; j++) perm[j] = (char)('0' + j);
        for (int j = k - 1; j > 0; j--) {
            int r = (int)rand_below((uint32_t)j + 1);
            char t = perm[j]; perm[j] = perm[r]; perm[r] = t;
        }
        perm[k] = 0;
        BI(s, 1, aid);
        BI(s, 2, i);
        BI(s, 3, qid[i]);
        BT(s, 4, perm);
        if (sqlite3_step(s) != SQLITE_DONE) die(sqlite3_errmsg(db));
        sqlite3_reset(s);
        sqlite3_clear_bindings(s);
    }
    sqlite3_finalize(s);
    exec_sql("COMMIT");
    set_cookie("tt", tok, STUDENT_TTL);
    redirect_to("/take");
}

static void student_take(void) NORETURN;
static void student_take(void)
{
    attempt_t A;
    if (!load_attempt(&A)) redirect_to("/");
    if (A.submitted) score_page(&A);

    sqlite3_stmt *s = prep("SELECT an.pos, an.perm, an.choice, q.prompt, q.opt0, q.opt1, q.opt2, q.opt3"
                           " FROM answers an JOIN questions q ON q.id = an.question_id"
                           " WHERE an.attempt_id = ? ORDER BY an.pos");
    BI(s, 1, A.id);
    sb b = {0};
    page_begin(&b, "Test", 0);
    sb_puts(&b, "<div class=\"bar\"><div><strong>");
    sb_html(&b, A.first);
    sb_puts(&b, " ");
    sb_html(&b, A.last);
    sb_puts(&b, "</strong> <span class=\"muted\">&middot; ");
    sb_html(&b, A.label);
    sb_puts(&b, "</span></div><div><span id=\"answered\" class=\"muted\"></span> <span class=\"muted\">&middot;</span> "
                "<span id=\"savestatus\" class=\"muted\">Answers save automatically</span></div></div>");
    sb_puts(&b, "<form id=\"testform\" method=\"post\" action=\"");
    href(&b, "/submit");
    sb_puts(&b, "\" data-save=\"");
    href(&b, "/save");
    sb_printf(&b, "\" data-total=\"%lld\">", A.total);

    static const char letters[] = "ABCD";
    while (sqlite3_step(s) == SQLITE_ROW) {
        int pos = (int)CI(s, 0);
        const char *perm = col_str(s, 1);
        int has_choice = sqlite3_column_type(s, 2) != SQLITE_NULL;
        int choice = (int)CI(s, 2);
        sb_printf(&b, "<fieldset class=\"q\"><legend>Question %d of %lld</legend><p class=\"prompt\">", pos + 1,
                  A.total);
        sb_html(&b, col_str(s, 3));
        sb_puts(&b, "</p>");
        for (int d = 0; perm[d] && d < MAX_OPTS; d++) {
            int orig = perm[d] - '0';
            if (orig < 0 || orig >= MAX_OPTS) continue;
            int checked = has_choice && choice == orig;
            sb_printf(&b, "<label class=\"opt\"><input type=\"radio\" name=\"q%d\" value=\"%d\"%s>"
                          "<span class=\"letter\">%c.</span><span>",
                      pos, d, checked ? " checked" : "", letters[d]);
            sb_html(&b, col_str(s, 4 + orig));
            sb_puts(&b, "</span></label>");
        }
        sb_puts(&b, "</fieldset>");
    }
    sqlite3_finalize(s);
    sb_puts(&b, "<div class=\"card\"><p class=\"muted\">Check your answers, then submit. "
                "You cannot change answers after submitting.</p>"
                "<button type=\"submit\">Submit test</button></div></form>");
    page_end(&b);
    send_html(200, &b);
}

/* map a displayed choice to the original option index; -1 if invalid */
static int display_to_orig(const char *perm, const char *val)
{
    long d;
    if (!to_long(val, &d) || d < 0 || (size_t)d >= strlen(perm)) return -1;
    return perm[d] - '0';
}

static void student_save(const kvlist *F) NORETURN;
static void student_save(const kvlist *F)
{
    attempt_t A;
    long pos;
    if (!load_attempt(&A)) send_raw(403, "text/plain; charset=utf-8", "expired\n", 8);
    if (A.submitted) send_raw(409, "text/plain; charset=utf-8", "submitted\n", 10);
    if (!to_long(kv_get(F, "pos"), &pos) || pos < 0) send_raw(400, "text/plain; charset=utf-8", "bad\n", 4);
    sqlite3_stmt *s = prep("SELECT perm FROM answers WHERE attempt_id = ? AND pos = ?");
    BI(s, 1, A.id);
    BI(s, 2, pos);
    char *perm = NULL;
    if (sqlite3_step(s) == SQLITE_ROW) perm = col_dup(s, 0);
    sqlite3_finalize(s);
    if (!perm) send_raw(400, "text/plain; charset=utf-8", "bad\n", 4);
    int orig = display_to_orig(perm, kv_get(F, "c"));
    if (orig < 0) send_raw(400, "text/plain; charset=utf-8", "bad\n", 4);
    s = prep("UPDATE answers SET choice = ? WHERE attempt_id = ? AND pos = ?"
             " AND EXISTS (SELECT 1 FROM attempts WHERE id = ? AND submitted IS NULL)");
    BI(s, 1, orig);
    BI(s, 2, A.id);
    BI(s, 3, pos);
    BI(s, 4, A.id);
    step_done(s);
    send_raw(204, NULL, NULL, 0);
}

static void student_submit(const kvlist *F) NORETURN;
static void student_submit(const kvlist *F)
{
    attempt_t A;
    if (!load_attempt(&A)) redirect_to("/");
    if (A.submitted) score_page(&A);

    exec_sql("BEGIN IMMEDIATE");
    sqlite3_stmt *s = prep("SELECT pos, perm FROM answers WHERE attempt_id = ?");
    sqlite3_stmt *u = prep("UPDATE answers SET choice = ? WHERE attempt_id = ? AND pos = ?");
    BI(s, 1, A.id);
    while (sqlite3_step(s) == SQLITE_ROW) {
        char key[24];
        long long pos = CI(s, 0);
        snprintf(key, sizeof key, "q%lld", pos);
        const char *v = kv_get(F, key);
        if (!v) continue;
        int orig = display_to_orig(col_str(s, 1), v);
        if (orig < 0) continue;
        BI(u, 1, orig);
        BI(u, 2, A.id);
        BI(u, 3, pos);
        if (sqlite3_step(u) != SQLITE_DONE) die(sqlite3_errmsg(db));
        sqlite3_reset(u);
    }
    sqlite3_finalize(s);
    sqlite3_finalize(u);

    s = prep("SELECT COALESCE(SUM(choice = 0), 0), COUNT(*) FROM answers WHERE attempt_id = ?");
    BI(s, 1, A.id);
    if (sqlite3_step(s) == SQLITE_ROW) {
        A.score = CI(s, 0);
        A.total = CI(s, 1);
    }
    sqlite3_finalize(s);
    s = prep("UPDATE attempts SET submitted = ?, score = ?, total = ? WHERE id = ? AND submitted IS NULL");
    BI(s, 1, time(NULL));
    BI(s, 2, A.score);
    BI(s, 3, A.total);
    BI(s, 4, A.id);
    step_done(s);
    exec_sql("COMMIT");
    set_cookie("tt", "", 0);
    score_page(&A);
}

/* ------------------------------------------------------------------ */
/* admin side                                                          */
/* ------------------------------------------------------------------ */
static char *make_hash(const char *pw)
{
    static const char al[] = "./ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    static struct crypt_data cd;
    char salt[17], setting[64];
    for (int i = 0; i < 16; i++) salt[i] = al[rand_below(64)];
    salt[16] = 0;
    snprintf(setting, sizeof setting, "$6$rounds=200000$%s", salt);
    memset(&cd, 0, sizeof cd);
    char *r = crypt_r(pw, setting, &cd);
    if (!r || r[0] == '*') die("password hashing failed");
    return xstrdup(r);
}
static int verify_password(const char *pw, const char *hash)
{
    static struct crypt_data cd;
    memset(&cd, 0, sizeof cd);
    char *r = crypt_r(pw, hash, &cd);
    if (!r) return 0;
    size_t a = strlen(r), b = strlen(hash);
    if (a != b) return 0;
    unsigned char d = 0;
    for (size_t i = 0; i < a; i++) d |= (unsigned char)(r[i] ^ hash[i]);
    return d == 0;
}

static int admin_ok(void)
{
    char *t = get_cookie("ta");
    int ok = 0;
    if (!t || strlen(t) != 64) { free(t); return 0; }
    sqlite3_stmt *s = prep("SELECT csrf FROM admin_sessions WHERE token = ? AND expires > ?");
    BT(s, 1, t);
    BI(s, 2, time(NULL));
    if (sqlite3_step(s) == SQLITE_ROW) {
        snprintf(admin_csrf, sizeof admin_csrf, "%s", col_str(s, 0));
        ok = 1;
    }
    sqlite3_finalize(s);
    free(t);
    return ok;
}
static void admin_require_post(const kvlist *F)
{
    if (!admin_ok()) redirect_to("/admin");
    const char *c = kv_get(F, "csrf");
    if (!c || strcmp(c, admin_csrf) != 0)
        msg_page(403, "Form expired", "That form was out of date. Go back, reload the page, and try again.",
                 "/admin", "Teacher admin");
}
static void csrf_field(sb *b) { sb_printf(b, "<input type=\"hidden\" name=\"csrf\" value=\"%s\">", admin_csrf); }

static void admin_login_page(int status, const char *err) NORETURN;
static void admin_login_page(int status, const char *err)
{
    sb b = {0};
    char *hash = config_get("admin_hash");
    page_begin(&b, "Teacher admin", 0);
    sb_puts(&b, "<h1>Teacher admin</h1>");
    if (!hash) {
        sb_puts(&b, "<div class=\"card\"><p>No teacher password has been set yet. On the server, run this as root:</p>"
                    "<pre>/srv/httpd/cgi-bin/testapp.cgi set-password</pre></div>");
        page_end(&b);
        send_html(200, &b);
    }
    if (err) {
        sb_puts(&b, "<div class=\"err\">");
        sb_html(&b, err);
        sb_puts(&b, "</div>");
    }
    sb_puts(&b, "<form class=\"card\" method=\"post\" action=\"");
    href(&b, "/admin/login");
    sb_puts(&b, "\"><label class=\"f\" for=\"pw\">Password</label>"
                "<input type=\"password\" id=\"pw\" name=\"password\" required autofocus>"
                "<button type=\"submit\">Log in</button></form>");
    page_end(&b);
    send_html(status, &b);
}

static void admin_login(const kvlist *F) NORETURN;
static void admin_login(const kvlist *F)
{
    const char *pw = kv_get(F, "password");
    char *hash = config_get("admin_hash");
    if (!hash || !pw || !verify_password(pw, hash)) {
        sleep(2);
        admin_login_page(403, "Wrong password.");
    }
    char tok[65], csrf[65];
    rand_hex(tok, 32);
    rand_hex(csrf, 32);
    sqlite3_stmt *s = prep("DELETE FROM admin_sessions WHERE expires <= ?");
    BI(s, 1, time(NULL));
    step_done(s);
    s = prep("INSERT INTO admin_sessions(token, csrf, expires) VALUES (?, ?, ?)");
    BT(s, 1, tok);
    BT(s, 2, csrf);
    BI(s, 3, time(NULL) + ADMIN_TTL);
    step_done(s);
    set_cookie("ta", tok, ADMIN_TTL);
    redirect_to("/admin");
}

static void admin_logout(const kvlist *F) NORETURN;
static void admin_logout(const kvlist *F)
{
    admin_require_post(F);
    char *t = get_cookie("ta");
    sqlite3_stmt *s = prep("DELETE FROM admin_sessions WHERE token = ?");
    BT(s, 1, t ? t : "");
    step_done(s);
    set_cookie("ta", "", 0);
    redirect_to("/admin");
}

static void admin_bar(sb *b)
{
    sb_puts(b, "<div class=\"bar\"><div><a href=\"");
    href(b, "/admin");
    sb_puts(b, "\"><strong>Teacher admin</strong></a></div><form class=\"inline\" method=\"post\" action=\"");
    href(b, "/admin/logout");
    sb_puts(b, "\">");
    csrf_field(b);
    sb_puts(b, "<button class=\"sec small\" type=\"submit\">Log out</button></form></div>");
}

static const char *admin_note(long m)
{
    switch (m) {
    case 2: return "Class session deleted.";
    case 4: return "Test deleted.";
    default: return NULL;
    }
}
static const char *admin_errnote(long m)
{
    switch (m) {
    case 3: return "That test is still used by a class session. Delete the session first.";
    case 5: return "Give the session a class name, like Period 1, and pick a test.";
    default: return NULL;
    }
}

static void admin_home(int status, const char *err, const char *note) NORETURN;
static void admin_home(int status, const char *err, const char *note)
{
    sb b = {0};
    char tbuf[64];
    page_begin(&b, "Teacher admin", 0);
    admin_bar(&b);
    sb_puts(&b, "<h1>Class sessions</h1>");
    if (err) { sb_puts(&b, "<div class=\"err\">"); sb_html(&b, err); sb_puts(&b, "</div>"); }
    if (note) { sb_puts(&b, "<div class=\"ok\">"); sb_html(&b, note); sb_puts(&b, "</div>"); }

    sqlite3_stmt *s = prep(
        "SELECT s.id, s.code, s.label, t.name, s.is_open,"
        " (SELECT COUNT(*) FROM attempts a WHERE a.session_id = s.id AND a.submitted IS NOT NULL),"
        " (SELECT COUNT(*) FROM attempts a WHERE a.session_id = s.id AND a.submitted IS NULL), s.created"
        " FROM sessions s JOIN tests t ON t.id = s.test_id ORDER BY s.created DESC");
    int any = 0;
    while (sqlite3_step(s) == SQLITE_ROW) {
        if (!any)
            sb_puts(&b, "<table><tr><th>Code</th><th>Class</th><th>Test</th><th>Status</th>"
                        "<th class=\"num\">Submitted</th><th class=\"num\">In progress</th><th>Created</th></tr>");
        any = 1;
        sb_puts(&b, "<tr><td><a class=\"mono\" href=\"");
        href(&b, "/admin/session");
        sb_printf(&b, "?id=%lld\">", CI(s, 0));
        sb_html(&b, col_str(s, 1));
        sb_puts(&b, "</a></td><td>");
        sb_html(&b, col_str(s, 2));
        sb_puts(&b, "</td><td>");
        sb_html(&b, col_str(s, 3));
        sb_printf(&b, "</td><td>%s</td><td class=\"num\">%lld</td><td class=\"num\">%lld</td><td>",
                  CI(s, 4) ? "<span class=\"open\">Open</span>" : "<span class=\"closed\">Closed</span>",
                  CI(s, 5), CI(s, 6));
        sb_html(&b, fmt_time(CI(s, 7), tbuf, sizeof tbuf, 0));
        sb_puts(&b, "</td></tr>");
    }
    sqlite3_finalize(s);
    sb_puts(&b, any ? "</table>" : "<p class=\"muted\">No class sessions yet.</p>");

    /* new session */
    sb_puts(&b, "<div class=\"card\" style=\"margin-top:16px\"><h2 style=\"margin-top:0\">New class session</h2>");
    s = prep("SELECT id, name FROM tests ORDER BY created DESC");
    int ntests = 0;
    sb opts = {0};
    while (sqlite3_step(s) == SQLITE_ROW) {
        ntests++;
        sb_printf(&opts, "<option value=\"%lld\">", CI(s, 0));
        sb_html(&opts, col_str(s, 1));
        sb_puts(&opts, "</option>");
    }
    sqlite3_finalize(s);
    if (!ntests) {
        sb_puts(&b, "<p class=\"muted\">Upload a test below first.</p>");
    } else {
        sb_puts(&b, "<form method=\"post\" action=\"");
        href(&b, "/admin/newsession");
        sb_puts(&b, "\">");
        csrf_field(&b);
        sb_puts(&b, "<div class=\"row\"><div><label class=\"f\" for=\"label\">Class</label>"
                    "<input type=\"text\" id=\"label\" name=\"label\" maxlength=\"60\" placeholder=\"Period 1\" required>"
                    "</div><div><label class=\"f\" for=\"test\">Test</label><select id=\"test\" name=\"test\">");
        sb_puts(&b, opts.p);
        sb_puts(&b, "</select></div></div><button type=\"submit\">Create session code</button></form>");
    }
    sb_puts(&b, "</div>");

    /* tests */
    sb_puts(&b, "<h2>Tests</h2>");
    s = prep("SELECT t.id, t.name, t.created, (SELECT COUNT(*) FROM questions q WHERE q.test_id = t.id),"
             " (SELECT COUNT(*) FROM sessions x WHERE x.test_id = t.id) FROM tests t ORDER BY t.created DESC");
    any = 0;
    while (sqlite3_step(s) == SQLITE_ROW) {
        if (!any)
            sb_puts(&b, "<table><tr><th>Test</th><th class=\"num\">Questions</th><th class=\"num\">Sessions</th>"
                        "<th>Uploaded</th></tr>");
        any = 1;
        sb_puts(&b, "<tr><td><a href=\"");
        href(&b, "/admin/test");
        sb_printf(&b, "?id=%lld\">", CI(s, 0));
        sb_html(&b, col_str(s, 1));
        sb_printf(&b, "</a></td><td class=\"num\">%lld</td><td class=\"num\">%lld</td><td>", CI(s, 3), CI(s, 4));
        sb_html(&b, fmt_time(CI(s, 2), tbuf, sizeof tbuf, 0));
        sb_puts(&b, "</td></tr>");
    }
    sqlite3_finalize(s);
    sb_puts(&b, any ? "</table>" : "<p class=\"muted\">No tests uploaded yet.</p>");

    sb_puts(&b, "<form class=\"card\" style=\"margin-top:16px\" method=\"post\" enctype=\"multipart/form-data\" action=\"");
    href(&b, "/admin/upload");
    sb_puts(&b, "\"><h2 style=\"margin-top:0\">Upload a test</h2>");
    csrf_field(&b);
    sb_puts(&b, "<label class=\"f\" for=\"csvfile\">CSV file</label>"
                "<input type=\"file\" id=\"csvfile\" name=\"csv\" accept=\".csv,text/csv\" required>"
                "<label class=\"f\" for=\"testname\">Test name</label>"
                "<input type=\"text\" id=\"testname\" name=\"name\" maxlength=\"120\" required>"
                "<p class=\"muted\">Column A = correct answer, column B = question, columns C&ndash;E = wrong "
                "answers. A header row is skipped automatically.</p>"
                "<button type=\"submit\">Upload test</button></form>");
    page_end(&b);
    send_html(status, &b);
}

static void admin_session(long long id) NORETURN;
static void admin_session(long long id)
{
    sqlite3_stmt *s = prep("SELECT s.code, s.label, s.is_open, t.name FROM sessions s JOIN tests t ON t.id = s.test_id"
                           " WHERE s.id = ?");
    BI(s, 1, id);
    if (sqlite3_step(s) != SQLITE_ROW) msg_page(404, "Not found", "No such class session.", "/admin", "Teacher admin");
    char *code = col_dup(s, 0), *label = col_dup(s, 1), *tname = col_dup(s, 3);
    int open = (int)CI(s, 2);
    sqlite3_finalize(s);

    sb b = {0}, rows = {0};
    char tbuf[64], tbuf2[64];
    long long nsub = 0, nprog = 0, sumpct = 0;
    s = prep("SELECT a.id, a.last, a.first, a.submitted, a.score, a.total, a.started,"
             " (SELECT COUNT(*) FROM answers x WHERE x.attempt_id = a.id AND x.choice IS NOT NULL),"
             " (SELECT COUNT(*) FROM answers x WHERE x.attempt_id = a.id)"
             " FROM attempts a WHERE a.session_id = ?"
             " ORDER BY a.last COLLATE NOCASE, a.first COLLATE NOCASE, a.id");
    BI(s, 1, id);
    while (sqlite3_step(s) == SQLITE_ROW) {
        int sub = sqlite3_column_type(s, 3) != SQLITE_NULL;
        long long sc = CI(s, 4), tot = CI(s, 5);
        sb_puts(&rows, "<tr><td>");
        sb_html(&rows, col_str(s, 1));
        sb_puts(&rows, "</td><td>");
        sb_html(&rows, col_str(s, 2));
        sb_puts(&rows, "</td>");
        if (sub) {
            nsub++;
            sumpct += pct(sc, tot);
            sb_printf(&rows, "<td>Submitted</td><td class=\"num\">%lld / %lld</td><td class=\"num\">%d%%</td>", sc, tot,
                      pct(sc, tot));
        } else {
            nprog++;
            sb_printf(&rows, "<td>In progress (%lld/%lld answered)</td><td class=\"num\"></td><td class=\"num\"></td>",
                      CI(s, 7), CI(s, 8));
        }
        sb_puts(&rows, "<td>");
        sb_html(&rows, fmt_time(CI(s, 6), tbuf, sizeof tbuf, 0));
        sb_puts(&rows, "</td><td>");
        sb_html(&rows, sub ? fmt_time(CI(s, 3), tbuf2, sizeof tbuf2, 0) : "");
        sb_puts(&rows, "</td><td><form class=\"inline\" method=\"post\" action=\"");
        href(&rows, "/admin/reset");
        sb_puts(&rows, "\" data-confirm=\"Reset ");
        sb_html(&rows, col_str(s, 2));
        sb_puts(&rows, " ");
        sb_html(&rows, col_str(s, 1));
        sb_puts(&rows, "? Their answers and score are deleted and they can start the test over.\">");
        csrf_field(&rows);
        sb_printf(&rows, "<input type=\"hidden\" name=\"id\" value=\"%lld\"><input type=\"hidden\" name=\"session\" "
                         "value=\"%lld\"><button class=\"danger small\" type=\"submit\">Reset</button></form></td></tr>",
                  CI(s, 0), id);
    }
    sqlite3_finalize(s);

    page_begin(&b, label, 30);
    admin_bar(&b);
    sb_puts(&b, "<div class=\"card\"><div class=\"muted\">Session code</div><div class=\"bigcode\">");
    sb_html(&b, code);
    sb_puts(&b, "</div><p><strong>");
    sb_html(&b, label);
    sb_puts(&b, "</strong> &middot; ");
    sb_html(&b, tname);
    sb_printf(&b, " &middot; %s</p><div class=\"actions\">",
              open ? "<span class=\"open\">Open</span>" : "<span class=\"closed\">Closed &mdash; students can't sign in</span>");
    sb_puts(&b, "<form class=\"inline\" method=\"post\" action=\"");
    href(&b, "/admin/toggle");
    sb_puts(&b, "\">");
    csrf_field(&b);
    sb_printf(&b, "<input type=\"hidden\" name=\"id\" value=\"%lld\"><button class=\"sec\" type=\"submit\">%s</button></form>",
              id, open ? "Close session" : "Reopen session");
    sb_puts(&b, "<a href=\"");
    href(&b, "/admin/live");
    sb_printf(&b, "?id=%lld\"><strong>Live answer grid</strong></a>", id);
    sb_puts(&b, "<a href=\"");
    href(&b, "/admin/export");
    sb_printf(&b, "?id=%lld\">Download scores (CSV)</a>", id);
    sb_puts(&b, "<form class=\"inline\" method=\"post\" action=\"");
    href(&b, "/admin/delsession");
    sb_puts(&b, "\" data-confirm=\"Delete this class session and every score in it? This cannot be undone.\">");
    csrf_field(&b);
    sb_printf(&b, "<input type=\"hidden\" name=\"id\" value=\"%lld\"><button class=\"danger\" type=\"submit\">"
                  "Delete session</button></form></div></div>", id);

    sb_printf(&b, "<p>%lld submitted, %lld in progress", nsub, nprog);
    if (nsub) sb_printf(&b, " &middot; class average %lld%%", (sumpct + nsub / 2) / nsub);
    sb_puts(&b, " <span class=\"muted\">&middot; this page refreshes every 30 seconds</span></p>");
    if (rows.n) {
        sb_puts(&b, "<table><tr><th>Last</th><th>First</th><th>Status</th><th class=\"num\">Score</th>"
                    "<th class=\"num\">%</th><th>Started</th><th>Submitted</th><th></th></tr>");
        sb_puts(&b, rows.p);
        sb_puts(&b, "</table>");
    } else {
        sb_puts(&b, "<p class=\"muted\">No students have signed in yet.</p>");
    }
    page_end(&b);
    send_html(200, &b);
}

/* Live answer grid: one row per student (by last name), one column per question
 * number from the CSV. Green = current answer correct, red = wrong, gray = unanswered. */
#define LIVE_REFRESH 10
typedef struct { long long id; char *last, *first; int submitted, answered, correct; } live_row;

static void admin_live(long long id) NORETURN;
static void admin_live(long long id)
{
    sqlite3_stmt *s = prep("SELECT s.code, s.label, s.test_id, t.name FROM sessions s JOIN tests t ON t.id = s.test_id"
                           " WHERE s.id = ?");
    BI(s, 1, id);
    if (sqlite3_step(s) != SQLITE_ROW) msg_page(404, "Not found", "No such class session.", "/admin", "Teacher admin");
    char *code = col_dup(s, 0), *label = col_dup(s, 1), *tname = col_dup(s, 3);
    long long tid = CI(s, 2);
    sqlite3_finalize(s);

    s = prep("SELECT COALESCE(MAX(seq), 0) FROM questions WHERE test_id = ?");
    BI(s, 1, tid);
    int nq = sqlite3_step(s) == SQLITE_ROW ? (int)CI(s, 0) : 0;
    sqlite3_finalize(s);

    live_row *st = NULL;
    int ns = 0, cap = 0;
    s = prep("SELECT id, last, first, submitted IS NOT NULL FROM attempts WHERE session_id = ?"
             " ORDER BY last COLLATE NOCASE, first COLLATE NOCASE, id");
    BI(s, 1, id);
    while (sqlite3_step(s) == SQLITE_ROW) {
        if (ns == cap) {
            cap = cap ? cap * 2 : 64;
            st = realloc(st, (size_t)cap * sizeof *st);
            if (!st) die("out of memory");
        }
        st[ns].id = CI(s, 0);
        st[ns].last = col_dup(s, 1);
        st[ns].first = col_dup(s, 2);
        st[ns].submitted = (int)CI(s, 3);
        st[ns].answered = st[ns].correct = 0;
        ns++;
    }
    sqlite3_finalize(s);

    /* grid[r * nq + (seq-1)]: 0 unanswered, 1 correct, 2 wrong */
    unsigned char *grid = calloc((size_t)ns * (size_t)(nq > 0 ? nq : 1), 1);
    int *qans = calloc((size_t)(nq > 0 ? nq : 1), sizeof *qans), *qok = calloc((size_t)(nq > 0 ? nq : 1), sizeof *qok);
    if (!grid || !qans || !qok) die("out of memory");
    s = prep("SELECT an.attempt_id, q.seq, an.choice FROM answers an"
             " JOIN attempts a ON a.id = an.attempt_id JOIN questions q ON q.id = an.question_id"
             " WHERE a.session_id = ? AND an.choice IS NOT NULL");
    BI(s, 1, id);
    while (sqlite3_step(s) == SQLITE_ROW) {
        long long aid = CI(s, 0), seq = CI(s, 1);
        int ok = CI(s, 2) == 0, r;
        if (seq < 1 || seq > nq) continue;
        for (r = 0; r < ns && st[r].id != aid; r++) ;
        if (r == ns) continue;
        grid[(size_t)r * nq + (size_t)(seq - 1)] = ok ? 1 : 2;
        st[r].answered++;
        qans[seq - 1]++;
        if (ok) { st[r].correct++; qok[seq - 1]++; }
    }
    sqlite3_finalize(s);

    sb b = {0};
    char tbuf[32];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(tbuf, sizeof tbuf, "%I:%M:%S %p", &tm);

    wide_main = 1;
    page_begin(&b, label, LIVE_REFRESH);
    admin_bar(&b);
    sb_puts(&b, "<h1>Live answers &middot; ");
    sb_html(&b, label);
    sb_puts(&b, "</h1><p>");
    sb_puts(&b, "<a href=\"");
    href(&b, "/admin/session");
    sb_printf(&b, "?id=%lld\">&larr; Scores page</a> &middot; code <span class=\"mono\">", id);
    sb_html(&b, code);
    sb_puts(&b, "</span> &middot; ");
    sb_html(&b, tname);
    sb_printf(&b, " &middot; <span class=\"muted\">updated %s, refreshes every %d seconds</span></p>", tbuf, LIVE_REFRESH);
    sb_puts(&b, "<p class=\"muted legend\">Columns are question numbers from your CSV; each student answers them in a "
                "shuffled order. <span style=\"background:#2e9e4f\"></span>correct <span style=\"background:#d93a3a\">"
                "</span>wrong <span style=\"background:#f6f7f9;border:1px solid #dde1e7\"></span>not answered yet</p>");

    if (!ns) {
        sb_puts(&b, "<p class=\"muted\">No students have signed in yet.</p>");
    } else {
        sb_puts(&b, "<div class=\"gridwrap\"><table class=\"grid\"><thead><tr><th class=\"nm\">Student</th>"
                    "<th>Status</th><th>Answered</th><th>Correct</th>");
        for (int q = 1; q <= nq; q++) sb_printf(&b, "<th class=\"qn\">%d</th>", q);
        sb_puts(&b, "</tr></thead><tbody>");
        for (int r = 0; r < ns; r++) {
            sb_printf(&b, "<tr%s><th class=\"nm\">", st[r].submitted ? " class=\"done\"" : "");
            sb_html(&b, st[r].last);
            sb_puts(&b, ", ");
            sb_html(&b, st[r].first);
            sb_printf(&b, "</th><td class=\"st\">%s</td><td class=\"num\">%d/%d</td><td class=\"num\">%d",
                      st[r].submitted ? "Submitted" : "Working", st[r].answered, nq, st[r].correct);
            if (st[r].answered) sb_printf(&b, " <span class=\"muted\">(%d%%)</span>", pct(st[r].correct, st[r].answered));
            sb_puts(&b, "</td>");
            for (int q = 0; q < nq; q++) {
                unsigned char g = grid[(size_t)r * nq + (size_t)q];
                if (g == 1) sb_printf(&b, "<td class=\"q ok\" title=\"Q%d correct\">&#10003;</td>", q + 1);
                else if (g == 2) sb_printf(&b, "<td class=\"q no\" title=\"Q%d wrong\">&#10007;</td>", q + 1);
                else sb_puts(&b, "<td class=\"q na\"></td>");
            }
            sb_puts(&b, "</tr>");
        }
        sb_puts(&b, "</tbody><tfoot><tr><th class=\"nm\">% correct</th><td></td><td></td><td></td>");
        for (int q = 0; q < nq; q++) {
            if (qans[q]) sb_printf(&b, "<td title=\"Q%d: %d of %d correct\">%d</td>", q + 1, qok[q], qans[q], pct(qok[q], qans[q]));
            else sb_puts(&b, "<td></td>");
        }
        sb_puts(&b, "</tr></tfoot></table></div>");
    }
    page_end(&b);
    send_html(200, &b);
}

static void admin_test(long long id, const kvlist *Q) NORETURN;
static void admin_test(long long id, const kvlist *Q)
{
    sqlite3_stmt *s = prep("SELECT name, (SELECT COUNT(*) FROM sessions x WHERE x.test_id = tests.id) FROM tests WHERE id = ?");
    BI(s, 1, id);
    if (sqlite3_step(s) != SQLITE_ROW) msg_page(404, "Not found", "No such test.", "/admin", "Teacher admin");
    char *name = col_dup(s, 0);
    long long nsess = CI(s, 1);
    sqlite3_finalize(s);

    sb b = {0};
    long added, skipped;
    page_begin(&b, name, 0);
    admin_bar(&b);
    sb_puts(&b, "<h1>");
    sb_html(&b, name);
    sb_puts(&b, "</h1>");
    if (to_long(kv_get(Q, "added"), &added) && to_long(kv_get(Q, "skipped"), &skipped)) {
        sb_printf(&b, "<div class=\"ok\">Loaded %ld questions.", added);
        if (skipped)
            sb_printf(&b, " Skipped %ld row%s missing a question, a correct answer, or any wrong answers.", skipped,
                      skipped == 1 ? "" : "s");
        sb_puts(&b, "</div>");
    }
    sb_puts(&b, "<p class=\"muted\">Students see questions and answer choices in a shuffled order. "
                "The correct answer is marked here.</p>");
    s = prep("SELECT seq, prompt, opt0, opt1, opt2, opt3 FROM questions WHERE test_id = ? ORDER BY seq");
    BI(s, 1, id);
    while (sqlite3_step(s) == SQLITE_ROW) {
        sb_printf(&b, "<div class=\"card\"><p class=\"prompt\">%lld. ", CI(s, 0));
        sb_html(&b, col_str(s, 1));
        sb_puts(&b, "</p><ol class=\"opts\" type=\"A\"><li class=\"correct\">");
        sb_html(&b, col_str(s, 2));
        sb_puts(&b, " &#10003;</li>");
        for (int i = 3; i <= 5; i++) {
            if (sqlite3_column_type(s, i) == SQLITE_NULL) continue;
            sb_puts(&b, "<li>");
            sb_html(&b, col_str(s, i));
            sb_puts(&b, "</li>");
        }
        sb_puts(&b, "</ol></div>");
    }
    sqlite3_finalize(s);
    if (nsess == 0) {
        sb_puts(&b, "<form method=\"post\" action=\"");
        href(&b, "/admin/deltest");
        sb_puts(&b, "\" data-confirm=\"Delete this test?\">");
        csrf_field(&b);
        sb_printf(&b, "<input type=\"hidden\" name=\"id\" value=\"%lld\"><button class=\"danger\" type=\"submit\">"
                      "Delete test</button></form>", id);
    } else {
        sb_printf(&b, "<p class=\"muted\">Used by %lld class session%s.</p>", nsess, nsess == 1 ? "" : "s");
    }
    page_end(&b);
    send_html(200, &b);
}

static void csv_field(sb *b, const char *s, int last)
{
    sb_putn(b, "\"", 1);
    if (*s == '=' || *s == '+' || *s == '-' || *s == '@' || *s == '\t' || *s == '\r') sb_putn(b, "'", 1);
    for (; *s; s++) {
        if (*s == '"') sb_putn(b, "\"\"", 2);
        else sb_putn(b, s, 1);
    }
    sb_puts(b, last ? "\"\r\n" : "\",");
}

static void admin_export(long long id) NORETURN;
static void admin_export(long long id)
{
    sqlite3_stmt *s = prep("SELECT code, label FROM sessions WHERE id = ?");
    BI(s, 1, id);
    if (sqlite3_step(s) != SQLITE_ROW) msg_page(404, "Not found", "No such class session.", "/admin", "Teacher admin");
    char *code = col_dup(s, 0), *label = col_dup(s, 1);
    sqlite3_finalize(s);
    char fname[96];
    size_t k = 0;
    for (const char *p = label; *p && k < 60; p++) {
        unsigned char c = (unsigned char)*p;
        fname[k++] = (char)(isalnum(c) ? c : '_');
    }
    fname[k] = 0;
    add_header("Content-Disposition: attachment; filename=\"scores-%s-%s.csv\"", fname, code);

    sb b = {0};
    char t1[64], t2[64], num[32];
    sb_puts(&b, "\"Last\",\"First\",\"Status\",\"Score\",\"Total\",\"Percent\",\"Started\",\"Submitted\"\r\n");
    s = prep("SELECT last, first, submitted, score, total, started FROM attempts WHERE session_id = ?"
             " ORDER BY last COLLATE NOCASE, first COLLATE NOCASE, id");
    BI(s, 1, id);
    while (sqlite3_step(s) == SQLITE_ROW) {
        int sub = sqlite3_column_type(s, 2) != SQLITE_NULL;
        csv_field(&b, col_str(s, 0), 0);
        csv_field(&b, col_str(s, 1), 0);
        csv_field(&b, sub ? "Submitted" : "In progress", 0);
        snprintf(num, sizeof num, "%lld", sub ? CI(s, 3) : 0);
        csv_field(&b, sub ? num : "", 0);
        snprintf(num, sizeof num, "%lld", CI(s, 4));
        csv_field(&b, sub ? num : "", 0);
        snprintf(num, sizeof num, "%d", pct(CI(s, 3), CI(s, 4)));
        csv_field(&b, sub ? num : "", 0);
        csv_field(&b, fmt_time(CI(s, 5), t1, sizeof t1, 1), 0);
        csv_field(&b, sub ? fmt_time(CI(s, 2), t2, sizeof t2, 1) : "", 1);
    }
    sqlite3_finalize(s);
    send_raw(200, "text/csv; charset=utf-8", b.p, b.n);
}

static void admin_newsession(const kvlist *F) NORETURN;
static void admin_newsession(const kvlist *F)
{
    admin_require_post(F);
    char *label = clean_text(kv_get(F, "label"), MAX_LABEL_BYTES);
    long tid;
    if (!*label || !to_long(kv_get(F, "test"), &tid)) redirect_to("/admin?e=5");
    sqlite3_stmt *s = prep("SELECT 1 FROM tests WHERE id = ?");
    BI(s, 1, tid);
    int ok = sqlite3_step(s) == SQLITE_ROW;
    sqlite3_finalize(s);
    if (!ok) redirect_to("/admin?e=5");
    for (int tries = 0; tries < 100; tries++) {
        char code[CODE_LEN + 1];
        for (int i = 0; i < CODE_LEN; i++) code[i] = CODE_ALPHABET[rand_below(sizeof CODE_ALPHABET - 1)];
        code[CODE_LEN] = 0;
        s = prep("INSERT INTO sessions(code, label, test_id, is_open, created) VALUES (?, ?, ?, 1, ?)");
        BT(s, 1, code);
        BT(s, 2, label);
        BI(s, 3, tid);
        BI(s, 4, time(NULL));
        int rc = sqlite3_step(s);
        sqlite3_finalize(s);
        if (rc == SQLITE_DONE) {
            char path[64];
            snprintf(path, sizeof path, "/admin/session?id=%lld", (long long)sqlite3_last_insert_rowid(db));
            redirect_to(path);
        }
        if ((rc & 0xff) != SQLITE_CONSTRAINT) die(sqlite3_errmsg(db));
    }
    die("could not generate a unique session code");
}

static long long post_id(const kvlist *F, const char *k)
{
    long v;
    if (!to_long(kv_get(F, k), &v) || v <= 0) msg_page(400, "Bad request", "Missing id.", "/admin", "Teacher admin");
    return v;
}

static void admin_toggle(const kvlist *F) NORETURN;
static void admin_toggle(const kvlist *F)
{
    admin_require_post(F);
    long long id = post_id(F, "id");
    sqlite3_stmt *s = prep("UPDATE sessions SET is_open = 1 - is_open WHERE id = ?");
    BI(s, 1, id);
    step_done(s);
    char path[64];
    snprintf(path, sizeof path, "/admin/session?id=%lld", id);
    redirect_to(path);
}

static void admin_reset(const kvlist *F) NORETURN;
static void admin_reset(const kvlist *F)
{
    admin_require_post(F);
    long long id = post_id(F, "id"), sid = post_id(F, "session");
    sqlite3_stmt *s = prep("DELETE FROM attempts WHERE id = ? AND session_id = ?");
    BI(s, 1, id);
    BI(s, 2, sid);
    step_done(s);
    char path[64];
    snprintf(path, sizeof path, "/admin/session?id=%lld", sid);
    redirect_to(path);
}

static void admin_delsession(const kvlist *F) NORETURN;
static void admin_delsession(const kvlist *F)
{
    admin_require_post(F);
    long long id = post_id(F, "id");
    sqlite3_stmt *s = prep("DELETE FROM sessions WHERE id = ?");
    BI(s, 1, id);
    step_done(s);
    redirect_to("/admin?m=2");
}

static void admin_deltest(const kvlist *F) NORETURN;
static void admin_deltest(const kvlist *F)
{
    admin_require_post(F);
    long long id = post_id(F, "id");
    sqlite3_stmt *s = prep("SELECT COUNT(*) FROM sessions WHERE test_id = ?");
    BI(s, 1, id);
    long long n = sqlite3_step(s) == SQLITE_ROW ? CI(s, 0) : 0;
    sqlite3_finalize(s);
    if (n) redirect_to("/admin?e=3");
    s = prep("DELETE FROM tests WHERE id = ?");
    BI(s, 1, id);
    step_done(s);
    redirect_to("/admin?m=4");
}

/* ------------------------------------------------------------------ */
/* CSV import                                                          */
/* ------------------------------------------------------------------ */
typedef struct { char **f; int n, cap; } csvrow;

static void row_clear(csvrow *r)
{
    for (int i = 0; i < r->n; i++) free(r->f[i]);
    r->n = 0;
}
static void row_add(csvrow *r, sb *fld)
{
    if (r->n == r->cap) {
        r->cap = r->cap ? r->cap * 2 : 8;
        r->f = realloc(r->f, (size_t)r->cap * sizeof *r->f);
        if (!r->f) die("out of memory");
    }
    r->f[r->n++] = sb_take(fld);
}
/* RFC 4180-style: quoted fields, doubled quotes, embedded commas and newlines, CRLF or LF */
static int csv_row(const char **pp, const char *end, csvrow *r)
{
    const char *p = *pp;
    sb fld = {0};
    int inq = 0;
    row_clear(r);
    if (p >= end) return 0;
    while (p < end) {
        char c = *p;
        if (inq) {
            if (c == '"') {
                if (p + 1 < end && p[1] == '"') { sb_putn(&fld, "\"", 1); p += 2; continue; }
                inq = 0;
                p++;
                continue;
            }
            sb_putn(&fld, &c, 1);
            p++;
            continue;
        }
        if (c == '"') { inq = 1; p++; continue; }
        if (c == ',') { row_add(r, &fld); p++; continue; }
        if (c == '\r' || c == '\n') {
            if (c == '\r' && p + 1 < end && p[1] == '\n') p++;
            p++;
            break;
        }
        sb_putn(&fld, &c, 1);
        p++;
    }
    row_add(r, &fld);
    *pp = p;
    return 1;
}

static long long import_csv(const char *name, const char *text, size_t len, int *added, int *skipped)
{
    const char *p = text, *end = text + len;
    csvrow r = {0};
    int first_row = 1;
    *added = *skipped = 0;
    if (len >= 3 && !memcmp(p, "\xEF\xBB\xBF", 3)) p += 3;

    exec_sql("BEGIN IMMEDIATE");
    sqlite3_stmt *t = prep("INSERT INTO tests(name, created) VALUES (?, ?)");
    BT(t, 1, name);
    BI(t, 2, time(NULL));
    step_done(t);
    long long tid = sqlite3_last_insert_rowid(db);
    sqlite3_stmt *q = prep("INSERT INTO questions(test_id, seq, prompt, opt0, opt1, opt2, opt3)"
                           " VALUES (?, ?, ?, ?, ?, ?, ?)");
    while (csv_row(&p, end, &r)) {
        char *f[5];
        int nonempty = 0;
        for (int i = 0; i < 5; i++) {
            f[i] = clean_text(i < r.n ? r.f[i] : "", MAX_TEXT_BYTES);
            if (*f[i]) nonempty++;
        }
        for (int i = 5; i < r.n; i++) {
            char *x = clean_text(r.f[i], 8);
            if (*x) nonempty++;
            free(x);
        }
        int keep = 1;
        if (!nonempty) keep = 0;
        else if (first_row) {
            first_row = 0;
            if (!strncasecmp(f[1], "question", 8)) keep = 0;
        }
        if (keep) {
            const char *prompt = strip_qnum(f[1]);
            const char *opts[MAX_OPTS] = {f[0], NULL, NULL, NULL};
            int no = 1;
            for (int i = 2; i < 5 && no < MAX_OPTS; i++)
                if (*f[i]) opts[no++] = f[i];
            if (!*f[0] || !*prompt || no < 2) {
                (*skipped)++;
            } else {
                (*added)++;
                BI(q, 1, tid);
                BI(q, 2, *added);
                BT(q, 3, prompt);
                for (int i = 0; i < MAX_OPTS; i++) {
                    if (opts[i]) BT(q, 4 + i, opts[i]);
                    else sqlite3_bind_null(q, 4 + i);
                }
                if (sqlite3_step(q) != SQLITE_DONE) die(sqlite3_errmsg(db));
                sqlite3_reset(q);
                sqlite3_clear_bindings(q);
            }
        }
        for (int i = 0; i < 5; i++) free(f[i]);
    }
    sqlite3_finalize(q);
    row_clear(&r);
    free(r.f);
    if (*added == 0) {
        exec_sql("ROLLBACK");
        return 0;
    }
    exec_sql("COMMIT");
    return tid;
}

static void admin_upload(const kvlist *F) NORETURN;
static void admin_upload(const kvlist *F)
{
    admin_require_post(F);
    char *name = clean_text(kv_get(F, "name"), 120);
    const kv_t *csv = kv_find(F, "csv");
    int added, skipped;
    if (!*name) admin_home(400, "Give the test a name.", NULL);
    if (!csv || csv->vlen == 0) admin_home(400, "Choose a CSV file to upload.", NULL);
    long long tid = import_csv(name, csv->v, csv->vlen, &added, &skipped);
    if (!tid)
        admin_home(400, "No questions were found in that file. Column A must hold the correct answer, column B the "
                        "question, and at least one of columns C-E a wrong answer.", NULL);
    char path[96];
    snprintf(path, sizeof path, "/admin/test?id=%lld&added=%d&skipped=%d", tid, added, skipped);
    redirect_to(path);
}

/* ------------------------------------------------------------------ */
/* command line                                                        */
/* ------------------------------------------------------------------ */
static void fix_owner(void)
{
    if (geteuid() != 0) return;
    struct passwd *pw = getpwnam("apache");
    if (!pw) return;
    static const char *sfx[] = {"", "-wal", "-shm"};
    char path[1100];
    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof path, "%s%s", dbpath, sfx[i]);
        if (chown(path, pw->pw_uid, pw->pw_gid) != 0 && errno != ENOENT) perror(path);
    }
    snprintf(path, sizeof path, "%s", dbpath);
    if (chown(dirname(path), pw->pw_uid, pw->pw_gid) != 0) perror(path);
}

static char *read_password(const char *prompt)
{
    if (isatty(STDIN_FILENO)) {
        char *p = getpass(prompt);
        return p ? xstrdup(p) : NULL;
    }
    char buf[512];
    if (!fgets(buf, sizeof buf, stdin)) return NULL;
    buf[strcspn(buf, "\r\n")] = 0;
    return xstrdup(buf);
}

static int cli(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "set-password")) {
        db_open();
        char *a = read_password("New teacher admin password: ");
        char *b = isatty(STDIN_FILENO) ? read_password("Type it again: ") : xstrdup(a);
        if (!a || !b || strcmp(a, b) != 0) { fprintf(stderr, "Passwords did not match.\n"); return 1; }
        if (strlen(a) < 8) { fprintf(stderr, "Use at least 8 characters.\n"); return 1; }
        config_set("admin_hash", make_hash(a));
        exec_sql("DELETE FROM admin_sessions");
        sqlite3_close(db);
        db = NULL;
        fix_owner();
        printf("Teacher admin password set (%s).\n", dbpath);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "import")) {
        FILE *fp = fopen(argv[3], "rb");
        if (!fp) { perror(argv[3]); return 1; }
        sb txt = {0};
        char buf[8192];
        size_t k;
        while ((k = fread(buf, 1, sizeof buf, fp)) > 0) sb_putn(&txt, buf, k);
        fclose(fp);
        db_open();
        int added, skipped;
        char *name = clean_text(argv[2], 120);
        long long tid = import_csv(name, txt.p ? txt.p : "", txt.n, &added, &skipped);
        sqlite3_close(db);
        db = NULL;
        fix_owner();
        if (!tid) { fprintf(stderr, "No questions found in %s\n", argv[3]); return 1; }
        printf("Imported \"%s\": %d questions, %d rows skipped (test id %lld).\n", name, added, skipped, tid);
        return 0;
    }
    fprintf(stderr, "usage:\n  %s set-password\n  %s import \"Test name\" questions.csv\n"
                    "Database: $TESTAPP_DB or %s\n", argv[0], argv[0], DEFAULT_DB);
    return 2;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */
int main(int argc, char **argv)
{
    if (!getenv("GATEWAY_INTERFACE")) return cli(argc, argv);
    cgi_mode = 1;

    const char *e;
    base = (e = getenv("SCRIPT_NAME")) ? e : "";
    is_https = (e = getenv("HTTPS")) && !strcasecmp(e, "on");
    const char *path = (e = getenv("PATH_INFO")) ? e : "";
    const char *method = (e = getenv("REQUEST_METHOD")) ? e : "GET";
    int post = !strcmp(method, "POST");

    if (!strcmp(path, "/app.js")) {
        add_header("Cache-Control: max-age=300");
        send_raw(200, "text/javascript; charset=utf-8", APP_JS, sizeof APP_JS - 1);
    }

    db_open();
    kvlist Q = {0}, F = {0};
    const char *qs = getenv("QUERY_STRING");
    if (qs) parse_urlenc(&Q, qs, strlen(qs));
    if (post) {
        const char *cl = getenv("CONTENT_LENGTH");
        const char *ct = getenv("CONTENT_TYPE");
        long n = 0;
        if (cl && (!to_long(cl, &n) || n < 0)) n = 0;
        if (n > MAX_BODY)
            msg_page(413, "Too large", "That upload is too large (limit 4 MB).", "/admin", "Teacher admin");
        char *body = malloc((size_t)n + 1);
        size_t got = 0;
        if (!body) die("out of memory");
        while (got < (size_t)n) {
            size_t k = fread(body + got, 1, (size_t)n - got, stdin);
            if (!k) break;
            got += k;
        }
        body[got] = 0;
        if (ct && !strncasecmp(ct, "multipart/form-data", 19)) {
            if (parse_multipart(&F, body, got, ct) != 0)
                msg_page(400, "Bad upload", "The upload could not be read. Try again.", "/admin", "Teacher admin");
        } else {
            parse_urlenc(&F, body, got);
        }
    }

    long v;
    if (!*path || !strcmp(path, "/")) {
        if (post) redirect_to("/");
        student_login_page(200, NULL, "", "", "");
    }
    if (!strcmp(path, "/start")) { if (post) student_start(&F); redirect_to("/"); }
    if (!strcmp(path, "/take")) student_take();
    if (!strcmp(path, "/save")) { if (post) student_save(&F); send_raw(405, "text/plain", "POST only\n", 10); }
    if (!strcmp(path, "/submit")) { if (post) student_submit(&F); redirect_to("/take"); }

    if (!strcmp(path, "/admin") || !strcmp(path, "/admin/")) {
        if (!admin_ok()) admin_login_page(200, NULL);
        const char *err = to_long(kv_get(&Q, "e"), &v) ? admin_errnote(v) : NULL;
        const char *note = to_long(kv_get(&Q, "m"), &v) ? admin_note(v) : NULL;
        admin_home(200, err, note);
    }
    if (!strcmp(path, "/admin/login")) { if (post) admin_login(&F); redirect_to("/admin"); }
    if (!strncmp(path, "/admin/", 7)) {
        if (post) {
            if (!strcmp(path, "/admin/logout")) admin_logout(&F);
            if (!strcmp(path, "/admin/newsession")) admin_newsession(&F);
            if (!strcmp(path, "/admin/toggle")) admin_toggle(&F);
            if (!strcmp(path, "/admin/reset")) admin_reset(&F);
            if (!strcmp(path, "/admin/delsession")) admin_delsession(&F);
            if (!strcmp(path, "/admin/deltest")) admin_deltest(&F);
            if (!strcmp(path, "/admin/upload")) admin_upload(&F);
        } else {
            if (!admin_ok()) redirect_to("/admin");
            long id = 0;
            to_long(kv_get(&Q, "id"), &id);
            if (!strcmp(path, "/admin/session")) admin_session(id);
            if (!strcmp(path, "/admin/live")) admin_live(id);
            if (!strcmp(path, "/admin/test")) admin_test(id, &Q);
            if (!strcmp(path, "/admin/export")) admin_export(id);
        }
    }
    msg_page(404, "Not found", "That page doesn't exist.", "/", "Back to sign-in");
}
