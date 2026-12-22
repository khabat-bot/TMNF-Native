#ifndef TMNFLZMA_H
#define TMNFLZMA_H

#include <stdint.h>

uint8_t *lzma_native_in_buf(void);
uint8_t *lzma_native_out_buf(void);
uint32_t lzma_get_in_cap(void);
uint32_t lzma_get_out_len(void);
uint32_t lzma_get_in_consumed(void);
int lzma_init(uint32_t prop_byte, uint32_t dict_size, uint64_t expected_out);
int lzma_decode(uint32_t in_len, int is_eof);

#endif
