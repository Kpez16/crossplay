#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
// Game Boy / Game Boy Color cartridge checks. Large cartridges use pinned SD
// banks instead of exhausting 8 MB PSRAM.
#define INK_ROM_MAX_BYTES (8U * 1024U * 1024U)
static inline const char* inkRomValidate(const uint8_t* header, size_t bytes) {
    if (!header || bytes < 32768 || bytes > INK_ROM_MAX_BYTES) return "ROM must be 32 KB to 8 MB";
    if (header[0x148] > 8 || bytes != (32768U << header[0x148])) return "ROM size does not match its header";
    if (header[0x149] > 5) return "Invalid cartridge RAM size";
    uint8_t sum = 0;
    for (unsigned i=0x134; i<=0x14c; ++i) sum = sum-header[i]-1;
    if (sum != header[0x14d]) return "Invalid ROM header checksum";
    return NULL;
}
