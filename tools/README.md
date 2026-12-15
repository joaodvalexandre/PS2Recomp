# Bring-up tools

Python tools for a game recompiled with PS2Recomp (MKSM: from the project's `patches/0126`). They need nothing but
Python (`ee_disasm.py` also `pip install capstone`) and read the generated runner folder (`ps2xRuntime/src/runner`)
and the game's ELF. Game specific names are arguments with generic defaults.

| Tool | What |
|---|---|
| `missing_targets.py <ELF> [--runner <folder>] [--data-pointers [--entry-points] [--prefix <name>]]` | direct calls and tail jumps, and function pointers in data, whose target has no generated function; `--entry-points` prints them as entry points of the recompiler's TOML |
| `return_targets.py [<runner folder>]` | return addresses of calls that fall inside another generated function without a resume point |
| `ee_disasm.py <ELF> <address, range or name> [--runner <folder>] [--config <toml>]` | disassembly with the EE's COP2 and MMI instructions decoded, call targets named from the runner and the TOML |
| `gs_dump.py <dump> [--magic XXXX] ...` | a recording of GIF packets: uploads, draw batches with their GS state, textures and buffers as PNG (the recorder is the game's override module) |
| `vif1_dump.py <dump> [--magic XXXX] ...` | a recording of raw VIF1 data: commands, summary, the UNPACKs between program launches |

Tests (synthetic inputs only: a few instructions in a tiny ELF, a runner folder, a small GIF and VIF stream):

    python -I -m unittest discover -s tools/tests
