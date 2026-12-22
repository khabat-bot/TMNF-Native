/*
 * Clean-room Streaming LZMA1 Decoder compiled to WebAssembly (wasm32)
 * Used in-browser to stream-unpack Inno Setup 5.x archives (530 MB+) at native speed
 * using minimal memory (~24 MB fixed WASM memory, zero JS heap churn).
 */

#include <stdint.h>

/* Native C build: neutralise the WebAssembly export attribute. */
#define export_name(x) unused

#define IN_BUF_SIZE   (1024u * 1024u)       /* 1 MB input staging buffer */
#define OUT_BUF_SIZE  (1024u * 1024u)       /* 1 MB contiguous output chunk buffer */
#define MAX_DICT_SIZE (32u * 1024u * 1024u) /* Up to 32 MB LZMA dictionary */
#define MAX_LIT_PROBS (768u * 64u)          /* Supports lc + lp <= 6 (standard max 4) */

#define NUM_STATES      12u
#define NUM_POS_BITS_MAX 4u
#define NUM_POS_STATES_MAX (1u << NUM_POS_BITS_MAX)
#define NUM_LEN_TO_POS_STATES 4u
#define START_POS_MODEL_INDEX 4u
#define END_POS_MODEL_INDEX   14u
#define NUM_FULL_DISTANCES    (1u << (END_POS_MODEL_INDEX >> 1))
#define ALIGN_BITS            4u
#define NUM_ALIGN_PROBS       (1u << ALIGN_BITS)
#define MATCH_MIN_LEN         2u
#define LOW_LEN_BITS          3u
#define MID_LEN_BITS          3u
#define HIGH_LEN_BITS         8u
#define LOW_LEN_SYMBOLS       (1u << LOW_LEN_BITS)
#define MID_LEN_SYMBOLS       (1u << MID_LEN_BITS)
#define HIGH_LEN_SYMBOLS      (1u << HIGH_LEN_BITS)

#define PROB_INIT 1024u

typedef struct {
    uint16_t choice;
    uint16_t choice2;
    uint16_t low[NUM_POS_STATES_MAX * LOW_LEN_SYMBOLS];
    uint16_t mid[NUM_POS_STATES_MAX * MID_LEN_SYMBOLS];
    uint16_t high[HIGH_LEN_SYMBOLS];
} LenDecoder;

static uint8_t  g_in_buf[IN_BUF_SIZE];
static uint8_t  g_out_buf[OUT_BUF_SIZE];
static uint8_t  g_dict[MAX_DICT_SIZE];

uint8_t *lzma_native_in_buf(void) { return g_in_buf; }
uint8_t *lzma_native_out_buf(void) { return g_out_buf; }

static uint16_t g_is_match[NUM_STATES * NUM_POS_STATES_MAX];
static uint16_t g_is_rep[NUM_STATES];
static uint16_t g_is_rep_g0[NUM_STATES];
static uint16_t g_is_rep_g1[NUM_STATES];
static uint16_t g_is_rep_g2[NUM_STATES];
static uint16_t g_is_rep0_long[NUM_STATES * NUM_POS_STATES_MAX];
static uint16_t g_pos_slot[NUM_LEN_TO_POS_STATES * 64u];
static uint16_t g_pos_spec[NUM_FULL_DISTANCES - END_POS_MODEL_INDEX + 16u];
static uint16_t g_pos_align[NUM_ALIGN_PROBS];
static uint16_t g_lit_probs[MAX_LIT_PROBS];
static LenDecoder g_len_dec;
static LenDecoder g_rep_len_dec;

/* Stream decoder state */
static uint32_t g_lc, g_lp, g_pb, g_pos_mask, g_lp_mask;
static uint32_t g_dict_size, g_dict_pos, g_dict_filled;
static uint32_t g_range, g_code;
static uint32_t g_state;
static uint32_t g_rep0, g_rep1, g_rep2, g_rep3;
static uint32_t g_in_pos, g_in_len;
static uint32_t g_out_pos;
static uint32_t g_need_rc_init;
static uint32_t g_finished;
static uint64_t g_total_out;
static uint64_t g_expected_out; /* 0xFFFFFFFFFFFFFFFFULL = unknown (until EOS or input end) */

/* Pending match copy across output chunk boundaries */
static uint32_t g_remain_len;

static inline void reset_probs(uint16_t *arr, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) arr[i] = PROB_INIT;
}

static inline void reset_len_dec(LenDecoder *d) {
    d->choice = PROB_INIT;
    d->choice2 = PROB_INIT;
    reset_probs(d->low, NUM_POS_STATES_MAX * LOW_LEN_SYMBOLS);
    reset_probs(d->mid, NUM_POS_STATES_MAX * MID_LEN_SYMBOLS);
    reset_probs(d->high, HIGH_LEN_SYMBOLS);
}

__attribute__((export_name("lzma_get_in_ptr")))
uint32_t lzma_get_in_ptr(void) { return (uint32_t)(uintptr_t)g_in_buf; }

__attribute__((export_name("lzma_get_in_cap")))
uint32_t lzma_get_in_cap(void) { return IN_BUF_SIZE; }

__attribute__((export_name("lzma_get_out_ptr")))
uint32_t lzma_get_out_ptr(void) { return (uint32_t)(uintptr_t)g_out_buf; }

__attribute__((export_name("lzma_get_out_len")))
uint32_t lzma_get_out_len(void) { return g_out_pos; }

__attribute__((export_name("lzma_get_in_consumed")))
uint32_t lzma_get_in_consumed(void) { return g_in_pos; }

/* Initialize a new LZMA1 stream from the 5-byte properties header (propByte, dictSizeLE32).
 * expected_out = 0xFFFFFFFFFFFFFFFFULL when uncompressed size is unknown (streaming). */
__attribute__((export_name("lzma_init")))
int lzma_init(uint32_t prop_byte, uint32_t dict_size, uint64_t expected_out) {
    if (prop_byte >= 9u * 5u * 5u) return -1;
    g_lc = prop_byte % 9u;
    uint32_t rem = prop_byte / 9u;
    g_lp = rem % 5u;
    g_pb = rem / 5u;
    if (g_lc + g_lp > 6u) return -2;

    if (dict_size < 4096u) dict_size = 4096u;
    if (dict_size > MAX_DICT_SIZE) return -3;
    g_dict_size = dict_size;
    g_dict_pos = 0u;
    g_dict_filled = 0u;

    g_pos_mask = (1u << g_pb) - 1u;
    g_lp_mask = (1u << g_lp) - 1u;

    g_range = 0xFFFFFFFFu;
    g_code = 0u;
    g_state = 0u;
    g_rep0 = g_rep1 = g_rep2 = g_rep3 = 1u;
    g_in_pos = 0u;
    g_in_len = 0u;
    g_out_pos = 0u;
    g_need_rc_init = 1u;
    g_finished = 0u;
    g_total_out = 0u;
    g_expected_out = expected_out;
    g_remain_len = 0u;

    reset_probs(g_is_match, NUM_STATES * NUM_POS_STATES_MAX);
    reset_probs(g_is_rep, NUM_STATES);
    reset_probs(g_is_rep_g0, NUM_STATES);
    reset_probs(g_is_rep_g1, NUM_STATES);
    reset_probs(g_is_rep_g2, NUM_STATES);
    reset_probs(g_is_rep0_long, NUM_STATES * NUM_POS_STATES_MAX);
    reset_probs(g_pos_slot, NUM_LEN_TO_POS_STATES * 64u);
    reset_probs(g_pos_spec, NUM_FULL_DISTANCES - END_POS_MODEL_INDEX + 16u);
    reset_probs(g_pos_align, NUM_ALIGN_PROBS);
    reset_probs(g_lit_probs, 768u << (g_lc + g_lp));
    reset_len_dec(&g_len_dec);
    reset_len_dec(&g_rep_len_dec);
    return 0;
}

static inline uint8_t rc_read_byte(void) {
    return (g_in_pos < g_in_len) ? g_in_buf[g_in_pos++] : 0u;
}

static inline void rc_norm(void) {
    if (g_range < 0x01000000u) {
        g_range <<= 8;
        g_code = (g_code << 8) | (uint32_t)rc_read_byte();
    }
}

static inline uint32_t rc_bit(uint16_t *prob) {
    rc_norm();
    uint32_t p = *prob;
    uint32_t bound = (g_range >> 11) * p;
    if (g_code < bound) {
        g_range = bound;
        *prob = (uint16_t)(p + ((2048u - p) >> 5));
        return 0u;
    } else {
        g_range -= bound;
        g_code -= bound;
        *prob = (uint16_t)(p - (p >> 5));
        return 1u;
    }
}

static inline uint32_t rc_direct_bits(uint32_t num_bits) {
    uint32_t res = 0u;
    for (uint32_t i = 0; i < num_bits; i++) {
        rc_norm();
        g_range >>= 1;
        uint32_t t = (g_code - g_range) >> 31;
        g_code -= g_range & (t - 1u);
        res = (res << 1) | (1u - t);
    }
    return res;
}

static inline uint32_t rc_bit_tree(uint16_t *probs, uint32_t num_bits) {
    uint32_t m = 1u;
    for (uint32_t i = 0; i < num_bits; i++) {
        m = (m << 1) | rc_bit(&probs[m]);
    }
    return m - (1u << num_bits);
}

static inline uint32_t rc_reverse_bit_tree(uint16_t *probs, uint32_t num_bits) {
    uint32_t m = 1u;
    uint32_t sym = 0u;
    for (uint32_t i = 0; i < num_bits; i++) {
        uint32_t b = rc_bit(&probs[m]);
        m = (m << 1) | b;
        sym |= (b << i);
    }
    return sym;
}

static inline uint32_t decode_len(LenDecoder *d, uint32_t pos_state) {
    if (rc_bit(&d->choice) == 0u) {
        return rc_bit_tree(&d->low[pos_state << LOW_LEN_BITS], LOW_LEN_BITS);
    }
    if (rc_bit(&d->choice2) == 0u) {
        return LOW_LEN_SYMBOLS + rc_bit_tree(&d->mid[pos_state << MID_LEN_BITS], MID_LEN_BITS);
    }
    return LOW_LEN_SYMBOLS + MID_LEN_SYMBOLS + rc_bit_tree(d->high, HIGH_LEN_BITS);
}

static inline uint8_t dict_get_back(uint32_t dist) {
    uint32_t pos = (g_dict_pos >= dist) ? (g_dict_pos - dist) : (g_dict_size + g_dict_pos - dist);
    return g_dict[pos];
}

static inline void emit_byte(uint8_t b) {
    g_dict[g_dict_pos] = b;
    g_dict_pos++;
    if (g_dict_pos == g_dict_size) {
        g_dict_pos = 0u;
        g_dict_filled = 1u;
    }
    g_out_buf[g_out_pos++] = b;
    g_total_out++;
}

/*
 * Decode from g_in_buf[0..in_len) into g_out_buf[0..g_out_pos).
 * Returns:
 *   0 = need more input (read g_out_pos bytes, keep unconsumed g_in_buf[g_in_pos..in_len))
 *   1 = output buffer chunk full (read g_out_pos bytes, call again with remaining input)
 *   2 = stream finished (EOS marker or expected_out reached)
 *  <0 = corrupt stream error
 */
__attribute__((export_name("lzma_decode")))
int lzma_decode(uint32_t in_len, int is_eof) {
    g_in_pos = 0u;
    g_in_len = in_len;
    g_out_pos = 0u;

    if (g_finished) return 2;

    if (g_need_rc_init) {
        if (in_len < 5u) return is_eof ? -10 : 0;
        /* First byte is typically 0x00 (range coder init byte) */
        (void)rc_read_byte();
        g_code = ((uint32_t)rc_read_byte() << 24) |
                 ((uint32_t)rc_read_byte() << 16) |
                 ((uint32_t)rc_read_byte() << 8)  |
                 ((uint32_t)rc_read_byte());
        g_range = 0xFFFFFFFFu;
        g_need_rc_init = 0u;
    }

    /* Flush any pending match bytes from previous call */
    while (g_remain_len > 0u && g_out_pos < OUT_BUF_SIZE) {
        emit_byte(dict_get_back(g_rep0));
        g_remain_len--;
        if (g_expected_out != 0xFFFFFFFFFFFFFFFFULL && g_total_out >= g_expected_out) {
            g_finished = 1u;
            return 2;
        }
    }
    if (g_out_pos >= OUT_BUF_SIZE) return 1;

    while (1) {
        if (g_expected_out != 0xFFFFFFFFFFFFFFFFULL && g_total_out >= g_expected_out) {
            g_finished = 1u;
            return 2;
        }
        if (g_out_pos >= OUT_BUF_SIZE) return 1;
        /* Keep 32-byte input lookahead margin unless EOF so a single symbol never starves */
        if (!is_eof && (g_in_len - g_in_pos) < 32u) {
            return 0;
        }
        if (is_eof && g_in_pos >= g_in_len && g_range < 0x01000000u) {
            /* Graceful end if caller knows stream boundary without EOS marker */
            g_finished = 1u;
            return 2;
        }

        uint32_t pos_state = (uint32_t)g_total_out & g_pos_mask;
        if (rc_bit(&g_is_match[(g_state << NUM_POS_BITS_MAX) + pos_state]) == 0u) {
            /* Literal */
            uint8_t prev = (g_total_out > 0u) ? dict_get_back(1u) : 0u;
            uint32_t lit_state = (((uint32_t)g_total_out & g_lp_mask) << g_lc) + (prev >> (8u - g_lc));
            uint16_t *probs = &g_lit_probs[lit_state * 768u];
            uint32_t sym = 1u;
            if (g_state >= 7u) {
                uint32_t match_byte = dict_get_back(g_rep0);
                do {
                    uint32_t match_bit = (match_byte >> 7) & 1u;
                    match_byte <<= 1;
                    uint32_t bit = rc_bit(&probs[((1u + match_bit) << 8) + sym]);
                    sym = (sym << 1) | bit;
                    if (match_bit != bit) break;
                } while (sym < 0x100u);
            }
            while (sym < 0x100u) {
                sym = (sym << 1) | rc_bit(&probs[sym]);
            }
            emit_byte((uint8_t)sym);
            if (g_state < 4u) g_state = 0u;
            else if (g_state < 10u) g_state -= 3u;
            else g_state -= 6u;
        } else {
            uint32_t len;
            if (rc_bit(&g_is_rep[g_state]) == 1u) {
                if (rc_bit(&g_is_rep_g0[g_state]) == 0u) {
                    if (rc_bit(&g_is_rep0_long[(g_state << NUM_POS_BITS_MAX) + pos_state]) == 0u) {
                        /* ShortRep: 1 byte from rep0 */
                        g_state = (g_state < 7u) ? 9u : 11u;
                        emit_byte(dict_get_back(g_rep0));
                        continue;
                    }
                } else {
                    uint32_t dist;
                    if (rc_bit(&g_is_rep_g1[g_state]) == 0u) {
                        dist = g_rep1;
                    } else {
                        if (rc_bit(&g_is_rep_g2[g_state]) == 0u) {
                            dist = g_rep2;
                        } else {
                            dist = g_rep3;
                            g_rep3 = g_rep2;
                        }
                        g_rep2 = g_rep1;
                    }
                    g_rep1 = g_rep0;
                    g_rep0 = dist;
                }
                len = MATCH_MIN_LEN + decode_len(&g_rep_len_dec, pos_state);
                g_state = (g_state < 7u) ? 8u : 11u;
            } else {
                g_rep3 = g_rep2;
                g_rep2 = g_rep1;
                g_rep1 = g_rep0;
                len = MATCH_MIN_LEN + decode_len(&g_len_dec, pos_state);
                g_state = (g_state < 7u) ? 7u : 10u;

                uint32_t len_state = (len - MATCH_MIN_LEN);
                if (len_state >= NUM_LEN_TO_POS_STATES) len_state = NUM_LEN_TO_POS_STATES - 1u;
                uint32_t pos_slot = rc_bit_tree(&g_pos_slot[len_state << 6], 6u);
                if (pos_slot >= START_POS_MODEL_INDEX) {
                    uint32_t num_direct_bits = (pos_slot >> 1) - 1u;
                    g_rep0 = (2u | (pos_slot & 1u)) << num_direct_bits;
                    if (pos_slot < END_POS_MODEL_INDEX) {
                        g_rep0 += rc_reverse_bit_tree(&g_pos_spec[g_rep0 - pos_slot], num_direct_bits);
                    } else {
                        g_rep0 += rc_direct_bits(num_direct_bits - ALIGN_BITS) << ALIGN_BITS;
                        g_rep0 += rc_reverse_bit_tree(g_pos_align, ALIGN_BITS);
                        if (g_rep0 == 0xFFFFFFFFu) {
                            /* End-of-Stream marker */
                            g_finished = 1u;
                            return 2;
                        }
                    }
                } else {
                    g_rep0 = pos_slot;
                }
                g_rep0 += 1u;
            }

            if (g_rep0 == 0u || (!g_dict_filled && g_rep0 > g_dict_pos) || g_rep0 > g_dict_size) {
                return -20;
            }

            /* Copy match bytes */
            while (len > 0u) {
                if (g_out_pos >= OUT_BUF_SIZE) {
                    g_remain_len = len;
                    return 1;
                }
                emit_byte(dict_get_back(g_rep0));
                len--;
                if (g_expected_out != 0xFFFFFFFFFFFFFFFFULL && g_total_out >= g_expected_out) {
                    g_finished = 1u;
                    return 2;
                }
            }
        }
    }
}
