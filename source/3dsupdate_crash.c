/* Crash reports for the 3DS: the exception handler saves a small record on the SD card (registers and call-stack
 * addresses); at the next start the app asks the user, and only a yes sends it to Sentry. */
#include <3ds.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "3dsupdate_internal.h"

#define BUTTON_A      0x0001
#define BUTTON_B      0x0002
#define HANDLER_STACK 8192

static ctrupdate_crash_record rec;
static char crash_path[320];
static char crash_dsn[160];
static ExceptionHandler prev_handler;
static ERRF_ExceptionData exception_data;
static void *handler_stack;

enum { CP_UNCHECKED, CP_ASK, CP_SENDING, CP_SENT, CP_FAILED, CP_REFUSED, CP_DONE };
static int cp_state;
static int crash_popup(uint32_t down, void *vp);

/* Where the app's code is mapped, found in CrashInit: reading outside it would fault inside the handler. */
static uint32_t code_start, code_end;

static int in_code(uint32_t a)
{
    return a >= code_start && a < code_end && code_end - a >= 4;
}

/* Is v a return address: ARM or Thumb code right after a BL/BLX? */
static int return_address(uint32_t v)
{
    uint32_t a = v & ~1u;
    if (!in_code(a - 4)) return 0;
    if (v & 1) {
        uint16_t hi = *(volatile uint16_t *)(a - 4), lo = *(volatile uint16_t *)(a - 2);
        return (hi & 0xF800) == 0xF000 && (lo & 0xE800) == 0xE800;
    }
    uint32_t in = *(volatile uint32_t *)(a - 4);
    return (in & 0x0F000000) == 0x0B000000 || (in & 0xFE000000) == 0xFA000000 || (in & 0x0FFFFFF0) == 0x012FFF30;
}

static void crash_handler(ERRF_ExceptionInfo *excep, CpuRegisters *regs)
{
    memset(&rec.r, 0, sizeof rec.r); /* the app and version were filled in by CrashInit */
    rec.magic = CTRUPDATE_CRASH_MAGIC;
    rec.size = sizeof rec;
    rec.type = (uint32_t)excep->type;
    rec.fsr = excep->fsr;
    rec.far = excep->far;
    rec.cpsr = regs->cpsr;
    for (int i = 0; i < 13; i++)
        rec.r[i] = regs->r[i];
    rec.sp = regs->sp;
    rec.lr = regs->lr;
    rec.pc = regs->pc;
    rec.nframes = 0;
    memset(rec.frames, 0, sizeof rec.frames);
    if (return_address(regs->lr)) rec.frames[rec.nframes++] = regs->lr;

    /* No frame pointers: scan the stack for words that look like return addresses, but only inside the page the
     * stack pointer is in (or, on the main thread, up to the end of its stack): the next page may not be mapped. */
    uint32_t sp = regs->sp & ~3u, end = (sp & ~0xFFFu) + 0x1000u;
    if (sp >= 0x0F000000u && sp < 0x10000000u) end = 0x10000000u;
    for (uint32_t at = sp; at + 4 <= end && at < sp + 2048 && rec.nframes < CTRUPDATE_CRASH_FRAMES; at += 4) {
        uint32_t v = *(volatile uint32_t *)at;
        if (return_address(v)) rec.frames[rec.nframes++] = v;
    }
    rec.check = ctrupdate_crash_check(&rec);

    if (crash_path[0]) {
        FILE *f = fopen(crash_path, "wb");
        if (f) {
            fwrite(&rec, 1, sizeof rec, f);
            fclose(f);
        }
    }
    if (prev_handler) prev_handler(excep, regs); /* the system's crash screen; does not return */
    ERRF_ExceptionHandler(excep, regs);
}

int CTRUPDATE_CrashInit(const char *app, const char *version, const char *dsn, const char *path)
{
    char url[320];
    if (!app || !version || ctrupdate_crash_url(dsn, url, sizeof url) < 0) return -1;
    if (path && path[0]) {
        snprintf(crash_path, sizeof crash_path, "%s", path);
    } else {
        /* next to the app: sdmc:/3ds/MyApp/MyApp.3dsx -> sdmc:/3ds/MyApp/crash.bin */
        const char *f = ctrupdate_app_file();
        const char *slash = strrchr(f, '/');
        if (!slash) return -1;
        snprintf(crash_path, sizeof crash_path, "%.*s/crash.bin", (int)(slash - f), f);
    }
    snprintf(crash_dsn, sizeof crash_dsn, "%s", dsn);

    memset(&rec, 0, sizeof rec);
    snprintf(rec.app, sizeof rec.app, "%s", app);
    snprintf(rec.version, sizeof rec.version, "%s", version);
    ctrupdate_crash_popup = crash_popup; /* the Popup prompt (a no-op for apps that do not draw it) */
    cp_state = CP_UNCHECKED;

    MemInfo mem;
    PageInfo page;
    if (R_SUCCEEDED(svcQueryMemory(&mem, &page, (u32)CTRUPDATE_CrashInit & ~3u))) {
        code_start = mem.base_addr;
        code_end = mem.base_addr + mem.size;
    }

    u8 *tls = (u8 *)getThreadLocalStorage();
    ExceptionHandler cur = *(ExceptionHandler *)(tls + 0x40);
    if (cur == crash_handler) return 0; /* already in */
    prev_handler = cur;
    if (*(u32 *)(tls + 0x44) == 0) { /* libctru has none set: give it a stack of its own */
        if (!handler_stack) handler_stack = memalign(8, HANDLER_STACK);
        if (!handler_stack) return -1;
        threadOnException(crash_handler, (u8 *)handler_stack + HANDLER_STACK, &exception_data);
    } else {
        *(u32 *)(tls + 0x40) = (u32)crash_handler; /* the stack and data it already has */
        __dsb();
        __isb();
    }
    return 0;
}

void CTRUPDATE_CrashStop(void)
{
    u8 *tls = (u8 *)getThreadLocalStorage();
    if (*(ExceptionHandler *)(tls + 0x40) == crash_handler && prev_handler) {
        *(u32 *)(tls + 0x40) = (u32)prev_handler;
        __dsb();
        __isb();
    }
    ctrupdate_crash_popup = NULL;
}

/* Reads the saved record; 1 when there is a whole one. A damaged file is removed. */
static int load(ctrupdate_crash_record *out)
{
    if (!crash_path[0]) return 0;
    FILE *f = fopen(crash_path, "rb");
    if (!f) return 0;
    size_t got = fread(out, 1, sizeof *out, f);
    fclose(f);
    if (got == sizeof *out && ctrupdate_crash_valid(out)) return 1;
    unlink(crash_path);
    return 0;
}

int CTRUPDATE_CrashPending(void)
{
    static ctrupdate_crash_record tmp;
    return load(&tmp);
}

void CTRUPDATE_CrashDiscard(void)
{
    if (crash_path[0]) unlink(crash_path);
}

int CTRUPDATE_CrashSend(void)
{
    static ctrupdate_crash_record saved;
    static volatile int no_cancel;
    if (!load(&saved)) return 0;

    char url[320];
    if (ctrupdate_crash_url(crash_dsn, url, sizeof url) < 0) return -1;
    char *body = malloc(4096);
    if (!body) return -1;
    int len = ctrupdate_crash_envelope(&saved, body, 4096);
    if (len < 0) {
        free(body);
        unlink(crash_path);
        return -1;
    }
    int status = 0;
    if (ctrupdate_sys_net_up(&no_cancel) == 0) {
        status = ctrupdate_http_post(url, "application/x-sentry-envelope", body, (size_t)len, &no_cancel);
        ctrupdate_sys_net_down();
    }
    free(body);
    /* Sent, or refused for good (a wrong DSN or a bad event will not get better): drop it. No reply, a busy server
     * (429) or a server error: keep it for the next run. */
    if ((status >= 200 && status < 300) || (status >= 400 && status < 500 && status != 429)) unlink(crash_path);
    return status ? status : -1;
}

/* ── The prompt ─────────────────────────────────────────────────────────── */

int CTRUPDATE_CrashConsole(void)
{
    if (!CTRUPDATE_CrashPending()) return 0;
    printf("\n%s crashed the last time it ran.\nSend the crash report to help fix it?\n"
           "It holds the error, registers and call-stack\naddresses, the version, and your IP address as\n"
           "any internet request does. No files or names.\n\nA: Send   B: Don't send\n",
           rec.app);
    for (int frames = 0; frames < 60 * 20 && aptMainLoop(); frames++) { /* no answer: keep it for next time */
        hidScanInput();
        u32 down = hidKeysDown();
        if (down & BUTTON_B) {
            CTRUPDATE_CrashDiscard();
            printf("Not sent.\n");
            return 0;
        }
        if (down & BUTTON_A) {
            printf("Sending...\n");
            gfxFlushBuffers();
            int st = CTRUPDATE_CrashSend();
            if (st >= 200 && st < 300)
                printf("Sent. Thank you.\n");
            else if (st >= 400 && st < 500 && st != 429)
                printf("Refused, so it was dropped.\n");
            else
                printf("Couldn't send it. You'll be asked\nagain next time.\n");
            return st;
        }
        gspWaitForVBlank();
        gfxSwapBuffers();
    }
    return 0;
}

/* The prompt for GUI apps that draw CTRUPDATE_Popup: ask, send on a thread of its own, say what came of it. */
static volatile int send_running, send_status;

static void *send_thread(void *arg)
{
    (void)arg;
    send_status = CTRUPDATE_CrashSend();
    send_running = 0;
    return NULL;
}

static int crash_popup(uint32_t down, void *vp)
{
    ctrupdate_popup *p = vp;
    int a = (down & BUTTON_A) != 0, b = (down & BUTTON_B) != 0;

    if (cp_state == CP_UNCHECKED) cp_state = CTRUPDATE_CrashPending() ? CP_ASK : CP_DONE;
    if (cp_state == CP_DONE) return 0;

    if (cp_state == CP_ASK) {
        if (a) {
            send_running = 1;
            if (ctrupdate_sys_thread(send_thread) == 0) {
                cp_state = CP_SENDING;
            } else {
                send_running = 0;
                cp_state = CP_FAILED;
            }
        } else if (b) {
            CTRUPDATE_CrashDiscard();
            cp_state = CP_DONE;
            return 0;
        }
    } else if (cp_state == CP_SENDING) {
        if (!send_running) {
            int st = send_status;
            cp_state =
                (st >= 200 && st < 300) ? CP_SENT : (st >= 400 && st < 500 && st != 429 ? CP_REFUSED : CP_FAILED);
        }
    } else if (a || b) {
        cp_state = CP_DONE;
        return 0;
    }

    p->progress = -1;
    p->detail = "";
    p->title = "Crash report";
    switch (cp_state) {
    case CP_ASK:
        snprintf(p->text, sizeof p->text, "%s crashed last time. Send a report to help fix it?", rec.app);
        p->detail = "It has the error, the call stack and your IP address. No files or names.";
        p->hint = "A: Send    B: Don't send";
        break;
    case CP_SENDING:
        snprintf(p->text, sizeof p->text, "Sending...");
        p->hint = "";
        break;
    case CP_SENT:
        snprintf(p->text, sizeof p->text, "Sent. Thank you.");
        p->hint = "Press A to continue";
        break;
    case CP_REFUSED:
        snprintf(p->text, sizeof p->text, "The report was refused, so it was dropped.");
        p->hint = "Press A to continue";
        break;
    default:
        snprintf(p->text, sizeof p->text, "Could not send it. You will be asked again next start.");
        p->hint = "Press A to continue";
        break;
    }
    return 1;
}
