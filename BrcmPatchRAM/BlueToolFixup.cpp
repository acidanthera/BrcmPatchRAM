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
#include <IOKit/IOLib.h>
#include <sys/proc.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/OSAtomic.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <IOKit/IOLocks.h>

#include "HfpScoRx.hpp"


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

// The HFP counters are published on this service (not on IOResources or any other object).
static IOService *gSelf = nullptr;
static void publishRxStats();
static void capsPublishNow();

bool BlueToolFixup::start(IOService *provider) {
    if (!IOService::start(provider)) {
        SYSLOG("init", "failed to start the parent");
        return false;
    }
    setProperty("VersionInfo", kextVersion);
    gSelf = this;
    publishRxStats();                               // both only with -btlfxcaps
    capsPublishNow();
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
#pragma mark - HFP wideband / AAC-ELD patches

// bluetoothd treats every USB controller handled via BlueToolFixup as chipset 0
// ("THIRD_PARTY_DONGLE"). The HFP codec offer is gated on the chipset ID:
//   - WBS (mSBC) support check:    chipset 0 -> no mSBC   (localCodec 1, CVSD only)
//   - UWBS (AAC-ELD HFP) check:    chipset 0 -> no AAC-ELD
// and the Broadcom mSBC path needs two VSCs bluetoothd only sends to known chipsets.
// bm3_usb picks USB alt 4 for transparent SCO (airMode 3); AAC-ELD runs on alt 1 instead
// (see -btlfxuwbs below and the kernel part, HfpScoRx).
//
// Boot arguments (see BlueToolFixup-HFP.md). Without one of them nothing of this is active.
//   -btlfxuwbs        AAC-ELD: UWBS check, alt 1 for transparent SCO, kernel RX rebuild
//   -btlfxwbs         mSBC by the standard command: WBS check, the kernel turns bluetoothd's
//                     Setup Synchronous Connection into Enhanced Setup with the mSBC codec
//   -btlfxwbsnative   mSBC by the Broadcom VSCs: WBS check + VSC allow (Broadcom only)
//   -btlfxuwbsauto       AAC-ELD and mSBC (-btlfxwbs), SCO alt chosen by the negotiated codec
//   -btlfxuwbsautonative AAC-ELD and mSBC (-btlfxwbsnative), SCO alt chosen by the negotiated codec
//   -btlfxcaps        read-only: the controller's answers to bluetoothd's startup queries and the
//                     HFP counters in ioreg
//   -btlfxnopace      with a mode: no SCO pacing, queue or realign (the AAC-ELD alt 1
//                     rebuild and the mSBC command substitution still run)
// (-btlfxuwbs together with -btlfxwbs or -btlfxwbsnative is the same as the auto mode.)
//
// Patterns were derived from macOS Tahoe 26.7.2 (25G332) x86_64 bluetoothd and verified
// on Sequoia 15.8.1 (24H32); Ventura 13.7.8 (22H730) has its own set below. Controller
// struct and vtable offsets are masked (chipset field: 0x334 on 25G332, 0x2f8 on 24H32;
// vtable slot 0x1b8 vs 0x1a0).

// -btlfxuwbs: UWBS (AAC-ELD HFP) chipset check -> always true.
// Function start: push rbp; mov rbp,rsp; push r14; push rbx; sub rsp,0x20;
//                 call <ctrl>; mov r14d,[rax+0x334]; call <cfg>; mov rcx,[rax]; mov rdi,rax; call [rcx+0x1b8]
// NOTE: Lilu's findPattern compares (data & mask) with the pattern byte as is, so every
// masked-out byte of an *Original pattern must be 0x00 (checked by static_assert below).
static constexpr uint8_t kHfpUwbsCheckOriginal[] =
{
    0x55, 0x48, 0x89, 0xE5, 0x41, 0x56, 0x53, 0x48, 0x83, 0xEC, 0x20,
    0xE8, 0x00, 0x00, 0x00, 0x00,
    0x44, 0x8B, 0xB0, 0x00, 0x00, 0x00, 0x00,       // mov r14d, [rax+<struct off>] (masked)
    0xE8, 0x00, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0x08, 0x48, 0x89, 0xC7, 0xFF, 0x91, 0x00, 0x00, 0x00, 0x00 // call [rcx+<vtable off>] (masked)
};

static constexpr uint8_t kHfpUwbsCheckMask[] =
{
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0xFF, 0x00, 0x00, 0xFF, 0xFF,
    0xFF, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0xFF, 0xFF
};

// -btlfxwbs, -btlfxwbsnative: WBS (mSBC) chipset check -> always true.
// NOTE: macOS has no host-side mSBC encoder for HFP; mSBC is encoded by the controller.
// -btlfxwbsnative also allows the two Broadcom VSCs (kHfpVscAllow* below), verified on DW1820A
// (BCM4350C5, 0A5C:6412), Sequoia 15.8.1 + AirPods 2 (A2031). -btlfxwbs leaves the VSCs
// alone and asks the controller for mSBC with the standard Enhanced Setup Synchronous
// Connection instead (kernel part, escoBuild), verified on MT7925.
// Function start: push rbp; mov rbp,rsp; call <ctrl>; mov ecx,[rax+0x334]; lea eax,[rcx-1];
//                 cmp eax,0x7ce; ja +0x10; mov al,1; cmp ecx,10
static constexpr uint8_t kHfpWbsCheckOriginal[] =
{
    0x55, 0x48, 0x89, 0xE5,
    0xE8, 0x00, 0x00, 0x00, 0x00,
    0x8B, 0x88, 0x00, 0x00, 0x00, 0x00,             // mov ecx, [rax+<struct off>] (masked)
    0x8D, 0x41, 0xFF, 0x3D, 0xCE, 0x07, 0x00, 0x00,
    0x77, 0x10, 0xB0, 0x01, 0x83, 0xF9, 0x0A
};

static constexpr uint8_t kHfpWbsCheckMask[] =
{
    0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0x00, 0x00, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
};

// mov al, 1; ret; nop
static constexpr uint8_t kHfpReturnTruePatched[] = { 0xB0, 0x01, 0xC3, 0x90 };

// -btlfxwbsnative: VSC support query, tail of isVSCSupported(this, vscId):
//   mov al, [rbx + r12 + 0xa8]   ; per-controller "VSC supported" table
//   <stack protector check>
// For THIRD_PARTY_DONGLE the table is empty, so BD_VSC_WRITE_PCM_PARAM (id 1) and
// BD_VSC_ENA_WBS (id 8) are never sent ("VSC ..., not supported"). Patched tail returns
// true for these two ids (r14d = vscId on every path), everything else is unchanged.
// The stack protector compare is dropped (it is only a canary check).
// Same layout and ids on Tahoe 26.7.2 (25G332) and Sequoia 15.8.1 (24H32).
static constexpr uint8_t kHfpVscAllowOriginal[] =
{
    0x42, 0x8A, 0x84, 0x23, 0xA8, 0x00, 0x00, 0x00, // mov al, [rbx+r12+0xa8]
    0x48, 0x8B, 0x0D, 0x00, 0x00, 0x00, 0x00,       // mov rcx, [rip+__stack_chk_guard]
    0x48, 0x8B, 0x09,                               // mov rcx, [rcx]
    0x48, 0x3B, 0x4D, 0xD8,                         // cmp rcx, [rbp-0x28]
    0x75, 0x00                                      // jne __stack_chk_fail
};

static constexpr uint8_t kHfpVscAllowMask[] =
{
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0x00
};

static constexpr uint8_t kHfpVscAllowPatched[] =
{
    0x42, 0x8A, 0x84, 0x23, 0xA8, 0x00, 0x00, 0x00, // mov al, [rbx+r12+0xa8]
    0x41, 0x83, 0xFE, 0x01,                         // cmp r14d, 1   (BD_VSC_WRITE_PCM_PARAM)
    0x74, 0x06,                                     // je  set
    0x41, 0x83, 0xFE, 0x08,                         // cmp r14d, 8   (BD_VSC_ENA_WBS)
    0x75, 0x02,                                     // jne done
    0xB0, 0x01,                                     // set: mov al, 1
    0x90, 0x90                                      // done:
};

// bm3_usb SCO alt setting: alt = (airMode == 3) * 2 + 2, airMode 2 (CVSD) -> alt 2, 3 (transparent) -> alt 4.
// (airMode is zero-extended by the only caller and validated to be 2 or 3 just above)
static constexpr uint8_t kHfpScoAltOriginal[] =
{
    0x45, 0x31, 0xFF,                   // xor  r15d, r15d
    0x80, 0xFA, 0x03,                   // cmp  dl, 3
    0x41, 0x0F, 0x94, 0xC7,             // sete r15b
    0x48, 0x8B, 0x06,                   // mov  rax, [rsi]
    0x42, 0x8D, 0x34, 0x7D, 0x02, 0x00, 0x00, 0x00, // lea esi, [r15*2+2]
    0x48, 0x89, 0xDF,                   // mov  rdi, rbx
    0xFF, 0x90, 0xB0, 0x00, 0x00, 0x00  // call [rax+0xb0]  (SetAlternateInterface)
};

// -btlfxuwbs (part 2, not in the auto modes): airMode 2 (CVSD) -> alt 2, airMode 3 (transparent) -> alt 1 (was 4).
// For controllers without alt 6 (most Broadcom, CSR, many Realtek), like Linux btusb since 5.11
// ("Always fallback to alt 1 for WBS"). On alt 1 (MPS 9) the stock packing sends 15*(9-1) = 120 bytes
// per 15 ms = 8000 B/s, exactly one 60-byte transparent packet per 7.5 ms. The controller delivers
// 24-byte SCO packets on the way in; the kernel part below (HfpScoRx) rebuilds 60-byte packets.
// Only "lea esi,[r15*2+2]" changes:
//   mov esi, 2; sub esi, r15d   => alt = 2 - (airMode == 3)
static constexpr uint8_t kHfpScoAlt1Patched[] =
{
    0x45, 0x31, 0xFF,                   // xor  r15d, r15d
    0x80, 0xFA, 0x03,                   // cmp  dl, 3
    0x41, 0x0F, 0x94, 0xC7,             // sete r15b
    0x48, 0x8B, 0x06,                   // mov  rax, [rsi]
    0xBE, 0x02, 0x00, 0x00, 0x00,       // mov  esi, 2
    0x44, 0x29, 0xFE                    // sub  esi, r15d
};

// Ventura 13.7.8 (22H730) compiles the same four functions differently; separate patterns,
// same patched behaviour. Each matches exactly once on 22H730 and nowhere on Sequoia/Tahoe.
// UWBS check: mov ebx,[rax+<off>] instead of mov r14d (chipset field 0x280, vtable 0x130).
static constexpr uint8_t kHfpUwbsCheck13Original[] =
{
    0x55, 0x48, 0x89, 0xE5, 0x41, 0x56, 0x53, 0x48, 0x83, 0xEC, 0x20,
    0xE8, 0x00, 0x00, 0x00, 0x00,
    0x8B, 0x98, 0x00, 0x00, 0x00, 0x00,             // mov ebx, [rax+<struct off>] (masked)
    0xE8, 0x00, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0x08, 0x48, 0x89, 0xC7, 0xFF, 0x91, 0x00, 0x00, 0x00, 0x00
};
static constexpr uint8_t kHfpUwbsCheck13Mask[] =
{
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0x00, 0x00, 0xFF, 0xFF,
    0xFF, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0xFF, 0xFF
};
// WBS check: different chipset ranges after the first compare (ja +0x14; add ecx,-2; mov al,1).
static constexpr uint8_t kHfpWbsCheck13Original[] =
{
    0x55, 0x48, 0x89, 0xE5,
    0xE8, 0x00, 0x00, 0x00, 0x00,
    0x8B, 0x88, 0x00, 0x00, 0x00, 0x00,             // mov ecx, [rax+<struct off>] (masked)
    0x8D, 0x41, 0xFF, 0x3D, 0xCE, 0x07, 0x00, 0x00,
    0x77, 0x14, 0x83, 0xC1, 0xFE, 0xB0, 0x01
};
static constexpr uint8_t kHfpWbsCheck13Mask[] =
{
    0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0x00, 0x00, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
};
// VSC support tail: cmp byte [r14+rbx+0xa8],0; setne al; vscId in r12d (ids 1 and 8 are
// BD_VSC_WRITE_PCM_PARAM and BD_VSC_ENA_WBS on 22H730 too). No jump lands inside.
static constexpr uint8_t kHfpVscAllow13Original[] =
{
    0x41, 0x80, 0xBC, 0x1E, 0xA8, 0x00, 0x00, 0x00, 0x00, // cmp byte [r14+rbx+0xa8], 0
    0x0F, 0x95, 0xC0,                               // setne al
    0x48, 0x8B, 0x0D, 0x00, 0x00, 0x00, 0x00,       // mov rcx, [rip+__stack_chk_guard]
    0x48, 0x8B, 0x09,                               // mov rcx, [rcx]
    0x48, 0x3B, 0x4D, 0xD8,                         // cmp rcx, [rbp-0x28]
    0x75, 0x00                                      // jne __stack_chk_fail
};
static constexpr uint8_t kHfpVscAllow13Mask[] =
{
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0x00
};
static constexpr uint8_t kHfpVscAllow13Patched[] =
{
    0x41, 0x80, 0xBC, 0x1E, 0xA8, 0x00, 0x00, 0x00, 0x00, // cmp byte [r14+rbx+0xa8], 0
    0x0F, 0x95, 0xC0,                               // setne al
    0x41, 0x83, 0xFC, 0x01,                         // cmp r12d, 1
    0x74, 0x06,                                     // je  set
    0x41, 0x83, 0xFC, 0x08,                         // cmp r12d, 8
    0x75, 0x02,                                     // jne done
    0xB0, 0x01,                                     // set: mov al, 1
    0x90, 0x90                                      // done:
};
// SCO alt selection: ebx/r12 instead of r15/rsi, esi = ebx*2 + 2 in two instructions.
static constexpr uint8_t kHfpScoAlt13Original[] =
{
    0x31, 0xDB,                         // xor  ebx, ebx
    0x80, 0xFA, 0x03,                   // cmp  dl, 3
    0x0F, 0x94, 0xC3,                   // sete bl
    0x49, 0x8B, 0x04, 0x24,             // mov  rax, [r12]
    0x8D, 0x34, 0x1B,                   // lea  esi, [rbx+rbx]
    0x83, 0xC6, 0x02,                   // add  esi, 2
    0x4C, 0x89, 0xE7                    // mov  rdi, r12   (then call [rax+0xb0])
};
static constexpr uint8_t kHfpScoAlt1v13Patched[] =
{
    0x31, 0xDB, 0x80, 0xFA, 0x03, 0x0F, 0x94, 0xC3,
    0x49, 0x8B, 0x04, 0x24,
    0x6A, 0x02, 0x5E,                   // push 2; pop rsi
    0x29, 0xDE,                         // sub  esi, ebx    (2 or 1)
    0x90
};
static_assert(sizeof(kHfpUwbsCheck13Original) == sizeof(kHfpUwbsCheck13Mask), "uwbs13 mask size");
static_assert(sizeof(kHfpWbsCheck13Original) == sizeof(kHfpWbsCheck13Mask), "wbs13 mask size");
static_assert(sizeof(kHfpVscAllow13Original) == sizeof(kHfpVscAllow13Mask), "vsc13 mask size");
static_assert(sizeof(kHfpVscAllow13Original) == sizeof(kHfpVscAllow13Patched), "vsc13 size");

static bool shouldPatchHfpUwbs = false;            // -btlfxuwbs, -btlfxuwbsauto*: UWBS check, AAC-ELD on alt 1, kernel RX
static bool shouldPatchHfpWbs = false;             // -btlfxwbs*, -btlfxuwbsauto*: WBS check
static bool shouldPatchHfpVsc = false;             // -btlfxwbsnative, -btlfxuwbsautonative: Broadcom VSC allow
// Set once the kernel parts are in place. The bluetoothd patches that need them are only applied
// then: without the alt 1 rebuild an AAC-ELD call has no microphone, and without the eSCO hooks
// -btlfxwbs gives mSBC noise on MT7925; plain CVSD (the stock behaviour) is better in both cases.
static volatile bool gIsocRouted = false;
static volatile bool gEscoRouted = false;
static volatile bool gAltRouted = false;            // auto modes: alt hooks and +BCS scan in place
static bool gAltAuto = false;                      // -btlfxuwbsauto*: alt by the negotiated codec, see altScanOut
// Kernel pacing/realign/queue of bluetoothd's SCO isochronous streams (all alt settings),
// on with every HFP mode unless -btlfxnopace. Without a mode the isochronous hook is not installed
// at all; with -btlfxnopace only when the AAC-ELD alt 1 rebuild needs it.
static bool gPaceOn = false;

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

static mach_vm_address_t orig_cs_validate {};


#pragma mark - Kernel patching code

static inline void searchAndPatch(const void *haystack, size_t haystackSize, const char *path, const void *needle, size_t findSize, const void *patch, size_t replaceSize) {
    if (KernelPatcher::findAndReplace(const_cast<void *>(haystack), haystackSize, needle, findSize, patch, replaceSize))
        DBGLOG(MODULE_SHORT, "found string to patch at %s!", path);
}

template <size_t findSize, size_t replaceSize, typename T>
static inline void searchAndPatch(const void *haystack, size_t haystackSize, const char *path, const T (&needle)[findSize], const T (&patch)[replaceSize]) {
    searchAndPatch(haystack, haystackSize, path, needle, findSize * sizeof(T), patch, replaceSize * sizeof(T));
}

static inline void searchAndPatchWithMask(const void *haystack, size_t haystackSize, const char *path, const void *needle, size_t findSize, const void *findMask, size_t findMaskSize, const void *patch, size_t replaceSize, const void *patchMask, size_t replaceMaskSize) {
    if (KernelPatcher::findAndReplaceWithMask(const_cast<void *>(haystack), haystackSize, needle, findSize, findMask, findMaskSize, patch, replaceSize, patchMask, replaceMaskSize))
        DBGLOG(MODULE_SHORT, "found string to patch at %s!", path);
}

template <size_t findSize, size_t findMaskSize, size_t replaceSize, size_t replaceMaskSize, typename T>
static inline void searchAndPatchWithMask(const void *haystack, size_t haystackSize, const char *path, const T (&needle)[findSize], const T (&findMask)[findMaskSize], const T (&patch)[replaceSize], const T (&patchMask)[replaceMaskSize]) {
    searchAndPatchWithMask(haystack, haystackSize, path, needle, findSize * sizeof(T), findMask, findMaskSize * sizeof(T), patch, replaceSize * sizeof(T), patchMask, replaceMaskSize * sizeof(T));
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

// Lilu compares (data & mask) with the pattern byte as is: masked-out bytes must be 0.
template <size_t N>
static constexpr bool hfpMaskedBytesZero(const uint8_t (&find)[N], const uint8_t (&mask)[N]) {
    for (size_t i = 0; i < N; i++)
        if ((find[i] & ~mask[i]) != 0)
            return false;
    return true;
}
static_assert(hfpMaskedBytesZero(kHfpUwbsCheckOriginal, kHfpUwbsCheckMask), "uwbs: masked bytes must be 0");
static_assert(hfpMaskedBytesZero(kHfpWbsCheckOriginal, kHfpWbsCheckMask), "wbs: masked bytes must be 0");
static_assert(hfpMaskedBytesZero(kHfpVscAllowOriginal, kHfpVscAllowMask), "wbs_vsc: masked bytes must be 0");
static_assert(hfpMaskedBytesZero(kHfpUwbsCheck13Original, kHfpUwbsCheck13Mask), "uwbs13: masked bytes must be 0");
static_assert(hfpMaskedBytesZero(kHfpWbsCheck13Original, kHfpWbsCheck13Mask), "wbs13: masked bytes must be 0");
static_assert(hfpMaskedBytesZero(kHfpVscAllow13Original, kHfpVscAllow13Mask), "vsc13: masked bytes must be 0");

// Reports a successful patch to the system log once per patch name, so it can be checked in
// release builds:  log show --last boot --predicate 'eventMessage CONTAINS "btlfx"'
static void searchAndPatchHfp(const void *haystack, size_t haystackSize, const char *name, bool &reported,
                              const void *needle, size_t findSize, const void *findMask,
                              const void *patch, size_t replaceSize) {
    if (KernelPatcher::findAndReplaceWithMask(const_cast<void *>(haystack), haystackSize, needle, findSize,
                                              findMask, findMask ? findSize : 0, patch, replaceSize, nullptr, 0)) {
        if (!reported) {
            reported = true;
            SYSLOG(MODULE_SHORT, "hfp: applied %s patch to bluetoothd", name);
        }
    }
}

#define HFP_PATCH(name, find, mask, repl) do { \
    static bool reported_##name = false; \
    searchAndPatchHfp(data, PAGE_SIZE, #name, reported_##name, find, sizeof(find), mask, repl, sizeof(repl)); \
} while (0)

static void applyHfpPatches(const void *data) {
    // Each pattern only on the macOS line it was made for (Lilu replaces every match on a page):
    // the _13 set on Ventura and older (also matched on Monterey), the other set on Sonoma and
    // newer (made on Sequoia 15.8.1 and Tahoe 26.7.2).
    bool v13 = getKernelVersion() < KernelVersion::Sonoma;
    // auto modes put AAC-ELD on alt 1 from the kernel (no alt 1 patch), so they need the alt hooks too
    bool uwbsReady = gIsocRouted && (!gAltAuto || gAltRouted);
    if (shouldPatchHfpUwbs && uwbsReady) {
        if (v13) {
            HFP_PATCH(uwbs_13, kHfpUwbsCheck13Original, kHfpUwbsCheck13Mask, kHfpReturnTruePatched);
            if (!gAltAuto)
                HFP_PATCH(alt1_13, kHfpScoAlt13Original, nullptr, kHfpScoAlt1v13Patched);
        } else {
            HFP_PATCH(uwbs, kHfpUwbsCheckOriginal, kHfpUwbsCheckMask, kHfpReturnTruePatched);
            if (!gAltAuto)
                HFP_PATCH(alt1, kHfpScoAltOriginal, nullptr, kHfpScoAlt1Patched);
        }
    }
    if (shouldPatchHfpWbs && (shouldPatchHfpVsc || gEscoRouted)) {   // native: the Broadcom commands need no hook
        if (v13)
            HFP_PATCH(wbs_13, kHfpWbsCheck13Original, kHfpWbsCheck13Mask, kHfpReturnTruePatched);
        else
            HFP_PATCH(wbs, kHfpWbsCheckOriginal, kHfpWbsCheckMask, kHfpReturnTruePatched);
    }
    if (shouldPatchHfpVsc) {
        if (v13)
            HFP_PATCH(wbs_vsc_13, kHfpVscAllow13Original, kHfpVscAllow13Mask, kHfpVscAllow13Patched);
        else
            HFP_PATCH(wbs_vsc, kHfpVscAllowOriginal, kHfpVscAllowMask, kHfpVscAllowPatched);
    }
}

#undef HFP_PATCH

#pragma mark - Patched functions

static void patched_cs_validate_page(vnode_t vp, memory_object_t pager, memory_object_offset_t page_offset, const void *data, int *validated_p, int *tainted_p, int *nx_p) {
    char path[PATH_MAX];
    int pathlen = PATH_MAX;
    FunctionCast(patched_cs_validate_page, orig_cs_validate)(vp, pager, page_offset, data, validated_p, tainted_p, nx_p);
    static constexpr size_t dirLength = sizeof("/usr/sbin/")-1;
    if (vn_getpath(vp, path, &pathlen) == 0 && UNLIKELY(strncmp(path, "/usr/sbin/", dirLength) == 0)) {
        if (strcmp(path + dirLength, "BlueTool") == 0) {
            searchAndPatch(data, PAGE_SIZE, path, kSkipUpdateFilePathOriginal, kSkipUpdateFilePathPatched);
            if (shouldPatchBoardId)
                searchAndPatch(data, PAGE_SIZE, path, boardIdsWithUSBBluetooth[0], kBoardIdSize, BaseDeviceInfo::get().boardIdentifier, kBoardIdSize);
        }
        else if (strcmp(path + dirLength, "bluetoothd") == 0) {
            searchAndPatch(data, PAGE_SIZE, path, kVendorCheckOriginal, kVendorCheckPatched);
            searchAndPatch(data, PAGE_SIZE, path, kBadChipsetCheckOriginal, kBadChipsetCheckPatched);
            if (getKernelVersion() >= KernelVersion::Ventura && getKernelVersion() < KernelVersion::Sequoia)
                searchAndPatch(data, PAGE_SIZE, path, kBadChipsetCheckOriginal13_3, kBadChipsetCheckPatched13_3);
            if (getKernelVersion() >= KernelVersion::Sequoia)
                searchAndPatch(data, PAGE_SIZE, path, kBadChipsetCheckOriginal15_4, kBadChipsetCheckPatched15_4);
            if (shouldPatchNvramCheck)
                searchAndPatchWithMask(data, PAGE_SIZE, path, kSkipInternalControllerNVRAMCheck13_3, sizeof(kSkipInternalControllerNVRAMCheck13_3), kSkipInternalControllerNVRAMCheckMask13_3, sizeof(kSkipInternalControllerNVRAMCheckMask13_3), kSkipInternalControllerNVRAMCheckPatched13_3, sizeof(kSkipInternalControllerNVRAMCheckPatched13_3), nullptr, 0);
            if (shouldPatchBoardId)
                searchAndPatch(data, PAGE_SIZE, path, boardIdsWithUSBBluetooth[0], kBoardIdSize, BaseDeviceInfo::get().boardIdentifier, kBoardIdSize);
            if (shouldPatchAddress)
                searchAndPatchWithMask(data, PAGE_SIZE, path, kSkipAddressCheckOriginal, kSkipAddressCheckMask, kSkipAddressCheckPatched, kSkipAddressCheckMask);
            if (shouldPatchA2DPCheck) {
                bool patched = false;
                
                // macOS 14.x/15.x/26.x (Sonoma/Sequoia/Tahoe) pattern
                if (getKernelVersion() >= KernelVersion::Sonoma) {
                    patched |= searchAndPatchNamedWithMask(data, PAGE_SIZE, path, "fast-connect A2DP BT-clock gate (macOS 14+)", kFastConnectA2DPGateOriginal14_0, kFastConnectA2DPGateMask14_0, kFastConnectA2DPGatePatched14_0, kFastConnectA2DPGateMask14_0);
                }
                // macOS 12.x/13.x (Monterey/Ventura) pattern
                else if (getKernelVersion() >= KernelVersion::Monterey) {
                    patched |= searchAndPatchNamedWithMask(data, PAGE_SIZE, path, "fast-connect A2DP BT-clock gate (macOS 12/13)", kFastConnectA2DPGateOriginal12_0, kFastConnectA2DPGateMask12_0, kFastConnectA2DPGatePatched12_0, kFastConnectA2DPGateMask12_0);
                }

                if (!patched && !loggedA2DPCheckMiss) {
                    loggedA2DPCheckMiss = true;
                    SYSLOG(MODULE_SHORT, "[a2dpcheck] enabled for bluetoothd, but no known FastConnect Gate pattern was seen yet");
                }
            }
            applyHfpPatches(data);
        }
    }
}


#pragma mark - HFP: SCO isochronous hook (alt 1 rebuild for AAC-ELD, pacing for all SCO)

// IOUSBHostFamily isochronous frame list entry and completion (IOUSBHostIOSource.h).
// Declared locally so BlueToolFixup does not need to link against IOUSBHostFamily.
struct BtlfxIsocFrame {
    IOReturn status;
    uint32_t requestCount;
    uint32_t completeCount;
    uint32_t reserved;
    uint64_t timeStamp;
} __attribute__((packed));
static_assert(sizeof(BtlfxIsocFrame) == 24, "IOUSBHostIsochronousFrame layout");

typedef void (*BtlfxIsocAction)(void *owner, void *parameter, IOReturn status, BtlfxIsocFrame *frameList);
struct BtlfxIsocCompletion {
    void *owner;
    BtlfxIsocAction action;
    void *parameter;
};

// IOReturn IOUSBHostPipe::io(IOMemoryDescriptor*, IOUSBHostIsochronousFrame*, uint32_t, uint64_t,
//                            IOUSBHostIsochronousCompletion*)
static const char *kIsocIoSymbol =
    "__ZN13IOUSBHostPipe2ioEP18IOMemoryDescriptorP25IOUSBHostIsochronousFramejyP30IOUSBHostIsochronousCompletion";

static const char *kUsbHostFamilyPath[] {
    "/System/Library/Extensions/IOUSBHostFamily.kext/Contents/MacOS/IOUSBHostFamily"
};
static KernelPatcher::KextInfo kUsbHostFamily {
    "com.apple.iokit.IOUSBHostFamily", kUsbHostFamilyPath, arrsize(kUsbHostFamilyPath),
    {true, true}, {}, KernelPatcher::KextInfo::Unloaded
};

static constexpr uint32_t kAlt1Mps = 9;             // USB Bluetooth SCO alt 1 max packet size
// Other SCO alt settings bm3 uses with 15-frame requests: alt 2 (17), alt 3 (25), alt 4 (33,
// controller mSBC: 16 kHz PCM in 99-byte HCI packets), alt 5 (49).
static bool isPacedScoMps(uint32_t mps) {
    return mps == 17 || mps == 25 || mps == 33 || mps == 49;
}
static constexpr uint32_t kMaxRxFrames = 128;
static constexpr uint32_t kCandidateMissLimit = 400; // ~6 s of 15-frame reads without a lock

static mach_vm_address_t orgIsocIo {};
static HfpScoRxReassembler gRx;
static void * volatile gRxPipe = nullptr;           // the one pipe gRx belongs to
static uint32_t gCandidateMiss = 0;

// Counters, published with -btlfxcaps: ioreg -l -w0 | grep -A12 BlueToolFixupHfpRx
static volatile SInt32 gStatIoSeenIn, gStatIoSeenOther, gStatIoWrapped, gStatRxXfers, gStatRxRewritten,
    gStatRxPassthrough, gStatRxErrors, gStatRxNotSco, gStatTxLate, gStatRxLate,
    gStatTxSubmitLate, gStatRxSubmitLate, gStatTxEarlyShift, gStatRxEarlyShift,
    gStatTxRealign, gStatTxRealignFail;

// Keeps an alt 1 stream in phase with the bus. bm3_usb schedules every request exactly 15
// frames after the previous one and never looks at the current frame number. Once a stream
// starts a frame or two late (busy system, e.g. a FaceTime call), the first frames of EVERY
// later request come back kIOReturnIsoTooOld: 2 of 15 frames lost for the rest of the call
// (garbled audio in the headset, "OI_HCI_Send failed to write SCO data"). Late frames are
// always the leading ones, so all later requests of that pipe are moved back by that many
// frames; the stream then runs a few ms later but complete. One entry per direction.
struct BtlfxPacer {
    void * volatile pipe;
    volatile SInt32 shift;
    volatile uint64_t busFrame;                     // a frame known to be done on the bus ...
    volatile uint64_t busNs;                        // ... and when (0: no estimate yet)
};
static BtlfxPacer gPace[2];                         // [0] IN, [1] OUT
static constexpr SInt32 kMaxPaceShift = 60000;      // frames (ms): sanity bound only
static constexpr SInt32 kMaxSubmitShift = 60000;    // frames (ms): sanity bound only
// Frames between "now" and a new request.
static constexpr uint64_t kSubmitMargin = 6;

// Outgoing bytes lost in late leading frames, still to be re-inserted (see txRealign).
static volatile SInt32 gTxPending = 0;
static constexpr SInt32 kSubmitStep = 15;           // one bm3 request

static BtlfxPacer &pacerFor(void *pipe, bool in) {
    BtlfxPacer &p = gPace[in ? 0 : 1];
    void *cur = p.pipe;
    if (cur != pipe && OSCompareAndSwapPtr(cur, pipe, &p.pipe)) {
        p.shift = 0;                                // new stream (alt setting change makes new pipes)
        p.busNs = 0;
    }
    return p;
}

static uint64_t nowNs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static void pacerComplete(void *pipe, bool in, IOReturn status, BtlfxIsocFrame *frames, uint32_t count,
                          uint64_t start) {
    BtlfxPacer &p = gPace[in ? 0 : 1];
    if (p.pipe != pipe)
        return;
    if (status != kIOReturnSuccess && status != kIOReturnIsoTooOld && status != kIOReturnUnderrun) {
        p.shift = 0;                                // aborted: the stream is over
        p.busNs = 0;
        return;
    }
    // Bus clock estimate for the next submits: the last frame of this request is done now.
    if (start != 0 && count != 0) {
        uint64_t ns = 0;
        if (frames && frames[count - 1].timeStamp != 0)
            absolutetime_to_nanoseconds(frames[count - 1].timeStamp, &ns);
        if (ns == 0)
            ns = nowNs();
        p.busFrame = start + count - 1;
        p.busNs = ns;
    }
    uint32_t late = 0;
    while (frames && late < count && frames[late].status == kIOReturnIsoTooOld)
        late++;
    if (late == 0)
        return;
    OSAddAtomic((SInt32)late, in ? &gStatRxLate : &gStatTxLate);
    if (!in && frames) {
        SInt32 lost = 0;
        for (uint32_t i = 0; i < late; i++)
            lost += (SInt32)frames[i].requestCount;
        OSAddAtomic(lost, &gTxPending);
    }
    // Requests already queued keep their frame numbers; they finish before the moved ones
    // start, so shifting by the late count never overlaps. Cap it so a stuck stream can't
    // run away.
    SInt32 cur = p.shift;
    if (cur >= kMaxPaceShift)
        return;                                     // already moved further by a rejected submit
    SInt32 next = cur + (SInt32)late;
    p.shift = next > kMaxPaceShift ? kMaxPaceShift : next;
}

// A stall in bluetoothd (FaceTime, a busy system: ~100 ms without new requests) leaves its
// next request scheduled in the past, and io() rejects the whole request with
// kIOReturnIsoTooOld before anything is sent ("USB WriteIsochPipeAsync failed -- returned
// kIOReturnIsoTooOld ... retry still returned"). bluetoothd then drops that request. On alt 1
// HCI SCO packets span requests, so a dropped OUT request leaves a partial packet behind and
// the controller reads every later packet from the wrong offset: broken headset audio for
// the rest of the SCO session. Instead the request (and every later one of that pipe) is moved
// forward in steps of one request until io() accepts it, so the byte stream stays whole.
typedef IOReturn (*BtlfxIsocIoFn)(void *, IOMemoryDescriptor *, BtlfxIsocFrame *, uint32_t, uint64_t,
                                  BtlfxIsocCompletion *);
//
// A request that is only a little late is worse: io() accepts it and the bus drops its leading
// frames (kIOReturnIsoTooOld per frame). On alt 1 every frame carries 9 bytes of the outgoing
// byte stream, and the controller cuts that stream into 60-byte air packets by counting bytes,
// so losing 9 or 18 bytes shifts every later AAC-ELD frame against the air packets until the
// SCO link is closed (DW1820A: headset audio broken, mic fine; 9/18-byte gaps in the USB
// capture exactly when it breaks). So before submitting, the bus frame is estimated from the
// last completion and a request that would start less than kSubmitMargin frames ahead is moved
// forward whole. Nothing is dropped; the stream only runs that much later.
static IOReturn submitPaced(BtlfxIsocIoFn org, void *pipe, bool in, IOMemoryDescriptor *buffer,
                            BtlfxIsocFrame *frames, uint32_t count, uint64_t firstFrameNumber,
                            BtlfxIsocCompletion *completion, uint64_t *usedFrame) {
    if (usedFrame)
        *usedFrame = 0;
    if (firstFrameNumber == 0 || !gPaceOn)
        return org(pipe, buffer, frames, count, firstFrameNumber, completion);
    BtlfxPacer &p = pacerFor(pipe, in);
    uint64_t busNs = p.busNs, busFrame = p.busFrame;
    if (busNs != 0) {
        uint64_t now = nowNs();
        uint64_t est = busFrame + (now > busNs ? (now - busNs) / 1000000ULL : 0);
        uint64_t start = firstFrameNumber + (uint64_t)p.shift;
        if (start < est + kSubmitMargin && est + kSubmitMargin - start < (uint64_t)kMaxSubmitShift) {
            SInt32 need = (SInt32)(est + kSubmitMargin - start);
            if (p.shift + need <= kMaxSubmitShift) {
                p.shift += need;
                OSIncrementAtomic(in ? &gStatRxEarlyShift : &gStatTxEarlyShift);
            }
        }
    }
    uint64_t frame = firstFrameNumber + (uint64_t)p.shift;
    if (usedFrame)
        *usedFrame = frame;
    IOReturn r = org(pipe, buffer, frames, count, frame, completion);
    // at most 40 requests (0.6 s) forward, like the queue: io() is called in bluetoothd's thread
    for (int tries = 0; r == kIOReturnIsoTooOld && tries < 40 && p.shift + kSubmitStep <= kMaxSubmitShift; tries++) {
        p.shift += kSubmitStep;
        OSIncrementAtomic(in ? &gStatRxSubmitLate : &gStatTxSubmitLate);
        frame = firstFrameNumber + (uint64_t)p.shift;
        if (usedFrame)
            *usedFrame = frame;
        r = org(pipe, buffer, frames, count, frame, completion);
    }
    return r;
}

// If leading frames of an outgoing request are dropped anyway (estimate too late, very long
// stall), the bytes they carried are missing from the stream and everything after them sits
// that many bytes early: HCI SCO packets (27 bytes = 3 frames on alt 1) and the 60-byte air
// packets the controller cuts are both off until the SCO link is reopened. txRealign puts
// the same number of filler bytes back in at the next request, so the byte count, and with it
// both alignments, is right again after a short glitch. From then on every outgoing request is
// passed through a small delay line (the carried bytes go out first). The carry never needs to
// exceed 540 bytes (a multiple of both 27 and 60); a longer one sheds 540 bytes at once.
// On alt 2..5 a bm3 request is 15 frames = 5 whole HCI packets (alt 4: 5 x 99 bytes) and the
// controller only parses HCI packets (no host air framing), so one request is the unit there.
static constexpr uint32_t kTxAlignUnit = 540;
static constexpr uint32_t kTxMaxReq = 768;          // alt 5: 15 x 49 = 735
static constexpr uint32_t kTxMaxUnit = kTxMaxReq;
static uint8_t gTxCarry[kTxMaxUnit + 64];
static uint32_t gTxCarryLen = 0;
static void *gTxCarryPipe = nullptr;
static uint8_t gTxWork[3 * kTxMaxUnit + 256];

// Works on the kext's own copy of the request (the kernel queue, txqSubmit), never on bluetoothd's
// buffer: b holds the n bytes of one bm3 request, mps the frame size. Without the queue (its
// allocation failed) lost bytes are not re-inserted. The filler is whole HCI packets with this
// stream's header and silent payload, one per packet the lost frames touched (restores the
// payload count if the controller drops a damaged packet and resyncs on the next header); a
// request without a valid header gets the same byte count of zeros.
static void txRealign(void *pipe, uint8_t *b, uint32_t n, uint32_t mps) {
    if (gTxCarryPipe != pipe) {
        gTxCarryPipe = pipe;                        // new stream: nothing carried over
        gTxCarryLen = 0;
        gTxPending = 0;
        return;
    }
    SInt32 pend = gTxPending;
    if (!b && pend > 0) {
        OSAddAtomic(-pend, &gTxPending);            // no copy to work on: forget the loss
        pend = 0;
    }
    if (!b || (pend <= 0 && gTxCarryLen == 0))
        return;
    if (n == 0 || n > kTxMaxReq) {
        OSIncrementAtomic(&gStatTxRealignFail);
        return;
    }
    uint32_t unit = mps == kAlt1Mps ? kTxAlignUnit : n;
    if (pend > (SInt32)unit)
        pend = (SInt32)unit;
    // This request starts on an HCI packet boundary: build carry + filler + request.
    const uint8_t *req = b;
    uint32_t total = gTxCarryLen;
    memcpy(gTxWork, gTxCarry, total);
    if (pend > 0) {
        if (n >= 3 && req[2] != 0 && req[2] <= 252) {
            uint32_t pkt = 3u + req[2];
            uint32_t cnt = ((uint32_t)pend + pkt - 1) / pkt;
            for (uint32_t i = 0; i < cnt && total + pkt <= sizeof(gTxWork) - n; i++) {
                gTxWork[total] = req[0];
                gTxWork[total + 1] = req[1];
                gTxWork[total + 2] = req[2];
                memset(gTxWork + total + 3, 0, req[2]);
                total += pkt;
            }
        } else if (total + (uint32_t)pend <= sizeof(gTxWork) - n) {
            memset(gTxWork + total, 0, (size_t)pend);  // no valid header: same byte count
            total += (uint32_t)pend;
        }
        OSAddAtomic(-pend, &gTxPending);
        OSIncrementAtomic(&gStatTxRealign);
    }
    memcpy(gTxWork + total, req, n);
    total += n;
    memcpy(b, gTxWork, n);                          // the first n bytes go out now
    uint32_t rest = total - n, from = n;
    while (rest > unit) {                           // shed whole units: both alignments survive
        from += unit;
        rest -= unit;
    }
    memcpy(gTxCarry, gTxWork + from, rest);
    gTxCarryLen = rest;
}

struct BtlfxTxContext {
    BtlfxIsocCompletion original;
    BtlfxIsocCompletion mine;
    void *pipe;
    uint32_t count;
    uint64_t frame;
};

struct BtlfxRxContext {
    BtlfxIsocCompletion original;
    BtlfxIsocCompletion mine;
    IOMemoryDescriptor *buffer;
    void *pipe;
    uint32_t count;
    uint64_t frame;
};

// Outgoing SCO queue state, see "outgoing SCO queue" below. On with every HFP mode once its lock
// and thread call are allocated.
static int gTxQueue = 0;
static constexpr SInt32 kTxqDepth = 3;
static volatile SInt32 gTxqInflight = 0;
static volatile SInt32 gStatTxqItems, gStatTxqEarly, gStatTxqGap, gStatTxqFallback, gStatTxqAbort;

// -btlfxwbs / -btlfxuwbsauto state, see "Enhanced Setup Synchronous Connection" below.
static int gEscoMode = 0;
static volatile uint64_t gEscoArmedNs = 0;          // a substituted command is waiting for its status
static volatile SInt32 gStatEscoSent, gStatEscoRenamed, gStatEscoSkip;
static volatile SInt32 gStatEscoStatus = 0xFF, gStatEscoComplete = 0xFF;   // 0xFF: none seen yet
static volatile bool gEscoPublish = false;
// The controller rejected an Enhanced Setup Synchronous Connection we sent (seen on DW1820A:
// 0x043D listed as supported, every one answered 0x12 Invalid HCI Command Parameters). From then
// on bluetoothd's own 0x0428 goes out unchanged, so its retry still gets a link (CVSD, or mSBC
// through the Broadcom commands where those work). Cleared by a reboot.
// Only answers that say the command or its parameters are not supported count (0x01 Unknown HCI
// Command, 0x11 Unsupported Feature or Parameter Value, 0x12 Invalid HCI Command Parameters).
// Busy answers are left alone: MT7925 answers 0x0A (Max Number of SCO Connections) when a headset
// switch sets up the new link while the old one still exists, and bluetoothd retries. Treating
// that as final once left every later mSBC call silent until a reboot (MT7925 has no other way
// to mSBC).
static int gEscoRejected = 0;
static volatile SInt32 gStatEscoBusy = 0;           // rejections with a busy status (not final)
static volatile SInt32 gStatEscoAirFix = 0;         // Synchronous Connection Complete air mode 5 -> 3
static volatile SInt32 gStatEscoFallback = 0;
static volatile UInt32 gEscoRoutes = 0;             // bit per hook that was routed

// -btlfxuwbsauto* state (see altScanOut)
struct BtlfxAltCodec { uint16_t handle; uint16_t codec; };
static BtlfxAltCodec gAltCodecs[8];
static volatile uint32_t gAltLastCodec = 0;         // last +BCS on any link
static volatile uint32_t gAltScoHandle = 0xFFFF;    // ACL handle of the last SCO setup
static volatile SInt32 gStatAltBcs, gStatAltSwitched, gStatAltKept, gStatAltSetup, gStatAltLastCodec;
static volatile uint32_t gAltSwitchedLast = 0, gAltKeptLast = 0; // handle << 16 | codec at the decision
static volatile SInt32 gStatIsocForeign = 0;        // SCO-shaped isochronous transfers from another process
static volatile SInt32 gStatCtlForeign = 0;         // 0x0428-shaped control requests from another process
static volatile SInt32 gStatAltForeign = 0;         // alt 4 on a Bluetooth-like interface from another process

static bool gCapsOn = false;                        // -btlfxcaps (see "controller capabilities" below)

// Read-only counters for bug reports, only with -btlfxcaps.
static void publishRxStats() {
    IOService *res = gCapsOn ? gSelf : nullptr;
    if (!res)
        return;
    OSDictionary *d = OSDictionary::withCapacity(12);
    if (!d)
        return;
    auto put = [d](const char *key, uint64_t v) {
        OSNumber *n = OSNumber::withNumber(v, 32);
        if (n) { d->setObject(key, n); n->release(); }
    };
    put("IoSeenIn", (uint32_t)gStatIoSeenIn);
    put("IoSeenOther", (uint32_t)gStatIoSeenOther);
    put("IoWrapped", (uint32_t)gStatIoWrapped);
    put("RxTransfers", (uint32_t)gStatRxXfers);
    put("RxRewritten", (uint32_t)gStatRxRewritten);
    put("RxPassthrough", (uint32_t)gStatRxPassthrough);
    put("RxErrors", (uint32_t)gStatRxErrors);
    put("RxNotSco", (uint32_t)gStatRxNotSco);
    put("TxLateFrames", (uint32_t)gStatTxLate);
    put("RxLateFrames", (uint32_t)gStatRxLate);
    put("TxSubmitLate", (uint32_t)gStatTxSubmitLate);
    put("RxSubmitLate", (uint32_t)gStatRxSubmitLate);
    put("TxEarlyShift", (uint32_t)gStatTxEarlyShift);
    put("RxEarlyShift", (uint32_t)gStatRxEarlyShift);
    put("TxRealign", (uint32_t)gStatTxRealign);
    put("TxRealignFail", (uint32_t)gStatTxRealignFail);
    put("TxqOn", (uint32_t)gTxQueue);
    put("TxqItems", (uint32_t)gStatTxqItems);
    put("TxqEarly", (uint32_t)gStatTxqEarly);
    put("TxqGap", (uint32_t)gStatTxqGap);
    put("TxqFallback", (uint32_t)gStatTxqFallback);
    put("TxqAbort", (uint32_t)gStatTxqAbort);
    put("TxqInflight", (uint32_t)gTxqInflight);
    put("EscoMode", (uint32_t)gEscoMode);
    put("EscoSent", (uint32_t)gStatEscoSent);
    put("EscoRenamed", (uint32_t)gStatEscoRenamed);
    put("EscoSkip", (uint32_t)gStatEscoSkip);
    put("EscoStatus", (uint32_t)gStatEscoStatus);
    put("EscoComplete", (uint32_t)gStatEscoComplete);
    put("EscoRejected", (uint32_t)gEscoRejected);
    put("EscoBusy", (uint32_t)gStatEscoBusy);
    put("EscoAirFix", (uint32_t)gStatEscoAirFix);
    put("EscoFallback", (uint32_t)gStatEscoFallback);
    put("EscoRoutes", (uint32_t)gEscoRoutes);
    put("IsocRouted", gIsocRouted);
    put("EscoRouted", gEscoRouted);
    put("AltRouted", gAltRouted);
    put("AltAuto", gAltAuto);
    put("AltBcs", (uint32_t)gStatAltBcs);
    put("AltLastCodec", (uint32_t)gStatAltLastCodec);
    put("AltSetup", (uint32_t)gStatAltSetup);
    put("AltScoHandle", (uint32_t)gAltScoHandle);
    put("AltSwitched", (uint32_t)gStatAltSwitched);
    put("AltKept", (uint32_t)gStatAltKept);
    put("AltSwitchedLast", gAltSwitchedLast);
    put("AltKeptLast", gAltKeptLast);
    put("RxFrameSize", (uint32_t)gRx.frameSize());
    put("IsocForeign", (uint32_t)gStatIsocForeign);
    put("CtlForeign", (uint32_t)gStatCtlForeign);
    put("AltForeign", (uint32_t)gStatAltForeign);
    put("TxCarry", gTxCarryLen);
    put("TxShift", (uint32_t)gPace[1].shift);
    put("RxShift", (uint32_t)gPace[0].shift);
    put("FramesOut", gRx.framesOut);
    put("SyncFound", gRx.syncFound);
    put("SyncLost", gRx.syncLost);
    put("PipeBound", gRxPipe != nullptr);
    put("PaceOn", gPaceOn);
    res->setProperty("BlueToolFixupHfpRx", d);
    d->release();
}

static void releaseRxPipe() {
    gRx.resetAll();
    gCandidateMiss = 0;
    gRxPipe = nullptr;
}

// Runs in the completion of an isochronous IN read on an alt 1 pipe, before the reader sees it.
static void processRx(BtlfxRxContext *c, IOReturn status, BtlfxIsocFrame *frames) {
    if (gRxPipe == nullptr && OSCompareAndSwapPtr(nullptr, c->pipe, &gRxPipe))
        gRx.resetAll();
    if (gRxPipe != c->pipe)
        return;

    if (status != kIOReturnSuccess && status != kIOReturnIsoTooOld && status != kIOReturnUnderrun) {
        // aborted (SCO closed, alt setting changed) or failed: start over with the next stream.
        // kIOReturnIsoTooOld only means some leading frames were late; the rest carry data.
        OSIncrementAtomic(&gStatRxErrors);
        releaseRxPipe();
        return;
    }
    OSIncrementAtomic(&gStatRxXfers);

    uint8_t tmp[64];
    uint32_t offset = 0;
    bool ok = true;
    for (uint32_t i = 0; i < c->count; i++) {
        BtlfxIsocFrame &f = frames[i];
        if (f.status == kIOReturnSuccess || f.status == kIOReturnUnderrun) {
            uint32_t n = f.completeCount < f.requestCount ? f.completeCount : f.requestCount;
            if (n > sizeof(tmp))
                n = sizeof(tmp);
            if (n && ok) {
                if (c->buffer->readBytes(offset, tmp, n) != n)
                    gRx.lose();
                else
                    ok = gRx.push(tmp, n);
            }
        } else {
            gRx.lose();
        }
        offset += f.requestCount;
    }

    if (!ok) {
        // not an HCI SCO stream: leave it alone
        OSIncrementAtomic(&gStatRxNotSco);
        releaseRxPipe();
        return;
    }
    if (!gRx.wasEverSynced()) {
        // Not locked on yet: hand bluetoothd nothing rather than raw pieces. Raw packets
        // followed by rebuilt ones leave bluetoothd's HCI parser mid-packet ("Received SCO
        // data for unknown handle"). Locking takes one or two requests. A pipe that never
        // locks is given back (and passes through untouched) after a while.
        gRx.dropOutput();
        OSIncrementAtomic(&gStatRxPassthrough);
        if (++gCandidateMiss > kCandidateMissLimit) {
            releaseRxPipe();
            return;
        }
        for (uint32_t i = 0; i < c->count; i++) {
            frames[i].completeCount = 0;
            frames[i].status = kIOReturnSuccess;
        }
        return;
    }

    // rewrite: rebuilt 60-byte SCO packets, frame by frame, at most requestCount bytes each
    offset = 0;
    for (uint32_t i = 0; i < c->count; i++) {
        BtlfxIsocFrame &f = frames[i];
        uint32_t cap = f.requestCount < sizeof(tmp) ? f.requestCount : sizeof(tmp);
        uint32_t n = (uint32_t)gRx.pull(tmp, cap);
        if (n)
            c->buffer->writeBytes(offset, tmp, n);
        f.completeCount = n;
        f.status = kIOReturnSuccess;
        offset += f.requestCount;
    }
    OSIncrementAtomic(&gStatRxRewritten);
}

static void rxIsocComplete(void *owner, void *parameter, IOReturn status, BtlfxIsocFrame *frames) {
    auto c = static_cast<BtlfxRxContext *>(parameter);
    // The USB family has already completed (unwired) its own preparation of the buffer when
    // this runs; ours from newIsocIo keeps the pages wired for readBytes/writeBytes.
    pacerComplete(c->pipe, true, status, frames, c->count, c->frame);
    if (frames)
        processRx(c, status, frames);
    BtlfxIsocCompletion original = c->original;
    IOMemoryDescriptor *buffer = c->buffer;
    buffer->complete(kIODirectionIn);
    IOFree(c, sizeof(*c));
    original.action(original.owner, original.parameter, status, frames);
    buffer->release();
}

static void txIsocComplete(void *owner, void *parameter, IOReturn status, BtlfxIsocFrame *frames) {
    auto c = static_cast<BtlfxTxContext *>(parameter);
    pacerComplete(c->pipe, false, status, frames, c->count, c->frame);
    BtlfxIsocCompletion original = c->original;
    IOFree(c, sizeof(*c));
    original.action(original.owner, original.parameter, status, frames);
}

static void paceInComplete(void *owner, void *parameter, IOReturn status, BtlfxIsocFrame *frames) {
    auto c = static_cast<BtlfxTxContext *>(parameter);
    pacerComplete(c->pipe, true, status, frames, c->count, c->frame);
    BtlfxIsocCompletion original = c->original;
    IOFree(c, sizeof(*c));
    original.action(original.owner, original.parameter, status, frames);
}

// Outgoing SCO queue in the kernel (on with every HFP mode). bm3 sends the next request when the previous one
// completes. At the start of every call bluetoothd stops writing for 0.1-0.2 s; when it goes on,
// bm3 often has a single request in flight instead of four (MT7925 mSBC, 2026-11-12: 1429 of
// 1952 requests with one in flight). Each request then arrives when the previous one has
// already left the bus, the pacing moves it 5 frames later, requests run every 20 frames
// instead of 15 and the controller gets 75 % of the audio: distorted headset audio for the whole
// call, as on BCM94352Z and DW1820A. With this mode every outgoing request is copied into a kernel
// buffer and sent from there, back to back after the previous one, and bm3's request is
// completed early (from a thread call) while fewer than kTxqDepth copies are on the bus, so bm3
// refills its queue; later ones complete when the oldest copy is done, as before.
struct BtlfxTxqItem {
    BtlfxTxqItem *next;                             // held list: bm3 requests not completed yet
    void *pipe;
    IOBufferMemoryDescriptor *buffer;               // our copy of the data
    BtlfxIsocFrame frames[kSubmitStep];
    uint32_t count;
    uint64_t frame;
    BtlfxIsocCompletion mine;
    BtlfxIsocFrame *userFrames;                     // bm3's request
    BtlfxIsocCompletion user;
    volatile SInt32 refs;                           // 1 for our transfer, 1 for bm3's request
};
static IOSimpleLock *gTxqLock = nullptr;
static BtlfxTxqItem *gTxqHead = nullptr, *gTxqTail = nullptr;
static void *gTxqPipe = nullptr;
static uint64_t gTxqNext = 0;                       // frame after the last copy on the bus
static thread_call_t gTxqCall = nullptr;
static volatile SInt32 gTxqEarlyPending = 0;

static void txqUnref(BtlfxTxqItem *it) {
    if (OSDecrementAtomic(&it->refs) == 1) {
        if (it->buffer)
            it->buffer->release();
        IOFree(it, sizeof(*it));
    }
}

static BtlfxTxqItem *txqPopHeld() {
    IOSimpleLockLock(gTxqLock);
    BtlfxTxqItem *it = gTxqHead;
    if (it) {
        gTxqHead = it->next;
        if (!gTxqHead)
            gTxqTail = nullptr;
        it->next = nullptr;
    }
    IOSimpleLockUnlock(gTxqLock);
    return it;
}

// Completes bm3's request of this item (its data was copied already).
static void txqDeliver(BtlfxTxqItem *it, IOReturn status) {
    BtlfxIsocFrame *f = it->userFrames;
    uint64_t now = mach_absolute_time();
    for (uint32_t i = 0; i < it->count; i++) {
        f[i].status = status == kIOReturnSuccess ? kIOReturnSuccess : status;
        f[i].completeCount = status == kIOReturnSuccess ? f[i].requestCount : 0;
        f[i].timeStamp = now;
    }
    BtlfxIsocCompletion user = it->user;
    txqUnref(it);
    user.action(user.owner, user.parameter, status, f);
}

static void txqEarly(thread_call_param_t, thread_call_param_t) {
    for (;;) {
        SInt32 old = OSDecrementAtomic(&gTxqEarlyPending);
        if (old <= 0) {
            OSIncrementAtomic(&gTxqEarlyPending);
            break;
        }
        BtlfxTxqItem *h = txqPopHeld();
        if (!h)
            break;
        OSIncrementAtomic(&gStatTxqEarly);
        txqDeliver(h, kIOReturnSuccess);
    }
}

static void txqComplete(void *owner, void *parameter, IOReturn status, BtlfxIsocFrame *frames) {
    auto it = static_cast<BtlfxTxqItem *>(parameter);
    pacerComplete(it->pipe, false, status, it->frames, it->count, it->frame);
    OSDecrementAtomic(&gTxqInflight);
    if (status != kIOReturnSuccess && status != kIOReturnIsoTooOld && status != kIOReturnUnderrun) {
        // aborted (SCO closed): hand bm3 back everything it is still waiting for
        OSIncrementAtomic(&gStatTxqAbort);
        gTxqNext = 0;
        while (BtlfxTxqItem *h = txqPopHeld())
            txqDeliver(h, status);
    } else if (BtlfxTxqItem *h = txqPopHeld()) {
        txqDeliver(h, kIOReturnSuccess);            // the oldest waiting request, normal timing
    }
    txqUnref(it);
}

// Returns true if the request was taken over (then r holds the result for bm3).
static bool txqSubmit(BtlfxIsocIoFn org, void *pipe, IOMemoryDescriptor *buffer, BtlfxIsocFrame *frames,
                      uint32_t count, uint64_t bm3Frame, BtlfxIsocCompletion *completion, IOReturn &r) {
    if (gTxQueue != 1 || !gTxqLock || !gTxqCall || count == 0 || count > (uint32_t)kSubmitStep || bm3Frame == 0)
        return false;
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; i++)
        n += frames[i].requestCount;
    if (n == 0 || n > kTxMaxReq)
        return false;
    auto it = static_cast<BtlfxTxqItem *>(IOMalloc(sizeof(BtlfxTxqItem)));
    if (!it)
        return false;
    bzero(it, sizeof(*it));
    it->buffer = IOBufferMemoryDescriptor::withCapacity(n, kIODirectionOut);
    bool ok = it->buffer != nullptr && buffer->prepare(kIODirectionOut) == kIOReturnSuccess;
    if (ok) {
        ok = buffer->readBytes(0, it->buffer->getBytesNoCopy(), n) == n;
        buffer->complete(kIODirectionOut);
    }
    if (!ok) {
        if (it->buffer)
            it->buffer->release();
        IOFree(it, sizeof(*it));
        OSIncrementAtomic(&gStatTxqFallback);
        return false;
    }
    it->buffer->setLength(n);
    txRealign(pipe, static_cast<uint8_t *>(it->buffer->getBytesNoCopy()), n, frames[0].requestCount);
    for (uint32_t i = 0; i < count; i++)
        it->frames[i].requestCount = frames[i].requestCount;
    it->count = count;
    it->pipe = pipe;
    it->userFrames = frames;
    it->user = *completion;
    it->refs = 2;
    it->mine.owner = it;
    it->mine.action = txqComplete;
    it->mine.parameter = it;

    if (gTxqPipe != pipe) {
        gTxqPipe = pipe;                            // new stream
        gTxqNext = 0;
    }
    BtlfxPacer &p = pacerFor(pipe, false);
    uint64_t est = 0;
    if (p.busNs != 0) {
        uint64_t now = nowNs();
        est = p.busFrame + (now > p.busNs ? (now - p.busNs) / 1000000ULL : 0);
    }
    uint64_t frame;
    if (gTxqNext != 0 && (est == 0 || gTxqNext >= est + 2)) {
        frame = gTxqNext;                           // right after the previous copy
    } else if (est != 0) {
        frame = est + kSubmitMargin;
        if (gTxqNext != 0)
            OSIncrementAtomic(&gStatTxqGap);        // the queue ran dry
    } else {
        frame = bm3Frame + (uint64_t)p.shift;
    }
    IOSimpleLockLock(gTxqLock);
    if (gTxqTail)
        gTxqTail->next = it;
    else
        gTxqHead = it;
    gTxqTail = it;
    IOSimpleLockUnlock(gTxqLock);
    OSIncrementAtomic(&gTxqInflight);

    r = org(pipe, it->buffer, it->frames, count, frame, &it->mine);
    for (int tries = 0; r == kIOReturnIsoTooOld && tries < 40; tries++) {
        frame += count;
        OSIncrementAtomic(&gStatTxSubmitLate);
        r = org(pipe, it->buffer, it->frames, count, frame, &it->mine);
    }
    if (r != kIOReturnSuccess) {
        // not submitted: take it out of the held list again (it is the newest entry)
        IOSimpleLockLock(gTxqLock);
        BtlfxTxqItem **pp = &gTxqHead, *prev = nullptr;
        while (*pp && *pp != it) {
            prev = *pp;
            pp = &(*pp)->next;
        }
        if (*pp) {
            *pp = it->next;
            if (gTxqTail == it)
                gTxqTail = prev;
        }
        IOSimpleLockUnlock(gTxqLock);
        OSDecrementAtomic(&gTxqInflight);
        it->buffer->release();
        IOFree(it, sizeof(*it));
        OSIncrementAtomic(&gStatTxqFallback);
        gTxCarryPipe = nullptr;                     // bluetoothd's own buffer goes out: start the realign over
        return false;
    }
    it->frame = frame;
    gTxqNext = frame + count;
    OSIncrementAtomic(&gStatTxqItems);
    if (gTxqInflight < kTxqDepth) {                     // let bm3 send the next one now
        OSIncrementAtomic(&gTxqEarlyPending);
        thread_call_enter(gTxqCall);
    }
    r = kIOReturnSuccess;
    return true;
}

// Alt 2..5 (controller mSBC on alt 4, CVSD): bm3 has the same fixed 15-frame schedule as on
// alt 1, and a stream that starts late loses the leading frames of every request (DW1820A mSBC:
// 2 of 15 frames = 66 bytes per request for 30 s, HCI packets cut mid-way, garbled headset
// audio). Only pacing and the OUT realign apply; the data is left as it is.
static IOReturn pacedScoIo(BtlfxIsocIoFn org, void *that, IOMemoryDescriptor *buffer, BtlfxIsocFrame *frames,
                           uint32_t count, uint64_t firstFrameNumber, BtlfxIsocCompletion *completion) {
    bool in = buffer->getDirection() == kIODirectionIn;
    SInt32 seen = OSIncrementAtomic(&gStatIoSeenOther);
    if ((seen & 0x1FF) == 0)
        publishRxStats();
    auto t = static_cast<BtlfxTxContext *>(IOMalloc(sizeof(BtlfxTxContext)));
    if (!t)
        return submitPaced(org, that, in, buffer, frames, count, firstFrameNumber, completion, nullptr);
    t->original = *completion;
    t->mine.owner = t;
    t->mine.action = in ? paceInComplete : txIsocComplete;
    t->mine.parameter = t;
    t->pipe = that;
    t->count = count;
    t->frame = 0;
    if (!in) {
        IOReturn q;
        if (txqSubmit(org, that, buffer, frames, count, firstFrameNumber, completion, q)) {
            IOFree(t, sizeof(*t));
            return q;
        }
        if (gTxQueue != 1)
            txRealign(that, nullptr, 0, 0);         // no queue: only follow the stream, forget losses
    }
    IOReturn r = submitPaced(org, that, in, buffer, frames, count, firstFrameNumber, &t->mine, &t->frame);
    if (r != kIOReturnSuccess)
        IOFree(t, sizeof(*t));
    return r;
}

static bool fromBluetoothd();
static IOReturn newIsocIo(void *that, IOMemoryDescriptor *buffer, BtlfxIsocFrame *frames, uint32_t count,
                          uint64_t firstFrameNumber, BtlfxIsocCompletion *completion) {
    auto org = FunctionCast(newIsocIo, orgIsocIo);
    if (!buffer || !frames || !completion || !completion->action || count == 0 || count > kMaxRxFrames)
        return org(that, buffer, frames, count, firstFrameNumber, completion);
    if (!shouldPatchHfpUwbs && !gPaceOn)
        return org(that, buffer, frames, count, firstFrameNumber, completion);
    uint32_t mps = frames[0].requestCount;
    for (uint32_t i = 1; i < count; i++)
        if (frames[i].requestCount != mps)
            return org(that, buffer, frames, count, firstFrameNumber, completion);
    // Every isochronous transfer of the system passes here (webcams, USB audio). Only bm3's SCO
    // requests are touched: the shape (all frames 9 bytes, or 15 frames of 17/25/33/49 bytes) and
    // the caller (bluetoothd's own thread, through its interface user client). A USB audio device
    // with the same frame sizes goes straight through.
    if (mps != kAlt1Mps && !(count == (uint32_t)kSubmitStep && isPacedScoMps(mps)))
        return org(that, buffer, frames, count, firstFrameNumber, completion);
    if (!fromBluetoothd()) {
        OSIncrementAtomic(&gStatIsocForeign);
        return org(that, buffer, frames, count, firstFrameNumber, completion);
    }
    static volatile SInt32 isocCalls = 0;           // refresh ioreg on every SCO path
    if ((OSIncrementAtomic(&isocCalls) & 0x3FF) == 0 || gEscoPublish) {
        gEscoPublish = false;
        publishRxStats();
    }
    if (mps != kAlt1Mps) {
        if (gPaceOn && count == (uint32_t)kSubmitStep && isPacedScoMps(mps))
            return pacedScoIo(org, that, buffer, frames, count, firstFrameNumber, completion);
        return org(that, buffer, frames, count, firstFrameNumber, completion);
    }
    if (!shouldPatchHfpUwbs)
        return org(that, buffer, frames, count, firstFrameNumber, completion);

    // alt 1 isochronous transfer. Only reads are rewritten: our own outgoing stream on the
    // same interface looks just like the incoming one.
    if (buffer->getDirection() != kIODirectionIn) {
        SInt32 seenOut = OSIncrementAtomic(&gStatIoSeenOther);
        if ((seenOut & 0x1FF) == 0)
            publishRxStats();
        auto t = static_cast<BtlfxTxContext *>(IOMalloc(sizeof(BtlfxTxContext)));
        if (!t)
            return submitPaced(org, that, false, buffer, frames, count, firstFrameNumber, completion, nullptr);
        t->original = *completion;
        t->mine.owner = t;
        t->mine.action = txIsocComplete;
        t->mine.parameter = t;
        t->pipe = that;
        t->count = count;
        t->frame = 0;
        IOReturn q;
        if (txqSubmit(org, that, buffer, frames, count, firstFrameNumber, completion, q)) {
            IOFree(t, sizeof(*t));
            return q;
        }
        if (gTxQueue != 1)
            txRealign(that, nullptr, 0, 0);         // no queue: only follow the stream, forget losses
        IOReturn r = submitPaced(org, that, false, buffer, frames, count, firstFrameNumber, &t->mine, &t->frame);
        if (r != kIOReturnSuccess)
            IOFree(t, sizeof(*t));
        return r;
    }
    SInt32 seen = OSIncrementAtomic(&gStatIoSeenIn);
    if ((seen & 0x1FF) == 0)
        publishRxStats();
    void *bound = gRxPipe;
    if (bound != nullptr && bound != that)
        return submitPaced(org, that, true, buffer, frames, count, firstFrameNumber, completion, nullptr);

    auto c = static_cast<BtlfxRxContext *>(IOMalloc(sizeof(BtlfxRxContext)));
    if (!c)
        return submitPaced(org, that, true, buffer, frames, count, firstFrameNumber, completion, nullptr);
    c->original = *completion;
    c->mine.owner = c;
    c->mine.action = rxIsocComplete;
    c->mine.parameter = c;
    c->buffer = buffer;
    c->pipe = that;
    c->count = count;
    // Wire the buffer for the whole transfer: readBytes/writeBytes on a user buffer that is
    // not prepared panics ("IOGMD: not wired for the IODMACommand").
    if (buffer->prepare(kIODirectionIn) != kIOReturnSuccess) {
        IOFree(c, sizeof(*c));
        return submitPaced(org, that, true, buffer, frames, count, firstFrameNumber, completion, nullptr);
    }
    buffer->retain();
    c->frame = 0;
    IOReturn ret = submitPaced(org, that, true, buffer, frames, count, firstFrameNumber, &c->mine, &c->frame);
    if (ret != kIOReturnSuccess) {
        buffer->complete(kIODirectionIn);
        buffer->release();
        IOFree(c, sizeof(*c));
    } else {
        OSIncrementAtomic(&gStatIoWrapped);
    }
    return ret;
}

#pragma mark - HFP: Enhanced Setup Synchronous Connection (-btlfxwbs, -btlfxuwbsauto)

// bluetoothd sets up every SCO link with HCI Setup Synchronous Connection (0x0428). A transparent
// air mode is all the controller learns about the codec there, and macOS has no host mSBC encoder:
// the controller has to be told to code mSBC itself. With -btlfxwbs and -btlfxuwbsauto the kext sends
// for mSBC links Enhanced Setup Synchronous Connection (0x043D) instead, with the same link parameters (handle,
// bandwidth, latency, packet types, retransmission) and mSBC spelled out (mSBC on the air,
// 16 kHz 16-bit PCM over HCI, encoded by the controller), and renames the opcode in the
// controller's Command Status back to 0x0428, so bluetoothd gets the answer it waits for.
// Synchronous Connection Complete is the same event for both commands.
// Only links with a transparent air mode (voice setting bits 0-1 = 3) are changed; CVSD setups
// go out as bluetoothd built them, and so does every setup after the controller rejected one
// 0x043D. HCI commands are USB class requests (request 0) on the default pipe, to the device
// (0x20) or, from bluetoothd, to the interface (0x21); the hook only reads those that are 20
// bytes long. AAC-ELD links (codec 256 in the auto modes) keep bluetoothd's 0x0428.
// State and counters (gEscoMode) are declared above publishRxStats.
static mach_vm_address_t orgIoAsync {}, orgIoSync {};
static mach_vm_address_t orgDevGated {}, orgPipeGated {};

// StandardUSB::DeviceRequest and IOUSBHostCompletion (IOUSBHostFamily), declared locally.
struct BtlfxDeviceRequest {
    uint8_t bmRequestType;
    uint8_t bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} __attribute__((packed));
static_assert(sizeof(BtlfxDeviceRequest) == 8, "StandardUSB::DeviceRequest layout");
typedef void (*BtlfxIoAction)(void *owner, void *parameter, IOReturn status, uint32_t bytesTransferred);
struct BtlfxIoCompletion {
    void *owner;
    BtlfxIoAction action;
    void *parameter;
};

static constexpr uint32_t kScoSetupLen = 3 + 17;    // 0x0428 with its parameters
static constexpr uint32_t kEscoLen = 3 + 59;        // 0x043D with its parameters

// The bottom of every control request, inside the command gate. bluetoothd's commands (from user
// space) only pass here; the public controlRequest/deviceRequest variants (hooked in earlier test
// builds) saw only the MediaTek firmware loader at boot, so only these two are hooked.
static const char *kDevGatedSymbol =
    "__ZN15IOUSBHostDevice26internalDeviceRequestGatedERN13IOUSBHostPipe33tInternalControlRequestParametersE";
static const char *kPipeGatedSymbol = "__ZN13IOUSBHostPipe19controlRequestGatedERNS_33tInternalControlRequestParametersE";
static const char *kIoAsyncSymbol = "__ZN13IOUSBHostPipe2ioEP18IOMemoryDescriptorjP19IOUSBHostCompletionj";
static const char *kIoSyncSymbol = "__ZN13IOUSBHostPipe2ioEP18IOMemoryDescriptorjRjj";

static bool escoCandidate(const BtlfxDeviceRequest &r) {
    // HCI command: class request with device (0x20, Bluetooth spec, firmware loaders) or interface
    // (0x21, bluetoothd through the interface user client) as recipient.
    bool hci = (r.bmRequestType == 0x20 || r.bmRequestType == 0x21) && r.bRequest == 0;
    if (hci && r.wLength == kScoSetupLen && fromBluetoothd())
        gEscoPublish = true;                        // published from the next SCO request (thread context)
    bool cand = gEscoMode == 1 && hci && r.wLength == kScoSetupLen;
    if (cand && !fromBluetoothd()) {
        // same shape from another process or a kernel driver (a VM with the dongle passed through,
        // a firmware loader): never read or replaced
        OSIncrementAtomic(&gStatCtlForeign);
        return false;
    }
    return cand;
}

// -btlfxcaps (defined below the control request hooks): notes when bluetoothd sent an HCI command.
static void capsNoteCommand(const BtlfxDeviceRequest &r);

// -btlfxuwbsauto, -btlfxuwbsautonative: the SCO alt setting follows the codec instead of the air mode.
// bm3_usb asks for alt 4 for every transparent link (mSBC and AAC-ELD alike). The kernel learns
// the codec from the AG's "+BCS:<id>" (RFCOMM text in an outgoing ACL packet, per ACL handle) and
// the link from Setup Synchronous Connection (0x0428 carries the ACL handle). When bluetoothd
// selects alt 4 on the Bluetooth SCO interface for a link whose codec is 256 (AAC-ELD), alt 1 is
// selected instead; mSBC (2) keeps alt 4, CVSD keeps alt 2. bluetoothd's own alt patch is then
// not applied, so mSBC and AAC-ELD work in the same boot.
// (state declared above publishRxStats)

// Every hook sits on a shared IOUSBHostFamily function and is called for every USB device. Nothing
// is read or changed unless the call is made in bluetoothd's own context (its user client
// requests); other drivers' transfers, which may come from completion or interrupt-like contexts,
// go straight to the original function.
static bool fromBluetoothd() {
    char name[20];
    proc_selfname(name, sizeof(name));
    return strcmp(name, "bluetoothd") == 0;
}

static void altNoteCodec(uint16_t handle, uint32_t codec) {
    gAltLastCodec = codec;
    gStatAltLastCodec = (SInt32)codec;
    OSIncrementAtomic(&gStatAltBcs);
    size_t free = arrsize(gAltCodecs);
    for (size_t i = 0; i < arrsize(gAltCodecs); i++) {
        if (gAltCodecs[i].codec != 0 && gAltCodecs[i].handle == handle) {
            gAltCodecs[i].codec = (uint16_t)codec;
            return;
        }
        if (gAltCodecs[i].codec == 0 && free == arrsize(gAltCodecs))
            free = i;
    }
    if (free == arrsize(gAltCodecs))
        free = handle % arrsize(gAltCodecs);        // full: overwrite a slot
    gAltCodecs[free].handle = handle;
    gAltCodecs[free].codec = (uint16_t)codec;
}

static uint32_t altCodecFor(uint32_t handle) {
    for (size_t i = 0; i < arrsize(gAltCodecs); i++)
        if (gAltCodecs[i].codec != 0 && gAltCodecs[i].handle == handle)
            return gAltCodecs[i].codec;
    return gAltLastCodec;
}

// Outgoing ACL (HCI ACL header: handle 2, length 2). The AG's codec selection is short RFCOMM
// text; only small writes are searched.
static void altScanOut(IOMemoryDescriptor *md, uint32_t length) {
    uint8_t b[128];
    uint32_t n = length < sizeof(b) ? length : (uint32_t)sizeof(b);
    if (n < 12 || md->prepare(kIODirectionOut) != kIOReturnSuccess)
        return;
    bool ok = md->readBytes(0, b, n) == n;
    md->complete(kIODirectionOut);
    if (!ok)
        return;
    for (uint32_t i = 4; i + 6 <= n; i++) {
        if (b[i] != '+' || b[i + 1] != 'B' || b[i + 2] != 'C' || b[i + 3] != 'S' || b[i + 4] != ':')
            continue;
        uint32_t v = 0, j = i + 5, digits = 0;
        while (j < n && b[j] >= '0' && b[j] <= '9' && digits < 5) {
            v = v * 10 + (b[j] - '0');
            j++;
            digits++;
        }
        if (digits)
            altNoteCodec((uint16_t)((b[0] | b[1] << 8) & 0x0FFF), v);
        return;
    }
}

static void altNoteScoSetup(const uint8_t *cmd) {
    if (cmd[0] == 0x28 && cmd[1] == 0x04 && cmd[2] == 17) {
        gAltScoHandle = (cmd[3] | cmd[4] << 8) & 0x0FFF;
        OSIncrementAtomic(&gStatAltSetup);
    }
}

static void escoPut16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void escoPut32(uint8_t *p, uint32_t v) { escoPut16(p, v); escoPut16(p + 2, v >> 16); }

// c: the Setup Synchronous Connection bluetoothd built
//    [28 04 11][handle 2][tx bw 4][rx bw 4][max latency 2][voice setting 2][retrans 1][packet types 2]
// o: Enhanced Setup Synchronous Connection with the same link parameters.
static bool escoBuild(const uint8_t *c, uint8_t *o) {
    if (c[0] != 0x28 || c[1] != 0x04 || c[2] != 17)
        return false;
    if ((c[15] & 3) != 3)
        return false;                               // not transparent (CVSD): leave it alone
    if (gEscoRejected) {
        OSIncrementAtomic(&gStatEscoFallback);
        return false;                               // the controller refused 0x043D before
    }
    uint32_t codec = gAltAuto ? altCodecFor((c[3] | c[4] << 8) & 0x0FFF) : 0;
    if (codec == 256)
        return false;                               // AAC-ELD link: mSBC coding would break it
    memset(o, 0, kEscoLen);
    o[0] = 0x3D;
    o[1] = 0x04;
    o[2] = 59;
    uint8_t *p = o + 3;
    p[0] = c[3];                                    // connection handle
    p[1] = c[4];
    memcpy(p + 2, c + 5, 4);                        // transmit bandwidth (8000)
    memcpy(p + 6, c + 9, 4);                        // receive bandwidth (8000)
    p[10] = 0x05;                                   // transmit coding format: mSBC
    p[15] = 0x05;                                   // receive coding format
    escoPut16(p + 20, 60);                          // transmit codec frame size
    escoPut16(p + 22, 60);                          // receive codec frame size
    escoPut32(p + 24, 32000);                       // input bandwidth: 16 kHz 16-bit PCM over HCI
    escoPut32(p + 28, 32000);                       // output bandwidth
    p[32] = 0x04;                                   // input coding format: linear PCM
    p[37] = 0x04;                                   // output coding format
    escoPut16(p + 42, 16);                          // input coded data size (bits)
    escoPut16(p + 44, 16);                          // output coded data size
    p[46] = 2;                                      // input PCM data format: 2's complement
    p[47] = 2;                                      // output PCM data format
    p[48] = 0;                                      // input PCM sample payload MSB position
    p[49] = 0;                                      // output
    p[50] = 0;                                      // input data path: HCI
    p[51] = 0;                                      // output data path: HCI
    p[52] = 1;                                      // input transport unit size
    p[53] = 1;                                      // output transport unit size
    p[54] = c[13];                                  // max latency
    p[55] = c[14];
    p[56] = c[18];                                  // packet types
    p[57] = c[19];
    p[58] = c[17];                                  // retransmission effort
    return true;
}

// bluetoothd's command buffer is larger than the command; wLength (checked by escoCandidate)
// is what counts.
static bool escoReadMd(IOMemoryDescriptor *md, uint8_t *cmd) {
    if (!md || md->getLength() < kScoSetupLen || md->prepare() != kIOReturnSuccess)
        return false;
    bool ok = md->readBytes(0, cmd, kScoSetupLen) == kScoSetupLen;
    md->complete();
    return ok;
}

// ioreg refresh for the eSCO outcome: escoFixEvent runs in a USB completion, publishing needs a thread.
static thread_call_t gEscoPublishCall = nullptr;
static void escoPublishNow(thread_call_param_t, thread_call_param_t) {
    publishRxStats();
}
static void escoPublishLater() {
    if (gEscoPublishCall)
        thread_call_enter(gEscoPublishCall);
}

static void escoNoteStatus(uint8_t status) {
    if (status == 0x01 || status == 0x11 || status == 0x12)
        gEscoRejected = 1;                          // bluetoothd's retry goes out as it built it
    else if (status != 0)
        OSIncrementAtomic(&gStatEscoBusy);
}

static void escoArm() {
    gEscoArmedNs = nowNs();
}

// Runs on every HCI event read while armed: renames 0x043D back to 0x0428 in Command Status /
// Command Complete and records the outcome.
static void escoFixEvent(IOMemoryDescriptor *md, uint32_t bytes) {
    uint64_t armed = gEscoArmedNs;
    if (armed == 0 || bytes < 3)
        return;
    if (nowNs() - armed > 5000000000ULL) {          // no answer within 5 s: give up
        gEscoArmedNs = 0;
        return;
    }
    uint8_t e[6] = {};
    uint32_t n = bytes < sizeof(e) ? bytes : (uint32_t)sizeof(e);
    if (md->readBytes(0, e, n) != n)
        return;
    uint8_t opLo = 0x28;
    // Only complete, well-formed events (the read holds exactly one: 2 + parameter length bytes),
    // so an ACL packet whose handle byte happens to be 0x0E/0x0F/0x2C is never taken for one.
    if (bytes != 2u + e[1])
        return;
    if (n >= 6 && e[0] == 0x0F && e[1] == 4 && e[4] == 0x3D && e[5] == 0x04) {
        md->writeBytes(4, &opLo, 1);                // Command Status
        gStatEscoStatus = e[2];
        OSIncrementAtomic(&gStatEscoRenamed);
        if (e[2] != 0) {
            gEscoArmedNs = 0;                       // rejected: no Synchronous Connection Complete follows
            escoNoteStatus(e[2]);
        }
        escoPublishLater();
    } else if (n >= 6 && e[0] == 0x0E && e[3] == 0x3D && e[4] == 0x04) {
        md->writeBytes(3, &opLo, 1);                // Command Complete (only on errors)
        gStatEscoStatus = e[5];
        OSIncrementAtomic(&gStatEscoRenamed);
        gEscoArmedNs = 0;
        escoNoteStatus(e[5]);
        escoPublishLater();
    } else if (e[0] == 0x2C && e[1] == 17) {
        gStatEscoComplete = e[2];                   // Synchronous Connection Complete status
        gEscoArmedNs = 0;
        // [2c][len][status][handle 2][bdaddr 6][link type][interval][window][rx len 2][tx len 2][air mode]
        // Intel AX210 reports air mode 5 (mSBC) for the link we set up, MT7925 reports 3 (transparent).
        // bluetoothd only knows 0..3: with 5 it sent audio but never delivered the incoming SCO data,
        // closed the link after 8-17 s and tried again. It asked for transparent, so it gets 3.
        uint8_t air = 0;
        if (e[2] == 0 && md->readBytes(18, &air, 1) == 1 && air == 0x05) {
            uint8_t transparent = 0x03;
            md->writeBytes(18, &transparent, 1);
            OSIncrementAtomic(&gStatEscoAirFix);
        }
        escoPublishLater();
    }
}

struct BtlfxEscoCtlContext {
    BtlfxIoCompletion original;
    BtlfxIoCompletion mine;
    BtlfxDeviceRequest request;                     // kept alive until the completion
    IOBufferMemoryDescriptor *buffer;
    uint32_t bytes;                                 // bytesTransferred slot for the 7-argument form
    uint8_t data[kEscoLen];
};

static void escoCtlComplete(void *owner, void *parameter, IOReturn status, uint32_t bytesTransferred) {
    auto c = static_cast<BtlfxEscoCtlContext *>(parameter);
    BtlfxIoCompletion original = c->original;
    if (c->buffer)
        c->buffer->release();
    IOFree(c, sizeof(*c));
    // bluetoothd wrote 20 bytes and expects 20 back
    uint32_t n = status == kIOReturnSuccess ? kScoSetupLen : (bytesTransferred < kScoSetupLen ? bytesTransferred : kScoSetupLen);
    original.action(original.owner, original.parameter, status, n);
}


// IOUSBHostPipe::tInternalControlRequestParameters (IOUSBHostPipe.h)
struct BtlfxCtlParams {
    IOService *forClient;
    BtlfxDeviceRequest *request;
    void *rawBuffer;
    IOMemoryDescriptor *descriptorBuffer;
    uint32_t *bytesTransferred;
    BtlfxIoCompletion *completion;
    uint32_t completionTimeoutMs;
};
typedef IOReturn (*BtlfxGatedFn)(void *, BtlfxCtlParams &);

// The raw buffer of a gated control request is read directly only if it is a kernel address
// (x86_64 kernel space starts at VM_MIN_KERNEL_ADDRESS); a user address is never touched.
static bool ctlReadRaw(const void *raw, uint8_t *cmd) {
    if (!raw || (uintptr_t)raw < 0xFFFFFF8000000000ULL)
        return false;
    memcpy(cmd, raw, kScoSetupLen);
    return true;
}

// Points the caller's parameter block at our request and buffer for the call, then restores it.
static IOReturn escoGated(BtlfxGatedFn org, void *that, BtlfxCtlParams &p) {
    if (p.request)
        capsNoteCommand(*p.request);
    if (gAltAuto && p.request && (p.request->bmRequestType == 0x20 || p.request->bmRequestType == 0x21) &&
        p.request->bRequest == 0 && p.request->wLength == kScoSetupLen && fromBluetoothd()) {
        uint8_t sc[kScoSetupLen];
        if (p.descriptorBuffer ? escoReadMd(p.descriptorBuffer, sc) : ctlReadRaw(p.rawBuffer, sc))
            altNoteScoSetup(sc);
    }
    if (!p.request || !escoCandidate(*p.request))
        return org(that, p);
    uint8_t cmd[kScoSetupLen];
    if (!(p.descriptorBuffer ? escoReadMd(p.descriptorBuffer, cmd) : ctlReadRaw(p.rawBuffer, cmd)))
        return org(that, p);
    auto c = static_cast<BtlfxEscoCtlContext *>(IOMalloc(sizeof(BtlfxEscoCtlContext)));
    if (!c)
        return org(that, p);
    if (!escoBuild(cmd, c->data)) {
        IOFree(c, sizeof(*c));
        OSIncrementAtomic(&gStatEscoSkip);
        return org(that, p);
    }
    uint32_t len = kEscoLen;                        // 0x043D, answered as 0x0428 by escoFixEvent
    c->buffer = IOBufferMemoryDescriptor::withBytes(c->data, len, kIODirectionOut);
    if (!c->buffer) {
        IOFree(c, sizeof(*c));
        return org(that, p);
    }
    c->bytes = 0;
    c->request = *p.request;
    c->request.wLength = (uint16_t)len;
    BtlfxCtlParams saved = p;
    bool async = p.completion && p.completion->action;
    p.request = &c->request;
    p.rawBuffer = nullptr;
    p.descriptorBuffer = c->buffer;
    if (async) {
        c->original = *p.completion;
        c->mine.owner = c;
        c->mine.action = escoCtlComplete;
        c->mine.parameter = c;
        p.completion = &c->mine;
    } else {
        p.bytesTransferred = &c->bytes;
    }
    escoArm();
    IOReturn r = org(that, p);
    p = saved;
    if (r != kIOReturnSuccess) {
        gEscoArmedNs = 0;
        c->buffer->release();
        IOFree(c, sizeof(*c));
        return org(that, p);                        // send the original instead
    }
    OSIncrementAtomic(&gStatEscoSent);
    if (!async) {                                   // done: the gated call waited for it
        if (p.bytesTransferred)
            *p.bytesTransferred = kScoSetupLen;
        c->buffer->release();
        IOFree(c, sizeof(*c));
    }
    return r;
}

static IOReturn newDevGated(void *that, BtlfxCtlParams &p) {
    return escoGated(FunctionCast(newDevGated, orgDevGated), that, p);
}

static IOReturn newPipeGated(void *that, BtlfxCtlParams &p) {
    return escoGated(FunctionCast(newPipeGated, orgPipeGated), that, p);
}

// MARK: -btlfxcaps, controller capabilities (read-only)
//
// The Command Complete events of bluetoothd's own startup queries are read on their way to
// bluetoothd and published, unchanged:
//   0x1001 Read Local Version, 0x1002 Read Local Supported Commands,
//   0x1003 / 0x1004 Read Local (Extended) Features.
// The kext sends nothing to the controller and changes no event.
// Results: ioreg -l -w0 | grep -o '"BlueToolFixupController" = {[^}]*}'
static thread_call_t gCapsPublishCall = nullptr;
static volatile uint64_t gCapsLastCmdNs = 0;
static void * volatile gCapsEvtPipe = nullptr;      // interrupt pipe that carried a parsed event
static volatile uint32_t gCapsSeen = 0;             // 1 version, 2 commands, 4 features, 8/16 ext pages 1/2
static uint8_t gCapsVer[8], gCapsCmds[64], gCapsFeat[8], gCapsExt[2][8];
static volatile SInt32 gCapsEvents = 0;

static bool fromBluetoothd();
static void capsNoteCommand(const BtlfxDeviceRequest &r) {
    if (!gCapsOn)
        return;
    if (!((r.bmRequestType == 0x20 || r.bmRequestType == 0x21) && r.bRequest == 0))
        return;
    // Class request 0 is also CDC SEND_ENCAPSULATED_COMMAND (RNDIS tethering, modems): only
    // bluetoothd's own commands count.
    if (!fromBluetoothd())
        return;
    gCapsLastCmdNs = nowNs();
    if (r.wLength == 3)
        gCapsEvtPipe = nullptr;                     // parameterless command (reset, startup reads): follow every pipe again
}

// Only reads that bluetoothd submits are followed (the callers check fromBluetoothd as well).
static bool capsWantRead(void *pipe) {
    if (!gCapsOn)
        return false;
    if (gCapsEvtPipe == pipe)
        return true;
    return gCapsEvtPipe == nullptr && fromBluetoothd();
}

static void capsPublish(thread_call_param_t = nullptr, thread_call_param_t = nullptr) {
    IOService *res = gCapsOn ? gSelf : nullptr;
    OSDictionary *d = res ? OSDictionary::withCapacity(32) : nullptr;
    if (!d)
        return;
    auto put = [d](const char *key, uint32_t v) {
        OSNumber *n = OSNumber::withNumber(v, 32);
        if (n) { d->setObject(key, n); n->release(); }
    };
    auto putBool = [d](const char *key, bool v) { d->setObject(key, v ? kOSBooleanTrue : kOSBooleanFalse); };
    auto putData = [d](const char *key, const void *p, size_t n) {
        OSData *o = OSData::withBytes(p, (unsigned)n);
        if (o) { d->setObject(key, o); o->release(); }
    };
    uint32_t seen = gCapsSeen;
    put("Seen", seen);
    if (seen & 1) {
        put("HciVersion", gCapsVer[0]);
        put("HciRevision", gCapsVer[1] | gCapsVer[2] << 8);
        put("LmpVersion", gCapsVer[3]);
        put("Manufacturer", gCapsVer[4] | gCapsVer[5] << 8);
        put("LmpSubversion", gCapsVer[6] | gCapsVer[7] << 8);
    }
    if (seen & 2) {
        putData("SupportedCommands", gCapsCmds, sizeof(gCapsCmds));
        putBool("EnhancedSetupSync", gCapsCmds[29] & 0x08);     // 0x043D
        putBool("ReadCodecs", gCapsCmds[29] & 0x20);            // 0x100B
        putBool("ReadCodecsV2", gCapsCmds[45] & 0x04);          // 0x100D
        putBool("ReadCodecCaps", gCapsCmds[45] & 0x08);         // 0x100E
        putBool("ConfigureDataPath", gCapsCmds[45] & 0x20);     // 0x0C83
    }
    if (seen & 4) {
        putData("Features", gCapsFeat, sizeof(gCapsFeat));
        putBool("CVSD", gCapsFeat[2] & 0x01);
        putBool("TransparentSco", gCapsFeat[2] & 0x08);
        putBool("eSCO", gCapsFeat[3] & 0x80);
        putBool("EV4", gCapsFeat[4] & 0x01);
        putBool("EV5", gCapsFeat[4] & 0x02);
        putBool("eSCO2M", gCapsFeat[5] & 0x20);
        putBool("eSCO3M", gCapsFeat[5] & 0x40);
    }
    if (seen & 8)
        putData("ExtFeatures1", gCapsExt[0], 8);
    if (seen & 16)
        putData("ExtFeatures2", gCapsExt[1], 8);
    put("Events", (uint32_t)gCapsEvents);
    res->setProperty("BlueToolFixupController", d);
    d->release();
}

static void capsPublishNow() {
    if (gCapsOn)
        capsPublish();
}

// One HCI event read by bluetoothd; only looked at, never changed.
static void capsEvent(void *pipe, IOMemoryDescriptor *md, uint32_t bytes) {
    if (!gCapsOn || !md || bytes < 6 || bytes > 260)
        return;
    uint8_t e[260];
    if (md->readBytes(0, e, bytes) != bytes)
        return;
    // A well-formed Command Complete / Status shortly after one of bluetoothd's commands marks
    // the controller's event pipe; until then (and after parameterless commands) every small
    // IN read of bluetoothd is followed.
    if ((e[0] == 0x0E || e[0] == 0x0F) && (uint32_t)e[1] + 2 == bytes && nowNs() - gCapsLastCmdNs < 1000000000ULL)
        gCapsEvtPipe = pipe;
    if (e[0] != 0x0E || (uint32_t)e[1] + 2 != bytes || e[5] != 0)
        return;
    uint16_t op = e[3] | e[4] << 8;
    const uint8_t *p = e + 6;
    uint32_t n = bytes - 6;
    bool publish = false;
    if (op == 0x1001 && n >= 8) {
        memcpy(gCapsVer, p, 8);
        OSBitOrAtomic(1, &gCapsSeen);
        publish = true;
    } else if (op == 0x1002 && n >= 64) {
        memcpy(gCapsCmds, p, 64);
        OSBitOrAtomic(2, &gCapsSeen);
        publish = true;
    } else if (op == 0x1003 && n >= 8) {
        memcpy(gCapsFeat, p, 8);
        OSBitOrAtomic(4, &gCapsSeen);
        publish = true;
    } else if (op == 0x1004 && n >= 10 && (p[0] == 1 || p[0] == 2)) {
        memcpy(gCapsExt[p[0] - 1], p + 2, 8);
        OSBitOrAtomic(p[0] == 1 ? 8 : 16, &gCapsSeen);
        publish = true;
    }
    if (publish) {
        OSIncrementAtomic(&gCapsEvents);
        if (gCapsPublishCall)
            thread_call_enter(gCapsPublishCall);
    }
}

// HCI events arrive on the interrupt IN pipe; the read that carries the Command Status was
// queued before the command went out, so every small IN read bluetoothd submits is followed while
// the mode is on. Only while a substituted command is waiting (at most 5 s) are its first bytes
// looked at.
struct BtlfxEscoEvtContext {
    BtlfxIoCompletion original;
    BtlfxIoCompletion mine;
    IOMemoryDescriptor *buffer;
    void *pipe;
};

static void escoEvtComplete(void *owner, void *parameter, IOReturn status, uint32_t bytesTransferred) {
    auto c = static_cast<BtlfxEscoEvtContext *>(parameter);
    if (status == kIOReturnSuccess) {
        escoFixEvent(c->buffer, bytesTransferred);
        capsEvent(c->pipe, c->buffer, bytesTransferred);
    }
    BtlfxIoCompletion original = c->original;
    IOMemoryDescriptor *buffer = c->buffer;
    buffer->complete(kIODirectionIn);
    IOFree(c, sizeof(*c));
    original.action(original.owner, original.parameter, status, bytesTransferred);
    buffer->release();
}

static IOReturn newIoAsync(void *pipe, IOMemoryDescriptor *buffer, uint32_t length, BtlfxIoCompletion *completion,
                           uint32_t timeout) {
    auto org = FunctionCast(newIoAsync, orgIoAsync);
    if (gAltAuto && buffer && length >= 12 && length <= 512 && buffer->getDirection() == kIODirectionOut &&
        fromBluetoothd())
        altScanOut(buffer, length);
    // HCI events are at most 257 bytes; large reads (bulk ACL, storage) are left alone. Only reads
    // bluetoothd submits are followed: every other USB driver's transfers go straight through.
    if ((gEscoMode == 0 && !capsWantRead(pipe)) || !buffer || !completion || !completion->action || length < 6 ||
        length > 1100 || buffer->getDirection() != kIODirectionIn || !fromBluetoothd())
        return org(pipe, buffer, length, completion, timeout);
    auto c = static_cast<BtlfxEscoEvtContext *>(IOMalloc(sizeof(BtlfxEscoEvtContext)));
    if (!c)
        return org(pipe, buffer, length, completion, timeout);
    if (buffer->prepare(kIODirectionIn) != kIOReturnSuccess) {
        IOFree(c, sizeof(*c));
        return org(pipe, buffer, length, completion, timeout);
    }
    buffer->retain();
    c->original = *completion;
    c->mine.owner = c;
    c->mine.action = escoEvtComplete;
    c->mine.parameter = c;
    c->buffer = buffer;
    c->pipe = pipe;
    IOReturn r = org(pipe, buffer, length, &c->mine, timeout);
    if (r != kIOReturnSuccess) {
        buffer->complete(kIODirectionIn);
        buffer->release();
        IOFree(c, sizeof(*c));
    }
    return r;
}

static IOReturn newIoSync(void *pipe, IOMemoryDescriptor *buffer, uint32_t length, uint32_t &bytesTransferred,
                          uint32_t timeout) {
    auto org = FunctionCast(newIoSync, orgIoSync);
    IOReturn r = org(pipe, buffer, length, bytesTransferred, timeout);
    if (r == kIOReturnSuccess && (gEscoArmedNs != 0 || capsWantRead(pipe)) && buffer && fromBluetoothd() &&
        buffer->getDirection() == kIODirectionIn && bytesTransferred < 1100 &&
        buffer->prepare(kIODirectionIn) == kIOReturnSuccess) {
        escoFixEvent(buffer, bytesTransferred);
        capsEvent(pipe, buffer, bytesTransferred);
        buffer->complete(kIODirectionIn);
    }
    return r;
}

static mach_vm_address_t orgSelectAlt {}, orgSelectAltGated {};
static const char *kSelectAltSymbol = "__ZN18IOUSBHostInterface22selectAlternateSettingEh";
static const char *kSelectAltGatedSymbol = "__ZN18IOUSBHostInterface27selectAlternateSettingGatedEh";

static bool altIsScoInterface(void *that) {
    auto iface = static_cast<IOService *>(that);
    auto num = [iface](const char *key) -> int {
        auto n = OSDynamicCast(OSNumber, iface->getProperty(key));
        return n ? (int)n->unsigned32BitValue() : -1;
    };
    int cls = num("bInterfaceClass");
    return (cls == 0xE0 || cls == 0xFF) && num("bInterfaceSubClass") == 1 && num("bInterfaceProtocol") == 1 &&
           num("bInterfaceNumber") == 1;
}

static uint8_t altChoose(void *that, uint8_t alt) {
    if (!gAltAuto || alt != 4 || !altIsScoInterface(that))
        return alt;
    if (!fromBluetoothd()) {                        // a vendor-class (0xFF/1/1) device that is not ours
        OSIncrementAtomic(&gStatAltForeign);
        return alt;
    }
    uint32_t handle = gAltScoHandle;
    uint32_t codec = altCodecFor(handle);
    if (codec == 256) {
        gAltSwitchedLast = (handle & 0x0FFF) << 16 | (codec & 0xFFFF);
        OSIncrementAtomic(&gStatAltSwitched);
        return 1;
    }
    gAltKeptLast = (handle & 0x0FFF) << 16 | (codec & 0xFFFF);
    OSIncrementAtomic(&gStatAltKept);
    return alt;
}

static IOReturn newSelectAlt(void *that, uint8_t alt) {
    uint8_t use = altChoose(that, alt);
    IOReturn r = FunctionCast(newSelectAlt, orgSelectAlt)(that, use);
    if (use != alt || alt == 4)
        gEscoPublish = true;                        // published from the next SCO request
    return r;
}

static IOReturn newSelectAltGated(void *that, uint8_t alt) {
    return FunctionCast(newSelectAltGated, orgSelectAltGated)(that, altChoose(that, alt));
}

static bool gEscoHooks = false;                     // -btlfxwbs / -btlfxuwbsauto: eSCO substitution

static void routeOne(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size,
                     const char *symbol, void *hook, mach_vm_address_t &org, const char *name, UInt32 bit) {
    KernelPatcher::RouteRequest request(symbol, hook, org);
    // Long routes: other Lilu plugins hook the same IOUSBHostFamily functions (IntelBTPatcher), and Lilu
    // panics when a later plugin routes a function an earlier one routed with a short jump
    // ("previous plugin had short jump type on a multiroute function").
    if (patcher.routeMultipleLong(index, &request, 1, address, size)) {
        OSBitOrAtomic(bit, &gEscoRoutes);
        SYSLOG(MODULE_SHORT, "hfp: routed %s", name);
    } else {
        SYSLOG(MODULE_SHORT, "hfp: failed to route %s, error %d", name, patcher.getError());
        patcher.clearError();
    }
}

static void routeIsocIo(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
    if (index != kUsbHostFamily.loadIndex)
        return;
    KernelPatcher::RouteRequest request(kIsocIoSymbol, newIsocIo, orgIsocIo);
    if (!shouldPatchHfpUwbs && !gPaceOn) {
        // -btlfxcaps alone, or a mode without AAC-ELD with -btlfxnopace: nothing to do on SCO streams
    } else if (patcher.routeMultipleLong(index, &request, 1, address, size)) {
        SYSLOG(MODULE_SHORT, "hfp: routed isochronous io for SCO (alt1=%d pace=%d)", shouldPatchHfpUwbs, gPaceOn);
        gRx.resetAll();
        gIsocRouted = true;
        publishRxStats();
    } else {
        SYSLOG(MODULE_SHORT, "hfp: failed to route isochronous io, error %d", patcher.getError());
        patcher.clearError();
    }
    if (gAltAuto) {
        routeOne(patcher, index, address, size, kSelectAltSymbol, reinterpret_cast<void *>(newSelectAlt), orgSelectAlt, "IOUSBHostInterface::selectAlternateSetting", 1024);
        routeOne(patcher, index, address, size, kSelectAltGatedSymbol, reinterpret_cast<void *>(newSelectAltGated), orgSelectAltGated, "IOUSBHostInterface::selectAlternateSettingGated", 2048);
    }
    if (gEscoHooks || gCapsOn || gAltAuto) {
        // EscoRoutes bits: 16/32 pipe io, 256 device internalDeviceRequestGated,
        // 512 pipe controlRequestGated, 1024/2048 the alt hooks.
        routeOne(patcher, index, address, size, kIoAsyncSymbol, reinterpret_cast<void *>(newIoAsync), orgIoAsync, "io (async)", 16);
        routeOne(patcher, index, address, size, kIoSyncSymbol, reinterpret_cast<void *>(newIoSync), orgIoSync, "io (sync)", 32);
        routeOne(patcher, index, address, size, kDevGatedSymbol, reinterpret_cast<void *>(newDevGated), orgDevGated, "IOUSBHostDevice::internalDeviceRequestGated", 256);
        routeOne(patcher, index, address, size, kPipeGatedSymbol, reinterpret_cast<void *>(newPipeGated), orgPipeGated, "IOUSBHostPipe::controlRequestGated", 512);
        // The substitution needs both sides: the gated hooks send 0x043D, the io hooks rename the
        // answer back to 0x0428. With only one of them bluetoothd would get an answer for a
        // command it never sent (or never get its own), so the mode stays off then.
        if (gEscoMode == 1 && ((gEscoRoutes & (256 | 512)) == 0 || (gEscoRoutes & (16 | 32)) != (16 | 32))) {
            gEscoMode = 0;
            SYSLOG(MODULE_SHORT, "hfp: eSCO substitution off, hooks missing (routes 0x%x)", (unsigned)gEscoRoutes);
        }
        gEscoRouted = gEscoMode == 1;
        // The alt choice needs both alt hooks and the outgoing io hook (+BCS); without them bm3's
        // alt 4 stays, as without the kext.
        gAltRouted = gAltAuto && (gEscoRoutes & (1024 | 2048)) == (1024 | 2048) && (gEscoRoutes & 16) != 0;
        if (gAltAuto && !gAltRouted)
            SYSLOG(MODULE_SHORT, "hfp: alt by codec hooks missing (routes 0x%x), AAC-ELD stays off", (unsigned)gEscoRoutes);
        publishRxStats();
        if (gCapsOn)
            capsPublish();
    }
}

#pragma mark - Patches on start/stop

static void pluginStart() {
    SYSLOG(MODULE_SHORT, "start");
    // There is no point in routing cs_validate_range, because this kext should only be running on Monterey+
    if (getKernelVersion() < KernelVersion::Monterey)
        return;
    // HFP modes (see the comment block above kHfpUwbsCheckOriginal). None of them: no HFP patch,
    // no USB hook, the kext behaves as without this code.
    //   -btlfxuwbs           AAC-ELD 24 kHz, encoded by macOS (AirPods/Beats, any controller)
    //   -btlfxwbs            mSBC 16 kHz by the controller, standard Enhanced Setup command
    //   -btlfxwbsnative      mSBC 16 kHz by the controller, Broadcom VSCs
    //   -btlfxuwbsauto       AAC-ELD + mSBC (standard command), SCO alt by the negotiated codec
    //   -btlfxuwbsautonative AAC-ELD + mSBC (Broadcom VSCs), SCO alt by the negotiated codec
    //   -btlfxcaps           read-only controller capabilities and HFP counters in ioreg
    //   -btlfxnopace         with a mode: no SCO pacing, queue or realign
    bool autoNative = checkKernelArgument("-btlfxuwbsautonative");
    bool autoStd = checkKernelArgument("-btlfxuwbsauto") && !autoNative;
    bool wbsNative = checkKernelArgument("-btlfxwbsnative") || autoNative;
    bool wbsStd = (checkKernelArgument("-btlfxwbs") || autoStd) && !wbsNative;
    bool uwbs = checkKernelArgument("-btlfxuwbs");
    // Both codecs in one boot only work with the alt chosen by codec, so -btlfxuwbs together
    // with -btlfxwbs or -btlfxwbsnative is the same as the auto mode.
    gAltAuto = autoStd || autoNative || (uwbs && (wbsStd || wbsNative));
    shouldPatchHfpUwbs = uwbs || gAltAuto;
    shouldPatchHfpWbs = wbsStd || wbsNative;
    shouldPatchHfpVsc = wbsNative;
    bool anyMode = shouldPatchHfpUwbs || shouldPatchHfpWbs;
    gPaceOn = anyMode && !checkKernelArgument("-btlfxnopace");
    if (anyMode)
        SYSLOG(MODULE_SHORT, "hfp: uwbs=%d wbs=%d native=%d auto=%d pace=%d", shouldPatchHfpUwbs, shouldPatchHfpWbs,
               shouldPatchHfpVsc, gAltAuto, gPaceOn);
    if (gPaceOn) {
        gTxqLock = IOSimpleLockAlloc();
        gTxqCall = thread_call_allocate(txqEarly, nullptr);
        if (gTxqLock && gTxqCall)
            gTxQueue = 1;
    }
    if (wbsStd) {
        gEscoMode = 1;
        gEscoHooks = true;
        gEscoPublishCall = thread_call_allocate(escoPublishNow, nullptr);
    }
    if (checkKernelArgument("-btlfxcaps")) {
        gCapsPublishCall = thread_call_allocate(capsPublish, nullptr);
        gCapsOn = gCapsPublishCall != nullptr;
    }
    if (shouldPatchHfpUwbs || gPaceOn || gEscoHooks || gAltAuto || gCapsOn)
        lilu.onKextLoadForce(&kUsbHostFamily, 1,
            [](void *user, KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
                routeIsocIo(patcher, index, address, size);
            });
    lilu.onPatcherLoadForce([](void *user, KernelPatcher &patcher) {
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
            // 12.4 Beta 3+, XNU 21.5
            shouldPatchAddress = checkKernelArgument("-btlfxallowanyaddr");
        if (getKernelVersion() <= KernelVersion::Sonoma)
            shouldPatchNvramCheck = checkKernelArgument("-btlfxnvramcheck");
        shouldPatchA2DPCheck = checkKernelArgument("-btlfxa2dpcheck");
        if (shouldPatchA2DPCheck)
            SYSLOG(MODULE_SHORT, "[a2dpcheck] bluetoothd Read Clock workaround enabled (fast-connect A2DP bypass)");
        KernelPatcher::RouteRequest csRoute = KernelPatcher::RouteRequest("_cs_validate_page", patched_cs_validate_page, orig_cs_validate);
        if (!patcher.routeMultipleLong(KernelPatcher::KernelID, &csRoute, 1))
            SYSLOG(MODULE_SHORT, "failed to route cs validation pages");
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
