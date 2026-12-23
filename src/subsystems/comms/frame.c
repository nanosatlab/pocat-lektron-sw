#include "frame.h"
#include "auth.h"
#include "test_instrumentation.h"
#include <string.h>

/* ---- Raw helpers (header+payload, no auth tag) ---- */

static uint8_t encode_raw(uint8_t *buf, uint8_t type, uint8_t flags,
                           uint8_t seq, const uint8_t *payload, uint8_t len)
{
    buf[0] = AIR_PROTOCOL_VER;
    buf[1] = type;
    buf[2] = flags;
    buf[3] = seq;
    buf[4] = len;
    if (len > 0u && payload != NULL) {
        memcpy(&buf[5], payload, len);
    }
    return (uint8_t)(AIR_FRAME_HDR + len);
}

/**
 * @brief Checks the header of a received frame and copies it and its payload into @p out.
 * @param buf     Received bytes.
 * @param buf_len Number of bytes received.
 * @param out     Decoded frame; its payload is written only when LEN passes both checks.
 * @return 0 on success; -1 for a NULL pointer, a frame shorter than the header,
 *         a wrong VER, a LEN above AIR_PAYLOAD_MAX, or a LEN longer than the bytes received.
 * @details Runs before authentication, on bytes anyone can transmit, so LEN is
 * checked against both the destination (out->payload holds AIR_PAYLOAD_MAX
 * bytes) and the source (buf_len), with the sum in 16 bits so it cannot wrap
 * (KB-1: (uint8_t)(5 + 251..255) wrapped to 0..4 and passed the check).
 */
static int decode_raw(const uint8_t *buf, uint8_t buf_len, AirFrame_t *out)
{
    if (buf == NULL || out == NULL)   { return -1; }
    if (buf_len < AIR_FRAME_HDR)      { return -1; }
    if (buf[0] != AIR_PROTOCOL_VER)   { return -1; }
    uint8_t len = buf[4];
    if (len > AIR_PAYLOAD_MAX)        { return -1; }   /* must fit out->payload */
    if ((uint16_t)AIR_FRAME_HDR + len > buf_len) { return -1; }   /* must have been received; no uint8_t wrap */
    out->ver   = buf[0];
    out->type  = buf[1];
    out->flags = buf[2];
    out->seq   = buf[3];
    out->len   = len;
    if (len > 0u) {
        memcpy(out->payload, &buf[5], len);
    }
    return 0;
}

/* ---- Public API ---- */

/**
 * Encode an authenticated air-frame (§4.7).
 * Sets AUTH_TAG_PRESENT in FLAGS and appends 8-byte HMAC-SHA256/8 tag.
 * Returns total byte count (5 + len + 8), or 0 on error.
 */
uint8_t air_encode(uint8_t *buf, uint8_t type, uint8_t flags,
                   uint8_t seq, const uint8_t *payload, uint8_t len)
{
    if (len > AIR_PAYLOAD_MAX) {
        return 0;
    }
    flags |= AIR_FLAG_AUTH_TAG;
    uint8_t hdr_len = encode_raw(buf, type, flags, seq, payload, len);
    /* hdr_len = 5 + len; auth_tag hashes header (buf[0..4]) then payload. */
    uint32_t t0 = TINSTR_US();
    auth_tag(buf, payload, len, &buf[hdr_len]);
    TINSTR_LOG("auth_tag_us=%lu len=%u", (unsigned long)(TINSTR_US() - t0), len);
    return (uint8_t)(hdr_len + AUTH_TAG_LEN);
}

/**
 * Decode and authenticate an air-frame (§4.7).
 * Returns 0 on success; -1 if the frame is too short, has wrong VER, has a
 * LEN above AIR_PAYLOAD_MAX or longer than the bytes received, is missing
 * AUTH_TAG_PRESENT, or the HMAC-SHA256/8 tag does not match.
 * Caller silently drops the frame on -1 (no NACK emitted, §4.7).
 */
int air_decode(const uint8_t *buf, uint8_t buf_len, AirFrame_t *out)
{
    if (decode_raw(buf, buf_len, out) != 0) {
        return -1;
    }
    /* Require AUTH_TAG_PRESENT (§4.7): OBC drops all unauthenticated frames. */
    if ((out->flags & AIR_FLAG_AUTH_TAG) == 0u) {
        return -1;
    }
    /* 16-bit sums: a uint8_t tag_off + 8 wrapped for LEN 243..250 (KB-1). */
    uint16_t tag_off = (uint16_t)AIR_FRAME_HDR + out->len;
    if (tag_off + AUTH_TAG_LEN > buf_len) {
        return -1;
    }
    uint32_t t0 = TINSTR_US();
    bool ok = auth_verify(buf, out->payload, out->len, &buf[tag_off]);
    TINSTR_LOG("auth_verify_us=%lu len=%u", (unsigned long)(TINSTR_US() - t0), out->len);
    if (!ok) {
        return -1;
    }
    return 0;
}

_Static_assert(AIR_ACK_FRAME_LEN == AIR_FRAME_HDR + 3u + AUTH_TAG_LEN, "callers size their ACK buffers with it");

uint8_t air_encode_ack(uint8_t *buf, uint8_t own_seq,
                       uint8_t ref_type, uint8_t ref_seq)
{
    uint8_t body[3] = { ref_type, ref_seq, 0x00 };
    return air_encode(buf, AIR_ACK, 0x00, own_seq, body, 3);
}

uint8_t air_encode_nack(uint8_t *buf, uint8_t own_seq,
                        uint8_t ref_type, uint8_t ref_seq, uint8_t reason)
{
    uint8_t body[3] = { ref_type, ref_seq, reason };
    return air_encode(buf, AIR_NACK, 0x00, own_seq, body, 3);
}
