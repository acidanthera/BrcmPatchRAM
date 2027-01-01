// clang++ -std=c++14 -O2 -Wall -Wextra -Werror Tests/NativeBluetooth.cpp -o /tmp/btpolicy
#include "../BrcmPatchRAM/NativeBluetooth.hpp"
#include <cassert>
#include <cstring>
#include <thread>

static void apple(NativeBluetooth &policy) {
    policy.observe(0x05AC, 0x8296, 0xEF, 2, 1);
}
static void other(NativeBluetooth &policy) {
    policy.observe(0x8087, 0x0029, 0xE0, 1, 1);
}

int main() {
    static_assert(NativeBluetooth::eligible(25, true, false), "Tahoe opt-in");
    static_assert(!NativeBluetooth::eligible(25, false, false), "default");
    static_assert(!NativeBluetooth::eligible(25, true, true), "explicit fixes");
    static_assert(!NativeBluetooth::eligible(24, true, false), "Sequoia");
    static_assert(!NativeBluetooth::eligible(26, true, false), "later systems");

    NativeBluetooth late;
    assert(!late.useNative());
    apple(late);
    assert(!late.useNative() && !strcmp(late.status(), "standard"));

    NativeBluetooth one;
    one.observe(0x05AC, 0x0267, 0, 0, 0);
    apple(one);
    assert(!strcmp(one.status(), "candidate") && one.observing());
    assert(one.useNative());
    other(one);
    assert(one.useNative() && !one.observing() && !strcmp(one.status(), "native"));

    NativeBluetooth mixed, reverse, duplicate, wrong, unknown;
    apple(mixed);
    other(mixed);
    other(reverse);
    apple(reverse);
    apple(duplicate);
    apple(duplicate);
    wrong.observe(0x05AC, 0x8296, 0, 0, 0);
    unknown.observe(0x05AC, 0x8297, 0xEF, 2, 1);
    assert(!mixed.useNative() && !reverse.useNative() && !duplicate.useNative());
    assert(!wrong.useNative() && !unknown.useNative());

    // A publication racing the first page must never split the two decisions.
    for (int i = 0; i < 100; i++) {
        NativeBluetooth race;
        bool first, second;
        std::thread a([&] { first = race.useNative(); });
        apple(race);
        std::thread b([&] { second = race.useNative(); });
        a.join();
        b.join();
        assert(first == second && first == race.useNative());
    }
}
