#ifndef PS2_GS_TEXTURE_REPLACEMENT_HOOK_H
#define PS2_GS_TEXTURE_REPLACEMENT_HOOK_H

// MKSM: the texture replacement hook of paraLLEl-GS. The build adds it to paraLLEl-GS's gs_interface.cpp
// (cmake/ParallelGSTextureHook.cmake); the runtime's backend fills it in (gs_parallel_backend.cpp, PS2X_HD_TEXTURES).
// Both functions are called on the thread that feeds the GS, inside GSInterface::gif_transfer.

#include <cstdint>
#include "image.hpp"

namespace ParallelGS
{
    struct TextureReplacementHook
    {
        void *user = nullptr;
        // The TEX0 of the last CLUT load (set by GSInterface::handle_clut_upload when it loads the CLUT).
        uint64_t clutTex0 = 0;
        // A cached texture image was made for a texture descriptor. regs: TEX0, TEX1, TEXA, CLAMP, MIPTBP1, MIPTBP2, and
        // the TEX0 of the last CLUT load (paraLLEl-GS clears CBP, CSM and CLD in its descriptor: the palette is in its CLUT bank);
        // rect: x, y, width, height, levels of the image (the part of the texture it holds). longTerm: the image is
        // kept across render passes (a resource texture; false for possible render-target feedback). Called for every
        // image made, so a pooled image made again for another texture is reported again.
        void (*created)(void *user, uint64_t cookie, const uint64_t *regs, const uint32_t *rect, uint32_t samples,
                        bool longTerm) = nullptr;
        // The image to sample instead of the cached image with this cookie, or an empty handle: a picture of the whole
        // texture, any size. The draw samples it over the whole texture (texel size 1 / (1 << TW), no bias, a CLAMP
        // region of the whole texture), whatever part of the texture the cached image held.
        Vulkan::ImageHandle (*replacement)(void *user, uint64_t cookie) = nullptr;
    };

    extern TextureReplacementHook textureReplacementHook;
}

#endif
