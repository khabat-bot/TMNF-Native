/* Compare probe: run the existing hand-written HLSL compiler in TMNFD3DX.c.
 * Built together with the host copy of that compiler and the shader
 * introspection helpers that run_cases.sh extracts from App/Core/TMNFD3DX.c.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "TMNFD3DX.h"
#include "TMNFShader.h"

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s <shader.hlsl> <entry> <profile> [out.msl]\n", argv[0]);
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *src = malloc((size_t)n + 1u);
    if (!src) return 2;
    size_t got = fread(src, 1, (size_t)n, f);
    fclose(f);
    src[got] = '\0';
    static uint32_t toks[8192];
    uint32_t count = 0;
    char log[4096] = {0};
    int ok = tmnf_d3dx_compile_hlsl_to_tokens(src, (uint32_t)got, argv[2], argv[3],
                                              toks, 8192, &count, log, sizeof(log));
    printf("=== %s entry=%s profile=%s\n", argv[1], argv[2], argv[3]);
    printf("current_compile: ok=%d tokens=%u log=%s\n", ok, count, log);
    if (ok && count >= 2) {
        int is_pixel = ((toks[0] >> 16) & 0xFFFFu) == 0xFFFFu;
        printf("bytecode: version=0x%08X end=0x%08X\n", toks[0], toks[count - 1]);
        static char msl[262144];
        char slog[2048] = {0};
        int tr = tmnf_translate_dx9_shader(toks, count, is_pixel, msl, sizeof(msl), slog, sizeof(slog));
        printf("translate: ok=%d log=%s msl_bytes=%zu\n", tr, slog, strlen(msl));
        if (argc > 4) {
            FILE *o = fopen(argv[4], "wb");
            if (o) { fwrite(msl, 1, strlen(msl), o); fclose(o); }
        }
    }
    free(src);
    return ok ? 0 : 1;
}
