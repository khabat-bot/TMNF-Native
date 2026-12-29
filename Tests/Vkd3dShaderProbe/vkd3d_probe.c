/* Off-device probe: compile HLSL with libvkd3d-shader to D3D9 bytecode,
 * then feed that bytecode to TMNFShader.c's translator.
 *
 * Usage: vkd3d_probe <shader.hlsl> <entry> <profile> [out.msl]
 * Exit status: 0 when vkd3d compiles AND TMNFShader translates, 1 otherwise.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vkd3d_shader.h>
#include "TMNFD3DX.h"
#include "TMNFShader.h"

static char *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return NULL; }
    char *buf = malloc((size_t)n + 1u);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = '\0';
    *size = got;
    return buf;
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s <shader.hlsl> <entry> <profile> [out.msl]\n", argv[0]);
        return 2;
    }
    const char *path = argv[1];
    const char *entry = argv[2];
    const char *profile = argv[3];
    const char *out_msl_path = argc > 4 ? argv[4] : NULL;

    size_t src_size = 0;
    char *src = read_file(path, &src_size);
    if (!src) { fprintf(stderr, "cannot read %s\n", path); return 2; }

    struct vkd3d_shader_hlsl_source_info hlsl = {0};
    hlsl.type = VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO;
    hlsl.entry_point = entry;
    hlsl.profile = profile;

    struct vkd3d_shader_compile_info info = {0};
    info.type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO;
    info.next = &hlsl;
    info.source.code = src;
    info.source.size = src_size;
    info.source_type = VKD3D_SHADER_SOURCE_HLSL;
    info.target_type = VKD3D_SHADER_TARGET_D3D_BYTECODE;
    info.log_level = VKD3D_SHADER_LOG_INFO;
    info.source_name = path;

    struct vkd3d_shader_code out = {0};
    char *messages = NULL;
    int rc = vkd3d_shader_compile(&info, &out, &messages);

    printf("=== %s entry=%s profile=%s\n", path, entry, profile);
    printf("vkd3d_compile: rc=%d (%s) bytes=%zu\n", rc,
           rc == VKD3D_OK ? "VKD3D_OK" : "FAILED", out.size);
    if (messages && messages[0]) {
        printf("--- vkd3d messages ---\n%s\n", messages);
    }
    if (rc != VKD3D_OK || !out.code || out.size < 8u || (out.size % 4u) != 0u) {
        printf("RESULT: VKD3D_FAIL\n");
        if (messages) vkd3d_shader_free_messages(messages);
        vkd3d_shader_free_shader_code(&out);
        free(src);
        return 1;
    }

    const uint32_t *tokens = (const uint32_t *)out.code;
    uint32_t count = (uint32_t)(out.size / 4u);
    int is_pixel = ((tokens[0] >> 16) & 0xFFFFu) == 0xFFFFu;
    printf("bytecode: version=0x%08X tokens=%u end=0x%08X\n",
           tokens[0], count, tokens[count - 1u]);
    TmnfShaderInfo sinfo;
    int analyzed = tmnf_shader_analyze(tokens, count, is_pixel, &sinfo);
    printf("analyze: ok=%d major=%d minor=%d inputs=0x%X samplers=0x%X\n",
           analyzed, sinfo.version_major, sinfo.version_minor,
           sinfo.used_input_mask, sinfo.used_sampler_mask);
    int ctab_seen = 0;
    for (uint32_t i = 1u; i + 1u < count; i++) {
        if ((tokens[i] & 0xFFFFu) == 0xFFFEu &&
            ((tokens[i] >> 16) & 0x7FFFu) >= 1u && tokens[i + 1u] == 0x42415443u)
            ctab_seen = 1;
    }
    int samplers[16];
    uint32_t sampler_count = 16u;
    int samp_ok = tmnf_d3dx_shader_samplers(tokens, count, samplers, &sampler_count);
    int const_count = tmnf_d3dx_shader_constant_count(tokens, count);
    printf("d3dx_compat: ctab=%d samplers_ok=%d samplers=%u constants=%d\n",
           ctab_seen, samp_ok, sampler_count, const_count);

    size_t msl_cap = 262144u;
    char *msl = malloc(msl_cap);
    char slog[2048] = {0};
    msl[0] = '\0';
    int tr = msl ? tmnf_translate_dx9_shader(tokens, count, is_pixel,
                                             msl, msl_cap, slog, sizeof(slog)) : 0;
    printf("translate: ok=%d log=%s", tr, slog);
    if (msl && out_msl_path) {
        FILE *f = fopen(out_msl_path, "wb");
        if (f) { fwrite(msl, 1, strlen(msl), f); fclose(f); }
    }
    int unimpl = 0;
    if (msl) {
        for (const char *p = msl; (p = strstr(p, "// unimpl dx9 op")) != NULL; p++) {
            unimpl++;
            printf("warning: %.*s\n", 24, p);
        }
        size_t lines = 1u;
        for (const char *p = msl; *p; p++) if (*p == '\n') lines++;
        printf("msl: bytes=%zu lines=%zu unimpl_ops=%d\n", strlen(msl), lines, unimpl);
    }
    int ok = analyzed && tr && msl && msl[0] != '\0';
    printf("RESULT: %s\n", ok ? "OK" : "TRANSLATE_FAIL");
    free(msl);
    if (messages) vkd3d_shader_free_messages(messages);
    vkd3d_shader_free_shader_code(&out);
    free(src);
    return ok ? 0 : 1;
}
