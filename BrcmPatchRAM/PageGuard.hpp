// 2026-12-17, BlueToolFixup APFS page selection for the 24H326 x86_64 kernel.
// Cache eviction approach: https://github.com/acidanthera/bugtracker/issues/2575
// The APFS verification units seen here are 16 KiB (four 4 KiB VM pages).
#pragma once

namespace PageGuard {
constexpr uint64_t blockSize = 16384;
constexpr unsigned maxPages = 16;

struct FilePages {
    vnode_t node;
    uint32_t generation;
    unsigned count;
    bool invalidating;
    uint64_t offsets[maxPages];

    // The caller serializes updates. Only dereference the live caller's vnode.
    void record(vnode_t current, uint32_t vid, uint64_t page) {
        if (page % PAGE_SIZE || page > static_cast<uint64_t>(INT64_MAX) - PAGE_SIZE)
            return;
        if (__atomic_load_n(&node, __ATOMIC_RELAXED) != current || generation != vid) {
            count = 0;
            generation = vid;
            __atomic_store_n(&node, current, __ATOMIC_RELEASE);
        }
        for (unsigned i = 0; i < count; ++i)
            if (offsets[i] == page)
                return;
        if (count < maxPages)
            offsets[count++] = page;
    }

    unsigned neighbours(vnode_t current, uint32_t vid, uint64_t start,
                        uint64_t size, uint64_t required, uint64_t *result) const {
        if (__atomic_load_n(&node, __ATOMIC_RELAXED) != current || generation != vid ||
            !size || required >= size || start > UINT64_MAX - (size - 1))
            return 0;

        const auto firstBlock = start / blockSize;
        const auto lastBlock = (start + size - 1) / blockSize;
        const auto faultPage = (start + required) / PAGE_SIZE;
        unsigned n = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto page = offsets[i];
            const auto block = page / blockSize;
            if (block >= firstBlock && block <= lastBlock && page / PAGE_SIZE != faultPage)
                result[n++] = page;
        }
        return n;
    }
};
} // namespace PageGuard
