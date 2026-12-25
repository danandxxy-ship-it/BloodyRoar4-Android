#pragma once
#include "runtime/gs/gs_backend.h"
#include <memory>
// Multi-threaded software GS: draws are queued and rasterized by a GS thread plus helpers (gs_fast_backend.inl).
std::unique_ptr<GSRasterBackend> createGsFastBackend();

// Short cut for GS::vertexKick. stateChanged: the state may differ from the last call's. shared: the first two vertices are the last
// two of the previous call (strips).
bool gsFastActive(const GSRasterBackend *backend);
void gsFastHold(GSRasterBackend *backend, bool on);
void gsFastSubmit(GSRasterBackend *backend, const GSVertex *vertices, int count, const GSDrawState &state, bool stateChanged, bool shared);
