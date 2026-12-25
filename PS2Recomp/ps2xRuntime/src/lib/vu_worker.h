#pragma once

// VIF1, VU1 and the GIF paths on a thread of their own. The game thread walks its DMA chains, decodes the VIFcodes only
// for what the game itself can see (stalls, interrupts, MARK, the PATH3 mask) and copies the data into a queue, in
// stream order; the worker owns a second VIF1 (its own PS2Memory object sharing VU1's memory), VU1 and the GS front end.
// The display registers travel through the same queue, so a picture is shown only when everything before its flip has
// been drawn. PS2X_VU_THREAD=0: everything on the game thread, as before.

#include "runtime/ps2_byte_span.h"

#include <cstddef>
#include <cstdint>
#include <mutex>

class PS2Memory;
class GS;
class GifArbiter;
class VU1Interpreter;
struct GSPresentationRequest;

namespace ps2xvu
{
    bool active();
    bool onWorker();
    // The caller is the game side while the worker runs (so: queue, don't do)
    inline bool queueing() { return active() && !onWorker(); }

    void start(PS2Memory &memory, VU1Interpreter &vu1, GS &gs, GifArbiter &arbiter);
    // Returns once everything queued has been done (no-op on the worker or without one)
    void sync();

    void vif1(const ps2_gsdump::Span *spans, size_t count);
    void gif(int path, const uint8_t *data, uint32_t sizeBytes, bool directHl);
    void direct(const uint8_t *data, uint32_t sizeBytes); // worker only: a GIF packet straight to the GS
    void vif1Reset();
    void codeModified(); // the game stored into VU1's program memory

    // Looks whether the game changed the display registers and queues them
    void displayRegisters();
    std::mutex &presentMutex();
    void displayRequest(GSPresentationRequest &request); // the registers as the worker reached them
}
