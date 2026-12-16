# Upstream

This toolkit started as a fork of [ran-j/PS2Recomp](https://github.com/ran-j/PS2Recomp) (GPLv3, see `LICENSE`; the
copyright notices of upstream's authors stay). It is developed on its own from here: no merges or rebases from upstream.

- Base: upstream commit `e563698` (2026-10-23) plus the project's own changes (128 patches, applied as one tree).
- Last upstream state read: `a25c97a` (2026-12-11, as in the fork's `main`).
- Taken from upstream after the base, with `git cherry-pick -x` (the hash is in each commit message): `86030f5`, `cdcf3f0`,
  `3df8710`, `61bad59`, `e787811`, `d13b819`, `de1bf51`, `7214150`, `9f3e303`, `4a2fad2`, `4c7e184`, `4056daf`, `4977b3d`.
- Not taken, to read and port by hand when needed: `ccc1655`, `acf2354`, `5810e20`, `5261e83`, `abaf0ca`, `9a095c3`, `0c8516b`,
  `0d4ef9d`, `a25c97a`. Already in our tree: `fdeaa66`. Not wanted (CPU rasterizer, unused): `2ab89fa`, `0ce49d1`.
- Removed from the tree: the Android and PS Vita ports and the Studio (`ps2xStudio`).

A fix read upstream is ported as a normal commit that says `ported from upstream <hash>` and is listed here.
