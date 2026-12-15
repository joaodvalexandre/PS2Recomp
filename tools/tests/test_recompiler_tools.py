"""Tests of missing_targets.py, return_targets.py and ee_disasm.py on synthetic inputs: a few instructions in a tiny ELF
and a runner folder written here. Run: python3 -I -m unittest discover -s PS2Recomp/tools/tests"""
import contextlib
import io
import os
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import ee_disasm  # noqa: E402
import missing_targets  # noqa: E402
import return_targets  # noqa: E402

BASE = 0x100000
JAL = lambda target: 0x0C000000 | ((target >> 2) & 0x03FFFFFF)
J = lambda target: 0x08000000 | ((target >> 2) & 0x03FFFFFF)
JR_RA = 0x03E00008
NOP = 0
ADDIU_SP = 0x27BDFFE0  # addiu sp, sp, -0x20


def write_elf(path, words, data=b"", data_vaddr=0x200000):
    """A little-endian ELF32 with one executable segment at BASE (the words) and, with `data`, a data segment."""
    code = b"".join(struct.pack("<I", w) for w in words)
    segments = [(BASE, code, 5)]
    if data:
        segments.append((data_vaddr, data, 6))
    header = bytearray(52)
    header[0:4] = b"\x7fELF"
    struct.pack_into("<I", header, 0x1C, 52)           # e_phoff
    struct.pack_into("<HH", header, 0x2A, 32, len(segments))  # e_phentsize, e_phnum
    offset = 52 + 32 * len(segments)
    table = b""
    body = b""
    for vaddr, blob, flags in segments:
        table += struct.pack("<IIIIIIII", 1, offset + len(body), vaddr, vaddr, len(blob), len(blob), flags, 4)
        body += blob
    with open(path, "wb") as handle:
        handle.write(bytes(header) + table + body)


def write_runner(folder, functions, registered):
    """functions: {start: (name, [(pc, True)...])}: one generated file each, commented with the pcs it translated."""
    os.makedirs(folder, exist_ok=True)
    for start, (name, pcs) in functions.items():
        with open(os.path.join(folder, "%s_0x%X.cpp" % (name, start)), "w") as handle:
            handle.write("// generated\n" + "".join("// 0x%x: instruction\n" % pc for pc in pcs))
    with open(os.path.join(folder, "register_functions.cpp"), "w") as handle:
        handle.write("".join("table[%d] = fn%d; // 0x%08X\n" % (i, i, a) for i, a in enumerate(registered)))


class MissingTargetsTest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        self.runner = os.path.join(self.dir.name, "runner")
        self.elf = os.path.join(self.dir.name, "game.elf")

    def run_tool(self, *extra):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            missing_targets.main(["missing_targets.py", self.elf, "--runner", self.runner, *extra])
        return out.getvalue()

    def test_a_call_to_an_unregistered_address_is_listed(self):
        # f at 0x100000 calls 0x100020, which no table entry serves; g at 0x100010 calls f (registered)
        words = [JAL(BASE + 0x20), NOP, JR_RA, NOP,
                 JAL(BASE), NOP, JR_RA, NOP,
                 ADDIU_SP, NOP, JR_RA, NOP]
        write_elf(self.elf, words)
        write_runner(self.runner, {BASE: ("f", [BASE]), BASE + 0x10: ("g", [BASE + 0x10])},
                     registered=[BASE, BASE + 0x10])
        text = self.run_tool()
        self.assertIn("0x00100020", text)
        self.assertIn("jal at 0x100000 in f", text)
        self.assertNotIn("0x00100000  first word", text)  # a registered target
        self.assertIn("1 unreachable targets in generated code", text)

    def test_nothing_is_listed_when_every_target_is_registered(self):
        write_elf(self.elf, [JAL(BASE + 0x10), NOP, JR_RA, NOP, JR_RA, NOP])
        write_runner(self.runner, {BASE: ("f", [BASE])}, registered=[BASE, BASE + 0x10])
        self.assertIn("0 unreachable targets", self.run_tool())

    def test_a_call_in_code_the_recompiler_did_not_translate_is_ignored(self):
        write_elf(self.elf, [JAL(BASE + 0x20), NOP, JR_RA, NOP])
        write_runner(self.runner, {BASE: ("f", [])}, registered=[BASE])  # no "// 0x100000:" line
        self.assertIn("0 unreachable targets", self.run_tool())

    def test_data_pointers_to_function_starts_become_entry_points_with_the_prefix(self):
        # 0x100010 allocates a stack frame (a function start) and a data word points at it; it is not registered
        words = [JR_RA, NOP, NOP, NOP, ADDIU_SP, NOP, JR_RA, NOP]
        write_elf(self.elf, words, data=struct.pack("<I", BASE + 0x10))
        write_runner(self.runner, {BASE: ("f", [BASE])}, registered=[BASE])
        text = self.run_tool("--data-pointers", "--entry-points", "--prefix", "game_ptr_")
        self.assertIn('"game_ptr_100010@0x00100010",', text)
        listing = self.run_tool("--data-pointers")
        self.assertIn("allocates a frame", listing)
        self.assertIn("1 function pointers to unregistered code", listing)


class ReturnTargetsTest(unittest.TestCase):
    def make(self, folder, label):
        os.makedirs(folder, exist_ok=True)
        # f: 0x100000-0x100010 calls and expects to resume at 0x100020, inside g (0x100010-0x100040)
        with open(os.path.join(folder, "sub_00100000.cpp"), "w") as handle:
            handle.write("// Address: 0x100000 - 0x100010\nSET_GPR_U32(ctx, 31, 0x100020u);\n")
        with open(os.path.join(folder, "sub_00100010.cpp"), "w") as handle:
            handle.write("// Address: 0x100010 - 0x100040\n" + ("case 0x100020u: goto label_100020;\n" if label else ""))

    def test_a_return_address_inside_another_function_without_a_label_is_reported(self):
        with tempfile.TemporaryDirectory() as folder:
            self.make(folder, label=False)
            functions, problems = return_targets.analyze(folder)
            self.assertEqual(len(functions), 2)
            self.assertEqual(problems, [(0x100020, 0x100000, "0x100010")])

    def test_a_resume_label_makes_it_fine(self):
        with tempfile.TemporaryDirectory() as folder:
            self.make(folder, label=True)
            self.assertEqual(return_targets.analyze(folder)[1], [])


class DisassemblerPartsTest(unittest.TestCase):
    def test_cop2_and_mmi_words_are_decoded_without_capstone(self):
        # vaddx.xyzw vf1, vf2, vf3: COP2, rs 0x10 (CO), dest 0xF, ft 3, fs 2, fd 1, function 0
        word = (0x12 << 26) | (1 << 25) | (0xF << 21) | (3 << 16) | (2 << 11) | (1 << 6) | 0x00
        self.assertEqual(ee_disasm.decode_special(word), "vaddx.xyzw vf1, vf2, vf3")
        self.assertTrue(ee_disasm.decode_special((0x1C << 26) | 0x04).startswith("plzcw"))
        self.assertEqual(ee_disasm.decode_special(0x0000000F), "sync")
        self.assertEqual(ee_disasm.decode_special((0x1E << 26) | (4 << 21) | (5 << 16) | 0xFFF0), "lq $a1, -16($a0)")
        self.assertEqual(ee_disasm.decode_special(0xFFFFFFFF)[:6], ".word ")

    def test_the_function_map_reads_the_runner_and_the_config(self):
        with tempfile.TemporaryDirectory() as folder:
            runner = os.path.join(folder, "runner")
            write_runner(runner, {BASE: ("start", []), BASE + 0x40: ("sub_00100040", [])}, registered=[])
            config = os.path.join(folder, "recomp.toml")
            with open(config, "w") as handle:
                handle.write('stubs = [\n  "sceCdSync@0x100100",\n]\n')
            starts, names = ee_disasm.load_map(runner, config)
            self.assertEqual(starts[BASE], ("start", BASE + 0x40))
            self.assertEqual(names["sceCdSync"], 0x100100)
            starts, _ = ee_disasm.load_map(runner, None)
            self.assertNotIn(0x100100, starts)

    def test_an_address_outside_the_file_image_is_refused(self):
        with tempfile.TemporaryDirectory() as folder:
            elf = os.path.join(folder, "g.elf")
            write_elf(elf, [JR_RA, NOP])
            data, segments = ee_disasm.load_elf(elf)
            self.assertEqual(ee_disasm.read_bytes(data, segments, BASE, 8), struct.pack("<II", JR_RA, NOP))
            with self.assertRaises(SystemExit):
                ee_disasm.read_bytes(data, segments, 0x300000, 4)


if __name__ == "__main__":
    unittest.main()
