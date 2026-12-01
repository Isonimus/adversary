/**
 * @file oui_lookup.cpp
 * @brief Placeholder OUI → vendor-tag table for LAN recon Phase 1 closure.
 *
 * ~30 common consumer / IoT vendor OUIs, hand-picked to cover what a home or
 * small-office LAN is most likely to surface: Apple, Google, Amazon, Samsung,
 * LG, Sony, Raspberry Pi, Espressif, Ubiquiti, TP-Link, Netgear, Xiaomi,
 * Intel, Huawei, HP, Dell. Entries are sorted by OUI so lookup is a binary
 * search. This is the minimum viable Phase-1-closure table: the real data
 * file (Wireshark `manuf` subset on SD, ~200 entries) ships with the
 * surveillance-device-detector epic.
 */

#include "oui_lookup.h"

#include <cstring>

namespace adversary {

namespace {

struct OuiEntry {
    uint8_t prefix[3];
    const char* tag;
};

// Sorted ascending by prefix. Sort checked at test time; the lookup assumes it.
constexpr OuiEntry kOuiTable[] = {
    { {0x00, 0x03, 0x93}, "Apple"       },
    { {0x00, 0x04, 0x1F}, "Sony"        },
    { {0x00, 0x08, 0x74}, "Dell"        },
    { {0x00, 0x09, 0x5B}, "Netgear"     },
    { {0x00, 0x0A, 0x95}, "Apple"       },
    { {0x00, 0x11, 0x0A}, "HP"          },
    { {0x00, 0x12, 0x3F}, "Dell"        },
    { {0x00, 0x12, 0xFB}, "Samsung"     },
    { {0x00, 0x14, 0x78}, "TP-Link"     },
    { {0x00, 0x17, 0xF2}, "Apple"       },
    { {0x00, 0x18, 0x82}, "Huawei"      },
    { {0x00, 0x19, 0x63}, "Sony"        },
    { {0x00, 0x1B, 0x21}, "Intel"       },
    { {0x00, 0x1C, 0x62}, "LG"          },
    { {0x00, 0x1E, 0x10}, "Huawei"      },
    { {0x00, 0x50, 0xBA}, "LG"          },
    { {0x04, 0x18, 0xD6}, "Ubiquiti"    },
    { {0x1C, 0xF2, 0x9A}, "Google"      },
    { {0x24, 0x0A, 0xC4}, "Espressif"   },
    { {0x28, 0x6C, 0x07}, "Xiaomi"      },
    { {0x3C, 0x22, 0xFB}, "Apple"       },
    { {0x3C, 0x5A, 0xB4}, "Google"      },
    { {0x3C, 0x71, 0xBF}, "Espressif"   },
    { {0x3C, 0xD9, 0x2B}, "HP"          },
    { {0x44, 0x65, 0x0D}, "Amazon"      },
    { {0x4C, 0x1F, 0xCC}, "Huawei"      },
    { {0x50, 0xC7, 0xBF}, "TP-Link"     },
    { {0x54, 0x60, 0x09}, "Google"      },
    { {0x5C, 0x0A, 0x5B}, "Samsung"     },
    { {0x74, 0x51, 0xBA}, "Xiaomi"      },
    { {0x74, 0x83, 0xC2}, "Ubiquiti"    },
    { {0x7C, 0x7A, 0x91}, "Intel"       },
    { {0x7C, 0xDF, 0xA1}, "Espressif"   },
    { {0x8C, 0xBE, 0xBE}, "Xiaomi"      },
    { {0xA0, 0x04, 0x60}, "Netgear"     },
    { {0xA4, 0xD1, 0x8C}, "Apple"       },
    { {0xB8, 0x27, 0xEB}, "RaspberryPi" },
    { {0xDC, 0xA6, 0x32}, "RaspberryPi" },
    { {0xE4, 0x5F, 0x01}, "RaspberryPi" },
    { {0xEC, 0x08, 0x6B}, "TP-Link"     },
};

constexpr size_t kOuiTableLen = sizeof(kOuiTable) / sizeof(kOuiTable[0]);

int compareOui(const uint8_t a[3], const uint8_t b[3]) {
    if (a[0] != b[0]) return a[0] < b[0] ? -1 : 1;
    if (a[1] != b[1]) return a[1] < b[1] ? -1 : 1;
    if (a[2] != b[2]) return a[2] < b[2] ? -1 : 1;
    return 0;
}

} // namespace

bool lookupOui(const uint8_t mac[6], char* out, size_t out_len) {
    if (!mac || !out || out_len == 0) return false;
    size_t lo = 0, hi = kOuiTableLen;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int cmp = compareOui(mac, kOuiTable[mid].prefix);
        if (cmp == 0) {
            std::strncpy(out, kOuiTable[mid].tag, out_len - 1);
            out[out_len - 1] = '\0';
            return true;
        }
        if (cmp < 0) hi = mid;
        else         lo = mid + 1;
    }
    return false;
}

size_t ouiTableSize() { return kOuiTableLen; }

const char* ouiTableTagAt(size_t index) {
    if (index >= kOuiTableLen) return nullptr;
    return kOuiTable[index].tag;
}

const uint8_t* ouiTablePrefixAt(size_t index) {
    if (index >= kOuiTableLen) return nullptr;
    return kOuiTable[index].prefix;
}

} // namespace adversary
