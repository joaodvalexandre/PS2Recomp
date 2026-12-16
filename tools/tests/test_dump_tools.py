"""Tests of gs_dump.py and vif1_dump.py on recordings built here: a few GIF packets and VIF commands.
Run: python3 -I -m unittest discover -s PS2Recomp/tools/tests"""
import contextlib
import io
import os
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import gs_dump  # noqa: E402
import vif1_dump  # noqa: E402


def giftag(nloop, eop, flg, nreg, regs):
    return struct.pack("<QQ", nloop | (eop << 15) | (flg << 58) | (nreg << 60), regs)


def ad(register, value):
    return struct.pack("<QQ", value, register)


def xyz(x, y, z=0):
    return (x << 4) | ((y << 4) << 16) | (z << 32)


def gs_record(path, packet, tick):
    return struct.pack("<III", tick, path, len(packet)) + packet


class GsDumpTest(unittest.TestCase):
    def dump(self, magic=b"MKGD"):
        setup = giftag(2, 1, 0, 1, 0xE) + ad(0x4C, 10 << 16) + ad(0x18, 0)   # FRAME_1 (fbw 10), XYOFFSET_1
        draw = (giftag(4, 1, 0, 1, 0xE) + ad(0x00, 3) +                          # PRIM triangle, then three XYZ2
                ad(0x05, xyz(10, 10)) + ad(0x05, xyz(50, 10)) + ad(0x05, xyz(10, 50)))
        handle = tempfile.NamedTemporaryFile(delete=False)
        self.addCleanup(os.unlink, handle.name)
        handle.write(magic + b"\0\0\0\0" + gs_record(3, setup, 1) + gs_record(1, draw, 2))
        handle.close()
        return handle.name

    def test_a_triangle_is_one_batch_with_its_box(self):
        gs = gs_dump.load(self.dump())
        batches = [b for frame in gs.frames for b in frame["batches"]]
        self.assertEqual(len(batches), 1)
        self.assertEqual(batches[0]["kicks"], 1)
        self.assertEqual((batches[0]["x0"], batches[0]["x1"], batches[0]["y0"], batches[0]["y1"]), (10.0, 50.0, 10.0, 50.0))

    def test_the_command_line_lists_the_batches(self):
        path = self.dump()
        out = io.StringIO()
        old = sys.argv
        sys.argv = ["gs_dump.py", path, "--batches"]
        try:
            with contextlib.redirect_stdout(out):
                gs_dump.main()
        finally:
            sys.argv = old
        self.assertIn("1 primitives drawn", out.getvalue())
        self.assertIn("batch    0  path 1", out.getvalue())

    def test_another_magic_is_refused_unless_named(self):
        other = self.dump(b"XXGD")
        with self.assertRaises(SystemExit):
            gs_dump.load(other)
        old_magic, old_argv = gs_dump.MAGIC, sys.argv
        sys.argv = ["gs_dump.py", other, "--magic", "XXGD"]
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                gs_dump.main()
        finally:
            gs_dump.MAGIC, sys.argv = old_magic, old_argv


class Vif1DumpTest(unittest.TestCase):
    def recording(self, magic=b"MKVD"):
        words = [0x00000000, (0x01 << 24) | 0x0404,            # NOP, STCYCL CL 4 WL 4
                 (0x6C << 24) | (1 << 16) | 0, 1, 2, 3, 4,   # UNPACK V4-32, NUM 1, ADDR 0, one vector
                 (0x14 << 24) | 0x0010]                      # MSCAL
        data = b"".join(struct.pack("<I", w) for w in words)
        handle = tempfile.NamedTemporaryFile(delete=False)
        self.addCleanup(os.unlink, handle.name)
        handle.write(magic + struct.pack("<II", 7, len(data)) + data)
        handle.close()
        return handle.name

    def test_commands_are_decoded_in_order(self):
        commands = vif1_dump.decode_all(vif1_dump.load(self.recording()), False)
        self.assertEqual([c["kind"] for c in commands], ["NOP", "STCYCL", "?", "MSCAL"])
        self.assertEqual(commands[2]["fmt"], "V4-32")
        self.assertEqual((commands[2]["cl"], commands[2]["wl"]), (4, 4))
        self.assertEqual(commands[3]["start"], 0x80)

    def test_launches_group_the_unpacks_before_them(self):
        commands = vif1_dump.decode_all(vif1_dump.load(self.recording()), False)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            vif1_dump.show_launches(commands, False)
        self.assertIn("before launch 0: 1 UNPACK", out.getvalue())
        self.assertIn("=> launch 0", out.getvalue())

    def test_a_truncated_last_record_is_read_as_far_as_it_goes(self):
        path = self.recording()
        blob = open(path, "rb").read()
        open(path, "wb").write(blob[:-6])
        records = vif1_dump.load(path)
        self.assertEqual(len(records), 1)
        self.assertLess(len(records[0][2]), records[0][1])

    def test_the_magic_is_checked_and_can_be_named(self):
        other = self.recording(b"XXVD")
        with self.assertRaises(SystemExit):
            vif1_dump.load(other)
        old_magic, old_argv = vif1_dump.MAGIC, sys.argv
        sys.argv = ["vif1_dump.py", other, "--magic", "XXVD", "--summary"]
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                vif1_dump.main()
        finally:
            vif1_dump.MAGIC, sys.argv = old_magic, old_argv


if __name__ == "__main__":
    unittest.main()
