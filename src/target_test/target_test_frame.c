/**
 * @file target_test_frame.c
 * @brief On-target KB-1 suite "frame_kb1": the air-frame decoder never writes past AirFrame_t (NOT flight software).
 *
 * @details
 * What is tested: `air_decode()` / `decode_raw()` in src/subsystems/comms/frame.c.
 * KB-1 (test/README.md) was a stack overflow: the LEN byte of a received frame
 * was used to copy into `AirFrame_t.payload[242]` before the HMAC tag was
 * checked, so anyone transmitting on the frequency could write up to 13 bytes
 * past the structure, in the stack of the transceiver task. The fix refuses
 * `LEN > AIR_PAYLOAD_MAX` and does the length sums in 16 bits.
 *
 * Why again on the target, if the host suite already covers it:
 * - the target is 32-bit (`uint8_t` sums, struct layout and stack frame differ);
 * - the compiler is arm-none-eabi-gcc -Og, not the host gcc with sanitizers;
 * - the buffers here live on a real FreeRTOS task stack of the transceiver
 *   task size (`TRANSCEIVER_STACK_SIZE`), where an overflow would corrupt real
 *   task data; and the HMAC runs on the real Cortex-M4 (timing is reported).
 *
 * Method (canary): each decode writes into an `AirFrame_t` placed inside a
 * struct with 16 canary bytes (0xC5) right after it. An overflow stays inside
 * that struct (the stack is not corrupted), so the test can count the changed
 * canary bytes and report it, instead of crashing. The received buffer is
 * filled with 0xEE so a copied byte can never equal the canary.
 *
 * Expected result with the fixed frame.c: 12 cases PASS. With the buggy frame.c
 * of the commit before the fix (the "before" image, see docs/testing/on-target.md) exactly
 * the cases 6, 7, 8, 9, 11 and 12 FAIL and cases 1-5 and 10 PASS.
 *
 * Host twins: every case with a host equivalent is named in its comment; the
 * host tests are in test/suites/test_comms_frame.c.
 *
 * This file has no HAL dependency (only tt_harness.h services), so it also
 * compiles on a PC with a small shim (target_test_checks.c plus a tt_now_us stub), which is how it is pre-checked.
 */

#include "tt_harness.h"
#include "frame.h"
#include "auth.h"
#include "types.h"
#include <stddef.h>
#include <string.h>


/** @brief Number of canary bytes after the decoded frame: more than the 13 bytes the worst LEN (255) writes past payload[]. */
#define KB1_CANARY_LEN   16u
/** @brief Canary byte value; any other value after air_decode() means it wrote past AirFrame_t. */
#define KB1_CANARY_BYTE  0xC5u
/** @brief Fill byte of the received buffer's payload area; differs from the canary so an overflow is always visible. */
#define KB1_FILL_BYTE    0xEEu
/** @brief Received-buffer size: 5 + 255 rounded up, larger than any read decode_raw() can do. */
#define KB1_RX_BUF_LEN   264u

/** @brief An AirFrame_t with a canary right after it, so writes past AirFrame_t.payload land in the canary. */
typedef struct {
    AirFrame_t frame;                  /**< Destination of air_decode(). */
    uint8_t    canary[KB1_CANARY_LEN]; /**< Guard bytes, KB1_CANARY_BYTE until overwritten. */
} kb1_guarded_frame_t;

_Static_assert(offsetof(kb1_guarded_frame_t, canary) == sizeof(AirFrame_t),
               "the canary must start right after AirFrame_t.payload");

/**
 * @brief Clears the frame and fills the canary with KB1_CANARY_BYTE.
 * @param g Guarded frame to prepare before calling air_decode().
 */
static void arm(kb1_guarded_frame_t *g)
{
    memset(&g->frame, 0, sizeof(g->frame));
    memset(g->canary, KB1_CANARY_BYTE, sizeof(g->canary));
}

/**
 * @brief Counts the canary bytes that air_decode() overwrote.
 * @param g Guarded frame after air_decode().
 * @return 0 if nothing was written past AirFrame_t, else the number of changed canary bytes.
 */
static unsigned damage(const kb1_guarded_frame_t *g)
{
    unsigned n = 0;
    for (unsigned i = 0; i < KB1_CANARY_LEN; i++) {
        if (g->canary[i] != KB1_CANARY_BYTE) { n++; }
    }
    return n;
}

/**
 * @brief Writes a header that passes every check before the length check.
 * @param buf   Received buffer (KB1_RX_BUF_LEN bytes); filled with KB1_FILL_BYTE first.
 * @param len   Value of the LEN field.
 * @param flags Value of the FLAGS field (AIR_FLAG_AUTH_TAG or 0).
 */
static void make_header(uint8_t *buf, uint8_t len, uint8_t flags)
{
    memset(buf, KB1_FILL_BYTE, KB1_RX_BUF_LEN);
    buf[0] = AIR_PROTOCOL_VER;
    buf[1] = AIR_TC;
    buf[2] = flags;
    buf[3] = 1;
    buf[4] = len;
}

/** @brief Valid 242-byte decode time in microseconds, measured by case 2 and printed at the end of the suite. */
static uint32_t s_valid_us;
/** @brief Refused LEN = 255 decode time in microseconds, measured by case 9. */
static uint32_t s_reject_us;

/**
 * @brief Checks that a refused frame returned -1 and left the canary untouched.
 * @param c  Case state.
 * @param rc Return value of air_decode().
 * @param g  Guarded frame after the call.
 */
static void check_refused(tt_case_ctx_t *c, int rc, const kb1_guarded_frame_t *g)
{
    tt_check_eq_i32(c, "rc", -1, rc);
    tt_check_eq_u32(c, "canary_damage", 0u, damage(g));
    tt_note(c, "rc=%d canary_damage=%u", rc, damage(g));
}

/**
 * @brief Case "layout_32bit": AirFrame_t has the size and payload offset the wire format assumes.
 * @details
 * - Arrange: none, only `sizeof` / `offsetof` of the 32-bit target.
 * - Expected (hdr:frame.h): `sizeof(AirFrame_t) == AIR_FRAME_HDR + AIR_PAYLOAD_MAX` (247, no
 *   padding) and `offsetof(payload) == AIR_FRAME_HDR` (5).
 * - Before the KB-1 fix: same result (the layout was never the bug); it is here because the canary method depends on it.
 * - Host twin: none (the host build checks it with a `_Static_assert`).
 * @param c Case state.
 */
static void case_layout_32bit(tt_case_ctx_t *c)
{
    tt_check_eq_u32(c, "sizeof", AIR_FRAME_HDR + AIR_PAYLOAD_MAX, (uint32_t)sizeof(AirFrame_t));
    tt_check_eq_u32(c, "payload_offset", AIR_FRAME_HDR, (uint32_t)offsetof(AirFrame_t, payload));
}

/**
 * @brief Case "roundtrip_max_payload_242": a 242-byte payload survives encode and decode.
 * @details
 * - Arrange: payload byte i = i*7+1, `air_encode(AIR_TC, seq 42, 242 bytes)`.
 * - Expected (hdr:frame.h, AIR_PAYLOAD_MAX): encode returns 255 (5 + 242 + 8-byte tag = AIR_FRAME_MAX);
 *   decode returns 0; len 242, type and seq match, payload identical, canary intact.
 * - Before the KB-1 fix: PASS (a valid frame was always accepted).
 * - Host twin: `test_encode_decode_roundtrip` (shorter payload) and `test_encode_accepts_242_rejects_243`.
 * @param c Case state.
 */
static void case_roundtrip_max_payload_242(tt_case_ctx_t *c)
{
    uint8_t tx[KB1_RX_BUF_LEN];
    uint8_t p[AIR_PAYLOAD_MAX];
    kb1_guarded_frame_t g;
    for (unsigned i = 0; i < AIR_PAYLOAD_MAX; i++) { p[i] = (uint8_t)(i * 7u + 1u); }

    uint8_t n = air_encode(tx, AIR_TC, 0, 42, p, AIR_PAYLOAD_MAX);
    arm(&g);
    uint32_t t0 = tt_now_us();
    int rc = air_decode(tx, n, &g.frame);
    s_valid_us = tt_now_us() - t0;

    tt_check_eq_u32(c, "encoded_len", AIR_FRAME_MAX, n);
    tt_check_eq_i32(c, "rc", 0, rc);
    tt_check_eq_u32(c, "len", AIR_PAYLOAD_MAX, g.frame.len);
    tt_check_eq_u32(c, "type", AIR_TC, g.frame.type);
    tt_check_eq_u32(c, "seq", 42u, g.frame.seq);
    tt_check_mem(c, "payload", p, g.frame.payload, AIR_PAYLOAD_MAX);
    tt_check_eq_u32(c, "canary_damage", 0u, damage(&g));
    tt_note(c, "decode_us=%lu", (unsigned long)s_valid_us);
}

/**
 * @brief Case "encode_rejects_243": the encoder refuses a payload above AIR_PAYLOAD_MAX.
 * @details
 * - Arrange: `air_encode()` with 243 payload bytes.
 * - Expected (hdr:frame.h, AIR_PAYLOAD_MAX = 242): returns 0 (error), nothing is built.
 * - Before the KB-1 fix: PASS (the encoder already checked).
 * - Host twin: `test_encode_accepts_242_rejects_243`.
 * @param c Case state.
 */
static void case_encode_rejects_243(tt_case_ctx_t *c)
{
    uint8_t tx[KB1_RX_BUF_LEN];
    uint8_t p[AIR_PAYLOAD_MAX + 1u];
    memset(p, 0x5A, sizeof(p));
    uint8_t n = air_encode(tx, AIR_TC, 0, 1, p, (uint8_t)(AIR_PAYLOAD_MAX + 1u));
    tt_check_eq_u32(c, "encoded_len", 0u, n);
}

/**
 * @brief Case "ack_roundtrip": an ACK frame encodes to 16 bytes and decodes back.
 * @details
 * - Arrange: `air_encode_ack(seq 7, ref type AIR_TC, ref seq 42)`.
 * - Expected (README:KB-2, 5 header + 3 body + 8 tag): 16 bytes; decode 0; type AIR_ACK,
 *   len 3, payload[0] = AIR_TC, payload[1] = 42.
 * - Before the KB-1 fix: PASS.
 * - Host twin: `test_ack_frame_is_16_bytes`.
 * @param c Case state.
 */
static void case_ack_roundtrip(tt_case_ctx_t *c)
{
    uint8_t buf[AIR_FRAME_MAX];
    kb1_guarded_frame_t g;
    uint8_t n = air_encode_ack(buf, 7, AIR_TC, 42);
    arm(&g);
    int rc = air_decode(buf, n, &g.frame);
    tt_check_eq_u32(c, "encoded_len", 16u, n);
    tt_check_eq_i32(c, "rc", 0, rc);
    tt_check_eq_u32(c, "type", AIR_ACK, g.frame.type);
    tt_check_eq_u32(c, "len", 3u, g.frame.len);
    tt_check_eq_u32(c, "ref_type", AIR_TC, g.frame.payload[0]);
    tt_check_eq_u32(c, "ref_seq", 42u, g.frame.payload[1]);
}

/**
 * @brief Case "tampered_242_rejected": flipping one payload bit of a valid 242-byte frame is refused.
 * @details
 * - Arrange: the frame of case 2, then `tx[105] ^= 1` (a payload byte).
 * - Expected (hdr:auth.h, spec §4.7): `air_decode()` returns -1: the HMAC-SHA256/8 tag no longer
 *   matches. It proves the authentication really runs on the target.
 * - Before the KB-1 fix: PASS.
 * - Host twin: `test_decode_rejects_tampered_payload`.
 * @param c Case state.
 */
static void case_tampered_242_rejected(tt_case_ctx_t *c)
{
    uint8_t tx[KB1_RX_BUF_LEN];
    uint8_t p[AIR_PAYLOAD_MAX];
    kb1_guarded_frame_t g;
    for (unsigned i = 0; i < AIR_PAYLOAD_MAX; i++) { p[i] = (uint8_t)(i * 7u + 1u); }
    uint8_t n = air_encode(tx, AIR_TC, 0, 42, p, AIR_PAYLOAD_MAX);
    tx[105] ^= 1u;
    arm(&g);
    int rc = air_decode(tx, n, &g.frame);
    tt_check_eq_i32(c, "rc", -1, rc);
}

/**
 * @brief Case "reject_len_250_full_frame": LEN = 250 in a full 255-byte frame is refused without an overflow.
 * @details
 * - Arrange: 255-byte frame, valid header, AUTH flag, LEN = 250 (5 + 250 fits the received bytes, but `payload[]` holds 242).
 * - Expected (README:KB-1, hdr:frame.h): rc = -1 and canary_damage = 0.
 * - Before the KB-1 fix: FAIL, rc = -1 but canary_damage = 8 (8 bytes written past payload[]).
 * - Host twin: `test_decode_rejects_len_above_payload_max`.
 * @param c Case state.
 */
static void case_reject_len_250_full_frame(tt_case_ctx_t *c)
{
    uint8_t buf[KB1_RX_BUF_LEN];
    kb1_guarded_frame_t g;
    make_header(buf, 250u, AIR_FLAG_AUTH_TAG);
    arm(&g);
    int rc = air_decode(buf, AIR_FRAME_MAX, &g.frame);
    check_refused(c, rc, &g);
}

/**
 * @brief Case "reject_len_243_full_frame": LEN = 243, the first value above the limit, is refused without an overflow.
 * @details
 * - Arrange: 255-byte frame, valid header, AUTH flag, LEN = 243.
 * - Expected (README:KB-1): rc = -1, canary_damage = 0. It is the boundary: 242 must be accepted (case 2) and 243 refused.
 * - Before the KB-1 fix: FAIL, canary_damage = 1 (one byte past payload[]).
 * - Host twin: `test_decode_rejects_len_243_without_overflow`.
 * @param c Case state.
 */
static void case_reject_len_243_full_frame(tt_case_ctx_t *c)
{
    uint8_t buf[KB1_RX_BUF_LEN];
    kb1_guarded_frame_t g;
    make_header(buf, 243u, AIR_FLAG_AUTH_TAG);
    arm(&g);
    int rc = air_decode(buf, AIR_FRAME_MAX, &g.frame);
    check_refused(c, rc, &g);
}

/**
 * @brief Case "reject_each_len_243_255": every LEN from 243 to 255 in a full frame is refused without an overflow.
 * @details
 * - Arrange: for each LEN 243..255 a 255-byte frame with that LEN.
 * - Expected (README:KB-1): every one returns -1 with canary_damage = 0 (bad=0).
 * - Before the KB-1 fix: FAIL with bad=13, first_len=243.
 * - Host twin: `test_decode_rejects_every_len_above_payload_max`.
 * @param c Case state.
 */
static void case_reject_each_len_243_255(tt_case_ctx_t *c)
{
    uint8_t buf[KB1_RX_BUF_LEN];
    kb1_guarded_frame_t g;
    unsigned bad = 0, first = 0;
    for (unsigned len = AIR_PAYLOAD_MAX + 1u; len <= 255u; len++) {
        make_header(buf, (uint8_t)len, AIR_FLAG_AUTH_TAG);
        arm(&g);
        int rc = air_decode(buf, AIR_FRAME_MAX, &g.frame);
        if (rc != -1 || damage(&g) != 0u) {
            if (bad == 0u) { first = len; }
            bad++;
        }
        tt_kick();
    }
    tt_check_eq_u32(c, "bad", 0u, bad);
    tt_note(c, "bad=%u first_len=%u", bad, first);
}

/**
 * @brief Case "reject_len_255_in_13_bytes": LEN = 255 in a 13-byte frame is refused without copying anything.
 * @details
 * - Arrange: 13 received bytes (5 header + 8 tag) whose header says LEN = 255, in a larger buffer.
 * - Expected (README:KB-1): rc = -1, canary_damage = 0. Also reports the refusal time.
 * - Before the KB-1 fix: FAIL, canary_damage = 13 (`(uint8_t)(5 + 255)` wrapped to 4).
 * - Host twin: `test_decode_rejects_wrapped_len_in_short_frame`.
 * @param c Case state.
 */
static void case_reject_len_255_in_13_bytes(tt_case_ctx_t *c)
{
    uint8_t buf[KB1_RX_BUF_LEN];
    kb1_guarded_frame_t g;
    make_header(buf, 255u, AIR_FLAG_AUTH_TAG);
    arm(&g);
    uint32_t t0 = tt_now_us();
    int rc = air_decode(buf, (uint8_t)(AIR_FRAME_HDR + AUTH_TAG_LEN), &g.frame);
    s_reject_us = tt_now_us() - t0;
    check_refused(c, rc, &g);
}

/**
 * @brief Case "reject_len_10_in_12_bytes": a LEN longer than the bytes received is refused.
 * @details
 * - Arrange: 12 received bytes, header says LEN = 10 (5 + 10 = 15 > 12).
 * - Expected (hdr:frame.h, README:KB-1): rc = -1, canary_damage = 0.
 * - Before the KB-1 fix: PASS (no wrap, LEN below 243); a regression guard.
 * - Host twin: `test_decode_rejects_len_longer_than_received`.
 * @param c Case state.
 */
static void case_reject_len_10_in_12_bytes(tt_case_ctx_t *c)
{
    uint8_t buf[KB1_RX_BUF_LEN];
    kb1_guarded_frame_t g;
    make_header(buf, 10u, AIR_FLAG_AUTH_TAG);
    arm(&g);
    int rc = air_decode(buf, 12u, &g.frame);
    check_refused(c, rc, &g);
}

/**
 * @brief Case "sweep_auth_len_0_255": no LEN from 0 to 255 in a full 255-byte frame is accepted or overflows.
 * @details
 * - Arrange: AUTH flag set, 255 received bytes, garbage tag, LEN = 0..255. For LEN <= 242 the decoder
 *   reaches the HMAC (243 times on the target) and the tag does not match.
 * - Expected (README:KB-1, spec §4.7): every LEN returns -1 with canary_damage = 0 (bad=0).
 * - Before the KB-1 fix: FAIL with bad=13, first_len=243.
 * - Host twin: none exactly; it extends `test_decode_rejects_every_len_above_payload_max` to every LEN.
 * @param c Case state.
 */
static void case_sweep_auth_len_0_255(tt_case_ctx_t *c)
{
    uint8_t buf[KB1_RX_BUF_LEN];
    kb1_guarded_frame_t g;
    unsigned bad = 0, first = 0;
    for (unsigned len = 0; len <= 255u; len++) {
        make_header(buf, (uint8_t)len, AIR_FLAG_AUTH_TAG);
        arm(&g);
        int rc = air_decode(buf, AIR_FRAME_MAX, &g.frame);
        if (rc != -1 || damage(&g) != 0u) {
            if (bad == 0u) { first = len; }
            bad++;
        }
        tt_kick();
    }
    tt_check_eq_u32(c, "bad", 0u, bad);
    tt_note(c, "bad=%u first_len=%u", bad, first);
}

/**
 * @brief Case "sweep_len_x_buflen_spec": for every (received length, LEN) pair, the header is accepted exactly when the spec says.
 * @details
 * - Arrange: FLAGS = 0, so `air_decode()` returns -1 right after `decode_raw()` (no HMAC, fast) and the
 *   return value is always -1. What shows whether `decode_raw()` accepted the frame is that it copied the
 *   header: `frame.ver` becomes AIR_PROTOCOL_VER. For all 256 x 256 pairs (buf_len b = 0..255, LEN l = 0..255):
 *   `expected = b >= 5 && l <= 242 && 5 + l <= b` (a frame needs its header, its payload must fit
 *   `AirFrame_t.payload` and must have been received).
 * - Expected (hdr:frame.h, README:KB-1): no violation, where a violation is rc != -1,
 *   accepted != expected or canary_damage != 0 (violations=0, checked=65536).
 * - Before the KB-1 fix: FAIL, violations=1291 with first_buf_len=5, first_len=251.
 * - Host twin: none; this exhaustive sweep is only in the on-target suite.
 * @param c Case state.
 */
static void case_sweep_len_x_buflen_spec(tt_case_ctx_t *c)
{
    uint8_t buf[KB1_RX_BUF_LEN];
    kb1_guarded_frame_t g;
    unsigned long violations = 0;
    unsigned first_b = 0, first_l = 0;

    make_header(buf, 0u, 0x00u);
    for (unsigned b = 0; b <= 255u; b++) {
        for (unsigned l = 0; l <= 255u; l++) {
            buf[4] = (uint8_t)l;
            memset(g.canary, KB1_CANARY_BYTE, sizeof(g.canary));
            g.frame.ver = 0;
            int rc = air_decode(buf, (uint8_t)b, &g.frame);
            bool accepted = (g.frame.ver == AIR_PROTOCOL_VER);
            bool expected = (b >= AIR_FRAME_HDR) && (l <= AIR_PAYLOAD_MAX) && (AIR_FRAME_HDR + l <= b);
            if (rc != -1 || accepted != expected || damage(&g) != 0u) {
                if (violations == 0u) { first_b = b; first_l = l; }
                violations++;
            }
        }
        tt_kick();
    }
    tt_check_eq_u32(c, "violations", 0u, (uint32_t)violations);
    tt_note(c, "checked=65536 violations=%lu first_buf_len=%u first_len=%u", violations, first_b, first_l);
}

/** @brief Case table of the suite; names are the ones used since the first target-test image (TS-10). */
static const tt_case_t s_cases[] = {
    TT_CASE("layout_32bit",               case_layout_32bit,               TT_CTX_RUNNER, 0,     "hdr:frame.h",           "none",                                               "none", NULL),
    TT_CASE("roundtrip_max_payload_242",  case_roundtrip_max_payload_242,  TT_CTX_RUNNER, 0,     "hdr:frame.h",           "test_encode_decode_roundtrip",                       "none", NULL),
    TT_CASE("encode_rejects_243",         case_encode_rejects_243,         TT_CTX_RUNNER, 0,     "hdr:frame.h",           "test_encode_accepts_242_rejects_243",                "none", NULL),
    TT_CASE("ack_roundtrip",              case_ack_roundtrip,              TT_CTX_RUNNER, 0,     "README:KB-2",           "test_ack_frame_is_16_bytes",                         "none", NULL),
    TT_CASE("tampered_242_rejected",      case_tampered_242_rejected,      TT_CTX_RUNNER, 0,     "hdr:auth.h",            "test_decode_rejects_tampered_payload",               "none", NULL),
    TT_CASE("reject_len_250_full_frame",  case_reject_len_250_full_frame,  TT_CTX_RUNNER, 0,     "README:KB-1",           "test_decode_rejects_len_above_payload_max",          "none", "KB-1"),
    TT_CASE("reject_len_243_full_frame",  case_reject_len_243_full_frame,  TT_CTX_RUNNER, 0,     "README:KB-1",           "test_decode_rejects_len_243_without_overflow",       "none", "KB-1"),
    TT_CASE("reject_each_len_243_255",    case_reject_each_len_243_255,    TT_CTX_RUNNER, 0,     "README:KB-1",           "test_decode_rejects_every_len_above_payload_max",    "none", "KB-1"),
    TT_CASE("reject_len_255_in_13_bytes", case_reject_len_255_in_13_bytes, TT_CTX_RUNNER, 0,     "README:KB-1",           "test_decode_rejects_wrapped_len_in_short_frame",     "none", "KB-1"),
    TT_CASE("reject_len_10_in_12_bytes",  case_reject_len_10_in_12_bytes,  TT_CTX_RUNNER, 0,     "hdr:frame.h",           "test_decode_rejects_len_longer_than_received",       "none", NULL),
    TT_CASE("sweep_auth_len_0_255",       case_sweep_auth_len_0_255,       TT_CTX_RUNNER, 15000, "README:KB-1",           "none",                                               "none", "KB-1"),
    TT_CASE("sweep_len_x_buflen_spec",    case_sweep_len_x_buflen_spec,    TT_CTX_RUNNER, 15000, "README:KB-1",           "none",                                               "none", "KB-1"),
};

/** @brief The suite: one shared boot (the cases only use stack buffers; TS-5 allows it). */
const tt_suite_t tt_suite_frame_kb1 = { "frame_kb1", 0u, false, s_cases, sizeof(s_cases) / sizeof(s_cases[0]), 0u };
