//
//  HfpScoRx.hpp
//  BlueToolFixup
//
//  Rebuilds the incoming (controller -> host) SCO stream of a USB Bluetooth controller
//  running AAC-ELD (transparent, host-coded) HFP audio on USB alternate setting 1.
//
//  Background: with transparent air mode bluetoothd sends and expects 60-byte SCO packets
//  (the USB Bluetooth spec puts them on alt 6, MPS 63). Controllers without alt 6
//  (most Broadcom, CSR, many Realtek) run transparent SCO on alt 1 instead, like Linux
//  btusb does since 5.11 ("Always fallback to alt 1 for WBS"). On alt 1 the controller
//  delivers 24-byte SCO packets. bluetoothd's HandsfreeGateway::ScoReceiveDataCB only
//  accepts a packet whose size equals the codec packet size (60 for AAC-ELD), so every
//  24-byte piece is dropped ("Clearing UL voice data").
//
//  This class takes the raw isochronous IN byte stream (HCI SCO packets cut into USB
//  frames), collects the payload bytes, finds the start of each codec frame
//  (AAC-ELD: [seq][58] ..., the next frame has seq+1) and emits 60-byte HCI SCO packets
//  again. Output is never larger than input (3 header bytes per packet versus at least
//  7.5 per 60 payload bytes on alt 1), so it fits into the same USB frames.
//
//  No kernel headers here so the logic can be unit-tested in user space.
//

#ifndef HfpScoRx_hpp
#define HfpScoRx_hpp

#include <stdint.h>
#include <stddef.h>

class HfpScoRxReassembler {
public:
    static constexpr size_t kMonoPacket  = 60;    // AAC-ELD mono: codec frame = SCO payload bluetoothd expects
    static constexpr uint8_t kAacEldLen  = 58;    // AAC-ELD mono frame header: [seq][58]
    static constexpr size_t kAccSize     = 1024;
    static constexpr size_t kOutSize     = 2048;
    static constexpr size_t kMaxHciLen   = 64;    // largest input SCO payload taken on alt 1 (MPS 9)

    // Forget everything including the "this pipe carries our stream" decision.
    void resetAll() {
        hdrLen = 0;
        left = 0;
        haveHandle = false;
        handleLo = handleHi = 0;
        lastLen = 0;
        hciSynced = false;  // the pipe may be picked up in the middle of a packet: hunt first
        huntLen = 0;
        w0 = w1 = 0;
        wn = 0;
        accLen = 0;
        outLen = 0;
        synced = false;
        bad = 0;
        everSynced = false;
        frame = 0;
    }

    // Some bytes of the stream were lost (a USB frame with an error status). The HCI packet
    // boundary and the codec frame boundary are both unknown now: hunt for the next header
    // with the known handle and length, then look for two consecutive codec frames again.
    void lose() {
        hdrLen = 0;
        left = 0;
        hciSynced = false;
        huntLen = 0;
        w0 = w1 = 0;
        wn = 0;
        accLen = 0;
        if (synced)
            syncLost++;
        synced = false;
        bad = 0;
    }

    // Feed raw isochronous IN bytes. Returns false if the bytes do not look like an HCI
    // SCO stream before we ever locked on (the caller then leaves the transfer untouched
    // and calls resetAll()).
    bool push(const uint8_t *in, size_t n) {
        for (size_t i = 0; i < n; i++) {
            uint8_t b = in[i];
            if (!hciSynced && !haveHandle) {
                hunt(b);
                continue;
            }
            if (!hciSynced) {
                // sliding 3-byte window: handle lo, handle hi (flags ignored), known length
                if (wn == 2 && w0 == handleLo && (w1 & 0x0F) == handleHi && b == lastLen) {
                    hciSynced = true;
                    left = lastLen;
                    wn = 0;
                    continue;
                }
                w0 = w1; w1 = b;
                if (wn < 2) wn++;
                continue;
            }
            if (left == 0) {
                hdr[hdrLen++] = b;
                if (hdrLen < 3)
                    continue;
                hdrLen = 0;
                uint8_t len = hdr[2];
                uint16_t handle = (uint16_t)(hdr[0] | ((hdr[1] & 0x0F) << 8));
                bool valid = len <= kMaxHciLen && handle <= 0x0EFF &&
                             (!haveHandle || (hdr[0] == handleLo && (hdr[1] & 0x0F) == handleHi && len == lastLen));
                if (!valid) {
                    lose();
                    continue;
                }
                haveHandle = true;
                handleLo = hdr[0];
                handleHi = hdr[1] & 0x0F;   // packet status flags of the output are "correct data"
                lastLen = len;
                left = len;
                continue;
            }
            if (accLen == kAccSize) {
                // should not happen (we drain every packet); drop the oldest packet worth
                consume(pkt);
                synced = false;
            }
            acc[accLen++] = b;
            left--;
            if (accLen >= pkt)
                drain();
        }
        return true;
    }

    // Copy up to max output bytes (complete or partial HCI packets, stream order).
    size_t pull(uint8_t *out, size_t max) {
        size_t n = outLen < max ? outLen : max;
        for (size_t i = 0; i < n; i++)
            out[i] = this->out[i];
        for (size_t i = n; i < outLen; i++)
            this->out[i - n] = this->out[i];
        outLen -= n;
        return n;
    }

    size_t pending() const { return outLen; }
    void dropOutput() { outLen = 0; }
    bool isSynced() const { return synced; }
    bool wasEverSynced() const { return everSynced; }
    size_t frameSize() const { return frame; }   // codec frame size of the last lock (0: none yet)

    uint32_t framesOut {0};
    uint8_t lastSeq {0};          // sequence number of the last codec frame handed out
    uint32_t syncLost {0};
    uint32_t syncFound {0};

private:
    // No packet boundary known yet (fresh pipe, maybe in the middle of a packet): look for
    // three HCI SCO headers in a row, each "handle lo, handle hi, len" with the same handle
    // and length, exactly 3 + len bytes apart. Then replay the bytes from the first header.
    static constexpr size_t kHuntSize = 3 * (3 + kMaxHciLen) + 3;

    void hunt(uint8_t b) {
        huntBuf[huntLen++] = b;
        size_t p;
        if (findHeaders(p)) {
            uint8_t len = huntBuf[p + 2];
            haveHandle = true;
            handleLo = huntBuf[p];
            handleHi = huntBuf[p + 1] & 0x0F;
            lastLen = len;
            hciSynced = true;
            hdrLen = 0;
            left = 0;
            // replay from the first header; with the handle known push() never comes back here
            // and does not touch huntBuf, so no copy is needed (no large buffer on the kernel stack)
            size_t n = huntLen - p;
            huntLen = 0;
            push(huntBuf + p, n);
            return;
        }
        if (huntLen >= kHuntSize) {
            // keep the part that may still hold the start of a header run
            size_t keep = 2 * (3 + kMaxHciLen) + 2;
            for (size_t k = 0; k < keep; k++)
                huntBuf[k] = huntBuf[huntLen - keep + k];
            huntLen = keep;
        }
    }

    bool findHeaders(size_t &out) const {
        for (size_t p = 0; p + 3 <= huntLen; p++) {
            uint8_t len = huntBuf[p + 2];
            if (len == 0 || len > kMaxHciLen)
                continue;
            if ((uint16_t)(huntBuf[p] | ((huntBuf[p + 1] & 0x0F) << 8)) > 0x0EFF)
                continue;
            size_t q = p + 3 + len, r = q + 3 + len;
            if (r + 3 > huntLen)
                return false;   // need more bytes before this candidate can be judged
            if (huntBuf[q] == huntBuf[p] && (huntBuf[q + 1] & 0x0F) == (huntBuf[p + 1] & 0x0F) && huntBuf[q + 2] == len &&
                huntBuf[r] == huntBuf[p] && (huntBuf[r + 1] & 0x0F) == (huntBuf[p + 1] & 0x0F) && huntBuf[r + 2] == len) {
                out = p;
                return true;
            }
        }
        return false;
    }

    // frame sizes that may carry this stream
    bool frameOk(size_t f) const { return f == kMonoPacket; }

    bool plausible(const uint8_t *f) const {
        return f[1] == (uint8_t)(frame - 2) || f[1] == 0;
    }

    void consume(size_t n) {
        if (n > accLen) n = accLen;
        for (size_t i = n; i < accLen; i++)
            acc[i - n] = acc[i];
        accLen -= n;
    }

    void emit(const uint8_t *p) {
        if (outLen + 3 + pkt > kOutSize)
            return;   // consumer stalled, drop
        out[outLen++] = handleLo;
        out[outLen++] = handleHi;
        out[outLen++] = (uint8_t)pkt;
        for (size_t i = 0; i < pkt; i++)
            out[outLen++] = p[i];
        size_t per = frame ? pkt / frame : 1;
        lastSeq = p[(per - 1) * frame];
        framesOut += (uint32_t)per;
    }

    // Look for two consecutive frames [s][L] ... [s+1][L] (L + 2 apart). Returns true and the
    // offset when found; otherwise wait is the first offset that could not be judged yet.
    bool findLock(size_t &at, size_t &wait) const {
        wait = accLen;
        for (size_t k = 0; k + 1 < accLen; k++) {
            size_t f = (size_t)acc[k + 1] + 2;
            if (!frameOk(f))
                continue;
            if (k + f + 1 >= accLen) {
                if (wait == accLen)
                    wait = k;
                continue;
            }
            if (acc[k + f + 1] == acc[k + 1] && acc[k + f] == (uint8_t)(acc[k] + 1)) {
                at = k;
                return true;
            }
        }
        return false;
    }

    void drain() {
        while (true) {
            if (!synced) {
                size_t k, wait;
                if (!findLock(k, wait)) {
                    // keep the tail that could still start a frame pair
                    size_t maxTail = kMonoPacket + 1;
                    size_t drop = accLen > maxTail ? accLen - maxTail : 0;
                    if (wait < drop)
                        drop = wait;
                    consume(drop);
                    return;
                }
                frame = (size_t)acc[k + 1] + 2;
                consume(k);
                synced = true;
                everSynced = true;
                bad = 0;
                syncFound++;
            }
            if (accLen < pkt)
                return;
            bool ok = true;
            for (size_t i = 0; i + frame <= pkt; i += frame)
                if (!plausible(acc + i))
                    ok = false;
            if (!ok) {
                if (++bad >= 3) {
                    synced = false;
                    syncLost++;
                    continue;
                }
            } else {
                bad = 0;
            }
            emit(acc);
            consume(pkt);
        }
    }

    uint8_t hdr[3];
    uint8_t hdrLen {0};
    uint8_t left {0};
    bool haveHandle {false};
    uint8_t handleLo {0}, handleHi {0};
    uint8_t lastLen {0};
    bool hciSynced {false};
    uint8_t w0 {0}, w1 {0}, wn {0};
    uint8_t huntBuf[kHuntSize];
    size_t huntLen {0};
    uint8_t acc[kAccSize];
    size_t accLen {0};
    uint8_t out[kOutSize];
    size_t outLen {0};
    bool synced {false};
    bool everSynced {false};
    uint8_t bad {0};
    static constexpr size_t pkt = kMonoPacket;
    size_t frame {0};
};


#endif /* HfpScoRx_hpp */
