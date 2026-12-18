/* Crash record -> Sentry envelope. Plain C, so the desktop tests build it. */
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "3dsupdate_internal.h"

uint32_t ctrupdate_crash_check(const ctrupdate_crash_record *r)
{
    const uint32_t *w = (const uint32_t *)r;
    size_t n = offsetof(ctrupdate_crash_record, check) / 4;
    uint32_t sum = 0x9E3779B9u;
    for (size_t i = 0; i < n; i++)
        sum = ((sum << 5) | (sum >> 27)) ^ w[i];
    return sum;
}

int ctrupdate_crash_valid(const ctrupdate_crash_record *r)
{
    return r->magic == CTRUPDATE_CRASH_MAGIC && r->size == sizeof *r && r->nframes <= CTRUPDATE_CRASH_FRAMES &&
           r->check == ctrupdate_crash_check(r);
}

/* Appends to out[*n], never past cap; sets *n to cap on overflow. */
static void put(char *out, size_t cap, size_t *n, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void put(char *out, size_t cap, size_t *n, const char *fmt, ...)
{
    if (*n >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(out + *n, cap - *n, fmt, ap);
    va_end(ap);
    if (k < 0 || (size_t)k >= cap - *n)
        *n = cap;
    else
        *n += (size_t)k;
}

static void put_str(char *out, size_t cap, size_t *n, const char *s, size_t max)
{
    put(out, cap, n, "\"");
    for (size_t i = 0; i < max && s[i]; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\')
            put(out, cap, n, "\\%c", c);
        else if (c < 0x20 || c > 0x7e)
            put(out, cap, n, "?");
        else
            put(out, cap, n, "%c", c);
    }
    put(out, cap, n, "\"");
}

/* libctru's ERRF_ExceptionType. */
static const char *exception_name(uint32_t t)
{
    static const char *const names[] = {"Prefetch abort", "Data abort", "Undefined instruction", "VFP exception"};
    return t < sizeof names / sizeof *names ? names[t] : "Exception";
}

int ctrupdate_crash_envelope(const ctrupdate_crash_record *r, char *out, size_t cap)
{
    if (!ctrupdate_crash_valid(r)) return -1;
    size_t n = 0;

    /* The same record always gets the same id, so a resend is not counted twice. */
    uint64_t a = 1469598103934665603ull, b = 0x9E3779B97F4A7C15ull;
    const unsigned char *p = (const unsigned char *)r;
    for (size_t i = 0; i < sizeof *r; i++) {
        a = (a ^ p[i]) * 1099511628211ull;
        b = (b ^ p[i]) * 0x100000001B3ull + i;
    }
    char id[33];
    snprintf(id, sizeof id, "%016llx%016llx", (unsigned long long)a, (unsigned long long)b);

    put(out, cap, &n,
        "{\"event_id\":\"%s\",\"sdk\":{\"name\":\"lib3dsupdate\",\"version\":\"1\"}}\n{\"type\":\"event\"}\n", id);
    put(out, cap, &n, "{\"event_id\":\"%s\",\"platform\":\"native\",\"level\":\"fatal\",\"release\":", id);
    char rel[80];
    snprintf(rel, sizeof rel, "%.31s@%.31s", r->app, r->version);
    put_str(out, cap, &n, rel, sizeof rel);
    put(out, cap, &n,
        ",\"exception\":{\"values\":[{\"type\":\"%s\",\"value\":\"ARM11 exception at 0x%08x\","
        "\"mechanism\":{\"type\":\"ctr_exception\",\"handled\":false},\"stacktrace\":{\"frames\":[",
        exception_name(r->type), (unsigned)r->pc);
    for (uint32_t i = r->nframes; i-- > 0;) /* Sentry wants the oldest call first */
        put(out, cap, &n, "{\"instruction_addr\":\"0x%08x\"},", (unsigned)r->frames[i]);
    put(out, cap, &n, "{\"instruction_addr\":\"0x%08x\"}],\"registers\":{", (unsigned)r->pc);
    for (int i = 0; i < 13; i++)
        put(out, cap, &n, "\"r%d\":\"0x%08x\",", i, (unsigned)r->r[i]);
    put(out, cap, &n,
        "\"sp\":\"0x%08x\",\"lr\":\"0x%08x\",\"pc\":\"0x%08x\",\"cpsr\":\"0x%08x\",\"far\":\"0x%08x\","
        "\"fsr\":\"0x%08x\"",
        (unsigned)r->sp, (unsigned)r->lr, (unsigned)r->pc, (unsigned)r->cpsr, (unsigned)r->far, (unsigned)r->fsr);
    put(out, cap, &n, "}}}]},\"contexts\":{\"device\":{\"model\":\"Nintendo 3DS\",\"arch\":\"arm\"}}}\n");
    return n >= cap ? -1 : (int)n;
}

int ctrupdate_crash_url(const char *dsn, char *out, size_t cap)
{
    static const char https[] = "https://";
    if (!dsn || strncmp(dsn, https, sizeof https - 1)) return -1;
    const char *key = dsn + sizeof https - 1;
    const char *at = strchr(key, '@');
    if (!at || at == key) return -1;
    const char *host = at + 1, *slash = strchr(host, '/');
    if (!slash || slash == host || !slash[1]) return -1;
    const char *proj = slash + 1;
    size_t pl = strcspn(proj, "/?#");
    if (!pl) return -1;
    int k = snprintf(out, cap,
                     "https://%.*s/api/%.*s/envelope/?sentry_version=7&sentry_client=lib3dsupdate/1&sentry_key=%.*s",
                     (int)(slash - host), host, (int)pl, proj, (int)(at - key), key);
    return k < 0 || (size_t)k >= cap ? -1 : 0;
}
