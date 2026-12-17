// clang++ -std=c++14 -IBrcmPatchRAM Tests/PageGuard.cpp -o test_pages
#include <cassert>
#include <cstdint>
#include <cstdio>
using vnode_t = void *;
constexpr unsigned PAGE_SIZE = 4096;
#include "PageGuard.hpp"

int main() {
    PageGuard::FilePages file {};
    uint64_t result[PageGuard::maxPages] {};
    int object, other;
    // Physical file offsets from bluetoothd on 24H326, including the fat header.
    const uint64_t modified[] {856064, 1798144, 3051520, 3276800};
    for (auto offset : modified) {
        file.record(&object, 7, offset);
        file.record(&object, 7, offset);
    }
    assert(file.count == 4);
    for (auto offset : modified) {
        const auto block = offset / PageGuard::blockSize * PageGuard::blockSize;
        for (unsigned required = 0; required < PageGuard::blockSize; required += PAGE_SIZE) {
            const auto fault = block + required;
            const unsigned expected = fault == offset ? 0U : 1U;
            assert(file.neighbours(&object, 7, fault, PAGE_SIZE, 0, result) == expected);
            if (expected)
                assert(result[0] == offset);
            assert(file.neighbours(&object, 7, block, PageGuard::blockSize, required, result) == expected);
            if (expected)
                assert(result[0] == offset);
        }
    }
    assert(file.neighbours(&other, 7, 864256, PAGE_SIZE, 0, result) == 0);
    assert(file.neighbours(&object, 8, 864256, PAGE_SIZE, 0, result) == 0);
    assert(file.neighbours(&object, 7, 868352, PAGE_SIZE, 0, result) == 0);
    assert(file.neighbours(&object, 7, 864256, 0, 0, result) == 0);
    assert(file.neighbours(&object, 7, 864256, PAGE_SIZE, PAGE_SIZE, result) == 0);
    assert(file.neighbours(&object, 7, UINT64_MAX - 7, PAGE_SIZE, 0, result) == 0);
    file.record(&object, 8, 225280);
    file.record(&object, 8, 225281);
    file.record(&object, 8, UINT64_MAX - (PAGE_SIZE - 1));
    assert(file.count == 1 && file.neighbours(&object, 8, 864256, PAGE_SIZE, 0, result) == 0);
    assert(file.neighbours(&object, 8, 212992, PAGE_SIZE, 0, result) == 1 && result[0] == 225280);

    // A cluster straddles two verification blocks. Keep the requested page
    // even if it is itself patched, and return neighbours from both blocks.
    file.record(&other, 9, 0);
    file.record(&other, 9, 4 * PAGE_SIZE);
    file.record(&other, 9, 5 * PAGE_SIZE);
    assert(file.neighbours(&other, 9, 3 * PAGE_SIZE, 2 * PAGE_SIZE, PAGE_SIZE, result) == 2);
    assert(result[0] == 0 && result[1] == 5 * PAGE_SIZE);
    assert(file.neighbours(&object, 8, 212992, PAGE_SIZE, 0, result) == 0);
    puts("PASS: 24H326 Bluetooth pages, clustered reads, unrelated files, range and generation guards");
}
