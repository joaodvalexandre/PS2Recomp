#ifndef PS2_GS_TEXTURE_REPLACEMENTS_H
#define PS2_GS_TEXTURE_REPLACEMENTS_H

// MKSM: texture replacements (PS2X_HD_TEXTURES, a pack in PCSX2's format) switched on and off while the game runs, for
// a game's settings. On by default; off, the GS backend draws the game's own textures and follows no uploads.

void ps2xSetTextureReplacements(bool on);
bool ps2xTextureReplacementsAvailable(); // the GPU backend opened a pack (PS2X_HD_TEXTURES named one with pictures)

#endif
