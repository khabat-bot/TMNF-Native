#ifndef TMNFMETALRENDERER_H
#define TMNFMETALRENDERER_H

#include <stdint.h>

typedef struct TmnfRenderTestResult {
    int passed;
    int shader_ok;
    int pipeline_ok;
    int draw_ok;
    int width;
    int height;
    uint32_t center_r;
    uint32_t center_g;
    uint32_t center_b;
    uint32_t center_a;
    uint32_t expected_r;
    uint32_t expected_g;
    uint32_t expected_b;
    uint32_t expected_a;
} TmnfRenderTestResult;

const TmnfRenderTestResult *tmnf_metal_self_test_run(void);
const char *tmnf_metal_last_log(void);
int tmnf_metal_present_frame(void);
const char *tmnf_metal_present_log(void);

#endif
