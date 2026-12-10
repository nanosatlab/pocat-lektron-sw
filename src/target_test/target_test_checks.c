/**
 * @file target_test_checks.c
 * @brief Check functions of the on-target test harness: tt_check(), tt_block(), tt_note() and the typed helpers (NOT flight software).
 *
 * @details
 * HAL-free on purpose (only stdio, string and stdarg), so the same file is
 * compiled on a PC together with a small shim to pre-check pure suites
 * (frame_kb1, comms_frame) before they go on the board. Verdict rules (TS-3):
 * - a case starts as TT_PASS;
 * - the first failed check turns it into TT_FAIL and keeps its text; later
 *   failed checks only count;
 * - tt_block() turns it into TT_BLOCKED unless it already failed;
 * - tt_check_* helpers print expected and actual values (TS-4), never captured from a run.
 */

#include "tt_harness.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

bool tt_check(tt_case_ctx_t *c, bool ok, const char *chk, const char *fmt, ...)
{
    c->checks++;
    if (!ok && c->result == TT_PASS) {
        c->result = TT_FAIL;
        size_t n = (size_t)snprintf(c->chk, sizeof(c->chk), "chk=%s", chk);
        if (fmt != NULL && n < sizeof(c->chk) - 2u) {
            c->chk[n++] = ' ';
            va_list ap;
            va_start(ap, fmt);
            (void)vsnprintf(c->chk + n, sizeof(c->chk) - n, fmt, ap);
            va_end(ap);
        }
    }
    return ok;
}

void tt_block(tt_case_ctx_t *c, const char *fmt, ...)
{
    if (c->result == TT_PASS) {
        c->result = TT_BLOCKED;
        size_t n = (size_t)snprintf(c->chk, sizeof(c->chk), "reason=");
        va_list ap;
        va_start(ap, fmt);
        (void)vsnprintf(c->chk + n, sizeof(c->chk) - n, fmt, ap);
        va_end(ap);
    }
}

void tt_note(tt_case_ctx_t *c, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(c->note, sizeof(c->note), fmt, ap);
    va_end(ap);
}

bool tt_check_eq_u32(tt_case_ctx_t *c, const char *chk, uint32_t exp, uint32_t act)
{
    return tt_check(c, exp == act, chk, "exp=0x%lX act=0x%lX", (unsigned long)exp, (unsigned long)act);
}

bool tt_check_eq_i32(tt_case_ctx_t *c, const char *chk, int32_t exp, int32_t act)
{
    return tt_check(c, exp == act, chk, "exp=%ld act=%ld", (long)exp, (long)act);
}

bool tt_check_mem(tt_case_ctx_t *c, const char *chk, const void *exp, const void *act, size_t n)
{
    const uint8_t *e = (const uint8_t *)exp;
    const uint8_t *a = (const uint8_t *)act;
    size_t i = 0;
    while (i < n && e[i] == a[i]) { i++; }
    if (i == n) {
        return tt_check(c, true, chk, NULL);
    }
    return tt_check(c, false, chk, "first_diff_at=%u exp=0x%02X act=0x%02X", (unsigned)i, e[i], a[i]);
}

bool tt_check_near_u32(tt_case_ctx_t *c, const char *chk, uint32_t exp, uint32_t tol, uint32_t act)
{
    bool ok = (act + tol >= exp) && (act <= exp + tol);
    return tt_check(c, ok, chk, "exp=%lu+-%lu act=%lu", (unsigned long)exp, (unsigned long)tol, (unsigned long)act);
}
