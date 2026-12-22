#ifndef TMNFINNO_H
#define TMNFINNO_H

#include <stdint.h>
#include <stddef.h>

typedef struct TmnfInnoResult {
    int ok;
    int files;
    uint64_t bytes;
} TmnfInnoResult;

int tmnf_inno_is_installer(const char *path);
int tmnf_inno_describe(const char *path, char *out, size_t cap);
const TmnfInnoResult *tmnf_inno_extract_setup(const char *setup_path, const char *out_root);
const char *tmnf_inno_last_log(void);
void tmnf_inno_get_progress(uint32_t *done, uint32_t *total, uint64_t *bytes,
                            char *path, size_t path_cap);

#endif
