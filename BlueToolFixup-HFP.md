# BlueToolFixup: HFP wideband (mSBC) and AAC-ELD

Wideband call audio (HFP) for USB Bluetooth controllers that macOS drives through BlueToolFixup.
Patterns match macOS Tahoe 26.7.2 (25G332) and Sequoia 15.8.1 (24H32); Ventura 13.7.8 (22H730)
has its own set (`uwbs_13`, `wbs_13`, `wbs_vsc_13`, `alt1_13`, same boot-args), also matched on
Monterey. Tested with MediaTek MT7925, Broadcom DW1820A, DW1830, BCM20702 (several modules),
Intel AC9560 and AX210, Realtek RTL8822BE.

**Without one of the boot-args below nothing of this is active**: no bluetoothd patch beyond
upstream BlueToolFixup, no USB hook, no ioreg entry.

## Quick start

| Controller | Boot-arg | Codecs |
|---|---|---|
| any USB controller, AirPods / Beats | `-btlfxuwbs` | AAC-ELD 24 kHz |
| Broadcom with controller mSBC (DW1820A, DW1830) | `-btlfxuwbsautonative` | AAC-ELD + mSBC 16 kHz |
| Intel AX210 | `-btlfxuwbsauto` | AAC-ELD + mSBC 16 kHz |
| MT7925 | `-btlfxwbs` (mSBC for every headset) or `-btlfxuwbs` (AAC-ELD for AirPods) | not both: see "MT7925" |
| BCM20702, Intel AC9560 / 8265, Realtek | `-btlfxuwbs` | AAC-ELD; no controller mSBC over HCI |

## Problem

On Monterey and later, `bluetoothd` drives every controller passed through BlueToolFixup over its
userspace USB transport (`bm3_usb`) and classifies it as chipset `0` = `THIRD_PARTY_DONGLE`. The
HFP codec offer is gated on the chipset ID, so headsets always fall back to CVSD 8 kHz:

```
WBS / mSBC for HFP disabled by defaults write        <- printed whenever the check is false
UWBS / AAC-ELD for HFP disabled by defaults write
Creating HFPAudioDevice ... with codec: CSVD
```

## Boot-args

| Boot-arg | bluetoothd patches | Kernel (USB hooks, bluetoothd's transfers only) | Result |
|---|---|---|---|
| `-btlfxuwbs` | UWBS check → `true`; transparent SCO on **alt 1** instead of 4 (CVSD stays on 2) | incoming 24-byte SCO packets on alt 1 rebuilt into 60-byte AAC-ELD packets; SCO pacing | AAC-ELD 24 kHz, encoded by macOS, for AirPods / Beats on **any USB controller**. Other headsets: CVSD |
| `-btlfxwbs` | WBS check → `true` | bluetoothd's Setup Synchronous Connection (`0x0428`) for transparent links goes out as Enhanced Setup (`0x043D`) with mSBC; the answer is renamed back; stops after the controller rejects it as unsupported; SCO pacing | mSBC 16 kHz, encoded by the controller, for any HFP 1.6 headset. Controllers that accept `0x043D` with mSBC: MT7925, AX210. Not DW1820A (rejects it), not AC9560 (silent) |
| `-btlfxwbsnative` | WBS check → `true`; Broadcom VSCs `BD_VSC_WRITE_PCM_PARAM` / `BD_VSC_ENA_WBS` allowed | SCO pacing | mSBC 16 kHz through the Broadcom commands: DW1820A, DW1830; not BCM20702 |
| `-btlfxuwbsauto` | as `-btlfxuwbs` + `-btlfxwbs`, without the alt 1 patch | SCO alt by the negotiated codec (AAC-ELD → alt 1, mSBC → alt 4, CVSD → alt 2); Enhanced Setup only for mSBC links | AAC-ELD for AirPods, mSBC for other headsets, in one boot |
| `-btlfxuwbsautonative` | as `-btlfxuwbs` + `-btlfxwbsnative`, without the alt 1 patch | SCO alt by the negotiated codec | the same on Broadcom |
| `-btlfxnopace` | | with a mode: no SCO pacing, queue or realign. The AAC-ELD alt 1 rebuild, the mSBC command substitution and the alt by codec still run; with `-btlfxwbsnative` alone no USB hook is installed at all | for comparison, or if the pacing is suspected |
| `-btlfxcaps` | | reads (never changes) the controller's answers to bluetoothd's startup queries; publishes them and the HFP counters in ioreg | diagnostics only; sends nothing to the controller |

`-btlfxuwbs` together with `-btlfxwbs` (or `-btlfxwbsnative`) is the same as `-btlfxuwbsauto` (or
`-btlfxuwbsautonative`): with both codecs in one boot the alt setting has to follow the codec.
`-btlfxwbsnative` wins over `-btlfxwbs`, `-btlfxuwbsautonative` over `-btlfxuwbsauto`.

Every HFP mode also turns on the SCO pacing (below) unless `-btlfxnopace` is given. There are no
other switches, tunables or sysctls.

## What the kernel part does

### AAC-ELD on alt 1

With a transparent air mode bluetoothd sends and expects 60-byte SCO packets (USB alt 6, MPS 63
in the spec). Most controllers have no alt 6; bm3 then picks alt 4, which on MT7925 carries
96-byte packets that bluetoothd drops. Like Linux btusb since 5.11, the AAC-ELD stream runs on
alt 1: the stock packing sends 15 × (9 − 1) = 120 bytes per 15 ms = 8000 B/s, exactly one 60-byte
packet per 7.5 ms, so the outgoing stream is left as bluetoothd built it. The controller returns
24-byte SCO packets; `HfpScoRx.hpp` finds the AAC-ELD frames (`[seq][58]`, the next one `seq+1`)
and hands bluetoothd 60-byte packets in the same USB frames. Until it has locked on, bluetoothd
gets nothing rather than raw pieces; a stream that never locks is given back untouched.

### SCO pacing (all SCO alt settings)

bm3 schedules every isochronous request exactly 15 frames after the previous one. When
bluetoothd stalls (busy system, FaceTime start), requests arrive late and the bus drops their
leading frames for the rest of the call (garbled headset audio). The kernel part:

* moves a request that would start too close to "now" to a later bus frame (the audio runs a few
  ms later; nothing is dropped) and retries a request the bus rejects as too old;
* sends outgoing SCO from its own copy, back to back, and completes bm3's request early while
  fewer than three copies are on the bus, so bm3 keeps its queue full;
* re-inserts outgoing bytes that were lost anyway (whole silent HCI packets), so the byte stream
  stays aligned to the HCI and air packets.

### Enhanced Setup for mSBC (`-btlfxwbs`, `-btlfxuwbsauto`)

macOS has no host mSBC encoder, and `0x0428` only tells the controller "transparent". The kext
sends `0x043D` with the same link parameters and mSBC on the air / 16 kHz 16-bit PCM over HCI,
and renames `0x043D` back to `0x0428` in the Command Status, so bluetoothd gets the answer it
waits for. Only the answer within 5 s of a substituted command is looked at. Rejections with
"unknown command" / "unsupported parameter" (`0x01`, `0x11`, `0x12`) end the substitution until
reboot; busy answers (MT7925: `0x0A` while the old link still exists) do not. Intel AX210 reports
air mode 5 (mSBC) for the new link, which bluetoothd does not know (it would close the link after
8-17 s); the kext reports 3 (transparent), which bluetoothd asked for.

### SCO alt by codec (`-btlfxuwbsauto`, `-btlfxuwbsautonative`)

bm3 asks for alt 4 for every transparent link. The kernel reads the AG's `+BCS:<id>` in
bluetoothd's outgoing ACL (read only) and the ACL handle in its `0x0428`; when bluetoothd selects
alt 4 on the Bluetooth SCO interface for a link with codec 256 (AAC-ELD), alt 1 is selected
instead. mSBC keeps alt 4, CVSD alt 2.

## Scope and isolation

Every hook sits on a shared IOUSBHostFamily function and so sees all USB devices. Each one first
checks the shape of the call and that it comes from `bluetoothd` itself (its own thread, through
its user clients); everything else goes to the original function unread and unchanged. Kernel
drivers, VirtualBox with a passed-through dongle, USB audio interfaces, webcams, storage,
CDC/RNDIS modems are never touched.

| Hook | Acts on | Everything else |
|---|---|---|
| `IOUSBHostPipe::io` (isochronous) | bm3 SCO requests from bluetoothd: all frames 9 bytes (alt 1), or 15 frames of 17/25/33/49 bytes (alt 2..5) | passed through; `IsocForeign` counts SCO-shaped ones from other processes |
| `IOUSBHostDevice::internalDeviceRequestGated`, `IOUSBHostPipe::controlRequestGated` | HCI command `0x0428` (class request 0, 20 bytes) from bluetoothd | passed through unread; `CtlForeign` counts same-shaped requests from others |
| `IOUSBHostPipe::io` (bulk/interrupt) | bluetoothd's reads of up to 1100 bytes (only complete HCI events are looked at) and, in the auto modes, its writes of 12-512 bytes (`+BCS` is read, never changed) | passed through |
| `IOUSBHostInterface::selectAlternateSetting(Gated)` (auto modes) | alt 4 on interface 1 with class `E0`/`FF`, subclass 1, protocol 1, from bluetoothd | passed through; `AltForeign` |
| bluetoothd code patches | pages of `/usr/sbin/bluetoothd` only; each pattern carries its surrounding code and matches once per build | |

Without a mode no hook is installed. The hooks used by a mode are installed only for that mode
(`-btlfxuwbs`/`-btlfxwbsnative`: isochronous only, `-btlfxwbsnative -btlfxnopace`: none; `-btlfxwbs`: plus control and bulk/interrupt;
auto: plus the alt hooks; `-btlfxcaps`: control and bulk/interrupt, read-only). A bluetoothd
patch that depends on a kernel part is only applied once that part is in place; without it the
headset stays on CVSD, as without the kext. If only one side of the `0x043D` substitution could be
hooked, the substitution stays off. The hooks use long routes, so they coexist with other Lilu
plugins on the same functions (IntelBTPatcher).

## Checking

```
log show --last boot --predicate 'eventMessage CONTAINS "btlfx"'
```

Expected: `hfp: uwbs=... wbs=... native=... auto=... pace=...`, `hfp: routed ...`,
`hfp: applied uwbs patch to bluetoothd` and so on (Lilu messages do not reach the unified log on
every setup).

With `-btlfxcaps` added:

```
ioreg -l -w0 | grep -o '"BlueToolFixupController" = {[^}]*}'   # controller version, commands, features
ioreg -l -w0 | grep -A60 BlueToolFixupHfpRx                    # HFP counters
```

`IsocRouted`, `EscoRouted`, `AltRouted` = 1 when the kernel parts for the mode are in place.

## Test procedure

1. Add the boot-args, reboot, toggle Bluetooth off/on, reconnect the headset.
2. Watch the HFP setup:
   ```
   log stream --level debug --predicate 'process == "bluetoothd"' | grep -iE "WBS|UWBS|localCodec|codec:|new codec|airMode|ISOC|Clearing UL"
   ```
   AAC-ELD: `UWBS / AAC-ELD for HFP enabled`, `new codec AAC-ELD sampleRate 24000`,
   `airMode = 0x03`, no `Clearing UL voice data` during the call.
3. Audio MIDI Setup: headset input 24 000 Hz for AAC-ELD, 16 000 Hz for mSBC.

## MT7925

**Not the auto mode.** After one mSBC link (set up with `0x043D`) the controller no longer delivers
the next plain transparent link as AAC-ELD frames: the next AirPods call is silent or garbled both
ways (seen 2026-11-19 with firmware 20260813113236 and 2026-12-10 with 20250526153203; the kernel
part works, the rebuild finds no AAC-ELD frame grid in what the controller sends). Turning
Bluetooth off and on does not clear it (bluetoothd sends HCI Reset), a cold start does. USB capture
of the third call of AAC-ELD → mSBC → AAC-ELD (2026-12-10, firmware 20250526153203, min build): the
link parameters are the same as in the first call (eSCO, 7.5 ms, 60-byte packets, air mode 3), but
in the controller's incoming stream every second AAC-ELD frame is cut: per 120 bytes one whole
frame, 12 zero bytes, 24 bytes of the next frame and 24 zero bytes (frame starts 72 and 48 bytes
apart instead of 60; 39 % of the frames intact against 99 % in the first call). The headset
direction is garbled the same way. A CVSD link in between does not do this: AAC-ELD → CVSD →
AAC-ELD with `-btlfxuwbs` is clean (2026-12-10), so it is the mSBC link set up with `0x043D`. Sending the AAC-ELD link as `0x043D`
with transparent coding spelled out was accepted by the controller but changed nothing (tested
with 20260813113236). So on MT7925 use `-btlfxwbs` (mSBC 16 kHz for every headset, AirPods
included) or `-btlfxuwbs` (AAC-ELD 24 kHz for AirPods, CVSD for the others).

### Firmware and AAC-ELD

AAC-ELD headset audio (Mac → headset) on MT7925 depends on the controller's Bluetooth firmware,
not on the kext. From build 20250721233113 on, the firmware writes the mSBC H2 sequence number
into byte 1 of every 60-byte transparent packet; for AAC-ELD that byte is the frame length, so
the headset hears garbled audio (the microphone stays clean, mSBC is not affected). Bisection on
macOS (WTLWireless with the MT7925 firmware built in, cold start per build):

| Build | Headset audio |
|---|---|
| 20250305133215 (linux-firmware 20250410) | clean |
| 20250526153203 | clean (last good) |
| 20250721233113 | garbled (first bad) |
| 20251015213201, 20260813113236, 20261016233221 | garbled |

The chip keeps its firmware while powered: after changing it, shut down fully.

## Known problems

* **Do not combine with another HFP patch.** BTLEAdvFixup from ForbiddenItlwmEnhanced has its own
  HFP option (`-btleadvhfpcodec`) that patches the same `bluetoothd` checks and the same SCO
  stream. With both enabled the incoming AAC-ELD stream is rebuilt twice and the call breaks.
  Use one or the other; BTLEAdvFixup's AirDrop features without `-btleadvhfpcodec` are fine.
* **Switching the HFP headset during a call crashes bluetoothd when the SCO alt setting changes**
  (AAC-ELD on alt 1 ↔ mSBC on alt 4 or CVSD on alt 2; it restarts, headsets reconnect). A
  use-after-free in bluetoothd's SCO read callback after the alt setting change aborts its reads;
  it happens without any hook too. End the call, switch, call again. Switching between two mSBC
  headsets (both alt 4) is seamless (MT7925 `-btlfxwbs`, 2026-12-10: bluetoothd's setup for the
  new headset gets "busy" while the old link exists, then it closes the old link and opens the new
  one, no restart).
* **Stuck Bluetooth after a series of crashes** (headsets dropped after a few seconds,
  `OI_HCIIfc_FatalErrorDetected`): the module keeps power over a restart. Shut down, unplug the
  charger for 15-20 s.
* **Silence after switching the output during playback**: the app keeps feeding the previous
  output until playback is paused and resumed (CoreAudio).
* **Two headsets connected**: one sometimes drops, or does not get A2DP back after a call
  (bluetoothd, also without the auto modes).
* Do not use NVRAM `bluetoothHostControllerSwitchBehavior=never` with a USB dongle: it switches
  bluetoothd to the internal Apple controller path.

## Notes on controllers

* Broadcom DW1820A (BCM4350C5, `0A5C:6412`) and DW1830 (`0A5C:6410`): `-btlfxwbsnative` mSBC and
  `-btlfxuwbs` AAC-ELD both ways. DW1820A with `-btlfxuwbsautonative` (2026-12-10, min build): AirPods
  AAC-ELD → Redmi mSBC → AirPods AAC-ELD in one boot, every call clean both ways, no lost frames. DW1820A rejects `0x043D` (`0x12`), has no alt 6 and a 64-byte
  SCO buffer.
* BCM20702 (`04CA:2003`, `0A5C:6417`, `04CA:200B`): `-btlfxuwbs` works. `-btlfxwbsnative` does
  not: after `BD_VSC_ENA_WBS` the controller passes raw mSBC air frames to the host instead of
  decoding them. BCM94352Z with `-btlfxuwbs`: headset audio clean in about one start of five.
* Intel AC9560 (`8087:0AAA`): `-btlfxuwbs` gives AAC-ELD 24 kHz. Intel AX210 (`8087:0032`):
  `-btlfxuwbs` and `-btlfxuwbsauto` (AAC-ELD + mSBC) clean both ways.
* MediaTek MT7925: `-btlfxwbs` (mSBC, any firmware) or `-btlfxuwbs` (AAC-ELD, firmware up to
  20250526153203), not the auto mode (see "MT7925").
* Realtek RTL8822BE (`0BDA:B00B`, Ventura): patterns match, AAC-ELD is negotiated, but the system
  had no Bluetooth audio at all (A2DP included); controller setup, not HFP.
