#pragma once
#include "runtime/gs/gs_backend.h"

#include <memory>

// MKSM: a backend that takes the frontend's cooked calls (primitives, uploads, CLUT loads; not raw GIF packets) on a
// thread of its own, so that its work runs beside the VU1 programs and the GIF parsing instead of after them (the
// native renderer: its texture work took half of the VIF1 thread with three characters on screen). The calls that
// return nothing are queued with copies of their data and run in order on the worker; the calls that return data
// (and Initialize, Reset) are queued too and wait for their turn, so the wrapped backend only ever runs on the worker.
// Present and the debug queries go straight to the wrapped backend, which must already be thread-safe for them (the
// native renderer's Present runs on the window thread). Not for backends that take raw commands (see
// gs_threaded_backend.h).
std::unique_ptr<GSRasterBackend> CreateThreadedCookedGSBackend(std::unique_ptr<GSRasterBackend> inner);
