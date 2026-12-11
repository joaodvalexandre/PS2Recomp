#pragma once
#include "runtime/gs/gs_backend.h"

#include <cstddef>
#include <memory>

// MKSM: the GS on its own thread, as PCSX2's MTGS. The returned backend queues what the EE thread hands the backend
// (GIF packets, register writes, flushes, vertical blanks), with copies of their data, in a ring that a worker thread
// runs in order on the wrapped backend; the calls that return data wait until the worker has run everything queued
// before them. Present and the debug queries go straight to the wrapped backend, which must be thread-safe for them
// (paraLLEl-GS's backend locks its own mutex). Only for backends that take raw commands (UsesRawCommands).
std::unique_ptr<GSRasterBackend> CreateThreadedGSBackend(std::unique_ptr<GSRasterBackend> inner,
                                                         size_t ringBytes = 64u * 1024u * 1024u);
