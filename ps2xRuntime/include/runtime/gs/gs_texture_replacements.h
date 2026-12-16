#ifndef PS2_GS_TEXTURE_REPLACEMENTS_H
#define PS2_GS_TEXTURE_REPLACEMENTS_H

// MKSM: texture replacements (PS2X_HD_TEXTURES, a pack in PCSX2's format) switched on and off while the game runs, for
// a game's settings. On by default; off, the GS backend draws the game's own textures and follows no uploads.

void ps2xSetTextureReplacements(bool on);
bool ps2xTextureReplacementsAvailable(); // the GPU backend opened a pack (PS2X_HD_TEXTURES named one with pictures)
// MKSM: the scene the game is in (a room, a menu; any number the game's module chooses): the pictures used in a scene
// are learned (kept beside the pack, <folder>.scenes) and loaded ahead the next time it is entered.
void ps2xTextureReplacementsScene(unsigned scene);
// MKSM: for another backend that replaces textures (the native one, patches/0102): the switch above, and whether it
// opened a pack (what ps2xTextureReplacementsAvailable reports)
bool ps2xTextureReplacementsOn();
void ps2xNoteTextureReplacementsAvailable(bool available);

#endif
