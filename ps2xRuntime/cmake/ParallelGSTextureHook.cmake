# MKSM: the texture replacement hook (patch 0087), included by ParallelGSTransferTails.cmake before it writes the patched
# gs_interface.cpp. Four single-line string replacements (the file has CRLF line ends): the hook's definition, the TEX0
# of each CLUT load, a call when a cached texture image is made, and the swap of the image bound for a draw (sampled
# over the whole texture). Without a hook installed (runtime/gs/gs_texture_replacement_hook.h) nothing changes. A failed
# match is a configure error, as for the tails.

patch_gs_transfer("#include \"gs_registers_debug.hpp\""
    "#include \"gs_registers_debug.hpp\"\n#include \"runtime/gs/gs_texture_replacement_hook.h\" // MKSM\nnamespace ParallelGS { TextureReplacementHook textureReplacementHook; } // MKSM")

patch_gs_transfer("PaletteUploadDescriptor palette_desc = {};"
    "PaletteUploadDescriptor palette_desc = {}; textureReplacementHook.clutTex0 = ctx.tex0.bits; // MKSM")

patch_gs_transfer("image = renderer.create_cached_texture(desc);"
    "image = renderer.create_cached_texture(desc); if (textureReplacementHook.created) { const uint64_t mksmRegs[7] = { desc.tex0.bits, desc.tex1.bits, desc.texa.bits, desc.clamp.bits, desc.miptbp1_3.bits, desc.miptbp4_6.bits, textureReplacementHook.clutTex0 }; const uint32_t mksmRect[5] = { desc.rect.x, desc.rect.y, desc.rect.width, desc.rect.height, desc.rect.levels }; textureReplacementHook.created(textureReplacementHook.user, image->get_cookie(), mksmRegs, mksmRect, desc.samples, long_term_cache_texture); } // MKSM")

patch_gs_transfer("render_pass.tex_infos.push_back(info);"
    "if (textureReplacementHook.replacement && !info.info.arrayed) { Vulkan::ImageHandle mksmImage = textureReplacementHook.replacement(textureReplacementHook.user, image->get_cookie()); if (mksmImage) { info.view = &mksmImage->get_view(); info.info.sizes.z = 1.0f / float(width); info.info.sizes.w = 1.0f / float(height); info.info.bias.x = 0.0f; info.info.bias.y = 0.0f; if (uint32_t(desc.clamp.desc.WMS) == CLAMPBits::CLAMP) info.info.region.z = float(width) - 1.0f; if (uint32_t(desc.clamp.desc.WMT) == CLAMPBits::CLAMP) info.info.region.w = float(height) - 1.0f; render_pass.held_images.push_back(std::move(mksmImage)); } } // MKSM\n\t\trender_pass.tex_infos.push_back(info);")

target_include_directories(parallel-gs PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../include")
