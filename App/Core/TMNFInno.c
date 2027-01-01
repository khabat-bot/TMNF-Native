#include "TMNFInno.h"
#include "TMNFLzma.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

typedef struct {
    uint8_t *p;
    size_t len;
    size_t cap;
} Buf;

typedef struct {
    uint32_t chunk_offset;
    uint64_t file_offset;
    uint64_t file_size;
    uint64_t chunk_size;
    uint8_t md5[16];
    uint16_t flags;
} DataEntry;

typedef struct {
    char rel_path[300];
    int data_index;
    int is_d3dx_cab;
} FileEntry;

static char g_log[16384];
static TmnfInnoResult g_result;
static volatile uint32_t g_progress_done;
static volatile uint32_t g_progress_total;
static volatile uint64_t g_progress_bytes;
static char g_progress_path[256];
static pthread_mutex_t g_progress_mu = PTHREAD_MUTEX_INITIALIZER;

static void log_append(const char *fmt, ...) {
    size_t used = strlen(g_log);
    if (used >= sizeof(g_log) - 1u) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_log + used, sizeof(g_log) - used, fmt, ap);
    va_end(ap);
}

static uint16_t rd16(const uint8_t *p, size_t off) {
    return (uint16_t)(p[off] | ((uint16_t)p[off + 1u] << 8));
}
static uint32_t rd32(const uint8_t *p, size_t off) {
    return (uint32_t)p[off] | ((uint32_t)p[off + 1u] << 8) |
           ((uint32_t)p[off + 2u] << 16) | ((uint32_t)p[off + 3u] << 24);
}
static uint64_t rd64(const uint8_t *p, size_t off) {
    return (uint64_t)rd32(p, off) | ((uint64_t)rd32(p, off + 4u) << 32);
}
static int32_t rd_i32(const uint8_t *p, size_t off) { return (int32_t)rd32(p, off); }

static int buf_reserve(Buf *b, size_t need) {
    if (need <= b->cap) return 1;
    size_t cap = b->cap ? b->cap : 4096u;
    while (cap < need) {
        if (cap > (size_t)1 << 40) return 0;
        cap <<= 1;
    }
    uint8_t *np = (uint8_t *)realloc(b->p, cap);
    if (!np) return 0;
    b->p = np; b->cap = cap;
    return 1;
}
static int buf_append(Buf *b, const uint8_t *data, size_t len) {
    if (len == 0u) return 1;
    if (!buf_reserve(b, b->len + len)) return 0;
    memcpy(b->p + b->len, data, len);
    b->len += len;
    return 1;
}
static void buf_free(Buf *b) { free(b->p); b->p = NULL; b->len = b->cap = 0u; }

static int find_bytes(const uint8_t *hay, size_t hay_len, const uint8_t *needle, size_t needle_len, size_t from) {
    if (needle_len == 0u || hay_len < needle_len) return -1;
    size_t limit = hay_len - needle_len;
    for (size_t i = from; i <= limit; i++) {
        if (memcmp(hay + i, needle, needle_len) == 0) return (int)i;
    }
    return -1;
}

static int read_slice(FILE *fp, uint64_t off, size_t len, uint8_t *out) {
    if (fseeko(fp, (off_t)off, SEEK_SET) != 0) return 0;
    return fread(out, 1u, len, fp) == len;
}

static int lzma_decompress_mem(const uint8_t *src, size_t src_len, uint64_t expected, Buf *out) {
    if (src_len < 5u) return 0;
    uint32_t prop = src[0];
    uint32_t dict = rd32(src, 1u);
    uint64_t exp = expected ? expected : UINT64_MAX;
    if (lzma_init(prop, dict, exp) != 0) return 0;

    uint32_t in_cap = lzma_get_in_cap();
    uint8_t *inbuf = lzma_native_in_buf();
    uint8_t *outbuf = lzma_native_out_buf();
    uint8_t *carry = (uint8_t *)malloc(in_cap);
    if (!carry) return 0;

    size_t pos = 5u;
    size_t carry_len = 0u;
    uint64_t total_out = 0u;
    int ok = 0;

    for (;;) {
        size_t avail = (size_t)in_cap - carry_len;
        if (avail > src_len - pos) avail = src_len - pos;
        if (carry_len > 0u) memcpy(inbuf, carry, carry_len);
        if (avail > 0u) memcpy(inbuf + carry_len, src + pos, avail);
        size_t total_in = carry_len + avail;
        pos += avail;
        int eof = (pos >= src_len) ? 1 : 0;
        int st = lzma_decode((uint32_t)total_in, eof);
        uint32_t out_len = lzma_get_out_len();
        if (out_len > 0u) {
            if (!buf_append(out, outbuf, out_len)) break;
            total_out += out_len;
        }
        uint32_t consumed = lzma_get_in_consumed();
        if (consumed > total_in) consumed = (uint32_t)total_in;
        carry_len = total_in - consumed;
        if (carry_len > 0u) memmove(carry, inbuf + consumed, carry_len);
        if (st == 2 || (st == 0 && eof)) { ok = 1; break; }
        if (st < 0) break;
        if (expected && total_out > expected + 1024u * 1024u) break;
    }
    free(carry);
    return ok;
}

static void decode_inno_call_filter(uint8_t *data, size_t len) {
    for (size_t block_start = 0u; block_start < len; block_start += 0x10000u) {
        size_t block_end = block_start + 0x10000u;
        if (block_end > len) block_end = len;
        size_t p = block_start;
        while (p + 5u <= block_end) {
            if (data[p] == 0xE8u || data[p] == 0xE9u) {
                p++;
                uint8_t b3 = data[p + 3u];
                if (b3 == 0x00u || b3 == 0xFFu) {
                    uint32_t v = (uint32_t)data[p] | ((uint32_t)data[p + 1u] << 8) |
                                 ((uint32_t)data[p + 2u] << 16);
                    uint32_t rel = (v - (uint32_t)(p + 4u)) & 0xFFFFFFu;
                    data[p] = (uint8_t)(rel & 0xFFu);
                    data[p + 1u] = (uint8_t)((rel >> 8) & 0xFFu);
                    data[p + 2u] = (uint8_t)((rel >> 16) & 0xFFu);
                }
                p += 4u;
            } else {
                p++;
            }
        }
    }
}

/* ---- MSZIP CAB extraction (uses zlib's raw deflate + 32 KB preset dictionary) ---- */
static int extract_cab_file(const uint8_t *cab, size_t cab_len, const char *target_name, Buf *out) {
    if (cab_len < 36u || memcmp(cab, "MSCF", 4u) != 0) return 0;
    uint32_t coff_files = rd32(cab, 16u);
    uint16_t c_folders = rd16(cab, 26u);
    uint16_t c_files = rd16(cab, 28u);
    uint16_t flags = rd16(cab, 30u);
    size_t off = 36u;
    uint8_t folder_reserve = 0u;
    uint8_t data_reserve = 0u;
    if (flags & 4u) {
        if (off + 4u > cab_len) return 0;
        uint16_t cb_header = rd16(cab, off);
        folder_reserve = cab[off + 2u];
        data_reserve = cab[off + 3u];
        off += 4u + cb_header;
    }
    if (flags & 1u) { while (off < cab_len && cab[off++]); while (off < cab_len && cab[off++]); }
    if (flags & 2u) { while (off < cab_len && cab[off++]); while (off < cab_len && cab[off++]); }
    if (off + (size_t)c_folders * (8u + folder_reserve) > cab_len) return 0;

    typedef struct { uint32_t start; uint16_t data_count; uint16_t method; } Folder;
    Folder *folders = (Folder *)calloc(c_folders ? c_folders : 1u, sizeof(Folder));
    if (!folders) return 0;
    for (uint16_t i = 0; i < c_folders; i++) {
        folders[i].start = rd32(cab, off);
        folders[i].data_count = rd16(cab, off + 4u);
        folders[i].method = rd16(cab, off + 6u);
        off += 8u + folder_reserve;
    }

    uint32_t target_file_size = 0u;
    uint32_t target_folder_offset = 0u;
    uint16_t target_folder = 0u;
    int found = 0;
    size_t foff = coff_files;
    for (uint16_t i = 0; i < c_files && foff + 16u <= cab_len; i++) {
        uint32_t cb_file = rd32(cab, foff);
        uint32_t uoff = rd32(cab, foff + 4u);
        uint16_t ifolder = rd16(cab, foff + 8u);
        size_t name_start = foff + 16u;
        size_t name_end = name_start;
        while (name_end < cab_len && cab[name_end]) name_end++;
        if (name_end >= cab_len) break;
        if (strlen(target_name) == name_end - name_start &&
            strncasecmp((const char *)cab + name_start, target_name, name_end - name_start) == 0) {
            target_file_size = cb_file;
            target_folder_offset = uoff;
            target_folder = ifolder;
            found = 1;
            break;
        }
        foff = name_end + 1u;
    }
    if (!found || target_folder >= c_folders) { free(folders); return 0; }

    Folder f = folders[target_folder];
    uint32_t method = f.method & 0x0Fu;
    uint64_t need_end = (uint64_t)target_folder_offset + target_file_size;
    size_t dpos = f.start;
    Buf all = {0};
    Buf prev = {0};
    uint64_t total_decomp = 0u;
    for (uint16_t i = 0; i < f.data_count && total_decomp < need_end; i++) {
        if (dpos + 8u + data_reserve > cab_len) break;
        uint16_t cb_data = rd16(cab, dpos + 4u);
        uint16_t cb_uncomp = rd16(cab, dpos + 6u);
        dpos += 8u + data_reserve;
        if (dpos + cb_data > cab_len) break;
        const uint8_t *payload = cab + dpos;
        dpos += cb_data;
        Buf block = {0};
        if (method == 0u) {
            if (!buf_append(&block, payload, cb_data)) { buf_free(&block); break; }
        } else if (method == 1u) {
            if (cb_data < 2u || payload[0] != 0x43u || payload[1] != 0x4Bu) {
                buf_free(&block); break;
            }
            if (!buf_reserve(&block, cb_uncomp)) { buf_free(&block); break; }
            z_stream zs;
            memset(&zs, 0, sizeof(zs));
            if (inflateInit2(&zs, -15) != Z_OK) { buf_free(&block); break; }
            if (prev.len > 0u) {
                size_t use = prev.len < 32768u ? prev.len : 32768u;
                inflateSetDictionary(&zs, prev.p + prev.len - use, (uInt)use);
            }
            zs.next_in = (Bytef *)(payload + 2u);
            zs.avail_in = (uInt)(cb_data - 2u);
            zs.next_out = block.p;
            zs.avail_out = (uInt)cb_uncomp;
            int zr = inflate(&zs, Z_FINISH);
            uint32_t got = (uint32_t)zs.total_out;
            inflateEnd(&zs);
            if ((zr != Z_STREAM_END && zr != Z_OK && zr != Z_BUF_ERROR) ||
                (zr == Z_BUF_ERROR && got != cb_uncomp)) { buf_free(&block); break; }
            block.len = got;
        } else {
            buf_free(&block);
            break;
        }
        if (block.len == 0u) { buf_free(&block); break; }
        if (!buf_append(&all, block.p, block.len)) { buf_free(&block); break; }
        buf_free(&prev);
        prev = block;
        total_decomp += block.len;
    }
    buf_free(&prev);
    int ok = 0;
    if ((uint64_t)target_folder_offset + target_file_size <= all.len) {
        if (buf_append(out, all.p + target_folder_offset, target_file_size)) ok = 1;
    }
    buf_free(&all);
    free(folders);
    return ok;
}

static int contains_case_bytes(const uint8_t *data, size_t len, const char *needle) {
    size_t nl = strlen(needle);
    if (nl == 0u || len < nl) return 0;
    for (size_t i = 0; i + nl <= len; i++) {
        if (strncasecmp((const char *)data + i, needle, nl) == 0) return 1;
    }
    return 0;
}

static int ensure_parent_dirs(const char *root, const char *rel) {
    char path[1200];
    snprintf(path, sizeof(path), "%s/%s", root, rel);
    for (char *p = path + strlen(root) + 1u; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(path, 0755) != 0 && errno != EEXIST) return 0;
            *p = '/';
        }
    }
    return 1;
}

static int write_out_file(const char *root, const char *rel, const uint8_t *data, size_t len) {
    if (!ensure_parent_dirs(root, rel)) return 0;
    char path[1200];
    snprintf(path, sizeof(path), "%s/%s", root, rel);
    FILE *fp = fopen(path, "wb");
    if (!fp) return 0;
    size_t wrote = len ? fwrite(data, 1u, len, fp) : 0u;
    int ok = (wrote == len && fclose(fp) == 0);
    return ok;
}

static int rel_path_is_safe(const char *rel) {
    if (!rel || !*rel) return 0;
    if (rel[0] == '/') return 0;
    if (strstr(rel, "../") || strstr(rel, "..\\")) return 0;
    return 1;
}

static void format_size(uint64_t n, char *out, size_t cap) {
    char digits[32];
    snprintf(digits, sizeof(digits), "%llu", (unsigned long long)n);
    size_t len = strlen(digits);
    size_t o = 0u;
    for (size_t i = 0u; i < len && o + 2u < cap; i++) {
        if (i > 0u && ((len - i) % 3u) == 0u) out[o++] = ' ';
        out[o++] = digits[i];
    }
    out[o] = '\0';
}

static int build_checksum_xml(const FileEntry *files, int file_count,
                              const DataEntry *data, int data_count,
                              const char *out_root) {
    int *idx = (int *)calloc((size_t)file_count, sizeof(int));
    if (!idx) return 0;
    int n = 0;
    for (int i = 0; i < file_count; i++) {
        if (strncasecmp(files[i].rel_path, "GameData/Skins/", 15u) == 0) idx[n++] = i;
    }
    for (int i = 1; i < n; i++) {
        int key = idx[i];
        int j = i - 1;
        while (j >= 0 && strcasecmp(files[idx[j]].rel_path, files[key].rel_path) > 0) {
            idx[j + 1] = idx[j]; j--;
        }
        idx[j + 1] = key;
    }
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char stamp[32];
    snprintf(stamp, sizeof(stamp), "%02d/%02d/%04d %02d:%02d",
             tmv.tm_mday, tmv.tm_mon + 1, tmv.tm_year + 1900, tmv.tm_hour, tmv.tm_min);

    Buf xml = {0};
    const char *head = "<?xml version=\"1.0\" encoding=\"utf-8\" ?>\r\n<cache version=4.0>\r\n";
    if (!buf_append(&xml, (const uint8_t *)head, strlen(head))) { free(idx); return 0; }
    for (int k = 0; k < n; k++) {
        const FileEntry *fe = &files[idx[k]];
        if (fe->data_index < 0 || fe->data_index >= data_count) continue;
        const DataEntry *de = &data[fe->data_index];
        const char *relwin = fe->rel_path + 9; /* skip GameData/ */
        char winbuf[300];
        snprintf(winbuf, sizeof(winbuf), "%s", relwin);
        for (char *p = winbuf; *p; p++) if (*p == '/') *p = '\\';
        char rev[33];
        for (int i = 0; i < 16; i++) {
            snprintf(rev + i * 2, 3u, "%02X", de->md5[15 - i]);
        }
        char sz[32]; format_size(de->file_size, sz, sizeof(sz));
        char part[1024];
        int m = snprintf(part, sizeof(part),
                         "\t<packdesc>\r\n\t\t<name>%s</name>\r\n\t\t<root>data</root>\r\n"
                         "\t\t<file>%s</file>\r\n\t\t<checksum>0x%s</checksum>\r\n"
                         "\t\t<size>%s</size>\r\n\t\t<lastuse>%s</lastuse>\r\n\t</packdesc>\r\n",
                         winbuf, winbuf, rev, sz, stamp);
        if (m < 0 || !buf_append(&xml, (const uint8_t *)part, (size_t)m)) break;
    }
    const char *tail = "</cache>\r\n";
    buf_append(&xml, (const uint8_t *)tail, strlen(tail));
    int ok = write_out_file(out_root, "Config/checksum.txt", xml.p, xml.len);
    buf_free(&xml);
    free(idx);
    return ok;
}

static int read_inno_block(const uint8_t *exe, size_t exe_len, uint32_t pos,
                           Buf *out, uint32_t *next_pos) {
    if ((uint64_t)pos + 9u > exe_len) return 0;
    uint32_t stored = rd32(exe, pos + 4u);
    int compressed = exe[pos + 8u] != 0;
    uint64_t end64 = (uint64_t)pos + 9u + stored;
    if (end64 > exe_len) return 0;
    size_t end = (size_t)end64;
    Buf raw = {0};
    size_t p = (size_t)pos + 9u;
    while (p < end) {
        if (p + 4u > end) { buf_free(&raw); return 0; }
        p += 4u; /* skip sub-block CRC32 */
        size_t len = end - p;
        if (len > 4096u) len = 4096u;
        if (!buf_append(&raw, exe + p, len)) { buf_free(&raw); return 0; }
        p += len;
    }
    int ok = 0;
    if (compressed) {
        ok = lzma_decompress_mem(raw.p, raw.len, 0u, out);
        buf_free(&raw);
    } else {
        *out = raw;
        ok = 1;
    }
    *next_pos = (uint32_t)end;
    return ok;
}

static void hex_preview(const uint8_t *p, size_t n, char *out, size_t cap) {
    size_t o = 0u;
    for (size_t i = 0u; i < n && o + 3u < cap; i++) {
        int m = snprintf(out + o, cap - o, "%02X", p[i]);
        if (m < 0) break;
        o += (size_t)m;
    }
    out[o] = '\0';
}

int tmnf_inno_describe(const char *path, char *out, size_t cap) {
    if (!out || cap == 0u) return 0;
    out[0] = '\0';
    if (!path) { snprintf(out, cap, "path is null"); return 0; }
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        snprintf(out, cap, "open failed (errno=%d)", errno);
        return 0;
    }
    if (fseeko(fp, 0, SEEK_END) != 0) { fclose(fp); snprintf(out, cap, "seek end failed"); return 0; }
    uint64_t size = (uint64_t)ftello(fp);
    rewind(fp);
    size_t head_len = (size_t)(size < 512u * 1024u ? size : 512u * 1024u);
    uint8_t *head = (uint8_t *)malloc(head_len ? head_len : 1u);
    if (!head) { fclose(fp); snprintf(out, cap, "out of memory"); return 0; }
    size_t got = fread(head, 1u, head_len, fp);
    uint8_t tail[16];
    memset(tail, 0, sizeof(tail));
    if (size >= 16u) read_slice(fp, size - 16u, 16u, tail);
    char hh[64], th[64];
    hex_preview(head, got < 16u ? got : 16u, hh, sizeof(hh));
    hex_preview(tail, 16u, th, sizeof(th));
    static const uint8_t sig7z[] = { 0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C };
    static const uint8_t sigId[] = "idska32\x1a";
    static const uint8_t sigRdl[] = "rDlPtS";
    int off7z = find_bytes(head, got, sig7z, sizeof(sig7z), 0u);
    int rdl = find_bytes(head, got, sigRdl, 6u, 0u);
    int idska = 0;
    uint64_t slice_start = 0u;
    uint32_t bin_size = 0u;
    if (off7z >= 0) {
        slice_start = (uint64_t)off7z + 32u;
        uint8_t slice[16];
        memset(slice, 0, sizeof(slice));
        if (read_slice(fp, slice_start, 16u, slice)) {
            idska = (memcmp(slice, sigId, 8u) == 0);
            bin_size = rd32(slice, 8u);
        }
    }
    const char *branch = "unknown";
    if (off7z >= 0) branch = idska ? "7z-sfx+idska32" : "7z-sfx-no-idska32";
    else if (rdl >= 0) branch = "standalone-rdlpts";
    snprintf(out, cap,
             "size=%llu first16=%s last16=%s 7zOff=%d rdlOff=%d idska=%d slice=0x%llX binSize=%u branch=%s",
             (unsigned long long)size, hh, th, off7z, rdl, idska,
             (unsigned long long)slice_start, bin_size, branch);
    free(head);
    fclose(fp);
    return off7z >= 0 || rdl >= 0;
}

int tmnf_inno_is_installer(const char *path) {
    if (!path) return 0;
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;
    uint8_t *head = (uint8_t *)malloc(512u * 1024u);
    if (!head) { fclose(fp); return 0; }
    size_t n = fread(head, 1u, 512u * 1024u, fp);
    fclose(fp);
    static const uint8_t sig7z[] = { 0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C };
    static const uint8_t sigId[] = "idska32\x1a";
    static const uint8_t sigRdl[] = "rDlPtS";
    int off7z = find_bytes(head, n, sig7z, sizeof(sig7z), 0u);
    int is = 0;
    if (off7z >= 0 && (size_t)off7z + 32u + 8u <= n) {
        if (memcmp(head + off7z + 32u, sigId, 8u) == 0) is = 1;
    }
    if (!is && find_bytes(head, n, sigRdl, 6u, 0u) >= 0) is = 1;
    free(head);
    return is;
}

const TmnfInnoResult *tmnf_inno_extract_setup(const char *setup_path, const char *out_root) {
    memset(&g_result, 0, sizeof(g_result));
    g_log[0] = '\0';
    pthread_mutex_lock(&g_progress_mu);
    g_progress_done = 0u;
    g_progress_total = 0u;
    g_progress_bytes = 0u;
    g_progress_path[0] = '\0';
    pthread_mutex_unlock(&g_progress_mu);

    if (!setup_path || !out_root) {
        log_append("Inno FAIL: missing path\n");
        return &g_result;
    }
    FILE *fp = fopen(setup_path, "rb");
    if (!fp) {
        log_append("Inno FAIL: cannot open setup file\n");
        return &g_result;
    }
    if (fseeko(fp, 0, SEEK_END) != 0) { fclose(fp); return &g_result; }
    uint64_t file_size = (uint64_t)ftello(fp);
    rewind(fp);
    if (file_size < 1024u) { fclose(fp); log_append("Inno FAIL: file too small\n"); return &g_result; }

    static const uint8_t sig7z[] = { 0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C };
    static const uint8_t sigId[] = "idska32\x1a";
    static const uint8_t sigRdl[] = "rDlPtS";
    uint8_t *head = (uint8_t *)malloc(512u * 1024u);
    if (!head) { fclose(fp); return &g_result; }
    size_t head_len = (size_t)(file_size < 512u * 1024u ? file_size : 512u * 1024u);
    if (!read_slice(fp, 0u, head_len, head)) { free(head); fclose(fp); return &g_result; }

    uint64_t bin_offset = 0u;
    uint64_t bin_size = file_size;
    uint64_t exe_offset = 0u;
    int off7z = find_bytes(head, head_len, sig7z, sizeof(sig7z), 0u);
    if (off7z >= 0) {
        uint64_t slice_start = (uint64_t)off7z + 32u;
        uint8_t slice_hdr[16];
        if (!read_slice(fp, slice_start, 16u, slice_hdr) || memcmp(slice_hdr, sigId, 8u) != 0) {
            log_append("Inno FAIL: 7-Zip SFX found but idska32 slice missing\n");
            free(head); fclose(fp); return &g_result;
        }
        bin_offset = slice_start;
        bin_size = rd32(slice_hdr, 8u);
        exe_offset = slice_start + bin_size;
    } else if (find_bytes(head, head_len, sigRdl, 6u, 0u) < 0) {
        log_append("Inno FAIL: unrecognized installer format\n");
        free(head); fclose(fp); return &g_result;
    }
    free(head);

    if (exe_offset >= file_size) {
        fclose(fp);
        log_append("Inno FAIL: embedded setup offset outside file\n");
        return &g_result;
    }
    size_t exe_cap = (size_t)(file_size - exe_offset < 2u * 1024u * 1024u ? file_size - exe_offset : 2u * 1024u * 1024u);
    uint8_t *exe = (uint8_t *)malloc(exe_cap);
    if (!exe || !read_slice(fp, exe_offset, exe_cap, exe)) {
        free(exe); fclose(fp); log_append("Inno FAIL: cannot read embedded setup\n"); return &g_result;
    }
    int rdl = find_bytes(exe, exe_cap, sigRdl, 6u, 0u);
    if (rdl < 0) { free(exe); fclose(fp); log_append("Inno FAIL: rDlPtS marker not found\n"); return &g_result; }
    uint32_t data_offset = rd32(exe, (size_t)rdl + 32u);
    if ((uint64_t)data_offset + 64u > exe_cap) {
        free(exe); fclose(fp); log_append("Inno FAIL: setup data offset outside header\n"); return &g_result;
    }
    char version[65];
    memcpy(version, exe + data_offset, 64u);
    version[64] = '\0';
    if (!strstr(version, "Inno Setup Setup Data (5.2.")) {
        log_append("Inno FAIL: unsupported version '%s'\n", version);
        free(exe); fclose(fp); return &g_result;
    }
    log_append("Inno Setup 5.2 installer detected (%s)\n", version);

    Buf b0 = {0}, b1 = {0};
    uint32_t next = 0u;
    if (!read_inno_block(exe, exe_cap, data_offset + 64u, &b0, &next) ||
        !read_inno_block(exe, exe_cap, next, &b1, &next)) {
        buf_free(&b0); buf_free(&b1); free(exe); fclose(fp);
        log_append("Inno FAIL: could not read setup header blocks\n");
        return &g_result;
    }
    free(exe);

    int data_count = (int)(b1.len / 70u);
    DataEntry *data = (DataEntry *)calloc((size_t)(data_count ? data_count : 1), sizeof(DataEntry));
    if (!data) { buf_free(&b0); buf_free(&b1); fclose(fp); return &g_result; }
    for (int i = 0; i < data_count; i++) {
        const uint8_t *p = b1.p + (size_t)i * 70u;
        data[i].chunk_offset = rd32(p, 8u);
        data[i].file_offset = rd64(p, 12u);
        data[i].file_size = rd64(p, 20u);
        data[i].chunk_size = rd64(p, 28u);
        memcpy(data[i].md5, p + 36u, 16u);
        data[i].flags = rd16(p, 68u);
    }

    size_t hp = 0u;
    for (int i = 0; i < 32; i++) {
        if (hp + 4u > b0.len) break;
        uint32_t slen = rd32(b0.p, hp);
        hp += 4u + slen;
    }
    if (hp + 48u + 4u > b0.len) {
        free(data); buf_free(&b0); buf_free(&b1); fclose(fp);
        log_append("Inno FAIL: bad Block 0 counts\n");
        return &g_result;
    }
    uint32_t num_file_entries = rd32(b0.p, hp + 48u);
    size_t first_entry = (size_t)-1;
    const char *pat_app = "{app}\\";
    const char *pat_tmp = "{tmp}\\";
    for (size_t scan = hp; scan + 16u < b0.len; scan++) {
        if (b0.p[scan] != '{') continue;
        if (memcmp(b0.p + scan, pat_app, 6u) != 0 && memcmp(b0.p + scan, pat_tmp, 6u) != 0) continue;
        if (scan < 8u) continue;
        uint32_t src_len = rd32(b0.p, scan - 8u);
        uint32_t dst_len = rd32(b0.p, scan - 4u);
        if (src_len != 0u || dst_len < 8u || dst_len > 260u) continue;
        size_t after = scan + dst_len;
        if (after + 28u >= b0.len) continue;
        if (rd32(b0.p, after) == 0u && rd32(b0.p, after + 4u) == 0u) {
            first_entry = scan - 8u;
            break;
        }
    }
    if (first_entry == (size_t)-1) {
        free(data); buf_free(&b0); buf_free(&b1); fclose(fp);
        log_append("Inno FAIL: file table not found\n");
        return &g_result;
    }

    FileEntry *files = NULL;
    int file_cap = 0;
    int file_count = 0;
    size_t fp_pos = first_entry;
    for (uint32_t i = 0u; i < num_file_entries; i++) {
        if (fp_pos + 4u > b0.len) break;
        uint32_t src_len = rd32(b0.p, fp_pos);
        if ((uint64_t)fp_pos + 4u + src_len > b0.len) break;
        fp_pos += 4u + src_len;
        if (fp_pos + 4u > b0.len) break;
        uint32_t dst_len = rd32(b0.p, fp_pos);
        if ((uint64_t)fp_pos + 4u + dst_len > b0.len) break;
        fp_pos += 4u;
        char dest[300];
        size_t copy = dst_len < sizeof(dest) - 1u ? dst_len : sizeof(dest) - 1u;
        memcpy(dest, b0.p + fp_pos, copy);
        dest[copy] = '\0';
        fp_pos += dst_len;
        int ok = 1;
        for (int s = 0; s < 7; s++) {
            if (fp_pos + 4u > b0.len) { ok = 0; break; }
            uint32_t sl = rd32(b0.p, fp_pos);
            if ((uint64_t)fp_pos + 4u + sl > b0.len) { ok = 0; break; }
            fp_pos += 4u + sl;
        }
        if (!ok) break;
        if (fp_pos + 20u + 4u + 19u > b0.len) break;
        fp_pos += 20u;
        int32_t loc = rd_i32(b0.p, fp_pos);
        fp_pos += 4u + 4u + 8u + 2u + 4u + 1u;
        if (loc < 0 || loc >= data_count) continue;
        int is_app = strncasecmp(dest, "{app}\\", 6u) == 0;
        size_t dl = strlen(dest);
        int is_d3dx = dl >= 25u && strcasecmp(dest + dl - 25u, "\\Apr2006_d3dx9_30_x86.cab") == 0;
        if (!is_app && !is_d3dx) continue;
        char rel[300];
        if (is_app) {
            snprintf(rel, sizeof(rel), "%s", dest + 6);
            for (char *p = rel; *p; p++) if (*p == '\\') *p = '/';
        } else {
            snprintf(rel, sizeof(rel), "__dxredist__/Apr2006_d3dx9_30_x86.cab");
        }
        if (!rel_path_is_safe(rel)) continue;
        int dup = 0;
        for (int j = 0; j < file_count; j++) {
            if (strcasecmp(files[j].rel_path, rel) == 0) { dup = 1; break; }
        }
        if (dup) continue;
        if (file_count >= file_cap) {
            int nc = file_cap ? file_cap * 2 : 64;
            FileEntry *nf = (FileEntry *)realloc(files, (size_t)nc * sizeof(FileEntry));
            if (!nf) break;
            files = nf; file_cap = nc;
        }
        snprintf(files[file_count].rel_path, sizeof(files[file_count].rel_path), "%s", rel);
        files[file_count].data_index = loc;
        files[file_count].is_d3dx_cab = is_d3dx;
        file_count++;
    }
    if (file_count == 0) {
        free(files); free(data); buf_free(&b0); buf_free(&b1); fclose(fp);
        log_append("Inno FAIL: no game files found\n");
        return &g_result;
    }
    uint64_t total_bytes = 0u;
    for (int i = 0; i < file_count; i++) {
        int di = files[i].data_index;
        if (di >= 0 && di < data_count) total_bytes += data[di].file_size;
    }
    pthread_mutex_lock(&g_progress_mu);
    g_progress_total = (uint32_t)file_count;
    g_progress_bytes = 0u;
    pthread_mutex_unlock(&g_progress_mu);
    log_append("Inno file table: %d files, %llu compressed bytes\n", file_count, (unsigned long long)total_bytes);

    int extracted = 0;
    uint64_t extracted_bytes = 0u;
    for (int i = 0; i < file_count; i++) {
        int di = files[i].data_index;
        if (di < 0 || di >= data_count) continue;
        DataEntry d = data[di];
        if (d.chunk_size > 512ULL * 1024ULL * 1024ULL) {
            log_append("Inno FAIL: file too large %s\n", files[i].rel_path);
            break;
        }
        uint64_t abs_off = bin_offset + (uint64_t)d.chunk_offset + 4u;
        uint8_t *raw = (uint8_t *)malloc((size_t)d.chunk_size);
        if (!raw || !read_slice(fp, abs_off, (size_t)d.chunk_size, raw)) {
            free(raw); log_append("Inno FAIL: read chunk for %s\n", files[i].rel_path); break;
        }
        Buf out = {0};
        int ok;
        if (d.flags & 0x80u) {
            ok = lzma_decompress_mem(raw, (size_t)d.chunk_size, d.file_size, &out);
        } else {
            ok = buf_append(&out, raw, (size_t)d.chunk_size);
        }
        free(raw);
        if (!ok) {
            buf_free(&out);
            log_append("Inno FAIL: decompress %s\n", files[i].rel_path);
            break;
        }
        if (d.flags & 0x10u) decode_inno_call_filter(out.p, out.len);
        if (strcasecmp(files[i].rel_path, "nadeo.ini") == 0) {
            if (!contains_case_bytes(out.p, out.len, "distro")) {
                const char *patch = "\r\nDistro=MILIN\r\n";
                buf_append(&out, (const uint8_t *)patch, strlen(patch));
            }
        }
        int wrote = 0;
        if (files[i].is_d3dx_cab) {
            Buf dll = {0};
            if (extract_cab_file(out.p, out.len, "d3dx9_30.dll", &dll)) {
                wrote = write_out_file(out_root, "d3dx9_30.dll", dll.p, dll.len);
                extracted_bytes += dll.len;
                log_append("Inno extracted d3dx9_30.dll (%zu bytes)\n", dll.len);
            }
            buf_free(&dll);
        } else {
            wrote = write_out_file(out_root, files[i].rel_path, out.p, out.len);
            extracted_bytes += out.len;
        }
        buf_free(&out);
        if (!wrote) {
            log_append("Inno FAIL: write %s\n", files[i].rel_path);
            break;
        }
        extracted++;
        pthread_mutex_lock(&g_progress_mu);
        g_progress_done = (uint32_t)extracted;
        g_progress_bytes = extracted_bytes;
        snprintf(g_progress_path, sizeof(g_progress_path), "%s", files[i].rel_path);
        pthread_mutex_unlock(&g_progress_mu);
    }

    int checksum_ok = build_checksum_xml(files, file_count, data, data_count, out_root);
    if (!checksum_ok) log_append("Inno warning: Config/checksum.txt was not written\n");

    g_result.ok = (extracted == file_count) ? 1 : 0;
    g_result.files = extracted;
    g_result.bytes = extracted_bytes;
    log_append("Inno unpack %s: files=%d/%d bytes=%llu\n",
               g_result.ok ? "PASS" : "FAIL", extracted, file_count,
               (unsigned long long)extracted_bytes);

    free(files);
    free(data);
    buf_free(&b0);
    buf_free(&b1);
    fclose(fp);
    return &g_result;
}

const char *tmnf_inno_last_log(void) {
    return g_log;
}

void tmnf_inno_get_progress(uint32_t *done, uint32_t *total, uint64_t *bytes,
                            char *path, size_t path_cap) {
    pthread_mutex_lock(&g_progress_mu);
    if (done) *done = g_progress_done;
    if (total) *total = g_progress_total;
    if (bytes) *bytes = g_progress_bytes;
    if (path && path_cap) {
        snprintf(path, path_cap, "%s", g_progress_path);
    }
    pthread_mutex_unlock(&g_progress_mu);
}
