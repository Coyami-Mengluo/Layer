// Test-only UEFI x64 ABI exercise. Build this file twice: once as a PE32+
// application and once as a tiny freestanding virtual board. All firmware
// instructions execute inside Layer. No OS loader, device ROM or host EFI.
// https://uefi.org/specs/UEFI/2.10/04_EFI_System_Table.html
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
#define EFIAPI __attribute__((ms_abi))
#define SYSTEM_SIGNATURE 0x5453595320494249ull

typedef struct Console Console;
struct Console {
    void* reset;
    u64(EFIAPI *output)(Console*, const u16*);
    void* unused[8];
};

typedef struct {
    u64 signature;
    u32 revision, size, crc, reserved;
    const u16* vendor;
    u32 fw_version;
    void *in_handle, *in, *out_handle;
    Console* out;
    void *err_handle, *err, *runtime, *boot;
    u64 entries;
    void* tables;
} System;

_Static_assert(sizeof(System) == 120 && __builtin_offsetof(System, out) == 64, "x64 system table");

static u32 table_crc(const System* table) {
    u32 crc = ~0u;
    for (u32 i = 0; i < sizeof(System); i++) {
        if (i < 16 || i >= 20)
            crc ^= ((const u8*)table)[i];
        for (unsigned j = 0; j < 8; j++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
    }
    return ~crc;
}

#ifdef APPLICATION
u64 EFIAPI efi_main(void* handle, System* table) {
    if (!handle || !table || table->signature != SYSTEM_SIGNATURE || table->size != sizeof(System) ||
        table->crc != table_crc(table) || !table->out || !table->out->output)
        return 1;
    return table->out->output(table->out, u"EFI x64 OutputString OK\r\n");
}
#else
__attribute__((naked, section(".entry"))) void _start(void) {
    __asm__("cli; cld; movq $0x8fff0, %rsp; movq %rsi, %rdi; call board; hlt");
}

static void serial(u8 c) {
    __asm__ volatile("outb %0,%1" : : "a"(c), "d"((u16)0x3f8));
}

static u64 EFIAPI output(Console* self, const u16* s) {
    if (!self || self->output != output || !s)
        return 1;
    for (unsigned i = 0; i < 80; i++) {
        if (!s[i])
            return 0;
        if (s[i] > 127)
            break;
        serial((u8)s[i]);
    }
    return 1;
}

static u16 word(const u8* p) { return p[0] | p[1] << 8; }
static u32 dword(const u8* p) { return word(p) | (u32)word(p + 2) << 16; }

// Only the fixed-base, import-free test application produced by efi_probe.py.
// The original PE file is passed unchanged in the guest initrd area.
static u64 run(const u8* file, u32 n) {
    if (!file || n < 512 || n > 65536 || word(file) != 0x5a4d)
        return 1;
    u32 off = dword(file + 60);
    if (off < 64 || off > n - 264)
        return 1;
    const u8* pe = file + off;
    const u8* opt = pe + 24;
    u32 sections = word(pe + 6), entry = dword(opt + 16);
    u32 span = dword(opt + 56), header = dword(opt + 60);
    if (dword(pe) != 0x4550 || word(pe + 4) != 0x8664 || word(pe + 20) != 240 ||
        word(opt) != 0x20b || word(opt + 68) != 10 || dword(opt + 24) != 0x400000 ||
        dword(opt + 28) || !sections || sections > 8 || span > 65536 || header > span ||
        header > n || off + 264 + 40 * sections > header || entry >= span)
        return 1;
    for (unsigned i = 112; i < 240; i++)
        if (opt[i]) // no imports, relocations, signatures or other directories
            return 1;
    u8* image = (u8*)0x400000;
    for (u32 i = 0; i < span; i++)
        image[i] = i < header ? file[i] : 0;
    int found = 0;
    u32 end = header;
    for (u32 i = 0; i < sections; i++) {
        const u8* s = opt + 240 + i * 40;
        u32 size = dword(s + 8), addr = dword(s + 12), raw = dword(s + 16), pos = dword(s + 20);
        if (addr < end || addr > span || size > span - addr || pos > n || raw > n - pos)
            return 1;
        end = addr + size;
        u32 copy = raw < size ? raw : size;
        for (u32 j = 0; j < copy; j++)
            image[addr + j] = file[pos + j];
        if (entry >= addr && entry < addr + copy && (dword(s + 36) & 0x20000000))
            found = 1;
    }
    if (!found)
        return 1;
    static Console con = {.output = output};
    static System table = {.signature = SYSTEM_SIGNATURE, .revision = 0x20064,
                           .size = sizeof(System), .vendor = u"Layer test", .fw_version = 1,
                           .out_handle = &con, .out = &con};
    table.crc = table_crc(&table);
    typedef u64(EFIAPI *Entry)(void*, System*);
    return ((Entry)(image + entry))(image, &table);
}

void board(const u8* params) {
    const u8* file = (const u8*)(u64)dword(params + 0x218);
    const char* msg = run(file, dword(params + 0x21c)) ? "EFI REJECT" : "EFI RETURN OK";
    while (*msg)
        serial(*msg++);
}
#endif
