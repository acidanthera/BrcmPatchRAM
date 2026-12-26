//
// Native Bluetooth on Intel Tahoe. The decision is shared by both binaries
// and cannot change after the first target page, including on wake.
//

#ifndef BRCM_NATIVE_BLUETOOTH_HPP
#define BRCM_NATIVE_BLUETOOTH_HPP

#include <stdint.h>

class NativeBluetooth {
    enum State : uint32_t { Waiting, Candidate, Conflict, Native, Standard };
    uint32_t state;

    uint32_t load() const {
        return __atomic_load_n(&state, __ATOMIC_ACQUIRE);
    }

    bool change(uint32_t &old, State next) {
        return __atomic_compare_exchange_n(&state, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }

public:
    constexpr NativeBluetooth() : state(Waiting) {}

    static constexpr bool eligible(int darwin, bool requested, bool explicitFix) {
        return darwin == 25 && requested && !explicitFix;
    }

    bool observing() const {
        const auto current = load();
        return current == Waiting || current == Candidate;
    }

    void observe(uint32_t vendor, uint32_t product, uint32_t deviceClass,
                 uint32_t subclass, uint32_t protocol) {
        // Apple BCM20703A2 is a composite USB device. Also account for
        // published USB wireless controllers and additional Apple adapters.
        const bool apple = vendor == 0x05AC && (product & 0xFF00) == 0x8200;
        const bool wireless = deviceClass == 0xE0 && subclass == 1 && protocol == 1;
        if (!apple && !wireless)
            return;

        const bool supported = apple && product == 0x8296 && deviceClass == 0xEF &&
                               subclass == 2 && protocol == 1;
        uint32_t old = load();
        while (old == Waiting || old == Candidate) {
            if (change(old, supported && old == Waiting ? Candidate : Conflict))
                break;
        }
    }

    bool useNative() {
        uint32_t old = load();
        while (old != Native && old != Standard) {
            const State next = old == Candidate ? Native : Standard;
            if (change(old, next))
                return next == Native;
        }
        return old == Native;
    }

    const char *status() const {
        switch (load()) {
            case Native: return "native";
            case Standard: return "standard";
            case Candidate: return "candidate";
            case Conflict: return "conflict";
            default: return "waiting";
        }
    }
};

#endif
