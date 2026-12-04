/**
 * @file test_ble_name_cache.cpp
 * @brief Native tests for the BLE address-to-name LRU cache (slice-0192).
 */

#include <unity.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "modules/ble/ble_name_cache.h"

using namespace adversary;

void setUp(void) {}
void tearDown(void) {}

namespace {

void makeAddr(uint8_t out[6], uint8_t seed) {
    for (int i = 0; i < 6; ++i) out[i] = static_cast<uint8_t>(seed + i);
}

} // namespace

void test_cacheBleName_storesAndReadsBack(void) {
    BleNameCache c;
    bleNameCacheReset(c);

    uint8_t addr[6];
    makeAddr(addr, 0x10);
    bleNameCacheInsert(c, addr, "Pixel 8", 1000);

    char out[32] = {0};
    TEST_ASSERT_TRUE(bleNameCacheLookup(c, addr, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("Pixel 8", out);
}

void test_cacheBleName_overwritesSameAddress(void) {
    BleNameCache c;
    bleNameCacheReset(c);

    uint8_t addr[6];
    makeAddr(addr, 0x20);
    bleNameCacheInsert(c, addr, "A", 1000);
    bleNameCacheInsert(c, addr, "B", 2000);

    TEST_ASSERT_EQUAL_UINT8(1, c.count);

    char out[32] = {0};
    TEST_ASSERT_TRUE(bleNameCacheLookup(c, addr, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("B", out);
}

void test_cacheBleName_lruEvictsStalestOnOverflow(void) {
    BleNameCache c;
    bleNameCacheReset(c);

    for (uint8_t i = 0; i < BleNameCache::kSize; ++i) {
        uint8_t addr[6];
        makeAddr(addr, static_cast<uint8_t>(0x30 + i));
        char nm[8];
        snprintf(nm, sizeof(nm), "N%u", static_cast<unsigned>(i));
        bleNameCacheInsert(c, addr, nm, 1000u + i); // entry 0 stalest
    }

    uint8_t stalestAddr[6];
    makeAddr(stalestAddr, 0x30);

    uint8_t newAddr[6];
    makeAddr(newAddr, 0xF0);
    bleNameCacheInsert(c, newAddr, "NEW", 9999);

    TEST_ASSERT_EQUAL_UINT8(BleNameCache::kSize, c.count);

    char out[32] = {0};
    TEST_ASSERT_FALSE(bleNameCacheLookup(c, stalestAddr, out, sizeof(out)));
    TEST_ASSERT_TRUE(bleNameCacheLookup(c, newAddr, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("NEW", out);
}

void test_cacheBleName_lookupMissReturnsFalse(void) {
    BleNameCache c;
    bleNameCacheReset(c);

    uint8_t addr[6];
    makeAddr(addr, 0x40);

    char out[32];
    std::memset(out, 0x55, sizeof(out));
    TEST_ASSERT_FALSE(bleNameCacheLookup(c, addr, out, sizeof(out)));
    TEST_ASSERT_EQUAL_UINT8(0x55, static_cast<uint8_t>(out[0]));
}

void test_cacheBleName_truncatesLongName(void) {
    BleNameCache c;
    bleNameCacheReset(c);

    uint8_t addr[6];
    makeAddr(addr, 0x50);
    const char* longName = "0123456789012345678901234567890123456789"; // 40 chars
    bleNameCacheInsert(c, addr, longName, 1000);

    char out[32] = {0};
    TEST_ASSERT_TRUE(bleNameCacheLookup(c, addr, out, sizeof(out)));
    TEST_ASSERT_EQUAL_size_t(31, std::strlen(out));
    TEST_ASSERT_EQUAL_CHAR('\0', out[31]);
}

void test_cacheBleName_rejectsNullOrZeroLenOut(void) {
    BleNameCache c;
    bleNameCacheReset(c);

    uint8_t addr[6];
    makeAddr(addr, 0x60);
    bleNameCacheInsert(c, addr, "X", 1000);

    char out[4] = {0};
    TEST_ASSERT_FALSE(bleNameCacheLookup(c, addr, nullptr, sizeof(out)));
    TEST_ASSERT_FALSE(bleNameCacheLookup(c, addr, out, 0));
}

void test_cacheBleName_resetClearsAll(void) {
    BleNameCache c;
    bleNameCacheReset(c);

    uint8_t addr[6];
    makeAddr(addr, 0x70);
    bleNameCacheInsert(c, addr, "KeepMe", 1000);
    TEST_ASSERT_EQUAL_UINT8(1, c.count);

    bleNameCacheReset(c);
    TEST_ASSERT_EQUAL_UINT8(0, c.count);

    char out[32] = {0};
    TEST_ASSERT_FALSE(bleNameCacheLookup(c, addr, out, sizeof(out)));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_cacheBleName_storesAndReadsBack);
    RUN_TEST(test_cacheBleName_overwritesSameAddress);
    RUN_TEST(test_cacheBleName_lruEvictsStalestOnOverflow);
    RUN_TEST(test_cacheBleName_lookupMissReturnsFalse);
    RUN_TEST(test_cacheBleName_truncatesLongName);
    RUN_TEST(test_cacheBleName_rejectsNullOrZeroLenOut);
    RUN_TEST(test_cacheBleName_resetClearsAll);
    return UNITY_END();
}
