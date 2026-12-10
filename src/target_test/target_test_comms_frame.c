/**
 * @file target_test_comms_frame.c
 * @brief On-target suite "comms_frame": frame authentication, encode/decode and the duplicate ring (NOT flight software).
 *
 * @details
 * **Context.** Host twin: test/suites/test_comms_frame.c (23 tests). Real modules on the board:
 * src/subsystems/comms/frame.c, dedup.c and auth.c (compiled for the Cortex-M4 with arm-none-eabi-gcc -Og).
 *
 * **Classes.**
 * - A (14 cases): encode/decode (11) and the duplicate ring (3), against the real `frame.o`, `dedup.o`.
 * - B (3 cases): the SHA-256 and HMAC known-answer tests need the `static` helpers of auth.c. This file
 *   includes a private copy of auth.c with `auth_tag` / `auth_verify` renamed (`tt_auth_tag_copy`,
 *   `tt_auth_verify_copy`) so it does not clash with the real `auth.o`; the copy is the same source compiled
 *   here, the key is passed explicitly, so these cases do not depend on the board's PSK.
 * - Mapped, not duplicated (5): the five KB-1 host tests are covered by the suite `frame_kb1`
 *   (`reject_len_250_full_frame`, `reject_len_243_full_frame`, `reject_each_len_243_255`,
 *   `reject_len_255_in_13_bytes`, `reject_len_10_in_12_bytes`).
 * - C (1 host test, `psk_is_test_key`): the board uses the development or flight PSK, not the test key. The
 *   weaker target-only equivalent `tgt_psk_fingerprint` reports the first 4 bytes of SHA-256(PSK), never the key.
 *
 * **Regions.** None. **Isolation.** One shared boot (TS-5); every case uses stack buffers only.
 * **Injections.** None.
 */

#include "tt_harness.h"
#include "frame.h"
#include "dedup.h"
#include "types.h"
#include <stddef.h>
#include <string.h>

/* Private copy of auth.c: the public functions are renamed so the real auth.o is not duplicated. */
#define auth_tag    tt_auth_tag_copy
#define auth_verify tt_auth_verify_copy
#include "../subsystems/comms/auth.c"
#undef auth_tag
#undef auth_verify

/**
 * @brief Case "sha256_abc_known_answer": SHA-256("abc") matches the FIPS 180-4 test vector.
 * @details
 * - Arrange: the 3 bytes "abc" through `sha256_init`, `sha256_update`, `sha256_final`.
 * - Expected (FIPS 180-4, Appendix B.1): `ba7816bf 8f01cfea 414140de 5dae2223 b00361a3 96177a9c b410ff61 f20015ad`.
 * - Injection: none (class B: private copy of auth.c).
 * - Host twin: `test_sha256_abc_known_answer`.
 * @param c Case state.
 */
static void case_sha256_abc_known_answer(tt_case_ctx_t *c)
{
    static const uint8_t expected[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad };
    sha256_ctx_t ctx;
    uint8_t digest[32];
    sha256_init(&ctx);
    sha256_update(&ctx, (const uint8_t *)"abc", 3);
    sha256_final(&ctx, digest);
    tt_check_mem(c, "digest", expected, digest, 32);
}

/**
 * @brief Case "hmac_rfc4231_case2_first8": HMAC-SHA256 matches RFC 4231 test case 2 (first 8 bytes).
 * @details
 * - Arrange: key "Jefe" padded with zeros to 16 bytes (HMAC pads short keys with zeros, so the result is
 *   the same as the RFC's 4-byte key), message "what do ya want for nothing?" (28 bytes).
 * - Expected (RFC 4231 §4.3, test case 2): the first 8 bytes of the HMAC are `5b dc c1 46 bf 60 75 4e`.
 * - Injection: none (class B).
 * - Host twin: `test_hmac_rfc4231_case2_first8`.
 * @param c Case state.
 */
static void case_hmac_rfc4231_case2_first8(tt_case_ctx_t *c)
{
    static const uint8_t expected[8] = { 0x5b,0xdc,0xc1,0x46,0xbf,0x60,0x75,0x4e };
    uint8_t key[AUTH_PSK_LEN] = { 'J','e','f','e' };
    uint8_t tag[AUTH_TAG_LEN];
    hmac_sha256_8(key, (const uint8_t *)"what do ya want for nothing?", 28, NULL, 0, tag);
    tt_check_mem(c, "tag", expected, tag, 8);
}

/**
 * @brief Case "hmac_two_part_input_equals_single_part": passing the message as header plus payload gives the tag of the whole message.
 * @details
 * - Arrange: the 28-byte message of RFC 4231 case 2 whole, and split as 5 + 23 bytes.
 * - Expected (hdr:auth.h: the tag covers `[VER|TYPE|FLAGS|SEQ|LEN|PAYLOAD]` as one stream): both tags are equal.
 * - Injection: none (class B).
 * - Host twin: `test_hmac_two_part_input_equals_single_part`.
 * @param c Case state.
 */
static void case_hmac_two_part_input_equals_single_part(tt_case_ctx_t *c)
{
    const char *msg = "what do ya want for nothing?";
    uint8_t key[AUTH_PSK_LEN] = { 'J','e','f','e' };
    uint8_t whole[AUTH_TAG_LEN], split[AUTH_TAG_LEN];
    hmac_sha256_8(key, (const uint8_t *)msg, 28, NULL, 0, whole);
    hmac_sha256_8(key, (const uint8_t *)msg, 5, (const uint8_t *)msg + 5, 23, split);
    tt_check_mem(c, "tags", whole, split, AUTH_TAG_LEN);
}

/**
 * @brief Case "tgt_psk_fingerprint": reports the PSK fingerprint and checks the PSK is not blank.
 * @details
 * - Arrange: SHA-256 of the 16-byte `COMMS_PSK` built into this image.
 * - Expected (hdr:auth.h: a 128-bit pre-shared key): the key is not all 0x00 or all 0xFF (an unset key). The first 4 bytes of the
 *   digest are printed as `psk_fp=` so a bench operator can tell which key an image carries; the key itself is never printed.
 * - Host twin: none (weaker target-only equivalent of the host `psk_is_test_key`, which cannot hold on a board built with another key).
 * @param c Case state.
 */
static void case_tgt_psk_fingerprint(tt_case_ctx_t *c)
{
    sha256_ctx_t ctx;
    uint8_t digest[32];
    unsigned zeros = 0, ones = 0;
    for (unsigned i = 0; i < AUTH_PSK_LEN; i++) {
        if (COMMS_PSK[i] == 0x00u) { zeros++; }
        if (COMMS_PSK[i] == 0xFFu) { ones++; }
    }
    sha256_init(&ctx);
    sha256_update(&ctx, COMMS_PSK, AUTH_PSK_LEN);
    sha256_final(&ctx, digest);
    tt_check(c, zeros != AUTH_PSK_LEN && ones != AUTH_PSK_LEN, "psk_not_blank", "exp=set act=blank");
    tt_note(c, "psk_fp=%02x%02x%02x%02x", digest[0], digest[1], digest[2], digest[3]);
}

/**
 * @brief Case "encode_decode_roundtrip": a frame encoded with `air_encode()` decodes back to the same contents.
 * @details
 * - Arrange: a TC, flag REQUIRES_ACK, seq 42, a 10-byte payload.
 * - Expected (hdr:auth.h: the encoder sets AUTH_TAG_PRESENT; hostdoc:test_encode_decode_roundtrip): decode returns 0; version, type, seq,
 *   length and payload unchanged; flags = REQUIRES_ACK | AUTH_TAG.
 * - Host twin: `test_encode_decode_roundtrip`.
 * @param c Case state.
 */
static void case_encode_decode_roundtrip(tt_case_ctx_t *c)
{
    uint8_t payload[10] = { 1,2,3,4,5,6,7,8,9,10 };
    uint8_t buf[AIR_FRAME_MAX];
    AirFrame_t out;
    memset(&out, 0, sizeof(out));
    uint8_t n = air_encode(buf, AIR_TC, AIR_FLAG_REQUIRES_ACK, 42, payload, sizeof(payload));
    tt_check(c, n > 0u, "encoded", "exp>0 act=%u", (unsigned)n);
    tt_check_eq_i32(c, "rc", 0, air_decode(buf, n, &out));
    tt_check_eq_u32(c, "ver", AIR_PROTOCOL_VER, out.ver);
    tt_check_eq_u32(c, "type", AIR_TC, out.type);
    tt_check_eq_u32(c, "flags", AIR_FLAG_REQUIRES_ACK | AIR_FLAG_AUTH_TAG, out.flags);
    tt_check_eq_u32(c, "seq", 42u, out.seq);
    tt_check_eq_u32(c, "len", sizeof(payload), out.len);
    tt_check_mem(c, "payload", payload, out.payload, sizeof(payload));
}

/**
 * @brief Case "encode_sets_auth_flag_and_total_length": the encoder sets AUTH_TAG and returns header + payload + tag as the length.
 * @details
 * - Arrange: a 7-byte payload.
 * - Expected (hdr:auth.h, AIR_FRAME_HDR = 5, AUTH_TAG_LEN = 8): length = 5 + 7 + 8 = 20; byte 2 has AUTH_TAG set; byte 4 (LEN) = 7.
 * - Host twin: `test_encode_sets_auth_flag_and_total_length`.
 * @param c Case state.
 */
static void case_encode_sets_auth_flag_and_total_length(tt_case_ctx_t *c)
{
    uint8_t payload[7] = { 0 };
    uint8_t buf[AIR_FRAME_MAX];
    uint8_t n = air_encode(buf, AIR_TM, 0x00, 1, payload, sizeof(payload));
    tt_check_eq_u32(c, "total", AIR_FRAME_HDR + sizeof(payload) + AUTH_TAG_LEN, n);
    tt_check_eq_u32(c, "auth_flag", AIR_FLAG_AUTH_TAG, buf[2] & AIR_FLAG_AUTH_TAG);
    tt_check_eq_u32(c, "len_byte", sizeof(payload), buf[4]);
}

/**
 * @brief Case "decode_rejects_tampered_payload": one flipped payload bit makes `air_decode()` reject the frame.
 * @details
 * - Arrange: a valid 10-byte-payload frame; flip bit 0 of payload byte 3.
 * - Expected (hdr:auth.h, spec §4.7: a forged frame is dropped): -1.
 * - Host twin: `test_decode_rejects_tampered_payload`.
 * @param c Case state.
 */
static void case_decode_rejects_tampered_payload(tt_case_ctx_t *c)
{
    uint8_t payload[10] = { 1,2,3,4,5,6,7,8,9,10 };
    uint8_t buf[AIR_FRAME_MAX];
    AirFrame_t out;
    uint8_t n = air_encode(buf, AIR_TC, 0, 1, payload, sizeof(payload));
    buf[AIR_FRAME_HDR + 3] ^= 0x01;
    tt_check_eq_i32(c, "rc", -1, air_decode(buf, n, &out));
}

/**
 * @brief Case "decode_rejects_tampered_header": a modified header byte (SEQ) is rejected because the tag covers the header.
 * @details
 * - Arrange: a valid frame; flip bit 0 of SEQ (byte 3).
 * - Expected (hdr:auth.h: the tag covers `[VER|TYPE|FLAGS|SEQ|LEN|PAYLOAD]`): -1.
 * - Host twin: `test_decode_rejects_tampered_header`.
 * @param c Case state.
 */
static void case_decode_rejects_tampered_header(tt_case_ctx_t *c)
{
    uint8_t payload[4] = { 1,2,3,4 };
    uint8_t buf[AIR_FRAME_MAX];
    AirFrame_t out;
    uint8_t n = air_encode(buf, AIR_TC, 0, 1, payload, sizeof(payload));
    buf[3] ^= 0x01;
    tt_check_eq_i32(c, "rc", -1, air_decode(buf, n, &out));
}

/**
 * @brief Case "decode_rejects_wrong_version": a frame with another protocol version is rejected.
 * @details
 * - Arrange: a valid frame; set byte 0 to AIR_PROTOCOL_VER + 1.
 * - Expected (hdr:types.h `AIR_PROTOCOL_VER`): -1.
 * - Host twin: `test_decode_rejects_wrong_version`.
 * @param c Case state.
 */
static void case_decode_rejects_wrong_version(tt_case_ctx_t *c)
{
    uint8_t payload[4] = { 1,2,3,4 };
    uint8_t buf[AIR_FRAME_MAX];
    AirFrame_t out;
    uint8_t n = air_encode(buf, AIR_TC, 0, 1, payload, sizeof(payload));
    buf[0] = AIR_PROTOCOL_VER + 1u;
    tt_check_eq_i32(c, "rc", -1, air_decode(buf, n, &out));
}

/**
 * @brief Case "decode_rejects_missing_auth_flag": a frame without AUTH_TAG is dropped even if the rest is intact.
 * @details
 * - Arrange: a valid frame; clear AUTH_TAG in FLAGS.
 * - Expected (hdr:auth.h, spec §4.7: the OBC drops all unauthenticated frames): -1.
 * - Host twin: `test_decode_rejects_missing_auth_flag`.
 * @param c Case state.
 */
static void case_decode_rejects_missing_auth_flag(tt_case_ctx_t *c)
{
    uint8_t payload[4] = { 1,2,3,4 };
    uint8_t buf[AIR_FRAME_MAX];
    AirFrame_t out;
    uint8_t n = air_encode(buf, AIR_TC, 0, 1, payload, sizeof(payload));
    buf[2] &= (uint8_t)~AIR_FLAG_AUTH_TAG;
    tt_check_eq_i32(c, "rc", -1, air_decode(buf, n, &out));
}

/**
 * @brief Case "decode_rejects_truncated_frame": a truncated frame is rejected however short it is.
 * @details
 * - Arrange: a valid 10-byte-payload frame of length n; decode with n - 1 (tag one byte short), 5 + 3 (payload cut),
 *   4 (shorter than the header) and 0.
 * - Expected (hdr:frame.h: a frame needs its 5-byte header and `5 + LEN + 8` bytes): -1 for all four, and no read past the length given.
 * - Host twin: `test_decode_rejects_truncated_frame`.
 * @param c Case state.
 */
static void case_decode_rejects_truncated_frame(tt_case_ctx_t *c)
{
    uint8_t payload[10] = { 1,2,3,4,5,6,7,8,9,10 };
    uint8_t buf[AIR_FRAME_MAX];
    AirFrame_t out;
    uint8_t n = air_encode(buf, AIR_TC, 0, 1, payload, sizeof(payload));
    tt_check_eq_i32(c, "tag_one_byte_short", -1, air_decode(buf, (uint8_t)(n - 1), &out));
    tt_check_eq_i32(c, "payload_cut", -1, air_decode(buf, (uint8_t)(AIR_FRAME_HDR + 3), &out));
    tt_check_eq_i32(c, "shorter_than_header", -1, air_decode(buf, (uint8_t)(AIR_FRAME_HDR - 1), &out));
    tt_check_eq_i32(c, "empty", -1, air_decode(buf, 0, &out));
}

/**
 * @brief Case "retx_flag_does_not_change_tag": IS_RETX is not covered by the tag, so a retransmission can be marked without re-signing.
 * @details
 * - Arrange: the same frame encoded without and with IS_RETX; then IS_RETX set by hand on an encoded frame.
 * - Expected (hostdoc:test_retx_flag_does_not_change_tag, spec §4.7; `auth_tag()` masks the flag): same length, different FLAGS byte, identical
 *   8-byte tag, the second decodes with IS_RETX visible, and the hand-marked frame still decodes (0).
 * - Host twin: `test_retx_flag_does_not_change_tag`.
 * @param c Case state.
 */
static void case_retx_flag_does_not_change_tag(tt_case_ctx_t *c)
{
    uint8_t payload[6] = { 9,8,7,6,5,4 };
    uint8_t a[AIR_FRAME_MAX], b[AIR_FRAME_MAX];
    AirFrame_t out;
    uint8_t na = air_encode(a, AIR_TC, 0, 3, payload, sizeof(payload));
    uint8_t nb = air_encode(b, AIR_TC, AIR_FLAG_IS_RETX, 3, payload, sizeof(payload));
    tt_check_eq_u32(c, "same_length", na, nb);
    tt_check(c, a[2] != b[2], "flags_differ", "exp=different act=equal");
    tt_check_mem(c, "tags_equal", &a[na - AUTH_TAG_LEN], &b[nb - AUTH_TAG_LEN], AUTH_TAG_LEN);
    tt_check_eq_i32(c, "decode_with_retx", 0, air_decode(b, nb, &out));
    tt_check_eq_u32(c, "retx_visible", AIR_FLAG_IS_RETX, out.flags & AIR_FLAG_IS_RETX);
    a[2] |= AIR_FLAG_IS_RETX;
    tt_check_eq_i32(c, "hand_marked_decodes", 0, air_decode(a, na, &out));
}

/**
 * @brief Case "encode_accepts_242_rejects_243": the largest payload is 242 bytes (a 255-byte frame); 243 is refused.
 * @details
 * - Arrange: encode 242 bytes and decode; encode 243 bytes.
 * - Expected (hdr:frame.h `AIR_PAYLOAD_MAX` = 242 = 255 - 5 - 8): 242 gives 255 bytes and decodes with len 242; 243 returns 0 (error).
 * - Host twin: `test_encode_accepts_242_rejects_243`.
 * @param c Case state.
 */
static void case_encode_accepts_242_rejects_243(tt_case_ctx_t *c)
{
    uint8_t payload[243];
    uint8_t buf[AIR_FRAME_MAX + 1];
    AirFrame_t out;
    memset(payload, 0xA5, sizeof(payload));
    uint8_t n = air_encode(buf, AIR_DATA, 0, 1, payload, 242);
    tt_check_eq_u32(c, "len_242", AIR_FRAME_MAX, n);
    tt_check_eq_i32(c, "decode_242", 0, air_decode(buf, n, &out));
    tt_check_eq_u32(c, "decoded_len", 242u, out.len);
    tt_check_eq_u32(c, "len_243", 0u, air_encode(buf, AIR_DATA, 0, 1, payload, 243));
}

/**
 * @brief Case "ack_frame_is_16_bytes": an ACK frame is 16 bytes (5 header + 3 body + 8 tag) and carries the type and seq it acknowledges.
 * @details
 * - Arrange: `air_encode_ack(own seq 9, ref type TC, ref seq 4)`.
 * - Expected (hostdoc:test_ack_frame_is_16_bytes, body = [ref_type, ref_seq, 0]; README:KB-2): 16 bytes = AIR_FRAME_HDR + 3 + AUTH_TAG_LEN; decode 0;
 *   type AIR_ACK; payload[0] = AIR_TC; payload[1] = 4.
 * - Host twin: `test_ack_frame_is_16_bytes`.
 * @param c Case state.
 */
static void case_ack_frame_is_16_bytes(tt_case_ctx_t *c)
{
    uint8_t buf[AIR_FRAME_MAX];
    AirFrame_t out;
    uint8_t n = air_encode_ack(buf, 9, AIR_TC, 4);
    tt_check_eq_u32(c, "length", AIR_FRAME_HDR + 3u + AUTH_TAG_LEN, n);
    tt_check_eq_i32(c, "rc", 0, air_decode(buf, n, &out));
    tt_check_eq_u32(c, "type", AIR_ACK, out.type);
    tt_check_eq_u32(c, "ref_type", AIR_TC, out.payload[0]);
    tt_check_eq_u32(c, "ref_seq", 4u, out.payload[1]);
}

/**
 * @brief Case "nack_frame_carries_reason": a NACK frame is 16 bytes, verifies and carries the reason in its third body byte.
 * @details
 * - Arrange: `air_encode_nack(own seq 9, ref type TC, ref seq 4, NACK_UNKNOWN_TC_ID)`.
 * - Expected (hostdoc:test_nack_frame_carries_reason, hdr:types.h `NACK_UNKNOWN_TC_ID`): 16 bytes, decode 0, type AIR_NACK, payload[2] = NACK_UNKNOWN_TC_ID.
 * - Host twin: `test_nack_frame_carries_reason`.
 * @param c Case state.
 */
static void case_nack_frame_carries_reason(tt_case_ctx_t *c)
{
    uint8_t buf[AIR_FRAME_MAX];
    AirFrame_t out;
    uint8_t n = air_encode_nack(buf, 9, AIR_TC, 4, NACK_UNKNOWN_TC_ID);
    tt_check_eq_u32(c, "length", 16u, n);
    tt_check_eq_i32(c, "rc", 0, air_decode(buf, n, &out));
    tt_check_eq_u32(c, "type", AIR_NACK, out.type);
    tt_check_eq_u32(c, "reason", NACK_UNKNOWN_TC_ID, out.payload[2]);
}

/**
 * @brief Case "dedup_finds_added_entry": an entry added to the ring is found again and returns its cached ACK.
 * @details
 * - Arrange: an empty ring; add (TC, seq 5, ack A1 A2 A3).
 * - Expected (hostdoc:test_dedup_finds_added_entry, hdr:dedup.h): the empty ring finds nothing; (TC, 5) is found with the 3 ACK bytes;
 *   the same seq with another type, and the same type with another seq, are not duplicates.
 * - Host twin: `test_dedup_finds_added_entry`.
 * @param c Case state.
 */
static void case_dedup_finds_added_entry(tt_case_ctx_t *c)
{
    DedupRing_t r;
    const uint8_t ack[3] = { 0xA1, 0xA2, 0xA3 };
    const uint8_t *got = NULL;
    uint8_t len = 0;
    dedup_init(&r);
    tt_check(c, !dedup_check(&r, AIR_TC, 5, &got, &len), "empty_finds_nothing", "exp=false act=true");
    dedup_add(&r, AIR_TC, 5, ack, sizeof(ack));
    tt_check(c, dedup_check(&r, AIR_TC, 5, &got, &len), "found", "exp=true act=false");
    tt_check_eq_u32(c, "ack_len", 3u, len);
    if (got != NULL) { tt_check_mem(c, "ack_bytes", ack, got, 3); }
    tt_check(c, !dedup_check(&r, AIR_TC, 6, NULL, NULL), "other_seq", "exp=false act=true");
    tt_check(c, !dedup_check(&r, AIR_TM, 5, NULL, NULL), "other_type", "exp=false act=true");
}

/**
 * @brief Case "dedup_evicts_oldest_after_16": the ring keeps the last 16 entries; adding a 17th evicts the oldest.
 * @details
 * - Arrange: add seq 0 to 16 (17 entries).
 * - Expected (hdr:dedup.h `DEDUP_SIZE` = 16): the ring holds 16 entries, seq 0 is gone, seq 1 to 16 are found.
 * - Host twin: `test_dedup_evicts_oldest_after_16`.
 * @param c Case state.
 */
static void case_dedup_evicts_oldest_after_16(tt_case_ctx_t *c)
{
    DedupRing_t r;
    const uint8_t ack[1] = { 0 };
    dedup_init(&r);
    for (uint8_t seq = 0; seq < 17; seq++) { dedup_add(&r, AIR_TC, seq, ack, sizeof(ack)); }
    tt_check_eq_u32(c, "count", DEDUP_SIZE, r.n);
    tt_check(c, !dedup_check(&r, AIR_TC, 0, NULL, NULL), "oldest_evicted", "exp=false act=true");
    unsigned missing = 0;
    for (uint8_t seq = 1; seq < 17; seq++) {
        if (!dedup_check(&r, AIR_TC, seq, NULL, NULL)) { missing++; }
    }
    tt_check_eq_u32(c, "missing_of_1_to_16", 0u, missing);
}

/**
 * @brief Case "dedup_truncates_ack_to_16_bytes": a cached ACK longer than DEDUP_ACK_MAX is cut to 16 bytes.
 * @details
 * - Arrange: add a 24-byte ACK (bytes 0..23).
 * - Expected (hdr:dedup.h `DEDUP_ACK_MAX` = 16): the stored length is 16 and equals the first 16 bytes.
 * - Host twin: `test_dedup_truncates_ack_to_16_bytes`.
 * @param c Case state.
 */
static void case_dedup_truncates_ack_to_16_bytes(tt_case_ctx_t *c)
{
    DedupRing_t r;
    uint8_t ack[24];
    const uint8_t *got = NULL;
    uint8_t len = 0;
    for (uint8_t i = 0; i < sizeof(ack); i++) { ack[i] = i; }
    dedup_init(&r);
    dedup_add(&r, AIR_TC, 1, ack, sizeof(ack));
    tt_check(c, dedup_check(&r, AIR_TC, 1, &got, &len), "found", "exp=true act=false");
    tt_check_eq_u32(c, "stored_len", DEDUP_ACK_MAX, len);
    if (got != NULL) { tt_check_mem(c, "stored_bytes", ack, got, DEDUP_ACK_MAX); }
}

/** @brief Case table of the suite. */
static const tt_case_t s_cases[] = {
    TT_CASE("sha256_abc_known_answer",              case_sha256_abc_known_answer,              TT_CTX_RUNNER, 0, "FIPS-180-4:B.1",             "test_sha256_abc_known_answer",                 "raw", NULL),
    TT_CASE("hmac_rfc4231_case2_first8",            case_hmac_rfc4231_case2_first8,            TT_CTX_RUNNER, 0, "RFC4231:4.3",                "test_hmac_rfc4231_case2_first8",               "raw", NULL),
    TT_CASE("hmac_two_part_input_equals_single_part", case_hmac_two_part_input_equals_single_part, TT_CTX_RUNNER, 0, "hdr:auth.h",            "test_hmac_two_part_input_equals_single_part",  "raw", NULL),
    TT_CASE("tgt_psk_fingerprint",                  case_tgt_psk_fingerprint,                  TT_CTX_RUNNER, 0, "hdr:auth.h",                 "none",                                         "none", NULL),
    TT_CASE("encode_decode_roundtrip",              case_encode_decode_roundtrip,              TT_CTX_RUNNER, 0, "hostdoc:test_encode_decode_roundtrip", "test_encode_decode_roundtrip",       "none", NULL),
    TT_CASE("encode_sets_auth_flag_and_total_length", case_encode_sets_auth_flag_and_total_length, TT_CTX_RUNNER, 0, "hdr:auth.h",           "test_encode_sets_auth_flag_and_total_length",  "none", NULL),
    TT_CASE("decode_rejects_tampered_payload",      case_decode_rejects_tampered_payload,      TT_CTX_RUNNER, 0, "hdr:auth.h",                 "test_decode_rejects_tampered_payload",         "none", NULL),
    TT_CASE("decode_rejects_tampered_header",       case_decode_rejects_tampered_header,       TT_CTX_RUNNER, 0, "hdr:auth.h",                 "test_decode_rejects_tampered_header",          "none", NULL),
    TT_CASE("decode_rejects_wrong_version",         case_decode_rejects_wrong_version,         TT_CTX_RUNNER, 0, "hdr:types.h",                "test_decode_rejects_wrong_version",            "none", NULL),
    TT_CASE("decode_rejects_missing_auth_flag",     case_decode_rejects_missing_auth_flag,     TT_CTX_RUNNER, 0, "hdr:auth.h",                 "test_decode_rejects_missing_auth_flag",        "none", NULL),
    TT_CASE("decode_rejects_truncated_frame",       case_decode_rejects_truncated_frame,       TT_CTX_RUNNER, 0, "hdr:frame.h",                "test_decode_rejects_truncated_frame",          "none", NULL),
    TT_CASE("retx_flag_does_not_change_tag",        case_retx_flag_does_not_change_tag,        TT_CTX_RUNNER, 0, "hostdoc:test_retx_flag_does_not_change_tag", "test_retx_flag_does_not_change_tag", "none", NULL),
    TT_CASE("encode_accepts_242_rejects_243",       case_encode_accepts_242_rejects_243,       TT_CTX_RUNNER, 0, "hdr:frame.h",                "test_encode_accepts_242_rejects_243",          "none", NULL),
    TT_CASE("ack_frame_is_16_bytes",                case_ack_frame_is_16_bytes,                TT_CTX_RUNNER, 0, "hostdoc:test_ack_frame_is_16_bytes", "test_ack_frame_is_16_bytes",         "none", "KB-2"),
    TT_CASE("nack_frame_carries_reason",            case_nack_frame_carries_reason,            TT_CTX_RUNNER, 0, "hostdoc:test_nack_frame_carries_reason", "test_nack_frame_carries_reason", "none", NULL),
    TT_CASE("dedup_finds_added_entry",              case_dedup_finds_added_entry,              TT_CTX_RUNNER, 0, "hostdoc:test_dedup_finds_added_entry", "test_dedup_finds_added_entry",       "none", NULL),
    TT_CASE("dedup_evicts_oldest_after_16",         case_dedup_evicts_oldest_after_16,         TT_CTX_RUNNER, 0, "hdr:dedup.h",                "test_dedup_evicts_oldest_after_16",            "none", NULL),
    TT_CASE("dedup_truncates_ack_to_16_bytes",      case_dedup_truncates_ack_to_16_bytes,      TT_CTX_RUNNER, 0, "hdr:dedup.h",                "test_dedup_truncates_ack_to_16_bytes",         "none", NULL),
};

/** @brief The suite: no regions, one shared boot; 1 host-only test (psk_is_test_key). */
const tt_suite_t tt_suite_comms_frame = { "comms_frame", 0u, false, s_cases, sizeof(s_cases) / sizeof(s_cases[0]), 1u };
