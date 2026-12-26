//
//  BlueToolFixup.cpp
//  BrcmPatchRAM
//
//  Created by Dhinak G on 6/11/21.
//


#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>
#include <Headers/kern_user.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/kern_version.hpp>
#include <Headers/kern_devinfo.hpp>

#include <mach/vm_map.h>
#include <mach-o/loader.h>
#include <kern/cs_blobs.h>
#include <sys/kauth.h>
#include <sys/vm.h>
#include <IOKit/IOLocks.h>


#define MODULE_SHORT "btlfx"


class EXPORT BlueToolFixup : public IOService {
    OSDeclareDefaultStructors(BlueToolFixup)
public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(BlueToolFixup, IOService)


IOService *BlueToolFixup::probe(IOService *provider, SInt32 *score) {
    return ADDPR(startSuccess) ? IOService::probe(provider, score) : nullptr;
}

bool BlueToolFixup::start(IOService *provider) {
    if (!IOService::start(provider)) {
        SYSLOG("init", "failed to start the parent");
        return false;
    }
    setProperty("VersionInfo", kextVersion);
    registerService();
    
    return true;
}


#pragma mark - Patches

static const uint8_t kSkipUpdateFilePathOriginal[] = "/etc/bluetool/SkipBluetoothAutomaticFirmwareUpdate";
static const uint8_t kSkipUpdateFilePathPatched[]  = "/System/Library/CoreServices/boot.efi";


// Workaround 12.4 Beta 3+ bug where macOS may detect the Bluetooth chipset twice
// Once as internal, and second as an external dongle:
// 'ERROR -- Third Party Dongle has the same address as the internal module'
// Mainly applicable for BCM2046 and BCM2070 chipsets (BT2.1)
static const uint8_t kSkipAddressCheckOriginal[] =
{
    0x48, 0x89, 0xF3,             // mov    rbx, rsi
    0xE8, 0x00, 0x00, 0x00, 0x00, // call   <somewhere>
    0x85, 0xC0,                   // test   eax, eax
    0x74, 0x1D,                   // je
};

static const uint8_t kSkipAddressCheckPatched[] =
{
    0x48, 0x89, 0xF3,             // mov        rbx, rsi
    0xE8, 0x00, 0x00, 0x00, 0x00, // call       <somewhere>
    0x85, 0xC0,                   // test       eax, eax
    0x72, 0x1D,                   // jb short
};

static const uint8_t kSkipAddressCheckMask[] =
{
    0xFF, 0xFF, 0xFF,
    0xFF, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF,
    0xFF, 0xFF,
};

static const uint8_t kVendorCheckOriginal[] =
{
    0x81, 0xFA,              // cmp edx
    0x5C, 0x0A, 0x00, 0x00,  // Vendor BRCM,
    0x74                     // jnz short
};

static const uint8_t kVendorCheckPatched[] =
{
    0x81, 0xFA,              // cmp edx
    0x5C, 0x0A, 0x00, 0x00,  // Vendor BRCM,
    0xEB                     // jmp short
};

// Workaround for bugged chipset range check that
// doesn't consider 0 "THIRD_PARTY_DONGLE" as valid.
// This patch allows bluetooth to turn back on after the first power cycle.
// See https://github.com/acidanthera/BrcmPatchRAM/pull/18 for more details.
static const uint8_t kBadChipsetCheckOriginal[] =
{
    0x81, 0xF9,              // cmp ecx
    0xCF, 0x07, 0x00, 0x00,  // int 1999
    0x72                     // jb short
};

static const uint8_t kBadChipsetCheckPatched[] =
{
    0x81, 0xF9,              // cmp ecx
    0xCF, 0x07, 0x00, 0x00,  // int 1999
    0xEB                     // jmp short
};

static const uint8_t kBadChipsetCheckOriginal13_3[] =
{
    0x81, 0xF9,              // cmp ecx
    0x9E, 0x0F, 0x00, 0x00,  // int 3998
    0x77, 0x1A               // ja short
};

static const uint8_t kBadChipsetCheckPatched13_3[] =
{
    0x90, 0x90,
    0x90, 0x90, 0x90, 0x90,
    0x90, 0x90
};

static const uint8_t kSkipInternalControllerNVRAMCheck13_3[] =
{
    0x41, 0x80, 0x00, 0x01, // xor     r15b, 1
    0x75, 0x00,             // jnz     short
    0x84, 0xDB,             // test    bl, bl
    0x75, 0x00              // jnz     short
};

static const uint8_t kSkipInternalControllerNVRAMCheckMask13_3[] =
{
    0xFF, 0xFF, 0x00, 0xFF,
    0xFF, 0x00,
    0xFF, 0xFF,
    0xFF, 0x00
};

static const uint8_t kSkipInternalControllerNVRAMCheckPatched13_3[] =
{
    0x90, 0x90, 0x90, 0x90,
    0x90, 0x90,
    0x90, 0x90,
    0x90, 0x90
};

static const uint8_t kBadChipsetCheckOriginal15_4[] =
{
    0x81, 0xF9,              // cmp ecx
    0x6F, 0x17, 0x00, 0x00,  // int 5999
    0x77, 0x30               // ja short
};

static const uint8_t kBadChipsetCheckPatched15_4[] =
{
    0x90, 0x90,
    0x90, 0x90, 0x90, 0x90,
    0x90, 0x90
};

// Optional universal workaround for bluetoothd Read Clock failures.
// Many third-party Bluetooth controllers (like Intel) fail Apple's HCI_Read_Clock check.
// When connecting to modern Apple headphones with W1/H1/H2 chips (e.g., AirPods Pro 2),
// this causes bluetoothd to abort A2DP audio bring-up in the Fast-Connect reconnect path.
// This results in the infamous "connected but no sound" issue for these devices.
// See: https://github.com/OpenIntelWireless/IntelBluetoothFirmware/issues/462
// We patch the Fast-Connect A2DP gate to unconditionally force the success path.
// Activated by boot-arg -btlfxa2dpcheck

// Apple FastConnect A2DP reconnect gate.
// Replaces "test r14d, r14d; je" with "xor r14d, r14d; jmp" to
// unconditionally take the audio-publish path.

// macOS 14.x/15.x/16.x (Sonoma/Sequoia/Tahoe)
static const uint8_t kFastConnectA2DPGateOriginal14_0[] =
{
    0x45, 0x85, 0xF6,
    0x74, 0x25,
    0x48, 0x8D, 0x05, 0x00, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0x18
};

static const uint8_t kFastConnectA2DPGatePatched14_0[] =
{
    0x45, 0x31, 0xF6,
    0xEB, 0x25,
    0x48, 0x8D, 0x05, 0x00, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0x18
};

static const uint8_t kFastConnectA2DPGateMask14_0[] =
{
    0xFF, 0xFF, 0xFF,
    0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0xFF
};

// macOS 12.x/13.x (Monterey/Ventura)
static const uint8_t kFastConnectA2DPGateOriginal12_0[] =
{
    0x85, 0xDB,
    0x74, 0x25,
    0x48, 0x8D, 0x05, 0x00, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0x18
};

static const uint8_t kFastConnectA2DPGatePatched12_0[] =
{
    0x31, 0xDB,
    0xEB, 0x25,
    0x48, 0x8D, 0x05, 0x00, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0x18
};

static const uint8_t kFastConnectA2DPGateMask12_0[] =
{
    0xFF, 0xFF,
    0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0xFF
};

static bool shouldPatchBoardId = false;
static bool shouldPatchAddress = false;
static bool shouldPatchNvramCheck = false;
static bool shouldPatchA2DPCheck = false;
static bool loggedA2DPCheckMiss = false;

static constexpr size_t kBoardIdSize = sizeof("Mac-F60DEB81FF30ACF6");
static constexpr size_t kBoardIdSizeLegacy = sizeof("Mac-F22586C8");

static const char boardIdsWithUSBBluetooth[][kBoardIdSize] = {
    "Mac-F60DEB81FF30ACF6",
    "Mac-9F18E312C5C2BF0B",
    "Mac-937CB26E2E02BB01",
    "Mac-E43C1C25D4880AD6",
    "Mac-06F11FD93F0323C5",
    "Mac-06F11F11946D27C5",
    "Mac-A369DDC4E67F1C45",
    "Mac-FFE5EF870D7BA81A",
    "Mac-DB15BD556843C820",
    "Mac-B809C3757DA9BB8D",
    "Mac-65CE76090165799A",
    "Mac-4B682C642B45593E",
    "Mac-77F17D7DA9285301",
    "Mac-BE088AF8C5EB4FA2"
};

using t_getMapMin = vm_map_offset_t (*)(vm_map_t);
using t_getTaskMap = vm_map_t (*)(task_t);
using t_getBsdtaskInfo = proc_t (*)(task_t);
using t_vmMapSwitchProtect = void (*)(vm_map_t, boolean_t);
using t_vmMapReadUser = kern_return_t (*)(vm_map_t, vm_map_address_t, const void *, vm_size_t);
using t_vmMapWriteUser = kern_return_t (*)(vm_map_t, const void *, vm_map_address_t, vm_size_t);
using t_csprocDisableEnforcement = void (*)(proc_t);
using t_taskSetMainThreadQos = void (*)(task_t, thread_t);

static t_getMapMin orgGetMapMin {nullptr};
static t_getTaskMap orgGetTaskMap {nullptr};
static t_getBsdtaskInfo orgGetBsdtaskInfo {nullptr};
static t_vmMapSwitchProtect orgVmMapSwitchProtect {nullptr};
static t_vmMapReadUser orgVmMapReadUser {nullptr};
static t_vmMapWriteUser orgVmMapWriteUser {nullptr};
static t_csprocDisableEnforcement orgCsprocDisableEnforcement {nullptr};
static mach_vm_address_t orgTaskSetMainThreadQos {0};
static size_t csFlagsOffset {0};

struct PendingExec {
    thread_t thread;
    uint64_t seq;
    bool isBlueTool;
    bool active;
};

static constexpr size_t kMaxPendingExec = 32;
static PendingExec pendingExecs[kMaxPendingExec] {};
static uint64_t pendingSeq {0};
static IOSimpleLock *pendingLock {nullptr};
static kauth_listener_t kauthListener {nullptr};
static uint32_t kauthCookie {0};

static bool vmSymsReady {false};

struct ProcRef {
    LIST_ENTRY(proc) p_list;
    task_t task;
};

#pragma mark - Kernel patching code

static inline bool searchAndPatch(void *haystack, size_t haystackSize, const char *path, const void *needle, size_t findSize, const void *patch, size_t replaceSize) {
    if (KernelPatcher::findAndReplace(haystack, haystackSize, needle, findSize, patch, replaceSize)) {
        DBGLOG(MODULE_SHORT, "found string to patch at %s!", path);
        return true;
    }
    return false;
}

template <size_t findSize, size_t replaceSize, typename T>
static inline bool searchAndPatch(void *haystack, size_t haystackSize, const char *path, const T (&needle)[findSize], const T (&patch)[replaceSize]) {
    return searchAndPatch(haystack, haystackSize, path, needle, findSize * sizeof(T), patch, replaceSize * sizeof(T));
}

static inline bool searchAndPatchWithMask(void *haystack, size_t haystackSize, const char *path, const void *needle, size_t findSize, const void *findMask, size_t findMaskSize, const void *patch, size_t replaceSize, const void *patchMask, size_t replaceMaskSize) {
    if (KernelPatcher::findAndReplaceWithMask(haystack, haystackSize, needle, findSize, findMask, findMaskSize, patch, replaceSize, patchMask, replaceMaskSize)) {
        DBGLOG(MODULE_SHORT, "found string to patch at %s!", path);
        return true;
    }
    return false;
}

template <size_t findSize, size_t findMaskSize, size_t replaceSize, size_t replaceMaskSize, typename T>
static inline bool searchAndPatchWithMask(void *haystack, size_t haystackSize, const char *path, const T (&needle)[findSize], const T (&findMask)[findMaskSize], const T (&patch)[replaceSize], const T (&patchMask)[replaceMaskSize]) {
    return searchAndPatchWithMask(haystack, haystackSize, path, needle, findSize * sizeof(T), findMask, findMaskSize * sizeof(T), patch, replaceSize * sizeof(T), patchMask, replaceMaskSize * sizeof(T));
}




static bool searchAndPatchNamedWithMask(const void *haystack, size_t haystackSize, const char *path, const char *name, const void *needle, size_t findSize, const void *findMask, size_t findMaskSize, const void *patch, size_t replaceSize, const void *patchMask, size_t replaceMaskSize) {
    if (!KernelPatcher::findAndReplaceWithMask(const_cast<void *>(haystack), haystackSize, needle, findSize, findMask, findMaskSize, patch, replaceSize, patchMask, replaceMaskSize))
        return false;

    SYSLOG(MODULE_SHORT, "[a2dpcheck] patched %s in %s", name, path);
    return true;
}

template <size_t findSize, size_t findMaskSize, size_t replaceSize, size_t replaceMaskSize, typename T>
static bool searchAndPatchNamedWithMask(const void *haystack, size_t haystackSize, const char *path, const char *name, const T (&needle)[findSize], const T (&findMask)[findMaskSize], const T (&patch)[replaceSize], const T (&patchMask)[replaceMaskSize]) {
    return searchAndPatchNamedWithMask(haystack, haystackSize, path, name, needle, findSize * sizeof(T), findMask, findMaskSize * sizeof(T), patch, replaceSize * sizeof(T), patchMask, replaceMaskSize * sizeof(T));
}


#pragma mark - Process VM patching (COW-safe for APFS SSV)

/**
 *  Disables W^X / code-signing kill enforcement on the target process so
 *  vm_protect + vm_map_write_user can create private COW pages in __TEXT
 *  without mutating shared APFS-compressed UBC pages.
 */
static void disableWxEnforcement(proc_t targetProc, vm_map_t map) {
    if (targetProc != nullptr) {
        if (orgCsprocDisableEnforcement) {
            // macOS 13+ stores p_csflags in read-only proc_ro; use XNU's helper.
            orgCsprocDisableEnforcement(targetProc);
        } else if (getKernelVersion() < KernelVersion::Ventura) {
            auto procRef = reinterpret_cast<ProcRef *>(targetProc);
            if (csFlagsOffset == 0) {
                for (size_t off = 0x200; off < 0x400; off += sizeof(uint32_t)) {
                    auto csOff = off - sizeof(uint8_t[16]) - sizeof(uint32_t) * 2;
                    auto cpu = getMember<uint32_t>(procRef, off);
                    auto subcpu = getMember<uint32_t>(procRef, off + sizeof(uint32_t)) & ~CPU_SUBTYPE_MASK;
                    if ((cpu == CPU_TYPE_X86_64 || cpu == CPU_TYPE_I386) &&
                        (subcpu == CPU_SUBTYPE_X86_64_ALL || subcpu == CPU_SUBTYPE_X86_64_H) &&
                        !(getMember<uint32_t>(procRef, csOff) & CS_KILLED)) {
                        csFlagsOffset = csOff;
                        break;
                    }
                }
                if (csFlagsOffset == 0)
                    csFlagsOffset = 0x308;
            }
            uint32_t &flags = getMember<uint32_t>(procRef, csFlagsOffset);
            if (flags & (CS_ENFORCEMENT | CS_KILL | CS_HARD)) {
                flags &= ~(CS_KILL | CS_HARD | CS_ENFORCEMENT);
                flags |= CS_DEBUGGED;
            }
        }
    }
    if (orgVmMapSwitchProtect)
        orgVmMapSwitchProtect(map, FALSE);
}

static bool patchPageForBinary(uint8_t *data, const char *path, bool isBlueTool, bool &anyA2DPPatched) {
    bool modified = false;
    if (isBlueTool) {
        modified |= searchAndPatch(data, PAGE_SIZE, path, kSkipUpdateFilePathOriginal, kSkipUpdateFilePathPatched);
        if (shouldPatchBoardId)
            modified |= searchAndPatch(data, PAGE_SIZE, path, boardIdsWithUSBBluetooth[0], kBoardIdSize, BaseDeviceInfo::get().boardIdentifier, kBoardIdSize);
        return modified;
    }

    modified |= searchAndPatch(data, PAGE_SIZE, path, kVendorCheckOriginal, kVendorCheckPatched);
    modified |= searchAndPatch(data, PAGE_SIZE, path, kBadChipsetCheckOriginal, kBadChipsetCheckPatched);
    if (getKernelVersion() >= KernelVersion::Ventura && getKernelVersion() < KernelVersion::Sequoia)
        modified |= searchAndPatch(data, PAGE_SIZE, path, kBadChipsetCheckOriginal13_3, kBadChipsetCheckPatched13_3);
    if (getKernelVersion() >= KernelVersion::Sequoia)
        modified |= searchAndPatch(data, PAGE_SIZE, path, kBadChipsetCheckOriginal15_4, kBadChipsetCheckPatched15_4);
    if (shouldPatchNvramCheck)
        modified |= searchAndPatchWithMask(data, PAGE_SIZE, path, kSkipInternalControllerNVRAMCheck13_3, sizeof(kSkipInternalControllerNVRAMCheck13_3), kSkipInternalControllerNVRAMCheckMask13_3, sizeof(kSkipInternalControllerNVRAMCheckMask13_3), kSkipInternalControllerNVRAMCheckPatched13_3, sizeof(kSkipInternalControllerNVRAMCheckPatched13_3), nullptr, 0);
    if (shouldPatchBoardId)
        modified |= searchAndPatch(data, PAGE_SIZE, path, boardIdsWithUSBBluetooth[0], kBoardIdSize, BaseDeviceInfo::get().boardIdentifier, kBoardIdSize);
    if (shouldPatchAddress)
        modified |= searchAndPatchWithMask(data, PAGE_SIZE, path, kSkipAddressCheckOriginal, kSkipAddressCheckMask, kSkipAddressCheckPatched, kSkipAddressCheckMask);
    if (shouldPatchA2DPCheck) {
        bool patched = false;
        if (getKernelVersion() >= KernelVersion::Sonoma) {
            patched |= searchAndPatchNamedWithMask(data, PAGE_SIZE, path, "fast-connect A2DP BT-clock gate (macOS 14+)", kFastConnectA2DPGateOriginal14_0, kFastConnectA2DPGateMask14_0, kFastConnectA2DPGatePatched14_0, kFastConnectA2DPGateMask14_0);
        } else if (getKernelVersion() >= KernelVersion::Monterey) {
            patched |= searchAndPatchNamedWithMask(data, PAGE_SIZE, path, "fast-connect A2DP BT-clock gate (macOS 12/13)", kFastConnectA2DPGateOriginal12_0, kFastConnectA2DPGateMask12_0, kFastConnectA2DPGatePatched12_0, kFastConnectA2DPGateMask12_0);
        }
        if (patched) {
            anyA2DPPatched = true;
            modified = true;
        }
    }
    return modified;
}

static bool findTextSegmentRange(vm_map_t map, vm_map_offset_t &textStart, vm_map_size_t &textSize) {
    vm_map_offset_t baseAddr = orgGetMapMin(map);
    textStart = baseAddr;
    mach_header_64 hdr {};
    kern_return_t kr = orgVmMapReadUser(map, baseAddr, &hdr, sizeof(hdr));
    if (kr != KERN_SUCCESS) {
        SYSLOG(MODULE_SHORT, "failed to read Mach-O header at 0x%llx (%d)", (uint64_t)baseAddr, kr);
        return false;
    }
    if (hdr.magic != MH_MAGIC_64) {
        SYSLOG(MODULE_SHORT, "unexpected Mach-O magic 0x%x at 0x%llx", hdr.magic, (uint64_t)baseAddr);
        return false;
    }

    size_t cmdsSize = hdr.sizeofcmds;
    if (cmdsSize == 0 || cmdsSize > 64 * 1024) {
        SYSLOG(MODULE_SHORT, "unexpected sizeofcmds %zu", cmdsSize);
        return false;
    }

    auto *cmds = Buffer::create<uint8_t>(cmdsSize);
    if (!cmds) {
        SYSLOG(MODULE_SHORT, "failed to allocate load commands buffer");
        return false;
    }

    bool found = false;
    kr = orgVmMapReadUser(map, baseAddr + sizeof(mach_header_64), cmds, cmdsSize);
    if (kr == KERN_SUCCESS) {
        size_t offset = 0;
        for (uint32_t i = 0; i < hdr.ncmds && offset + sizeof(load_command) <= cmdsSize; i++) {
            auto *lc = reinterpret_cast<load_command *>(cmds + offset);
            if (lc->cmdsize < sizeof(load_command) || offset + lc->cmdsize > cmdsSize)
                break;
            if (lc->cmd == LC_SEGMENT_64 && lc->cmdsize >= sizeof(segment_command_64)) {
                auto *seg = reinterpret_cast<segment_command_64 *>(lc);
                if (strncmp(seg->segname, SEG_TEXT, sizeof(seg->segname)) == 0) {
                    textStart = baseAddr;
                    textSize = seg->vmsize;
                    found = true;
                    break;
                }
            }
            offset += lc->cmdsize;
        }
    }

    Buffer::deleter(cmds);
    return found;
}

static void onProcLoaded(proc_t targetProc, vm_map_t map, bool isBlueTool) {
    const char *path = isBlueTool ? "/usr/sbin/BlueTool" : "/usr/sbin/bluetoothd";

    if (!map) {
        SYSLOG(MODULE_SHORT, "missing vm_map for %s", path);
        return;
    }

    vm_map_offset_t textStart = 0;
    vm_map_size_t textSize = 0;
    if (!findTextSegmentRange(map, textStart, textSize) || textSize == 0) {
        return;
    }

    static constexpr size_t kChunkSize = 16 * PAGE_SIZE;
    auto *buf = Buffer::create<uint8_t>(kChunkSize);
    if (!buf) {
        SYSLOG(MODULE_SHORT, "failed to allocate scan buffer for %s", path);
        return;
    }

    bool wxDisabled = false;
    bool anyA2DPPatched = false;
    size_t matchedPages = 0;
    size_t patchedPages = 0;

    for (vm_map_size_t off = 0; off < textSize; off += kChunkSize) {
        size_t toRead = (textSize - off < kChunkSize) ? static_cast<size_t>(textSize - off) : kChunkSize;
        if (orgVmMapReadUser(map, textStart + off, buf, toRead) != KERN_SUCCESS)
            continue;

        for (size_t pageOff = 0; pageOff + PAGE_SIZE <= toRead; pageOff += PAGE_SIZE) {
            uint8_t *pagePtr = buf + pageOff;
            if (!patchPageForBinary(pagePtr, path, isBlueTool, anyA2DPPatched))
                continue;

            matchedPages++;
            if (!wxDisabled) {
                disableWxEnforcement(targetProc, map);
                wxDisabled = true;
            }

            vm_map_offset_t pageAddr = textStart + off + pageOff;
            kern_return_t kr = vm_protect(map, pageAddr, PAGE_SIZE, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
            if (kr != KERN_SUCCESS)
                kr = vm_protect(map, pageAddr, PAGE_SIZE, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE);
            if (kr != KERN_SUCCESS) {
                SYSLOG(MODULE_SHORT, "vm_protect rw failed at 0x%llx (%d) for %s", (uint64_t)pageAddr, kr, path);
                continue;
            }

            kr = orgVmMapWriteUser(map, pagePtr, pageAddr, PAGE_SIZE);
            if (kr != KERN_SUCCESS) {
                SYSLOG(MODULE_SHORT, "vm_map_write_user failed at 0x%llx (%d) for %s", (uint64_t)pageAddr, kr, path);
            } else {
                patchedPages++;
            }

            kern_return_t restoreKr = vm_protect(map, pageAddr, PAGE_SIZE, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
            if (restoreKr != KERN_SUCCESS) {
                SYSLOG(MODULE_SHORT, "vm_protect rx restore failed at 0x%llx (%d) for %s", (uint64_t)pageAddr, restoreKr, path);
            }
        }
    }

    Buffer::deleter(buf);
    DBGLOG(MODULE_SHORT, "patched %zu/%zu COW page(s) in %s", patchedPages, matchedPages, path);

    if (!isBlueTool && shouldPatchA2DPCheck && !anyA2DPPatched && !loggedA2DPCheckMiss) {
        loggedA2DPCheckMiss = true;
        SYSLOG(MODULE_SHORT, "[a2dpcheck] enabled for bluetoothd, but no known FastConnect Gate pattern was seen yet");
    }
}

static int execListener(kauth_cred_t, void *idata, kauth_action_t action, uintptr_t, uintptr_t arg1, uintptr_t, uintptr_t) {
    if (idata != &kauthCookie || action != KAUTH_FILEOP_EXEC || !arg1 || !pendingLock)
        return 0;

    const char *path = reinterpret_cast<const char *>(arg1);
    bool isBlueTool = strcmp(path, "/usr/sbin/BlueTool") == 0;
    bool isBluetoothd = !isBlueTool && strcmp(path, "/usr/sbin/bluetoothd") == 0;
    if (!isBlueTool && !isBluetoothd)
        return 0;

    thread_t thr = current_thread();
    IOSimpleLockLock(pendingLock);
    size_t slot = kMaxPendingExec;
    size_t oldestSlot = 0;
    uint64_t oldestSeq = UINT64_MAX;
    for (size_t i = 0; i < kMaxPendingExec; i++) {
        if (pendingExecs[i].active && pendingExecs[i].thread == thr) {
            slot = i;
            break;
        }
        if (!pendingExecs[i].active && slot == kMaxPendingExec)
            slot = i;
        if (pendingExecs[i].seq < oldestSeq) {
            oldestSeq = pendingExecs[i].seq;
            oldestSlot = i;
        }
    }
    if (slot == kMaxPendingExec)
        slot = oldestSlot;
    pendingExecs[slot].thread = thr;
    pendingExecs[slot].seq = ++pendingSeq;
    pendingExecs[slot].isBlueTool = isBlueTool;
    pendingExecs[slot].active = true;
    IOSimpleLockUnlock(pendingLock);
    return 0;
}

static void taskSetMainThreadQos(task_t task, thread_t main_thread) {
    FunctionCast(taskSetMainThreadQos, orgTaskSetMainThreadQos)(task, main_thread);

    if (!pendingLock || !vmSymsReady)
        return;

    thread_t thr = current_thread();
    bool found = false;
    bool isBlueTool = false;
    IOSimpleLockLock(pendingLock);
    for (size_t i = 0; i < kMaxPendingExec; i++) {
        if (pendingExecs[i].active && pendingExecs[i].thread == thr) {
            pendingExecs[i].active = false;
            isBlueTool = pendingExecs[i].isBlueTool;
            found = true;
            break;
        }
    }
    IOSimpleLockUnlock(pendingLock);

    if (!found)
        return;

    vm_map_t map = orgGetTaskMap(task);
    proc_t targetProc = orgGetBsdtaskInfo(task);
    onProcLoaded(targetProc, map, isBlueTool);
}


#pragma mark - Patches on start/stop

static void pluginStart() {
    SYSLOG(MODULE_SHORT, "start");
    // There is no point in running on pre-Monterey
    if (getKernelVersion() < KernelVersion::Monterey)
        return;

    lilu.onPatcherLoadForce([](void *, KernelPatcher &patcher) {
        if (getKernelVersion() >= KernelVersion::Sonoma) {
            shouldPatchBoardId = checkKernelArgument("-btlfxboardid");
        } else {
            auto boardId = BaseDeviceInfo::get().boardIdentifier;
            auto boardIdSize = strlen(boardId) + 1;
            shouldPatchBoardId = boardIdSize == kBoardIdSize || boardIdSize == kBoardIdSizeLegacy;
            if (shouldPatchBoardId)
                for (size_t i = 0; i < arrsize(boardIdsWithUSBBluetooth); i++)
                    if (strcmp(boardIdsWithUSBBluetooth[i], boardId) == 0) {
                        shouldPatchBoardId = false;
                        break;
                    }
        }
        if ((getKernelVersion() == KernelVersion::Monterey && getKernelMinorVersion() >= 5) || getKernelVersion() > KernelVersion::Monterey)
            shouldPatchAddress = checkKernelArgument("-btlfxallowanyaddr");
        if (getKernelVersion() <= KernelVersion::Sonoma)
            shouldPatchNvramCheck = checkKernelArgument("-btlfxnvramcheck");
        shouldPatchA2DPCheck = checkKernelArgument("-btlfxa2dpcheck");
        if (shouldPatchA2DPCheck)
            SYSLOG(MODULE_SHORT, "[a2dpcheck] bluetoothd Read Clock workaround enabled (fast-connect A2DP bypass)");

        orgGetMapMin = reinterpret_cast<t_getMapMin>(patcher.solveSymbol(KernelPatcher::KernelID, "_get_map_min"));
        orgGetTaskMap = reinterpret_cast<t_getTaskMap>(patcher.solveSymbol(KernelPatcher::KernelID, "_get_task_map"));
        orgGetBsdtaskInfo = reinterpret_cast<t_getBsdtaskInfo>(patcher.solveSymbol(KernelPatcher::KernelID, "_get_bsdtask_info"));
        orgVmMapReadUser = reinterpret_cast<t_vmMapReadUser>(patcher.solveSymbol(KernelPatcher::KernelID, "_vm_map_read_user"));
        orgVmMapWriteUser = reinterpret_cast<t_vmMapWriteUser>(patcher.solveSymbol(KernelPatcher::KernelID, "_vm_map_write_user"));
        if (patcher.getError() != KernelPatcher::Error::NoError) {
            SYSLOG(MODULE_SHORT, "failed to resolve VM user symbols");
            patcher.clearError();
        }
        vmSymsReady = orgGetMapMin && orgGetTaskMap && orgGetBsdtaskInfo && orgVmMapReadUser && orgVmMapWriteUser;

        orgVmMapSwitchProtect = reinterpret_cast<t_vmMapSwitchProtect>(patcher.solveSymbol(KernelPatcher::KernelID, "_vm_map_switch_protect"));
        if (patcher.getError() != KernelPatcher::Error::NoError)
            patcher.clearError();
        orgCsprocDisableEnforcement = reinterpret_cast<t_csprocDisableEnforcement>(patcher.solveSymbol(KernelPatcher::KernelID, "_csproc_disable_enforcement"));
        if (patcher.getError() != KernelPatcher::Error::NoError)
            patcher.clearError();

        // Lilu disables its built-in UserPatcher on macOS 11+ (isUserDisabled = true),
        // so register our own KAUTH_SCOPE_FILEOP exec listener + task_set_main_thread_qos hook.
        if (vmSymsReady) {
            pendingLock = IOSimpleLockAlloc();
            if (pendingLock) {
                KernelPatcher::RouteRequest qosRoute {"_task_set_main_thread_qos", taskSetMainThreadQos, orgTaskSetMainThreadQos};
                if (!patcher.routeMultipleLong(KernelPatcher::KernelID, &qosRoute, 1, 0, 0, true, false)) {
                    SYSLOG(MODULE_SHORT, "failed to hook _task_set_main_thread_qos");
                    patcher.clearError();
                } else {
                    kauthListener = kauth_listen_scope(KAUTH_SCOPE_FILEOP, execListener, &kauthCookie);
                    if (!kauthListener)
                        SYSLOG(MODULE_SHORT, "failed to register kauth exec listener");
                }
            }
        }
    });
}

// Boot args.
static const char *bootargOff[] {
    "-btlfxoff"
};
static const char *bootargDebug[] {
    "-btlfxdbg"
};
static const char *bootargBeta[] {
    "-btlfxbeta"
};

// Plugin configuration.
PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME),
    parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal | LiluAPI::AllowInstallerRecovery | LiluAPI::AllowSafeMode,
    bootargOff,
    arrsize(bootargOff),
    bootargDebug,
    arrsize(bootargDebug),
    bootargBeta,
    arrsize(bootargBeta),
    KernelVersion::Monterey,
    KernelVersion::Tahoe,
    pluginStart
};
