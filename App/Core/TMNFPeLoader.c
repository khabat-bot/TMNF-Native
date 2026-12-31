#include "TMNFCore.h"
#include "tmnf_guest.h"
#include "x86_core.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define PE_HEADER_OFF       0x40u
#define PE_OPT_HEADER_SIZE  0xE0u
#define PE_SECTION_SIZE     0x28u
#define PE_SECTION_COUNT    3u
#define PE_SIZE_OF_HEADERS  0x200u
#define PE_SIZE_OF_IMAGE    0x4000u
#define PE_FILE_ALIGNMENT   0x200u
#define PE_SECTION_ALIGN    0x1000u
#define PE_TEST_FILE_SIZE   0x800u
#define PE_TEXT_RVA         0x1000u
#define PE_DATA_RVA         0x2000u
#define PE_RELOC_RVA        0x3000u
#define PE_THUNK_PTR_RVA    0x1016u
#define PE_TEST_IMAGE_BASE  0x00400000u

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
} PeLog;

typedef struct {
    uint32_t va;
    uint32_t vsize;
    uint32_t raw_ptr;
    uint32_t raw_size;
} PeSection;

static uint16_t rd16(const uint8_t *p, uint32_t off) {
    return (uint16_t)((uint16_t)p[off] | ((uint16_t)p[off + 1u] << 8));
}

static uint32_t rd32(const uint8_t *p, uint32_t off) {
    return (uint32_t)p[off] | ((uint32_t)p[off + 1u] << 8) |
           ((uint32_t)p[off + 2u] << 16) | ((uint32_t)p[off + 3u] << 24);
}

static void wr16(uint8_t *p, uint32_t off, uint16_t v) {
    p[off] = (uint8_t)(v & 0xFFu);
    p[off + 1u] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr32(uint8_t *p, uint32_t off, uint32_t v) {
    p[off] = (uint8_t)(v & 0xFFu);
    p[off + 1u] = (uint8_t)((v >> 8) & 0xFFu);
    p[off + 2u] = (uint8_t)((v >> 16) & 0xFFu);
    p[off + 3u] = (uint8_t)((v >> 24) & 0xFFu);
}

static void log_line(PeLog *l, const char *fmt, ...) {
    if (!l || !l->buf || l->cap == 0u || l->len >= l->cap - 1u) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(l->buf + l->len, l->cap - l->len, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    size_t left = l->cap - l->len;
    if ((size_t)n >= left) l->len = l->cap - 1u;
    else l->len += (size_t)n;
}

static int rva_to_file_offset(const PeSection *sections, uint32_t count,
                              uint32_t header_size, uint32_t rva, uint32_t size,
                              uint32_t *out_off) {
    if (rva < header_size && size <= header_size - rva) {
        *out_off = rva;
        return 1;
    }
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t span = sections[i].vsize > sections[i].raw_size
                            ? sections[i].vsize
                            : sections[i].raw_size;
        if (rva < sections[i].va) continue;
        if ((uint64_t)rva + (uint64_t)size > (uint64_t)sections[i].va + (uint64_t)span) continue;
        uint32_t within = rva - sections[i].va;
        if ((uint64_t)within + (uint64_t)size > (uint64_t)sections[i].raw_size) return 0;
        *out_off = sections[i].raw_ptr + within;
        return 1;
    }
    return 0;
}

static int file_string_at_rva(const uint8_t *file, uint32_t file_size,
                              const PeSection *sections, uint32_t count,
                              uint32_t header_size, uint32_t rva,
                              char *out, size_t out_cap) {
    uint32_t off = 0u;
    if (!out || out_cap == 0u) return 0;
    if (!rva_to_file_offset(sections, count, header_size, rva, 1u, &off)) return 0;
    for (size_t i = 0u; i < out_cap; i++) {
        if ((uint64_t)off + i >= (uint64_t)file_size) return 0;
        char ch = (char)file[off + i];
        out[i] = ch;
        if (ch == '\0') return 1;
    }
    out[out_cap - 1u] = '\0';
    return 0;
}

int tmnf_pe_build_test_image(uint8_t *out, uint32_t cap, uint32_t *out_size) {
    if (!out || !out_size || cap < PE_TEST_FILE_SIZE) return 0;
    memset(out, 0, PE_TEST_FILE_SIZE);

    /* DOS header */
    wr16(out, 0x00u, 0x5A4Du);              /* MZ */
    wr32(out, 0x3Cu, PE_HEADER_OFF);        /* e_lfanew */

    /* PE signature and COFF header */
    memcpy(out + PE_HEADER_OFF, "PE\0\0", 4u);
    wr16(out, PE_HEADER_OFF + 4u, 0x014Cu);  /* IMAGE_FILE_MACHINE_I386 */
    wr16(out, PE_HEADER_OFF + 6u, (uint16_t)PE_SECTION_COUNT);
    wr16(out, PE_HEADER_OFF + 20u, (uint16_t)PE_OPT_HEADER_SIZE);
    wr16(out, PE_HEADER_OFF + 22u, 0x0102u); /* executable | 32-bit */

    uint32_t opt = PE_HEADER_OFF + 24u;
    wr16(out, opt + 0u, 0x010Bu);            /* PE32 */
    wr32(out, opt + 16u, PE_TEXT_RVA);       /* AddressOfEntryPoint */
    wr32(out, opt + 20u, PE_TEXT_RVA);       /* BaseOfCode */
    wr32(out, opt + 24u, PE_DATA_RVA);       /* BaseOfData */
    wr32(out, opt + 28u, PE_TEST_IMAGE_BASE);/* ImageBase */
    wr32(out, opt + 32u, PE_SECTION_ALIGN);
    wr32(out, opt + 36u, PE_FILE_ALIGNMENT);
    wr32(out, opt + 56u, PE_SIZE_OF_IMAGE);
    wr32(out, opt + 60u, PE_SIZE_OF_HEADERS);
    wr16(out, opt + 68u, 3u);                /* console subsystem */
    wr32(out, opt + 92u, 16u);               /* NumberOfRvaAndSizes */

    uint32_t reloc_dir = opt + 96u + 5u * 8u;
    wr32(out, reloc_dir + 0u, PE_RELOC_RVA);
    wr32(out, reloc_dir + 4u, 12u);

    uint32_t sec = opt + PE_OPT_HEADER_SIZE;
    memcpy(out + sec + 0u, ".text\0\0\0", 8u);
    wr32(out, sec + 8u, 0x40u);
    wr32(out, sec + 12u, PE_TEXT_RVA);
    wr32(out, sec + 16u, 0x200u);
    wr32(out, sec + 20u, 0x200u);
    wr32(out, sec + 36u, 0x60000020u);

    sec += PE_SECTION_SIZE;
    memcpy(out + sec + 0u, ".data\0\0\0", 8u);
    wr32(out, sec + 8u, 0x40u);
    wr32(out, sec + 12u, PE_DATA_RVA);
    wr32(out, sec + 16u, 0x200u);
    wr32(out, sec + 20u, 0x400u);
    wr32(out, sec + 36u, 0x40000040u);

    sec += PE_SECTION_SIZE;
    memcpy(out + sec + 0u, ".reloc\0\0", 8u);
    wr32(out, sec + 8u, 0x40u);
    wr32(out, sec + 12u, PE_RELOC_RVA);
    wr32(out, sec + 16u, 0x200u);
    wr32(out, sec + 20u, 0x600u);
    wr32(out, sec + 36u, 0x42000040u);

    /* Entry code: mov eax,0x1111; mov ebx,0x2222; mov ecx,0x3333;
     * mov edx,0x4444; call dword [0x00402000]; jmp $. */
    const uint8_t code[] = {
        0xB8, 0x11, 0x11, 0x00, 0x00,
        0xBB, 0x22, 0x22, 0x00, 0x00,
        0xB9, 0x33, 0x33, 0x00, 0x00,
        0xBA, 0x44, 0x44, 0x00, 0x00,
        0xFF, 0x15, 0x00, 0x20, 0x40, 0x00,
        0xEB, 0xFE
    };
    memcpy(out + 0x200u, code, sizeof(code));

    /* The Win32 stub pointer at 0x00402000. */
    wr32(out, 0x400u, THUNK_BASE_ADDR);

    /* One HIGHLOW relocation for the absolute address in call [0x00402000]. */
    wr32(out, 0x600u, PE_TEXT_RVA);
    wr32(out, 0x604u, 12u);
    wr16(out, 0x608u, (uint16_t)((3u << 12) | (PE_THUNK_PTR_RVA - PE_TEXT_RVA)));
    wr16(out, 0x60Au, 0u);

    *out_size = PE_TEST_FILE_SIZE;
    return 1;
}

/* Synthetic PE for Step 4: imports KERNEL32!GetTickCount (implemented) and
 * MISSING!MissingCall (unimplemented), so the startup path resolves imports,
 * logs a Win32 call, then continues past the missing call with a safe default. */
int tmnf_pe_build_import_test_image(uint8_t *out, uint32_t cap, uint32_t *out_size) {
    if (!out || !out_size || cap < PE_TEST_FILE_SIZE) return 0;
    memset(out, 0, PE_TEST_FILE_SIZE);

    wr16(out, 0x00u, 0x5A4Du);
    wr32(out, 0x3Cu, PE_HEADER_OFF);

    memcpy(out + PE_HEADER_OFF, "PE\0\0", 4u);
    wr16(out, PE_HEADER_OFF + 4u, 0x014Cu);
    wr16(out, PE_HEADER_OFF + 6u, (uint16_t)PE_SECTION_COUNT);
    wr16(out, PE_HEADER_OFF + 20u, (uint16_t)PE_OPT_HEADER_SIZE);
    wr16(out, PE_HEADER_OFF + 22u, 0x0102u);

    uint32_t opt = PE_HEADER_OFF + 24u;
    wr16(out, opt + 0u, 0x010Bu);
    wr32(out, opt + 16u, PE_TEXT_RVA);
    wr32(out, opt + 20u, PE_TEXT_RVA);
    wr32(out, opt + 24u, PE_DATA_RVA);
    wr32(out, opt + 28u, PE_TEST_IMAGE_BASE);
    wr32(out, opt + 32u, PE_SECTION_ALIGN);
    wr32(out, opt + 36u, PE_FILE_ALIGNMENT);
    wr32(out, opt + 56u, PE_SIZE_OF_IMAGE);
    wr32(out, opt + 60u, PE_SIZE_OF_HEADERS);
    wr16(out, opt + 68u, 3u);
    wr32(out, opt + 92u, 16u);

    uint32_t import_dir = opt + 96u + 1u * 8u;
    wr32(out, import_dir + 0u, 0x2010u);  /* import descriptor table RVA */
    wr32(out, import_dir + 4u, 0x3Cu);    /* two descriptors + null */

    uint32_t reloc_dir = opt + 96u + 5u * 8u;
    wr32(out, reloc_dir + 0u, PE_RELOC_RVA);
    wr32(out, reloc_dir + 4u, 12u);

    uint32_t sec = opt + PE_OPT_HEADER_SIZE;
    memcpy(out + sec + 0u, ".text\0\0\0", 8u);
    wr32(out, sec + 8u, 0x40u);
    wr32(out, sec + 12u, PE_TEXT_RVA);
    wr32(out, sec + 16u, 0x200u);
    wr32(out, sec + 20u, 0x200u);
    wr32(out, sec + 36u, 0x60000020u);

    sec += PE_SECTION_SIZE;
    memcpy(out + sec + 0u, ".data\0\0\0", 8u);
    wr32(out, sec + 8u, 0x200u);
    wr32(out, sec + 12u, PE_DATA_RVA);
    wr32(out, sec + 16u, 0x200u);
    wr32(out, sec + 20u, 0x400u);
    wr32(out, sec + 36u, 0x40000040u);

    sec += PE_SECTION_SIZE;
    memcpy(out + sec + 0u, ".reloc\0\0", 8u);
    wr32(out, sec + 8u, 0x40u);
    wr32(out, sec + 12u, PE_RELOC_RVA);
    wr32(out, sec + 16u, 0x200u);
    wr32(out, sec + 20u, 0x600u);
    wr32(out, sec + 36u, 0x42000040u);

    /* Entry: mov eax,0x1111; call [KERNEL32!GetTickCount];
     * mov eax,0x1111; push 0x1111; push 0x2222;
     * call [MISSING!MissingCall]; hlt. */
    const uint8_t code[] = {
        0xB8, 0x11, 0x11, 0x00, 0x00,
        0xFF, 0x15, 0x00, 0x20, 0x40, 0x00,
        0xB8, 0x11, 0x11, 0x00, 0x00,
        0x68, 0x11, 0x11, 0x00, 0x00,
        0x68, 0x22, 0x22, 0x00, 0x00,
        0xFF, 0x15, 0x08, 0x20, 0x40, 0x00,
        0xF4
    };
    memcpy(out + 0x200u, code, sizeof(code));

    /* Import thunk arrays (RVA 0x2000 and 0x2008). */
    wr32(out, 0x400u, 0x2070u);
    wr32(out, 0x404u, 0x0000u);
    wr32(out, 0x408u, 0x2080u);
    wr32(out, 0x40Cu, 0x0000u);

    /* Import descriptors at RVA 0x2010. */
    wr32(out, 0x410u, 0x2000u);
    wr32(out, 0x414u, 0u);
    wr32(out, 0x418u, 0u);
    wr32(out, 0x41Cu, 0x2050u);
    wr32(out, 0x420u, 0x2000u);

    wr32(out, 0x424u, 0x2008u);
    wr32(out, 0x428u, 0u);
    wr32(out, 0x42Cu, 0u);
    wr32(out, 0x430u, 0x2060u);
    wr32(out, 0x434u, 0x2008u);

    memcpy(out + 0x450u, "KERNEL32.dll", 13u);
    memcpy(out + 0x460u, "MISSING.dll", 12u);
    memcpy(out + 0x470u, "\0\0GetTickCount", 15u);
    memcpy(out + 0x480u, "\0\0MissingCall", 14u);

    /* Relocate the two absolute call addresses at RVA 0x1007 and 0x1012. */
    wr32(out, 0x600u, PE_TEXT_RVA);
    wr32(out, 0x604u, 12u);
    wr16(out, 0x608u, (uint16_t)((3u << 12) | 0x007u));
    wr16(out, 0x60Au, (uint16_t)((3u << 12) | 0x01Cu));

    *out_size = PE_TEST_FILE_SIZE;
    return 1;
}

int tmnf_pe_load(uint8_t *guest_memory, uint32_t guest_size,
                 const uint8_t *file, uint32_t file_size,
                 uint32_t force_base, TmnfPeInfo *info,
                 char *log_buf, size_t log_cap) {
    return tmnf_pe_load_ex(guest_memory, guest_size, file, file_size,
                           force_base, NULL, NULL, info, log_buf, log_cap);
}

int tmnf_pe_load_ex(uint8_t *guest_memory, uint32_t guest_size,
                    const uint8_t *file, uint32_t file_size,
                    uint32_t force_base, TmnfPeImportResolve resolve,
                    void *resolve_context, TmnfPeInfo *info,
                    char *log_buf, size_t log_cap) {
    PeLog lg;
    lg.buf = log_buf;
    lg.cap = log_cap;
    lg.len = 0u;
    if (log_buf && log_cap > 0u) {
        log_buf[log_cap - 1u] = 0;
        lg.len = strlen(log_buf);
    }

    if (!info) return 0;
    memset(info, 0, sizeof(*info));
    if (!guest_memory || !file) {
        log_line(&lg, "PE refused: missing guest memory or file buffer\n");
        info->refused = 1;
        return 0;
    }

#define PE_REFUSE(...) do { \
    log_line(&lg, "PE refused: " __VA_ARGS__); \
    info->refused = 1; \
    info->ok = 0; \
    return 0; \
} while (0)

    if (file_size < 0x40u) PE_REFUSE("file too small for a DOS header (%u bytes)\n", file_size);
    if (file[0] != 'M' || file[1] != 'Z') PE_REFUSE("not a DOS/PE file (missing MZ)\n");

    uint32_t pe_off = rd32(file, 0x3Cu);
    if (pe_off < 0x40u || (uint64_t)pe_off + 24u > (uint64_t)file_size) {
        PE_REFUSE("PE header outside the file (e_lfanew=0x%08X)\n", pe_off);
    }
    if (memcmp(file + pe_off, "PE\0\0", 4u) != 0) {
        PE_REFUSE("missing PE\\0\\0 signature at 0x%08X\n", pe_off);
    }

    uint16_t machine = rd16(file, pe_off + 4u);
    if (machine != 0x014Cu) {
        PE_REFUSE("not 32-bit x86 (machine=0x%04X, need 0x014C i386)\n", machine);
    }

    uint16_t num_sections = rd16(file, pe_off + 6u);
    uint16_t opt_size = rd16(file, pe_off + 20u);
    if (num_sections == 0u || num_sections > 96u) {
        PE_REFUSE("bad section count (%u)\n", num_sections);
    }
    if (opt_size < 96u) PE_REFUSE("optional header too small (%u bytes)\n", opt_size);

    uint32_t opt = pe_off + 24u;
    if ((uint64_t)opt + (uint64_t)opt_size > (uint64_t)file_size) {
        PE_REFUSE("optional header outside the file\n");
    }

    uint16_t magic = rd16(file, opt + 0u);
    if (magic != 0x010Bu) {
        PE_REFUSE("not PE32 (optional magic=0x%04X, need 0x010B)\n", magic);
    }

    uint32_t entry_rva = rd32(file, opt + 16u);
    uint32_t preferred_base = rd32(file, opt + 28u);
    uint32_t section_align = rd32(file, opt + 32u);
    uint32_t file_align = rd32(file, opt + 36u);
    uint32_t image_size = rd32(file, opt + 56u);
    uint32_t header_size = rd32(file, opt + 60u);
    uint32_t num_rva = rd32(file, opt + 92u);

    if (section_align == 0u || file_align == 0u) PE_REFUSE("zero section or file alignment\n");
    if (image_size == 0u) PE_REFUSE("image size is zero\n");
    uint32_t sec_table = opt + opt_size;
    if ((uint64_t)sec_table + (uint64_t)num_sections * PE_SECTION_SIZE > (uint64_t)file_size) {
        PE_REFUSE("section table outside the file\n");
    }
    if (header_size < sec_table + (uint32_t)num_sections * PE_SECTION_SIZE) {
        PE_REFUSE("SizeOfHeaders (0x%08X) does not cover the headers\n", header_size);
    }
    if (header_size > file_size) PE_REFUSE("SizeOfHeaders is larger than the file\n");
    if (header_size > image_size) {
        PE_REFUSE("SizeOfHeaders (0x%08X) is larger than SizeOfImage (0x%08X)\n",
                  header_size, image_size);
    }

    uint32_t base = force_base ? force_base : preferred_base;
    if (base < 0x10000u || base >= guest_size || image_size > guest_size - base) {
        PE_REFUSE("image at 0x%08X (size 0x%08X) does not fit %u bytes of guest memory\n",
                  base, image_size, guest_size);
    }

    PeSection sections[96];
    memset(sections, 0, sizeof(sections));
    for (uint32_t i = 0u; i < num_sections; i++) {
        uint32_t s = sec_table + i * PE_SECTION_SIZE;
        uint32_t vsize = rd32(file, s + 8u);
        uint32_t va = rd32(file, s + 12u);
        uint32_t raw_size = rd32(file, s + 16u);
        uint32_t raw_ptr = rd32(file, s + 20u);
        if (raw_size > 0u) {
            if ((uint64_t)raw_ptr + (uint64_t)raw_size > (uint64_t)file_size) {
                PE_REFUSE("section %u raw data outside the file\n", i);
            }
            if (va >= image_size || raw_size > image_size - va) {
                PE_REFUSE("section %u virtual range outside the image\n", i);
            }
        }
        sections[i].va = va;
        sections[i].vsize = vsize ? vsize : raw_size;
        sections[i].raw_ptr = raw_ptr;
        sections[i].raw_size = raw_size;
    }

    memset(guest_memory + base, 0, image_size);
    memcpy(guest_memory + base, file, header_size);

    for (uint32_t i = 0u; i < num_sections; i++) {
        if (sections[i].raw_size == 0u) continue;
        uint32_t copy = sections[i].raw_size;
        if (sections[i].vsize < copy) copy = sections[i].vsize;
        if (copy > 0u) {
            memcpy(guest_memory + base + sections[i].va,
                   file + sections[i].raw_ptr, copy);
        }
    }

    uint32_t reloc_rva = 0u, reloc_size = 0u;
    if (num_rva > 5u) {
        uint32_t dd = opt + 96u + 5u * 8u;
        if ((uint64_t)dd + 8u <= (uint64_t)opt + (uint64_t)opt_size &&
            (uint64_t)dd + 8u <= (uint64_t)file_size) {
            reloc_rva = rd32(file, dd + 0u);
            reloc_size = rd32(file, dd + 4u);
        }
    }

    uint32_t relocations = 0u;
    if (base != preferred_base) {
        if (reloc_rva == 0u || reloc_size == 0u) {
            PE_REFUSE("loaded at 0x%08X instead of 0x%08X but has no base relocation table\n",
                      base, preferred_base);
        }
        uint32_t reloc_off = 0u;
        if (!rva_to_file_offset(sections, num_sections, header_size,
                                reloc_rva, reloc_size, &reloc_off) ||
            (uint64_t)reloc_off + (uint64_t)reloc_size > (uint64_t)file_size) {
            PE_REFUSE("base relocation table is outside the file\n");
        }
        uint32_t end = reloc_off + reloc_size;
        uint32_t off = reloc_off;
        uint32_t delta = base - preferred_base;
        while (off + 8u <= end) {
            uint32_t page = rd32(file, off + 0u);
            uint32_t block_size = rd32(file, off + 4u);
            if (block_size < 8u || block_size > end - off) {
                PE_REFUSE("bad base relocation block at file offset 0x%08X\n", off);
            }
            uint32_t entries = (block_size - 8u) / 2u;
            for (uint32_t i = 0u; i < entries; i++) {
                uint16_t entry = rd16(file, off + 8u + i * 2u);
                uint16_t type = (uint16_t)(entry >> 12);
                uint16_t rva_off = (uint16_t)(entry & 0x0FFFu);
                if (type == 0u) continue;
                if (type != 3u) {
                    PE_REFUSE("unsupported base relocation type %u\n", type);
                }
                uint32_t rel_rva = page + rva_off;
                if (rel_rva > image_size - 4u) {
                    PE_REFUSE("base relocation RVA 0x%08X outside the image\n", rel_rva);
                }
                uint32_t at = base + rel_rva;
                uint32_t val = rd32(guest_memory, at);
                wr32(guest_memory, at, val + delta);
                relocations++;
            }
            off += block_size;
        }
    }

    info->ok = 1;
    info->image_base = base;
    info->preferred_base = preferred_base;
    info->entry_point = base + entry_rva;
    info->image_size = image_size;
    info->section_count = num_sections;
    info->relocations_applied = relocations;
    info->imports_resolved = 0u;

    log_line(&lg,
             "PE parsed: i386 PE32, preferredBase=0x%08X, imageBase=0x%08X, "
             "entry=0x%08X, sections=%u, imageSize=0x%08X, relocations=%u\n",
             preferred_base, base, info->entry_point, num_sections, image_size, relocations);

    uint32_t imports_resolved = 0u;
    if (num_rva > 1u) {
        uint32_t dd = opt + 96u + 1u * 8u;
        if ((uint64_t)dd + 8u <= (uint64_t)opt + (uint64_t)opt_size &&
            (uint64_t)dd + 8u <= (uint64_t)file_size) {
            uint32_t import_rva = rd32(file, dd + 0u);
            uint32_t import_size = rd32(file, dd + 4u);
            if (import_rva != 0u && import_size != 0u) {
                if (!resolve) {
                    log_line(&lg, "imports not resolved: no host resolver\n");
                } else {
                    uint32_t desc_off = 0u;
                    if (!rva_to_file_offset(sections, num_sections, header_size,
                                            import_rva, import_size, &desc_off) ||
                        (uint64_t)desc_off + (uint64_t)import_size > (uint64_t)file_size) {
                        PE_REFUSE("import directory is outside the file\n");
                    }
                    uint32_t off = desc_off;
                    uint32_t end = desc_off + import_size;
                    while (off + 20u <= end) {
                        uint32_t oft = rd32(file, off + 0u);
                        uint32_t name_rva = rd32(file, off + 12u);
                        uint32_t ft = rd32(file, off + 16u);
                        if (oft == 0u && name_rva == 0u && ft == 0u) break;
                        if (name_rva == 0u || ft == 0u) {
                            PE_REFUSE("import descriptor has no DLL name or IAT\n");
                        }
                        char dll[128];
                        if (!file_string_at_rva(file, file_size, sections, num_sections,
                                                header_size, name_rva, dll, sizeof(dll))) {
                            PE_REFUSE("bad import DLL name RVA 0x%08X\n", name_rva);
                        }
                        uint32_t thunk_rva = oft ? oft : ft;
                        for (uint32_t idx = 0u; idx < 4096u; idx++) {
                            uint64_t entry_rva64 = (uint64_t)thunk_rva + (uint64_t)idx * 4u;
                            if (entry_rva64 > 0xFFFFFFFFu) {
                                PE_REFUSE("import thunk RVA overflow\n");
                            }
                            uint32_t entry_rva = (uint32_t)entry_rva64;
                            uint32_t entry_off = 0u;
                            if (!rva_to_file_offset(sections, num_sections, header_size,
                                                    entry_rva, 4u, &entry_off) ||
                                (uint64_t)entry_off + 4u > (uint64_t)file_size) {
                                PE_REFUSE("bad import thunk RVA 0x%08X\n", entry_rva);
                            }
                            uint32_t entry = rd32(file, entry_off);
                            if (entry == 0u) break;

                            char proc[128];
                            if (entry & 0x80000000u) {
                                snprintf(proc, sizeof(proc), "#%u", entry & 0xFFFFu);
                            } else {
                                uint32_t hn_rva = entry & 0x7FFFFFFFu;
                                if (!file_string_at_rva(file, file_size, sections, num_sections,
                                                        header_size, hn_rva + 2u,
                                                        proc, sizeof(proc))) {
                                    PE_REFUSE("bad import name RVA 0x%08X\n", hn_rva + 2u);
                                }
                            }

                            if ((uint64_t)ft + (uint64_t)idx * 4u + 4u > (uint64_t)image_size) {
                                PE_REFUSE("import address table outside the image\n");
                            }
                            uint32_t thunk = resolve(resolve_context, dll, proc);
                            if (thunk == 0u) {
                                PE_REFUSE("could not resolve import %s!%s\n", dll, proc);
                            }
                            wr32(guest_memory, base + ft + idx * 4u, thunk);
                            imports_resolved++;
                            log_line(&lg, "import resolved: %s!%s -> thunk 0x%08X\n",
                                     dll, proc, thunk);
                        }
                        off += 20u;
                    }
                }
            }
        }
    }
    info->imports_resolved = imports_resolved;
    return 1;

#undef PE_REFUSE
}
