#pragma once

#include "runtime/gs/gs_types.h"

#include <cstdint>
#include <vector>

struct GSDebugSnapshot;

class GSRasterBackend
{
public:
    virtual ~GSRasterBackend() = default;

    virtual void Initialize(uint8_t *vram, uint32_t vramSize) = 0;
    virtual void Reset() = 0;
 
    virtual bool UsesRawCommands() const { return false; }
    virtual void ProcessGIF(uint32_t, const uint8_t *, uint32_t) {}
    virtual void WriteRegisterRaw(uint8_t, uint64_t) {}
    virtual void ReadRegisterState(GSDebugSnapshot &) const {} 
    virtual uint64_t GetReadbackCount() const { return 0; }

    virtual void Submit(const GSPrimitiveBatch &batch) = 0;
    virtual void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) = 0;

    virtual void BeginTransfer(const GSTransferCommand &command) = 0;
    virtual void UploadImage(const uint8_t *data, uint32_t sizeBytes) = 0;

    virtual void Flush() = 0;
    virtual void TextureFlush() = 0;
    virtual void Sync(GSSyncReason reason) = 0;
    virtual PresentationFrame Present(const GSPresentationRequest &request) = 0;

    virtual bool ClearFramebuffer(const GSContext &context, uint32_t rgba) = 0;
    virtual uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) = 0;

    virtual uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const = 0;
    virtual void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) = 0;
    virtual void SnapshotVram(std::vector<uint8_t> &out) const = 0;
    virtual GSTransferSnapshot GetTransferSnapshot() const = 0;

    // MKSM: a vertical blank, on the EE thread (EeScheduler, VBlankStart), for a backend that scans out itself: one call
    // per field, in order, as the CRTC sees them (paraLLEl-GS's deinterlacer weaves each field with the ones before).
    // Present then hands the host the last picture scanned out.
    virtual void VBlank(const GSPresentationRequest &) {}

    // MKSM: picture settings changed while the game runs (a settings menu), from any thread: super-sampling (1, 2, 4, 8
    // or 16 samples) and the progressive scanout. A backend without them ignores the call.
    virtual void SetPictureSettings(uint32_t /*samples*/, bool /*progressive*/) {}

    // MKSM: returns once every call made before it has run (a backend on a thread of its own, patch 0114); the others
    // run their calls at once.
    virtual void WaitIdle() {}

    // MKSM: patch 0119. DISPFB changed (the game flipped), in order with the drawing calls, with the display registers
    // and the field at the flip. A backend that keeps its own record of the drawing shows the buffer the last flip it
    // has drawn up to names, not the one the registers name now (whose drawing may still be queued).
    virtual void DisplayChanged(const GSPresentationRequest &) {}
};
