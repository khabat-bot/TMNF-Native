#ifndef TMNFD3DX_H
#define TMNFD3DX_H

#include <stdint.h>
#include <stddef.h>

/* Assembles D3DX shader assembly text (vs_2_0 / ps_2_0 / vs_3_0 / ps_3_0) into
 * Direct3D 9 shader bytecode tokens. The tokens end with 0x0000FFFF.
 * Returns 1 on success and writes the token count (including END) to out_count;
 * returns 0 on error and puts a message in log. */
int tmnf_d3dx_assemble_shader(const char *src, uint32_t len,
                              uint32_t *tokens, uint32_t token_cap,
                              uint32_t *out_count, char *log, size_t log_cap);

#endif
