/**
 * @file target_test_ring.c
 * @brief On-target suite "ring": the ring store on the real flash driver and the real chip (NOT flight software).
 *
 * @details
 * **Context.** Host twin: test/suites/test_ring.c (29 tests; its `fake_flash_driver` is a RAM model). Here
 * `ring_load()`, `ring_append()`, `ring_read()` and `ring_read_oldest()` (src/subsystems/obdh/ring.c) run on the
 * real flash driver and the real STM32L476 flash. The ring under test is the HT geometry: 128-byte slots in the
 * 64 KB HT region (512 slots, 16 per page, 32 pages, 112 data bytes at most); the slot-size case also uses the
 * PAYLOAD region with 1 KB and 2 KB slots. Block n is made from seed n (`length_for()`, `fill()`).
 *
 * **Classes (29 host tests).**
 * - A (10): `slot_layout_matches_the_spec`, `blank_region_holds_no_block`, `blocks_read_back_by_sequence_number`,
 *   `lengths_from_empty_to_a_full_slot`, `a_block_too_long_for_a_slot_is_refused` (spy), `a_reload_continues_after_the_newest_block`,
 *   `slots_of_half_a_page_and_of_a_whole_page` (spy), `a_full_ring_drops_its_oldest_page`, `one_erase_per_page_per_lap` (spy),
 *   `the_trailer_is_programmed_last` (spy: FLS-INT-010, checked on the order of the real flash_program calls instead of a power cut).
 * - B[RAW] (6): the slot is built straight into flash through the real driver with the layout of ring.h: `a_zeroed_slot_counts_as_blank`,
 *   `a_length_that_does_not_fit_counts_as_blank`, `sequence_numbers_keep_their_order_across_the_wrap` (KI-10), `a_slot_that_cannot_be_programmed_ends_its_page`
 *   (a real stray doubleword; the real FLS-DRV-120 refusal), `a_header_damaged_without_an_ecc_error_counts_as_blank` (a header with a wrong check;
 *   programmed flash cannot be edited back to arbitrary bits), `a_block_cut_short_is_not_read` (F14).
 * - B[SIM] (11): a simulated fault in the driver layer (target_test_wraps.c): `a_page_that_fails_to_erase_is_skipped`,
 *   `two_failing_pages_drop_one_block_after_two_erases` (KI-11), the three `*_does_not_read_back_*` (a read of the range fails as an ECC
 *   double error would), `an_ecc_error_in_a_header_hides_only_its_slot`, the three `*_reads_back_wrong_*` (a doubleword programmed with 3 bits wrong, no ECC error),
 *   `power_cut_during_an_append_without_ecc_error` and `..._that_erases_without_ecc_error` (the power cut is simulated; a cut inside an erase leaves the page unchanged).
 *   They are reported as "behaviour under a simulated fault" (TS-8).
 * - C (2): `power_cut_during_an_append` and `power_cut_during_an_append_that_erases` need a real half-programmed doubleword that fails ECC when read,
 *   which needs a real power cut. Weaker equivalents: the two `*_without_ecc_error` cases above.
 *
 * **Regions.** HT (and PAYLOAD for the slot-size case): erased before and after the suite and at the start of every case (flash keeps its content across reboots).
 * **Isolation.** One boot per case (TS-5). **Context.** Runner task: ring_*, flash_* and crc32 are not restricted to a task.
 */

#include "tt_harness.h"
#include "FreeRTOS.h"
#include "task.h"
#include "ring.h"
#include "crc32.h"
#include "flash.h"
#include <string.h>

/** @brief Slot size of the HT-like ring under test. */
#define SLOT      128u
/** @brief Most data in one block of that ring: 112. */
#define DATA_MAX  RING_DATA_MAX(SLOT)
/** @brief Slots in the HT region: 512. */
#define SLOTS     (FLASH_HT_SIZE / SLOT)
/** @brief Slots per page: 16. */
#define PER_PAGE  (FLASH_MAP_PAGE_SIZE / SLOT)
/** @brief Pages in the HT region: 32. */
#define PAGES     (FLASH_HT_SIZE / FLASH_MAP_PAGE_SIZE)

_Static_assert(RING_SLOT_SIZE_VALID(SLOT), "the ring under test must be valid");
_Static_assert(RING_SLOT_SIZE_VALID(1024u) && RING_SLOT_SIZE_VALID(2048u), "half-page and whole-page slots must be valid");

/** @brief The ring under test. */
static ring_t s_ring;

/** @brief Length of block seed: 1 to 112 bytes, different from one block to the next. */
static uint32_t length_for(uint32_t seed) { return 1u + (seed * 37u) % DATA_MAX; }

/**
 * @brief Fills a buffer with the pattern of block seed.
 * @param buf  Destination.
 * @param len  Bytes.
 * @param seed Seed of the block.
 */
static void fill(uint8_t *buf, uint32_t len, uint32_t seed)
{
    for (uint32_t i = 0; i < len; i++) { buf[i] = (uint8_t)(seed * 31u + i * 7u + 1u); }
}

/** @brief Reads a little-endian 32-bit value. @param p Source. @return Value. */
static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/** @brief Writes a little-endian 32-bit value. @param p Destination. @param v Value. */
static void put_le32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) { p[i] = (uint8_t)(v >> (8 * i)); }
}

/**
 * @brief Erases the HT region (and PAYLOAD if asked), clears the spy and the simulated faults, and loads the ring: the start state of a case.
 * @param c       Case state; a failure is a BLOCKED case.
 * @param payload true: also erase the PAYLOAD region.
 * @return true if the start state was reached.
 */
static bool setup(tt_case_ctx_t *c, bool payload)
{
    tt_sim_clear();
    if (!tt_erase_regions(TT_REGION_HT | (payload ? TT_REGION_PAYLOAD : 0u))) {
        tt_block(c, "region_erase_failed");
        return false;
    }
    memset(&s_ring, 0, sizeof(s_ring));
    s_ring.config.region = FLASH_REGION_HT;
    s_ring.config.slot_size = SLOT;
    ring_load(&s_ring);
    return true;
}

/** @brief Power back on and find the ring's position from flash alone, as when OBDH starts. */
static void reboot(void)
{
    tt_sim_power_on();
    ring_load(&s_ring);
}

/**
 * @brief Appends block seed and records whether it was stored.
 * @param c    Case state.
 * @param seed Seed of the block.
 * @return true if stored.
 */
static bool append(tt_case_ctx_t *c, uint32_t seed)
{
    uint8_t data[DATA_MAX];
    uint32_t len = length_for(seed);
    fill(data, len, seed);
    return tt_check_eq_i32(c, "append", HAL_OK, (int32_t)ring_append(&s_ring, data, len));
}

/**
 * @brief Appends blocks first, first + 1, ... (count blocks); stops at the first failure.
 * @param c     Case state.
 * @param first Seed of the first block.
 * @param count Number of blocks.
 */
static void append_blocks(tt_case_ctx_t *c, uint32_t first, uint32_t count)
{
    for (uint32_t k = 0; k < count; k++) {
        if (!append(c, first + k)) { return; }
        if ((k & 31u) == 0u) { tt_kick(); }
    }
}

/**
 * @brief Checks that reading from number from_seq gives block seed under number seq.
 * @param c        Case state.
 * @param name     Check name.
 * @param from_seq First number wanted.
 * @param seq      Number expected.
 * @param seed     Seed of the block expected.
 */
static void assert_read(tt_case_ctx_t *c, const char *name, uint32_t from_seq, uint32_t seq, uint32_t seed)
{
    uint8_t got[DATA_MAX], expected[DATA_MAX];
    uint32_t len = 0, got_seq = 0;
    if (!tt_check_eq_i32(c, name, HAL_OK, (int32_t)ring_read(&s_ring, from_seq, got, &len, &got_seq))) { return; }
    if (!tt_check_eq_u32(c, name, seq, got_seq)) { return; }
    if (!tt_check_eq_u32(c, name, length_for(seed), len)) { return; }
    fill(expected, len, seed);
    tt_check_mem(c, name, expected, got, len);
}

/**
 * @brief Reads bytes of a slot of the HT region straight from flash.
 * @param slot Slot number.
 * @param off  Offset inside the slot.
 * @param buf  Destination.
 * @param n    Bytes.
 */
static void slot_read(uint32_t slot, uint32_t off, uint8_t *buf, uint32_t n)
{
    (void)flash_read(FLASH_REGION_HT, slot * SLOT + off, buf, n);
}

/** @brief The sequence number in a slot's header, read from flash. @param slot Slot number. @return The number. */
static uint32_t slot_seq(uint32_t slot)
{
    uint8_t b[4];
    slot_read(slot, 4, b, 4);
    return le32(b);
}

/**
 * @brief The check of a header (ring.h): the low 16 bits of the CRC-32 of its length and number, little-endian.
 * @param len Data length.
 * @param seq Sequence number.
 * @return The 16-bit check.
 */
static uint16_t check_of(uint32_t len, uint32_t seq)
{
    const uint8_t bytes[6] = { (uint8_t)len, (uint8_t)(len >> 8),
                               (uint8_t)seq, (uint8_t)(seq >> 8), (uint8_t)(seq >> 16), (uint8_t)(seq >> 24) };
    return (uint16_t)crc32_finish(crc32_update(CRC32_INIT, bytes, sizeof(bytes)));
}

/**
 * @brief Programs a header straight into flash (real driver), with a right or a wrong check.
 * @param slot     Slot number.
 * @param len      Length field.
 * @param seq      Sequence number.
 * @param good     true: the check ring.h describes; false: that check with its lowest bit flipped.
 */
static void raw_header(uint32_t slot, uint32_t len, uint32_t seq, bool good)
{
    uint8_t h[8];
    uint16_t check = check_of(len, seq);
    if (!good) { check ^= 1u; }
    h[0] = (uint8_t)check;
    h[1] = (uint8_t)(check >> 8);
    h[2] = (uint8_t)len;
    h[3] = (uint8_t)(len >> 8);
    put_le32(h + 4, seq);
    (void)flash_program(FLASH_REGION_HT, slot * SLOT, h, 8);
}

/**
 * @brief Programs a whole valid block into a slot straight into flash, as an earlier lap would have left it.
 * @param slot Slot number.
 * @param seq  Sequence number.
 * @param seed Seed of the block.
 */
static void raw_block(uint32_t slot, uint32_t seq, uint32_t seed)
{
    uint8_t s[SLOT];
    uint32_t len = length_for(seed);
    memset(s, 0xFF, sizeof(s));
    uint16_t check = check_of(len, seq);
    s[0] = (uint8_t)check;
    s[1] = (uint8_t)(check >> 8);
    s[2] = (uint8_t)len;
    s[3] = (uint8_t)(len >> 8);
    put_le32(s + 4, seq);
    fill(s + 8, len, seed);
    uint32_t crc = crc32_finish(crc32_update(crc32_update(CRC32_INIT, s, 8), s + 8, len));
    put_le32(s + SLOT - 8, crc);
    put_le32(s + SLOT - 4, ~crc);
    (void)flash_program(FLASH_REGION_HT, slot * SLOT, s, SLOT);
}

/**
 * @brief Case "slot_layout_matches_the_spec": header, data, erased gap and trailer sit where ring.h says.
 * @details
 * - Arrange: one 10-byte block (1..10) appended to a blank ring.
 * - Expected (hdr:ring.h slot layout): header `C5 82 0A 00 00 00 00 00` (check = low 16 bits of the CRC-32 of `0A 00 00 00 00 00`, length 10, number 0);
 *   data at offset 8; every byte between the data and the trailer still 0xFF; trailer = CRC-32 of the header and data, then its complement.
 * - Host twin: `test_slot_layout_matches_the_spec`. Injection: none.
 * @param c Case state.
 */
static void case_slot_layout_matches_the_spec(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    const uint8_t data[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };
    tt_check_eq_i32(c, "append", HAL_OK, (int32_t)ring_append(&s_ring, data, sizeof(data)));

    uint8_t s[SLOT];
    slot_read(0, 0, s, SLOT);
    const uint8_t header[8] = { 0xC5, 0x82, 10, 0, 0, 0, 0, 0 };
    tt_check_mem(c, "header", header, s, 8);
    tt_check_mem(c, "data", data, s + 8, sizeof(data));
    unsigned not_erased = 0;
    for (uint32_t i = 8 + sizeof(data); i < SLOT - 8; i++) { if (s[i] != 0xFFu) { not_erased++; } }
    tt_check_eq_u32(c, "gap_not_erased_bytes", 0u, not_erased);
    uint32_t crc = crc32_finish(crc32_update(crc32_update(CRC32_INIT, header, 8), data, sizeof(data)));
    tt_check_eq_u32(c, "crc", crc, le32(s + SLOT - 8));
    tt_check_eq_u32(c, "crc_inverted", ~crc, le32(s + SLOT - 4));
}

/**
 * @brief Case "blank_region_holds_no_block": an erased region holds no block; the first one goes to slot 0 with number 0.
 * @details
 * - Expected (hdr:ring.h ring_load: "An empty ring starts at slot 0 with sequence number 0"; ring_read: HAL_ERROR if no such block): 512 slots, write 0, next number 0;
 *   `ring_read_oldest` and `ring_read(0)` return HAL_ERROR.
 * - Host twin: `test_blank_region_holds_no_block`. Injection: none.
 * @param c Case state.
 */
static void case_blank_region_holds_no_block(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    uint8_t data[DATA_MAX];
    uint32_t len, seq;
    tt_check_eq_u32(c, "slots", SLOTS, s_ring.slots);
    tt_check_eq_u32(c, "write", 0u, s_ring.write);
    tt_check_eq_u32(c, "next_seq", 0u, s_ring.next_seq);
    tt_check_eq_i32(c, "read_oldest", HAL_ERROR, (int32_t)ring_read_oldest(&s_ring, data, &len, &seq));
    tt_check_eq_i32(c, "read_0", HAL_ERROR, (int32_t)ring_read(&s_ring, 0, data, &len, &seq));
}

/**
 * @brief Case "blocks_read_back_by_sequence_number": each block reads back under its number; nothing is found from the next number on.
 * @details
 * - Arrange: 20 blocks appended.
 * - Expected (hdr:ring.h ring_read: oldest block numbered from_seq or later): block n reads back under number n; the oldest is number 0;
 *   reading from 20 (next) or 25 gives HAL_ERROR.
 * - Host twin: `test_blocks_read_back_by_sequence_number`. Injection: none.
 * @param c Case state.
 */
static void case_blocks_read_back_by_sequence_number(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    append_blocks(c, 0, 20);
    for (uint32_t seq = 0; seq < 20; seq++) { assert_read(c, "read_back", seq, seq, seq); }
    uint8_t data[DATA_MAX];
    uint32_t len, seq;
    tt_check_eq_i32(c, "oldest", HAL_OK, (int32_t)ring_read_oldest(&s_ring, data, &len, &seq));
    tt_check_eq_u32(c, "oldest_seq", 0u, seq);
    tt_check_eq_i32(c, "read_20", HAL_ERROR, (int32_t)ring_read(&s_ring, 20, data, &len, &seq));
    tt_check_eq_i32(c, "read_25", HAL_ERROR, (int32_t)ring_read(&s_ring, 25, data, &len, &seq));
}

/**
 * @brief Case "lengths_from_empty_to_a_full_slot": blocks of 0 bytes up to a full slot, with and without a partial last doubleword.
 * @details
 * - Arrange: blocks of 0, 1, 7, 8, 9, 15, 16, 111 and 112 bytes appended; the ring reloaded.
 * - Expected (hdr:ring.h: "len: Data length in bytes ... Padded with 0xFF to a multiple of 8 bytes"; ring_append: len at most RING_DATA_MAX): each reads back
 *   under its number with its length and bytes.
 * - Host twin: `test_lengths_from_empty_to_a_full_slot`. Injection: none.
 * @param c Case state.
 */
static void case_lengths_from_empty_to_a_full_slot(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    const uint32_t lengths[] = { 0, 1, 7, 8, 9, 15, 16, DATA_MAX - 1, DATA_MAX };
    const uint32_t count = sizeof(lengths) / sizeof(lengths[0]);
    uint8_t data[DATA_MAX], got[DATA_MAX];
    for (uint32_t i = 0; i < count; i++) {
        fill(data, lengths[i], 100 + i);
        tt_check_eq_i32(c, "append", HAL_OK, (int32_t)ring_append(&s_ring, data, lengths[i]));
    }
    reboot();
    for (uint32_t i = 0; i < count; i++) {
        uint32_t len = 0xFFFF, seq = 0xFFFF;
        tt_check_eq_i32(c, "read", HAL_OK, (int32_t)ring_read(&s_ring, i, got, &len, &seq));
        tt_check_eq_u32(c, "seq", i, seq);
        tt_check_eq_u32(c, "len", lengths[i], len);
        if (len > 0) {
            fill(data, len, 100 + i);
            tt_check_mem(c, "bytes", data, got, len);
        }
    }
}

/**
 * @brief Case "a_block_too_long_for_a_slot_is_refused": a block longer than a slot holds is refused and nothing is written.
 * @details
 * - Arrange: a block of 113 bytes (slot holds 112).
 * - Expected (hdr:ring.h ring_append: "HAL_ERROR if it was dropped or is too long (then nothing is written)"; stats: a refused block is not a dropped one):
 *   HAL_ERROR; no flash_program call and no page erase (spy); next number still 0; `stats.dropped` 0.
 * - Host twin: `test_a_block_too_long_for_a_slot_is_refused`. Injection: spy.
 * @param c Case state.
 */
static void case_a_block_too_long_for_a_slot_is_refused(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    uint8_t data[DATA_MAX + 1];
    memset(data, 0x5A, sizeof(data));
    tt_check_eq_i32(c, "append", HAL_ERROR, (int32_t)ring_append(&s_ring, data, DATA_MAX + 1));
    tt_check_eq_u32(c, "programs", 0u, tt_spy_program_count());
    tt_check_eq_u32(c, "erases_page0", 0u, tt_spy_erase_count(FLASH_REGION_HT, 0));
    tt_check_eq_u32(c, "next_seq", 0u, s_ring.next_seq);
    tt_check_eq_u32(c, "dropped", 0u, s_ring.stats.dropped);
}

/**
 * @brief Case "a_reload_continues_after_the_newest_block": after a reload the next block goes after the newest one, with the next number.
 * @details
 * - Arrange: 20 blocks; reload; one more block.
 * - Expected (hdr:ring.h ring_load: "finds the newest block from the headers"): after the reload next number 20 and next slot 20; the new block is in slot 20 under number 20; blocks 0..20 read back.
 * - Host twin: `test_a_reload_continues_after_the_newest_block`. Injection: none.
 * @param c Case state.
 */
static void case_a_reload_continues_after_the_newest_block(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    append_blocks(c, 0, 20);
    reboot();
    tt_check_eq_u32(c, "next_seq", 20u, s_ring.next_seq);
    tt_check_eq_u32(c, "write", 20u, s_ring.write);
    append(c, 20);
    tt_check_eq_u32(c, "slot20_seq", 20u, slot_seq(20));
    for (uint32_t seq = 0; seq <= 20; seq++) { assert_read(c, "read_back", seq, seq, seq); }
}

/**
 * @brief Fills two pages of a ring of slot_size-byte slots in the PAYLOAD region, starts a third, and reads every block back.
 * @param c         Case state.
 * @param slot_size Slot size (1024 or 2048).
 */
static void check_slot_size(tt_case_ctx_t *c, uint32_t slot_size)
{
    uint8_t *data = pvPortMalloc(2048);
    uint8_t *got = pvPortMalloc(2048);
    if (data == NULL || got == NULL) {
        tt_block(c, "heap_for_buffers");
        vPortFree(data);
        vPortFree(got);
        return;
    }
    ring_t big;
    memset(&big, 0, sizeof(big));
    big.config.region = FLASH_REGION_PAYLOAD;
    big.config.slot_size = slot_size;
    uint32_t max = RING_DATA_MAX(slot_size);
    uint32_t per_page = FLASH_MAP_PAGE_SIZE / slot_size;
    uint32_t blocks = 2u * per_page + 1u;   /* fills two pages and starts a third */

    if (!tt_erase_regions(TT_REGION_PAYLOAD)) { tt_block(c, "region_erase_failed"); }
    ring_load(&big);
    tt_check_eq_u32(c, "slots", FLASH_PAYLOAD_SIZE / slot_size, big.slots);
    for (uint32_t b = 0; b < blocks; b++) {
        fill(data, max, b);
        tt_check_eq_i32(c, "append", HAL_OK, (int32_t)ring_append(&big, data, max));
    }
    ring_load(&big);
    tt_check_eq_u32(c, "next_seq", blocks, big.next_seq);
    for (uint32_t b = 0; b < blocks; b++) {
        uint32_t len = 0, seq = 0;
        tt_check_eq_i32(c, "read", HAL_OK, (int32_t)ring_read(&big, b, got, &len, &seq));
        tt_check_eq_u32(c, "seq", b, seq);
        tt_check_eq_u32(c, "len", max, len);
        fill(data, max, b);
        tt_check_mem(c, "bytes", data, got, max);
    }
    for (uint32_t page = 0; page < 4; page++) {
        tt_check_eq_u32(c, "erases_per_page_entered", (page < 3) ? 1u : 0u, tt_spy_erase_count(FLASH_REGION_PAYLOAD, page));
    }
    vPortFree(data);
    vPortFree(got);
}

/**
 * @brief Case "slots_of_half_a_page_and_of_a_whole_page": the same rules hold for 1 KB slots (two per page) and 2 KB slots (one per page).
 * @details
 * - Arrange: in the PAYLOAD region, a ring of 1 KB slots (5 blocks) and then of 2 KB slots (3 blocks): two full pages and the start of a third.
 * - Expected (hdr:ring.h: "the writer erases each page as it enters it"; RING_SLOT_SIZE_VALID): slots = region size / slot size; next number = blocks stored; every block reads back under its number;
 *   pages 0-2 are erased once each (spy), page 3 never.
 * - Host twin: `test_slots_of_half_a_page_and_of_a_whole_page`. Injection: spy.
 * @param c Case state.
 */
static void case_slots_of_half_a_page_and_of_a_whole_page(tt_case_ctx_t *c)
{
    tt_sim_clear();
    check_slot_size(c, 1024u);
    check_slot_size(c, 2048u);
}

/**
 * @brief Case "one_erase_per_page_per_lap": two laps and one block erase every page twice, and page 0 a third time.
 * @details
 * - Arrange: 2 x 512 + 1 blocks appended.
 * - Expected (hdr:ring.h: "the writer erases each page as it enters it"): spy erase counts: page 0 three, every other page two.
 * - Host twin: `test_one_erase_per_page_per_lap`. Injection: spy. Time limit 60 s.
 * @param c Case state.
 */
static void case_one_erase_per_page_per_lap(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    append_blocks(c, 0, 2u * SLOTS + 1u);
    tt_check_eq_u32(c, "page0", 3u, tt_spy_erase_count(FLASH_REGION_HT, 0));
    for (uint32_t page = 1; page < PAGES; page++) {
        tt_check_eq_u32(c, "page_n", 2u, tt_spy_erase_count(FLASH_REGION_HT, page));
    }
}

/**
 * @brief Case "a_full_ring_drops_its_oldest_page": the block after a full lap erases page 0: its 16 blocks go, all others stay.
 * @details
 * - Arrange: 513 blocks appended.
 * - Expected (hdr:ring.h: "the oldest overwritten page by page"): the oldest block is number 16; reading from 0 gives 16; the newest (512) is in slot 0;
 *   after a reload next number 513 and next slot 1; block 16 is still readable.
 * - Host twin: `test_a_full_ring_drops_its_oldest_page`. Injection: none. Time limit 60 s.
 * @param c Case state.
 */
static void case_a_full_ring_drops_its_oldest_page(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    append_blocks(c, 0, SLOTS + 1u);
    uint8_t data[DATA_MAX];
    uint32_t len, seq;
    tt_check_eq_i32(c, "oldest", HAL_OK, (int32_t)ring_read_oldest(&s_ring, data, &len, &seq));
    tt_check_eq_u32(c, "oldest_seq", PER_PAGE, seq);
    assert_read(c, "from_dropped", 0, PER_PAGE, PER_PAGE);
    assert_read(c, "newest", SLOTS, SLOTS, SLOTS);
    reboot();
    tt_check_eq_u32(c, "next_seq", SLOTS + 1u, s_ring.next_seq);
    tt_check_eq_u32(c, "write", 1u, s_ring.write);
    assert_read(c, "oldest_after_reload", PER_PAGE, PER_PAGE, PER_PAGE);
}

/**
 * @brief Case "the_trailer_is_programmed_last": the CRC trailer is the last part of a slot to be programmed (FLS-INT-010).
 * @details
 * - Arrange: block 0, then a 20-byte block into slot 1; the order of the flash_program calls of that second append is read from the spy.
 * - Expected (hdr:ring.h: trailer "CRC-32 ... programmed last"; hostdoc:test_the_trailer_is_programmed_last): the last call ends at the end of slot 1; no earlier call
 *   touches the 8 trailer bytes of the slot, and the calls are in ascending address order.
 *   (The host test cuts the power after each step; the board checks the same ordering on the real driver calls.)
 * - Host twin: `test_the_trailer_is_programmed_last` (weaker equivalent). Injection: spy.
 * @param c Case state.
 */
static void case_the_trailer_is_programmed_last(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    append(c, 0);
    tt_spy_reset();
    uint8_t data[DATA_MAX];
    fill(data, 20, 77);
    tt_check_eq_i32(c, "append", HAL_OK, (int32_t)ring_append(&s_ring, data, 20));
    uint32_t calls = tt_spy_program_count();
    if (!tt_check(c, calls >= 1u && calls <= 64u, "program_calls", "exp=1..64 act=%lu", (unsigned long)calls)) { return; }
    const uint32_t slot_start = 1u * SLOT, trailer = slot_start + SLOT - RING_TRAILER_SIZE, slot_end = slot_start + SLOT;
    tt_check_eq_u32(c, "last_call_ends_at_slot_end", slot_end, tt_spy_program_offset(calls - 1u) + tt_spy_program_len(calls - 1u));
    unsigned earlier_touching_trailer = 0, out_of_order = 0;
    for (uint32_t i = 0; i + 1u < calls; i++) {
        uint32_t end = tt_spy_program_offset(i) + tt_spy_program_len(i);
        if (end > trailer) { earlier_touching_trailer++; }
        if (tt_spy_program_offset(i + 1u) < end) { out_of_order++; }
    }
    tt_check_eq_u32(c, "earlier_calls_touching_trailer", 0u, earlier_touching_trailer);
    tt_check_eq_u32(c, "calls_out_of_order", 0u, out_of_order);
    tt_note(c, "program_calls=%lu", (unsigned long)calls);
}

/**
 * @brief Case "a_zeroed_slot_counts_as_blank": a zeroed slot counts as blank, as an erased one does: its header fails the check.
 * @details
 * - Arrange (RAW): 128 zero bytes programmed into slot 0 through the real driver; the ring reloaded.
 * - Expected (hdr:ring.h: "A slot holds a block only if check passes"): next number 0 and next slot 0 (the zeroed header was not taken for block 0).
 * - Host twin: `test_a_zeroed_slot_counts_as_blank`. Injection: raw.
 * @param c Case state.
 */
static void case_a_zeroed_slot_counts_as_blank(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    uint8_t zeros[SLOT];
    memset(zeros, 0, sizeof(zeros));
    if (flash_program(FLASH_REGION_HT, 0, zeros, SLOT) != HAL_OK) { tt_block(c, "raw_program_failed"); return; }
    reboot();
    tt_check_eq_u32(c, "next_seq", 0u, s_ring.next_seq);
    tt_check_eq_u32(c, "write", 0u, s_ring.write);
}

/**
 * @brief Case "a_length_that_does_not_fit_counts_as_blank": a header whose length does not fit the slot counts as blank, so no read can overrun the caller's buffer.
 * @details
 * - Arrange (RAW): slot 0 gets a header with a right check but length 113 (number 7); slot 1 a valid block (number 3, seed 3); reload.
 * - Expected (hdr:ring.h: "A slot holds a block only if check passes, len fits the slot and the trailer matches"): next number 4, next slot 2 (slot 0 was not taken for a block), and number 3 reads back.
 * - Host twin: `test_a_length_that_does_not_fit_counts_as_blank`. Injection: raw.
 * @param c Case state.
 */
static void case_a_length_that_does_not_fit_counts_as_blank(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    raw_header(0, DATA_MAX + 1u, 7, true);
    raw_block(1, 3, 3);
    reboot();
    tt_check_eq_u32(c, "next_seq", 4u, s_ring.next_seq);
    tt_check_eq_u32(c, "write", 2u, s_ring.write);
    assert_read(c, "read_3", 0, 3, 3);
}

/**
 * @brief Case "sequence_numbers_keep_their_order_across_the_wrap": the newest block and the order of reads survive the wrap of the 32-bit number (KI-10).
 * @details
 * - Arrange (RAW): a valid block with number 0xFFFFFFF8 in slot 0; reload; 20 more blocks appended (numbers 0xFFFFFFF9 .. 0xFFFFFFFF, then 0 .. 12); reload.
 * - Expected (hdr:ring.h: "numbers wrap from 0xFFFFFFFF to 0 and are compared by their difference"; README:KI-10): next number 0xFFFFFFF9 after the first reload, 13 after the second;
 *   next slot 21; the oldest block is 0xFFFFFFF8; reads from 0xFFFFFFFE, 0 and 12 return those numbers.
 * - Host twin: `test_sequence_numbers_keep_their_order_across_the_wrap`. Injection: raw. Known issue: KI-10 (fixed in the ring module; expected PASS).
 * @param c Case state.
 */
static void case_sequence_numbers_keep_their_order_across_the_wrap(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    raw_block(0, 0xFFFFFFF8u, 1000);
    reboot();
    tt_check_eq_u32(c, "next_seq_1", 0xFFFFFFF9u, s_ring.next_seq);
    append_blocks(c, 1001, 20);
    reboot();
    tt_check_eq_u32(c, "next_seq_2", 13u, s_ring.next_seq);
    tt_check_eq_u32(c, "write", 21u, s_ring.write);
    uint8_t data[DATA_MAX];
    uint32_t len, seq;
    tt_check_eq_i32(c, "oldest", HAL_OK, (int32_t)ring_read_oldest(&s_ring, data, &len, &seq));
    tt_check_eq_u32(c, "oldest_seq", 0xFFFFFFF8u, seq);
    assert_read(c, "read_fffffffe", 0xFFFFFFFEu, 0xFFFFFFFEu, 1006);
    assert_read(c, "read_0", 0, 0, 1008);
    assert_read(c, "read_12", 12, 12, 1020);
}

/**
 * @brief Case "a_page_that_fails_to_erase_is_skipped": a page that no longer erases is skipped, once per lap, and history goes on (F10 / KI-11).
 * @details
 * - Arrange (SIM): the erase of page 1 of HT fails; 17 blocks appended (block 16 finds page 1 broken); then 496 more (a full lap); reload.
 * - Expected (hdr:ring.h: "If a page fails to erase ... the writer moves to the start of the next page"): after block 16: 1 erase failure, 0 dropped, block 16 in slot 32 (page 2) and readable;
 *   after the lap: 2 erase failures, page 1 tried twice, nothing dropped; after a reload the counters are kept, next number 513 and block 512 reads back.
 * - Host twin: `test_a_page_that_fails_to_erase_is_skipped`. Injection: sim. Known issue: README:KI-11 (fixed in the ring module).
 * @param c Case state.
 */
static void case_a_page_that_fails_to_erase_is_skipped(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    tt_sim_erase_fails_at(FLASH_REGION_HT, 1);
    append_blocks(c, 0, PER_PAGE + 1u);
    tt_check_eq_u32(c, "erase_failures_1", 1u, s_ring.stats.erase_failures);
    tt_check_eq_u32(c, "dropped_1", 0u, s_ring.stats.dropped);
    tt_check_eq_u32(c, "slot32_seq", PER_PAGE, slot_seq(2u * PER_PAGE));
    assert_read(c, "read_16", PER_PAGE, PER_PAGE, PER_PAGE);
    append_blocks(c, PER_PAGE + 1u, SLOTS - PER_PAGE);
    tt_check_eq_u32(c, "erase_failures_2", 2u, s_ring.stats.erase_failures);
    tt_check_eq_u32(c, "page1_tried", 2u, tt_spy_erase_count(FLASH_REGION_HT, 1));
    tt_check_eq_u32(c, "dropped_2", 0u, s_ring.stats.dropped);
    reboot();
    tt_check_eq_u32(c, "counters_kept", 2u, s_ring.stats.erase_failures);
    tt_check_eq_u32(c, "next_seq", SLOTS + 1u, s_ring.next_seq);
    assert_read(c, "newest", SLOTS, SLOTS, SLOTS);
}

/**
 * @brief Case "two_failing_pages_drop_one_block_after_two_erases": two broken pages in a row cost one block and two erases, no more (KI-11).
 * @details
 * - Arrange (SIM): the erases of pages 1 and 2 fail; page 0 is filled (16 blocks); a 20-byte block is appended (it must enter page 1).
 * - Expected (hdr:ring.h: "If that fails too, the block is dropped"; "Each attempt takes the next sequence number" is for programs): HAL_ERROR, 1 block dropped, 2 erase failures, one erase
 *   attempt each on pages 1 and 2 and none on page 3; the next block (16) goes to page 3 (slot 48) with number 16 and reads back.
 * - Host twin: `test_two_failing_pages_drop_one_block_after_two_erases`. Injection: sim.
 * @param c Case state.
 */
static void case_two_failing_pages_drop_one_block_after_two_erases(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    tt_sim_erase_fails_at(FLASH_REGION_HT, 1);
    tt_sim_erase_fails_at(FLASH_REGION_HT, 2);
    append_blocks(c, 0, PER_PAGE);
    uint8_t data[DATA_MAX];
    fill(data, 20, 99);
    tt_check_eq_i32(c, "append", HAL_ERROR, (int32_t)ring_append(&s_ring, data, 20));
    tt_check_eq_u32(c, "dropped", 1u, s_ring.stats.dropped);
    tt_check_eq_u32(c, "erase_failures", 2u, s_ring.stats.erase_failures);
    tt_check_eq_u32(c, "page1_erases", 1u, tt_spy_erase_count(FLASH_REGION_HT, 1));
    tt_check_eq_u32(c, "page2_erases", 1u, tt_spy_erase_count(FLASH_REGION_HT, 2));
    tt_check_eq_u32(c, "page3_erases", 0u, tt_spy_erase_count(FLASH_REGION_HT, 3));
    append(c, PER_PAGE);
    tt_check_eq_u32(c, "slot48_seq", PER_PAGE, slot_seq(3u * PER_PAGE));
    assert_read(c, "read_16", PER_PAGE, PER_PAGE, PER_PAGE);
}

/**
 * @brief Case "a_slot_that_cannot_be_programmed_ends_its_page": a slot holding stray data cannot be programmed: the block goes to the next page with the next number.
 * @details
 * - Arrange (RAW): 5 blocks appended; a stray doubleword of zeros programmed through the real driver at byte 40 of slot 5; block 5 appended (the real driver refuses to program over it, FLS-DRV-120).
 * - Expected (hdr:ring.h: "If ... a slot fails to program ... the writer moves to the start of the next page. Each attempt takes the next sequence number"): 1 program failure, next slot 17,
 *   the block reads back under number 6 (the attempt in slot 5 took number 5); after a reload next number 7, next slot 17, and blocks 0..4 still read back.
 * - Host twin: `test_a_slot_that_cannot_be_programmed_ends_its_page`. Injection: raw.
 * @param c Case state.
 */
static void case_a_slot_that_cannot_be_programmed_ends_its_page(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    append_blocks(c, 0, 5);
    const uint8_t stray[8] = { 0 };
    if (flash_program(FLASH_REGION_HT, 5u * SLOT + 40u, stray, 8) != HAL_OK) { tt_block(c, "stray_program_failed"); return; }
    append(c, 5);
    tt_check_eq_u32(c, "program_failures", 1u, s_ring.stats.program_failures);
    tt_check_eq_u32(c, "write", PER_PAGE + 1u, s_ring.write);
    assert_read(c, "read_5", 5, 6, 5);
    reboot();
    tt_check_eq_u32(c, "next_seq", 7u, s_ring.next_seq);
    tt_check_eq_u32(c, "write_reload", PER_PAGE + 1u, s_ring.write);
    assert_read(c, "read_5_reload", 5, 6, 5);
    for (uint32_t seq = 0; seq < 5; seq++) { assert_read(c, "read_early", seq, seq, seq); }
}

/**
 * @brief Appends block 3 into slot 3 with a simulated fault in one of its doublewords, which the read-back must catch.
 * @details Block 3 fills its slot: header at 0, data from 8 to 119, trailer at SLOT - 8. Blocks 0 to 2 come first.
 * @param c              Case state.
 * @param offset_in_slot The faulty doubleword: 0 for the header, SLOT - 16 for the last of the data, SLOT - 8 for the trailer, 16 for the first of the data.
 * @param ecc            true: reading it fails as an ECC double error would (sim). false: it is programmed with three bits wrong and reads back without an error (sim).
 */
static void check_a_fault_the_read_back_catches(tt_case_ctx_t *c, uint32_t offset_in_slot, bool ecc)
{
    if (!setup(c, false)) { return; }
    if (length_for(3) != DATA_MAX) { tt_block(c, "block_3_does_not_fill_its_slot"); return; }
    append_blocks(c, 0, 3);
    if (ecc) {
        tt_sim_read_fails_in(FLASH_REGION_HT, 3u * SLOT + offset_in_slot, 8);
    } else {
        tt_sim_program_corrupts(FLASH_REGION_HT, 3u * SLOT + offset_in_slot);
    }
    append(c, 3);
    tt_check_eq_u32(c, "program_failures", 1u, s_ring.stats.program_failures);
    tt_check_eq_u32(c, "write", PER_PAGE + 1u, s_ring.write);
    assert_read(c, "read_3", 3, 4, 3);   /* slot 3 kept number 3 but holds no valid block */
    reboot();
    tt_check_eq_u32(c, "next_seq", 5u, s_ring.next_seq);
    assert_read(c, "read_3_reload", 3, 4, 3);
    for (uint32_t seq = 0; seq < 3; seq++) { assert_read(c, "read_early", seq, seq, seq); }
}

/**
 * @brief Case "a_block_that_does_not_read_back_is_written_again": a block whose first data doubleword does not read back is written again on the next page under a new number.
 * @details
 * - Arrange (SIM): reading the doubleword at byte 16 of slot 3 fails (as an ECC double error would).
 * - Expected (hdr:ring.h: "If the erase, the program or the read-back fails, it tries once more at the start of the next page"; ring.h: "a slot that fails to program or to read back ... the rest of their page was skipped"):
 *   1 program failure; next slot 17; reading from 3 returns number 4 with block 3's data; after a reload next number 5 and the same read; blocks 0..2 intact.
 * - Host twin: `test_a_block_that_does_not_read_back_is_written_again`. Injection: sim.
 * @param c Case state.
 */
static void case_a_block_that_does_not_read_back_is_written_again(tt_case_ctx_t *c) { check_a_fault_the_read_back_catches(c, 16u, true); }

/** @brief Case "a_header_that_does_not_read_back_is_written_again": same as the previous case with the header's doubleword failing to read (sim). Host twin: `test_a_header_that_does_not_read_back_is_written_again`. @param c Case state. */
static void case_a_header_that_does_not_read_back_is_written_again(tt_case_ctx_t *c) { check_a_fault_the_read_back_catches(c, 0u, true); }

/** @brief Case "a_trailer_that_does_not_read_back_is_written_again": same with the trailer's doubleword failing to read (sim). Host twin: `test_a_trailer_that_does_not_read_back_is_written_again`. @param c Case state. */
static void case_a_trailer_that_does_not_read_back_is_written_again(tt_case_ctx_t *c) { check_a_fault_the_read_back_catches(c, SLOT - 8u, true); }

/** @brief Case "a_header_that_reads_back_wrong_is_written_again": same with the header programmed with 3 bits wrong, without an ECC error (sim). Host twin: `test_a_header_that_reads_back_wrong_is_written_again`. @param c Case state. */
static void case_a_header_that_reads_back_wrong_is_written_again(tt_case_ctx_t *c) { check_a_fault_the_read_back_catches(c, 0u, false); }

/** @brief Case "a_block_that_reads_back_wrong_is_written_again": same with the last data doubleword programmed with 3 bits wrong (sim). Host twin: `test_a_block_that_reads_back_wrong_is_written_again`. @param c Case state. */
static void case_a_block_that_reads_back_wrong_is_written_again(tt_case_ctx_t *c) { check_a_fault_the_read_back_catches(c, SLOT - 16u, false); }

/** @brief Case "a_trailer_that_reads_back_wrong_is_written_again": same with the trailer programmed with 3 bits wrong (sim). Host twin: `test_a_trailer_that_reads_back_wrong_is_written_again`. @param c Case state. */
static void case_a_trailer_that_reads_back_wrong_is_written_again(tt_case_ctx_t *c) { check_a_fault_the_read_back_catches(c, SLOT - 8u, false); }

/**
 * @brief Case "an_ecc_error_in_a_header_hides_only_its_slot": an ECC error in a header hides that slot only.
 * @details
 * - Arrange (SIM): 5 blocks appended; reading the header doubleword of slot 2 fails; reload.
 * - Expected (hdr:ring.h ring_load / ring_read: a slot that cannot be read holds no block): next number 5, next slot 5; block 0 reads back; reading from 2 returns number 3 (slot 2 is skipped).
 * - Host twin: `test_an_ecc_error_in_a_header_hides_only_its_slot`. Injection: sim.
 * @param c Case state.
 */
static void case_an_ecc_error_in_a_header_hides_only_its_slot(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    append_blocks(c, 0, 5);
    tt_sim_read_fails_in(FLASH_REGION_HT, 2u * SLOT, 8);
    reboot();
    tt_check_eq_u32(c, "next_seq", 5u, s_ring.next_seq);
    tt_check_eq_u32(c, "write", 5u, s_ring.write);
    assert_read(c, "read_0", 0, 0, 0);
    assert_read(c, "read_2", 2, 3, 3);
}

/**
 * @brief Case "a_header_damaged_without_an_ecc_error_counts_as_blank": a header that fails its check counts as blank, and the ring goes on after the newest block.
 * @details
 * - Arrange (RAW): blocks 0..19 programmed into slots 0..19 (pages 0 and 1) except slot 2, which gets a header with number 1000 and a wrong check; reload.
 *   (Programmed flash cannot be edited back to arbitrary bits, so the damage is built instead of applied.)
 * - Expected (hdr:ring.h: "A slot holds a block only if check passes"): next number 20 and next slot 20 (the damaged number 1000 was not taken for the newest block);
 *   appending block 20 erases no page again (page 1 count 0); blocks other than 2 read back; reading from 2 returns number 3.
 * - Host twin: `test_a_header_damaged_without_an_ecc_error_counts_as_blank`. Injection: raw.
 * @param c Case state.
 */
static void case_a_header_damaged_without_an_ecc_error_counts_as_blank(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    for (uint32_t s = 0; s < PER_PAGE + 4u; s++) {
        if (s == 2u) { raw_header(2, length_for(2), 1000, false); } else { raw_block(s, s, s); }
    }
    reboot();
    tt_spy_reset();
    tt_check_eq_u32(c, "next_seq", PER_PAGE + 4u, s_ring.next_seq);
    tt_check_eq_u32(c, "write", PER_PAGE + 4u, s_ring.write);
    append(c, PER_PAGE + 4u);
    tt_check_eq_u32(c, "page1_erases", 0u, tt_spy_erase_count(FLASH_REGION_HT, 1));
    assert_read(c, "read_2", 2, 3, 3);
    for (uint32_t seq = 0; seq <= PER_PAGE + 4u; seq++) {
        if (seq != 2u) { assert_read(c, "read_other", seq, seq, seq); }
    }
}

/**
 * @brief Case "a_block_cut_short_is_not_read": a slot whose header is programmed but whose trailer is not holds no block, and the ring goes on after it (F14).
 * @details
 * - Arrange (RAW): blocks 0..2 programmed; slot 3 gets only its header (number 3); reload.
 * - Expected (hdr:ring.h: "A slot holds a block only if ... the trailer matches"): reading from 3 gives HAL_ERROR (no block cut short is read); next slot 4 and next number 4; block 4 appended
 *   reads back from 3; blocks 0..2 intact.
 * - Host twin: `test_a_block_cut_short_is_not_read`. Injection: raw.
 * @param c Case state.
 */
static void case_a_block_cut_short_is_not_read(tt_case_ctx_t *c)
{
    if (!setup(c, false)) { return; }
    for (uint32_t s = 0; s < 3u; s++) { raw_block(s, s, s); }
    raw_header(3, length_for(3), 3, true);
    reboot();
    uint8_t data[DATA_MAX];
    uint32_t len, seq;
    tt_check_eq_u32(c, "slot3_seq", 3u, slot_seq(3));
    tt_check_eq_i32(c, "read_3", HAL_ERROR, (int32_t)ring_read(&s_ring, 3, data, &len, &seq));
    tt_check_eq_u32(c, "write", 4u, s_ring.write);
    tt_check_eq_u32(c, "next_seq", 4u, s_ring.next_seq);
    append(c, 4);
    assert_read(c, "read_4", 3, 4, 4);
    for (uint32_t s = 0; s < 3u; s++) { assert_read(c, "read_early", s, s, s); }
}

/**
 * @brief Checks what must hold after a power cut during an append.
 * @param c          Case state.
 * @param status     Result of the append that was cut.
 * @param first_kept First number that must still read back (earlier ones may have gone with an erased page).
 * @param new_seq    Number the cut block would have had.
 * @param new_data   Its bytes.
 * @param new_len    Its length.
 * @details Expected (hostdoc:test_power_cut_during_an_append): the blocks before are intact; the new block is whole or absent (if it is absent, the append must not have reported success);
 *          the ring works: the next block gets a number after every block stored (no number given twice), and after a reload reads back as the newest.
 */
static void check_after_cut(tt_case_ctx_t *c, HAL_StatusTypeDef status, uint32_t first_kept, uint32_t new_seq, const uint8_t *new_data, uint32_t new_len)
{
    reboot();
    for (uint32_t seq = first_kept; seq < new_seq; seq++) { assert_read(c, "earlier_block", seq, seq, seq); }
    uint8_t got[DATA_MAX];
    uint32_t len = 0, seq = 0;
    bool found = (ring_read(&s_ring, new_seq, got, &len, &seq) == HAL_OK);
    if (found) {
        tt_check_eq_u32(c, "new_seq", new_seq, seq);
        tt_check_eq_u32(c, "new_len", new_len, len);
        tt_check_mem(c, "new_bytes", new_data, got, new_len);
    } else {
        tt_check(c, status != HAL_OK, "reported_stored_but_lost", "exp=error act=HAL_OK");
    }
    append(c, 900);
    uint32_t stored = s_ring.next_seq - 1u;
    tt_check(c, (int32_t)(stored - new_seq) >= (found ? 1 : 0), "number_given_twice", "stored=%lu new_seq=%lu", (unsigned long)stored, (unsigned long)new_seq);
    reboot();
    assert_read(c, "after_cut_newest", stored, stored, 900);
    for (uint32_t s = first_kept; s < new_seq; s++) { assert_read(c, "earlier_after", s, s, s); }
}

/**
 * @brief Runs a power cut at every step of an append (simulated cut) until a cut point no longer cuts, and checks the number of steps.
 * @param c         Case state.
 * @param full_ring true: the append enters a page of a full ring (an erase plus the doublewords); false: it goes into the middle of page 0 (5 blocks before).
 * @details The cut doubleword is half programmed and reads without an ECC error (inj=sim). The number of steps expected is computed from ring.h: 1 header doubleword + the data
 *          padded to doublewords + 1 trailer doubleword, plus 1 erase when the append enters a page.
 */
static void sweep_power_cut(tt_case_ctx_t *c, bool full_ring)
{
    const uint32_t doublewords = 1u + (20u + 7u) / 8u + 1u;
    const uint32_t steps = doublewords + (full_ring ? 1u : 0u);
    uint8_t data[DATA_MAX];
    fill(data, 20, 77);
    uint32_t cut = 0;
    for (;;) {
        tt_kick();
        if (!setup(c, false)) { return; }
        append_blocks(c, 0, full_ring ? SLOTS : 5u);
        tt_sim_cut_power_after(cut, true);
        HAL_StatusTypeDef status = ring_append(&s_ring, data, 20);
        bool cut_happened = tt_sim_power_is_cut();
        check_after_cut(c, status, full_ring ? PER_PAGE : 0u, full_ring ? SLOTS : 5u, data, 20);
        if (!cut_happened) { break; }
        cut++;
        if (cut > 40u) { break; }
    }
    tt_check_eq_u32(c, "steps_of_an_append", steps, cut);
}

/**
 * @brief Case "power_cut_during_an_append_without_ecc_error": a simulated power cut at every step of an append leaves the ring consistent; the cut doubleword is readable but half programmed.
 * @details
 * - Arrange (SIM): 5 blocks, then a 20-byte block with the power cut after 0, 1, 2, ... steps; each time the ring is reloaded and checked.
 * - Expected (hdr:ring.h: "trailer ... programmed last"; hostdoc:test_power_cut_during_an_append_without_ecc_error): see check_after_cut(); the append has 5 steps (header, 3 data doublewords, trailer).
 * - Host twin: `test_power_cut_during_an_append_without_ecc_error`. Injection: sim. Time limit 60 s.
 * @param c Case state.
 */
static void case_power_cut_during_an_append_without_ecc_error(tt_case_ctx_t *c) { sweep_power_cut(c, false); }

/**
 * @brief Case "power_cut_during_an_append_that_erases_without_ecc_error": the same sweep for the append that enters a page of a full ring (an erase plus 5 doublewords).
 * @details
 * - Arrange (SIM): a full ring (512 blocks), then a 20-byte block with the power cut after 0 .. 6 steps; a cut inside the erase leaves the page unchanged.
 * - Expected (hostdoc:test_power_cut_during_an_append_that_erases_without_ecc_error): see check_after_cut() with page 0's blocks allowed to go and every other block kept; 6 steps.
 * - Host twin: `test_power_cut_during_an_append_that_erases_without_ecc_error`. Injection: sim. Time limit 180 s (7 fills of the ring).
 * @param c Case state.
 */
static void case_power_cut_during_an_append_that_erases_without_ecc_error(tt_case_ctx_t *c) { sweep_power_cut(c, true); }

/** @brief Case table of the suite. */
static const tt_case_t s_cases[] = {
    TT_CASE("slot_layout_matches_the_spec",                         case_slot_layout_matches_the_spec,                         TT_CTX_RUNNER, 0, "hdr:ring.h", "test_slot_layout_matches_the_spec", "none", NULL),
    TT_CASE("blank_region_holds_no_block",                          case_blank_region_holds_no_block,                          TT_CTX_RUNNER, 0, "hdr:ring.h", "test_blank_region_holds_no_block", "none", NULL),
    TT_CASE("blocks_read_back_by_sequence_number",                  case_blocks_read_back_by_sequence_number,                  TT_CTX_RUNNER, 0, "hdr:ring.h", "test_blocks_read_back_by_sequence_number", "none", NULL),
    TT_CASE("lengths_from_empty_to_a_full_slot",                    case_lengths_from_empty_to_a_full_slot,                    TT_CTX_RUNNER, 0, "hdr:ring.h", "test_lengths_from_empty_to_a_full_slot", "none", NULL),
    TT_CASE("a_block_too_long_for_a_slot_is_refused",               case_a_block_too_long_for_a_slot_is_refused,               TT_CTX_RUNNER, 0, "hdr:ring.h", "test_a_block_too_long_for_a_slot_is_refused", "spy", NULL),
    TT_CASE("a_reload_continues_after_the_newest_block",            case_a_reload_continues_after_the_newest_block,            TT_CTX_RUNNER, 0, "hdr:ring.h", "test_a_reload_continues_after_the_newest_block", "none", NULL),
    TT_CASE("slots_of_half_a_page_and_of_a_whole_page",             case_slots_of_half_a_page_and_of_a_whole_page,             TT_CTX_RUNNER, 0, "hdr:ring.h", "test_slots_of_half_a_page_and_of_a_whole_page", "spy", NULL),
    TT_CASE("one_erase_per_page_per_lap",                           case_one_erase_per_page_per_lap,                           TT_CTX_RUNNER, 60000, "hdr:ring.h", "test_one_erase_per_page_per_lap", "spy", NULL),
    TT_CASE("a_full_ring_drops_its_oldest_page",                    case_a_full_ring_drops_its_oldest_page,                    TT_CTX_RUNNER, 60000, "hdr:ring.h", "test_a_full_ring_drops_its_oldest_page", "none", NULL),
    TT_CASE("the_trailer_is_programmed_last",                       case_the_trailer_is_programmed_last,                       TT_CTX_RUNNER, 0, "hdr:ring.h", "test_the_trailer_is_programmed_last", "spy", NULL),
    TT_CASE("a_zeroed_slot_counts_as_blank",                        case_a_zeroed_slot_counts_as_blank,                        TT_CTX_RUNNER, 0, "hdr:ring.h", "test_a_zeroed_slot_counts_as_blank", "raw", NULL),
    TT_CASE("a_length_that_does_not_fit_counts_as_blank",           case_a_length_that_does_not_fit_counts_as_blank,           TT_CTX_RUNNER, 0, "hdr:ring.h", "test_a_length_that_does_not_fit_counts_as_blank", "raw", NULL),
    TT_CASE("sequence_numbers_keep_their_order_across_the_wrap",    case_sequence_numbers_keep_their_order_across_the_wrap,    TT_CTX_RUNNER, 0, "hdr:ring.h", "test_sequence_numbers_keep_their_order_across_the_wrap", "raw", "KI-10"),
    TT_CASE("a_slot_that_cannot_be_programmed_ends_its_page",       case_a_slot_that_cannot_be_programmed_ends_its_page,       TT_CTX_RUNNER, 0, "hdr:ring.h", "test_a_slot_that_cannot_be_programmed_ends_its_page", "raw", NULL),
    TT_CASE("a_header_damaged_without_an_ecc_error_counts_as_blank", case_a_header_damaged_without_an_ecc_error_counts_as_blank, TT_CTX_RUNNER, 0, "hdr:ring.h", "test_a_header_damaged_without_an_ecc_error_counts_as_blank", "raw", NULL),
    TT_CASE("a_block_cut_short_is_not_read",                        case_a_block_cut_short_is_not_read,                        TT_CTX_RUNNER, 0, "hdr:ring.h", "test_a_block_cut_short_is_not_read", "raw", NULL),
    TT_CASE("a_page_that_fails_to_erase_is_skipped",                case_a_page_that_fails_to_erase_is_skipped,                TT_CTX_RUNNER, 60000, "hdr:ring.h", "test_a_page_that_fails_to_erase_is_skipped", "sim", "KI-11"),
    TT_CASE("two_failing_pages_drop_one_block_after_two_erases",    case_two_failing_pages_drop_one_block_after_two_erases,    TT_CTX_RUNNER, 0, "hdr:ring.h", "test_two_failing_pages_drop_one_block_after_two_erases", "sim", "KI-11"),
    TT_CASE("a_block_that_does_not_read_back_is_written_again",     case_a_block_that_does_not_read_back_is_written_again,     TT_CTX_RUNNER, 0, "hdr:ring.h", "test_a_block_that_does_not_read_back_is_written_again", "sim", NULL),
    TT_CASE("a_header_that_does_not_read_back_is_written_again",    case_a_header_that_does_not_read_back_is_written_again,    TT_CTX_RUNNER, 0, "hdr:ring.h", "test_a_header_that_does_not_read_back_is_written_again", "sim", NULL),
    TT_CASE("a_trailer_that_does_not_read_back_is_written_again",   case_a_trailer_that_does_not_read_back_is_written_again,   TT_CTX_RUNNER, 0, "hdr:ring.h", "test_a_trailer_that_does_not_read_back_is_written_again", "sim", NULL),
    TT_CASE("a_header_that_reads_back_wrong_is_written_again",      case_a_header_that_reads_back_wrong_is_written_again,      TT_CTX_RUNNER, 0, "hdr:ring.h", "test_a_header_that_reads_back_wrong_is_written_again", "sim", NULL),
    TT_CASE("a_block_that_reads_back_wrong_is_written_again",       case_a_block_that_reads_back_wrong_is_written_again,       TT_CTX_RUNNER, 0, "hdr:ring.h", "test_a_block_that_reads_back_wrong_is_written_again", "sim", NULL),
    TT_CASE("a_trailer_that_reads_back_wrong_is_written_again",     case_a_trailer_that_reads_back_wrong_is_written_again,     TT_CTX_RUNNER, 0, "hdr:ring.h", "test_a_trailer_that_reads_back_wrong_is_written_again", "sim", NULL),
    TT_CASE("an_ecc_error_in_a_header_hides_only_its_slot",         case_an_ecc_error_in_a_header_hides_only_its_slot,         TT_CTX_RUNNER, 0, "hdr:ring.h", "test_an_ecc_error_in_a_header_hides_only_its_slot", "sim", NULL),
    TT_CASE("power_cut_during_an_append_without_ecc_error",         case_power_cut_during_an_append_without_ecc_error,         TT_CTX_RUNNER, 60000, "hdr:ring.h", "test_power_cut_during_an_append_without_ecc_error", "sim", NULL),
    TT_CASE("power_cut_during_an_append_that_erases_without_ecc_error", case_power_cut_during_an_append_that_erases_without_ecc_error, TT_CTX_RUNNER, 180000, "hdr:ring.h", "test_power_cut_during_an_append_that_erases_without_ecc_error", "sim", NULL),
};

/** @brief The suite: HT and PAYLOAD regions erased before and after; one boot per case; 2 host-only tests (the ECC power-cut sweeps). */
const tt_suite_t tt_suite_ring = { "ring", TT_REGION_HT | TT_REGION_PAYLOAD, true, s_cases, sizeof(s_cases) / sizeof(s_cases[0]), 2u };
