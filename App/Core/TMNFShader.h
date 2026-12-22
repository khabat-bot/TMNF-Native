#ifndef TMNFSHADER_H
#define TMNFSHADER_H

#include <stdint.h>
#include <stddef.h>

/* Translates DX9 SM2/3 bytecode to Metal Shader Language for the startup path. */
int tmnf_translate_dx9_shader(const uint32_t *tokens, uint32_t count, int is_pixel,
                              char *out_msl, size_t out_cap,
                              char *log, size_t log_cap);

#endif
