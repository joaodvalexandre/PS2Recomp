"""Lists the VIF1 commands of a recording of VIF1 data (MKVD file; --magic names another 4-byte magic).

    python tools/vif1_dump.py <dump> [--magic XXXX] [--record N] [--from I --count K] [--data] [--summary] [--launches]

The file is the magic "MKVD" and then records: tick (u32 LE), size (u32 LE), and `size` bytes of VIF1 data (one
transfer: a DMA chain's VIF data concatenated, or a smaller piece). The VIF state (STCYCL, BASE, OFFSET, TOPS, DBF,
ITOPS, MODE, MASK, ROW, COL) carries across records, so does the data of a DIRECT / DIRECTHL that goes on in the next
record. A truncated last record is read as far as it goes. The commands are numbered in order from 0 across the file.

  default      one line per command: index, record and byte offset, the decoded fields. An UNPACK shows its format,
               NUM, ADDR, FLG (address relative to TOPS) / USN / m (mask), CL/WL, MODE, the absolute VU1 data memory
               rows it writes (first..last and the step; "a/b" is a rows written of every b) and the TOPS it used.
               MSCAL, MSCALF and MSCNT show the start address, the TOP the program gets and the new TOPS.
  --record N   only the commands of record N (the state is still followed from the start of the file)
  --from I --count K
               only the commands I..I+K-1 (--from alone goes to the end, --count alone starts at 0)
  --data       also the first 4 source vectors of each UNPACK as integers (and floats for the 32-bit formats)
  --summary    per record: how many commands of each kind, and the UNPACKs grouped by (format, CL, WL, FLG, ADDR, m)
  --launches   one block per program launch (MSCAL, MSCALF, MSCNT): the UNPACKs that came after the previous launch
               (so, for the program of the launch before it, data for the NEXT launch) and then the launch line

It needs nothing but Python. The recording holds game data: keep it outside the repository.
"""
import struct
import sys
from collections import OrderedDict

NAMES = {0x00: "NOP", 0x01: "STCYCL", 0x02: "OFFSET", 0x03: "BASE", 0x04: "ITOP", 0x05: "STMOD", 0x06: "MSKPATH3",
         0x07: "MARK", 0x10: "FLUSHE", 0x11: "FLUSH", 0x13: "FLUSHA", 0x14: "MSCAL", 0x15: "MSCALF", 0x17: "MSCNT",
         0x20: "STMASK", 0x30: "STROW", 0x31: "STCOL", 0x4A: "MPG", 0x50: "DIRECT", 0x51: "DIRECTHL"}
LAUNCHES = (0x14, 0x15, 0x17)
ROWS = 0x400                         # rows (16 bytes) of VU1 data memory


class Vif:
    """The VIF1 registers that the decoding needs."""

    def __init__(self):
        self.cl = self.wl = 0
        self.base = self.ofst = self.tops = self.itops = 0
        self.dbf = 0
        self.mode = 0
        self.mask = 0
        self.row = (0, 0, 0, 0)
        self.col = (0, 0, 0, 0)
        self.pending = 0             # qwords of a DIRECT that continue in the next record


def ceil4(n):
    return (n + 3) & ~3


def unpack_format(cmd):
    vl, vn = cmd & 3, (cmd >> 2) & 3
    if vl == 3:
        return "V%d-5" % (vn + 1), 16, vn + 1
    bits = (32, 16, 8)[vl]
    return "V%d-%d" % (vn + 1, bits), bits * (vn + 1), vn + 1


def source_count(num, cl, wl):
    if wl == 0 or cl >= wl:
        return num
    return (num // wl) * cl + min(num % wl, cl)


def dest_row(base, i, cl, wl):
    if wl == 0:
        return (base + i) % ROWS
    if cl >= wl:
        return (base + (i // wl) * cl + i % wl) % ROWS
    return (base + i) % ROWS


def row_step(cl, wl):
    if wl == 0 or cl == wl or cl < wl:
        return "1"
    if wl == 1:
        return str(cl)
    return "%d/%d" % (wl, cl)


def launch(vif):
    """MSCAL, MSCALF, MSCNT: the program gets TOP = TOPS; TOPS moves to the other buffer."""
    top = vif.tops
    vif.tops = vif.base if vif.dbf else (vif.base + vif.ofst) % ROWS
    vif.dbf ^= 1
    return top, vif.tops


def decode_record(vif, number, tick, data, cmds, keep_data):
    """Appends the commands of one record to cmds; the state in vif is followed."""
    pos = 0
    if vif.pending:
        take = min(vif.pending, (len(data) + 15) // 16)
        vif.pending -= take
        pos = min(take * 16, len(data))
    while pos + 4 <= len(data):
        word = struct.unpack_from("<I", data, pos)[0]
        irq, cmd, num, imm = word >> 31, (word >> 24) & 0x7F, (word >> 16) & 0xFF, word & 0xFFFF
        c = {"idx": len(cmds), "rec": number, "off": pos, "cmd": cmd, "word": word, "kind": NAMES.get(cmd, "?"),
             "irq": irq}
        size = 4
        note = ""
        if cmd == 0x00:
            text = ""
        elif cmd == 0x01:
            vif.cl, vif.wl = imm & 0xFF, imm >> 8
            text = "CL %d WL %d" % (vif.cl, vif.wl)
        elif cmd == 0x02:
            vif.ofst = imm & 0x3FF
            vif.dbf = 0
            vif.tops = vif.base
            text = "OFST %d  DBF 0  TOPS = BASE = %d" % (vif.ofst, vif.tops)
        elif cmd == 0x03:
            vif.base = imm & 0x3FF
            text = "BASE %d" % vif.base
        elif cmd == 0x04:
            vif.itops = imm & 0x3FF
            text = "ITOPS %d" % vif.itops
        elif cmd == 0x05:
            vif.mode = imm & 3
            text = "MODE %d" % vif.mode
        elif cmd == 0x06:
            text = "PATH3 %s" % ("masked" if imm & 0x8000 else "enabled")
        elif cmd == 0x07:
            text = "MARK 0x%04X" % imm
        elif cmd in (0x10, 0x11, 0x13):
            text = ""
        elif cmd in LAUNCHES:
            top, new_tops = launch(vif)
            c["top"], c["tops_new"] = top, new_tops
            if cmd == 0x17:
                text = "continues  TOP %d  TOPS -> %d  (DBF %d)" % (top, new_tops, vif.dbf)
            else:
                c["start"] = imm * 8
                text = "start 0x%04X (imm 0x%04X)  TOP %d  TOPS -> %d  (DBF %d)" % (imm * 8, imm, top, new_tops,
                                                                                   vif.dbf)
        elif cmd == 0x20:
            size = 8
            if pos + 8 <= len(data):
                vif.mask = struct.unpack_from("<I", data, pos + 4)[0]
            text = "MASK 0x%08X" % vif.mask
        elif cmd in (0x30, 0x31):
            size = 20
            if pos + 20 <= len(data):
                vals = struct.unpack_from("<4I", data, pos + 4)
                if cmd == 0x30:
                    vif.row = vals
                else:
                    vif.col = vals
                text = " ".join("%08X" % v for v in vals)
            else:
                text = "(truncated)"
        elif cmd == 0x4A:
            count = num or 256
            size = 4 + count * 8
            text = "NUM %d  load address 0x%04X" % (count, imm * 8)
        elif cmd in (0x50, 0x51):
            qwords = imm or 65536
            start = pos + 4
            if start % 16:
                note = "  [unaligned: data starts at +0x%X, not on a qword]" % start
            have = max(0, len(data) - start)
            if qwords * 16 > have:
                vif.pending = qwords - (have + 15) // 16
                note += "  [continues in the next record: %d qwords pending]" % vif.pending
            text = "%d qwords" % qwords
            size = 4 + qwords * 16
        elif 0x60 <= cmd <= 0x7F:
            fmt, vbits, comps = unpack_format(cmd)
            count = num or 256
            addr, usn, flg, mask_on = imm & 0x3FF, (imm >> 14) & 1, (imm >> 15) & 1, (cmd >> 4) & 1
            nsrc = source_count(count, vif.cl, vif.wl)
            nbytes = ceil4((nsrc * vbits + 7) // 8)
            base = (addr + vif.tops) % ROWS if flg else addr
            c.update({"fmt": fmt, "num": count, "addr": addr, "usn": usn, "flg": flg, "m": mask_on, "cl": vif.cl,
                      "wl": vif.wl, "mode": vif.mode, "row0": dest_row(base, 0, vif.cl, vif.wl),
                      "row1": dest_row(base, count - 1, vif.cl, vif.wl), "step": row_step(vif.cl, vif.wl),
                      "tops": vif.tops, "nsrc": nsrc, "vbits": vbits, "comps": comps, "vl": cmd & 3})
            if keep_data:
                c["data"] = data[pos + 4:pos + 4 + nbytes]
            if cmd & 3 == 3 and comps != 4:
                note = "  [reserved: 5-5-5-1 needs V4]"
            text = unpack_text(c)
            size = 4 + nbytes
        else:
            c["kind"] = "unknown"
            text = "unknown word 0x%08X" % word
        if pos + size > len(data) and cmd not in (0x50, 0x51):
            note += "  [truncated: record ends %d bytes early]" % (pos + size - len(data))
        c["text"] = text + note + ("  IRQ" if irq else "")
        cmds.append(c)
        pos += size
    if pos < len(data) and not vif.pending:
        cmds.append({"idx": len(cmds), "rec": number, "off": pos, "cmd": -1, "word": 0, "kind": "unknown", "irq": 0,
                     "text": "%d trailing bytes (less than a word)" % (len(data) - pos)})


def rows_text(c):
    if c["row0"] == c["row1"] and c["num"] == 1:
        return "row %d" % c["row0"]
    return "rows %d..%d step %s" % (c["row0"], c["row1"], c["step"])


def unpack_text(c):
    flags = "%s %s m %d" % ("FLG" if c["flg"] else "abs", "USN" if c["usn"] else "sgn", c["m"])
    where = "ADDR %d" % c["addr"] + (" + TOPS %d" % c["tops"] if c["flg"] else "")
    return "%-5s NUM %3d  %s  %s  CL/WL %d/%d  MODE %d  %s  [%d src vectors]" % (
        c["fmt"], c["num"], flags, where, c["cl"], c["wl"], c["mode"], rows_text(c), c["nsrc"])


def vectors(c):
    """The first 4 source vectors of an UNPACK, as lists of numbers (and a list of floats for 32 bit data)."""
    data, comps, vbits = c["data"], c["comps"], c["vbits"]
    out = []
    for n in range(min(4, c["nsrc"])):
        start = n * vbits // 8
        chunk = data[start:start + vbits // 8]
        if len(chunk) < vbits // 8:
            break
        if c["vl"] == 3:
            v = struct.unpack("<H", chunk)[0]
            ints = [(v & 31) << 3, ((v >> 5) & 31) << 3, ((v >> 10) & 31) << 3, (v >> 15) << 7]
            out.append((ints, None))
            continue
        size = vbits // comps // 8
        code = {4: "I" if c["usn"] else "i", 2: "H" if c["usn"] else "h", 1: "B" if c["usn"] else "b"}[size]
        ints = list(struct.unpack("<%d%s" % (comps, code), chunk))
        floats = list(struct.unpack("<%df" % comps, chunk)) if size == 4 else None
        out.append((ints, floats))
    return out


def print_command(c, show_data, indent=""):
    print("%s%5d  r%-3d +0x%05X  %-8s %s" % (indent, c["idx"], c["rec"], c["off"], c["kind"] if c["cmd"] < 0x60 or
                                                c["cmd"] > 0x7F else "UNPACK", c["text"]))
    if show_data and "data" in c:
        for n, (ints, floats) in enumerate(vectors(c)):
            line = "%s         [%d] %s" % (indent, n, " ".join("%d" % v for v in ints))
            if floats:
                line += "   | " + " ".join("%.6g" % v for v in floats)
            print(line)


MAGIC = b"MKVD"


def load(path):
    with open(path, "rb") as f:
        blob = f.read()
    if blob[:4] != MAGIC:
        raise SystemExit("%s: not a VIF1 recording (magic %s)" % (path, MAGIC.decode("ascii", "replace")))
    records = []
    pos = 4
    while pos + 8 <= len(blob):
        tick, size = struct.unpack_from("<II", blob, pos)
        pos += 8
        data = blob[pos:pos + size]
        records.append((tick, size, data))
        pos += size
    return records


def decode_all(records, keep_data):
    vif = Vif()
    cmds = []
    for number, (tick, size, data) in enumerate(records):
        decode_record(vif, number, tick, data, cmds, keep_data)
    return cmds


def show_default(cmds, records, show_data):
    last = None
    for c in cmds:
        if c["rec"] != last:
            tick, size, data = records[c["rec"]]
            cut = "  (truncated: %d present)" % len(data) if len(data) < size else ""
            print("record %d  tick %d  %d bytes%s" % (c["rec"], tick, size, cut))
            last = c["rec"]
        print_command(c, show_data, "  ")


def show_summary(cmds, records):
    for number, (tick, size, data) in enumerate(records):
        mine = [c for c in cmds if c["rec"] == number]
        if not mine:
            continue
        print("record %d  tick %d  %d bytes  %d commands" % (number, tick, size, len(mine)))
        kinds = OrderedDict()
        for c in mine:
            name = "UNPACK" if 0x60 <= c["cmd"] <= 0x7F else c["kind"]
            kinds[name] = kinds.get(name, 0) + 1
        print("   " + "  ".join("%s %d" % (k, n) for k, n in kinds.items()))
        groups = OrderedDict()
        for c in mine:
            if "fmt" in c:
                key = (c["fmt"], c["cl"], c["wl"], c["flg"], c["addr"], c["m"])
                groups[key] = groups.get(key, 0) + 1
        if groups:
            print("   %-6s %3s %3s %3s %5s %2s  %s" % ("format", "CL", "WL", "FLG", "ADDR", "m", "count"))
            for (fmt, cl, wl, flg, addr, m), n in sorted(groups.items(), key=lambda kv: (kv[0][3], kv[0][4], kv[0])):
                print("   %-6s %3d %3d %3d %5d %2d  %d" % (fmt, cl, wl, flg, addr, m, n))


def show_launches(cmds, show_data):
    since = []
    count = 0

    def block(title):
        print("-- %s: %d UNPACK%s --" % (title, len(since), "" if len(since) == 1 else "s"))
        for u in since:
            print("      #%-5d r%-3d %-5s NUM %3d  %s  ADDR %-4d %-3s  CL/WL %d/%d  src %d" % (
                u["idx"], u["rec"], u["fmt"], u["num"], rows_text(u), u["addr"],
                "FLG" if u["flg"] else "abs", u["cl"], u["wl"], u["nsrc"]) + ("  TOPS %d" % u["tops"] if u["flg"]
                                                                              else ""))
            if show_data and "data" in u:
                for n, (ints, floats) in enumerate(vectors(u)):
                    print("               [%d] %s" % (n, " ".join("%d" % v for v in ints)) +
                          ("   | " + " ".join("%.6g" % v for v in floats) if floats else ""))

    for c in cmds:
        if "fmt" in c:
            since.append(c)
        elif c["cmd"] in LAUNCHES:
            block("before launch %d%s" % (count, "" if count == 0 else ", after launch %d" % (count - 1)))
            print("=> launch %d  #%d r%d +0x%05X  %s %s" % (count, c["idx"], c["rec"], c["off"], c["kind"], c["text"]))
            print()
            count += 1
            since = []
    if since:
        block("after the last launch (%d launches)" % count)


def main():
    args = sys.argv[1:]
    if not args:
        raise SystemExit(__doc__)
    global MAGIC
    if "--magic" in args:
        index = args.index("--magic")
        MAGIC = args[index + 1].encode("ascii")
        del args[index:index + 2]
    show_data = "--data" in args
    want_record = int(args[args.index("--record") + 1]) if "--record" in args else None
    first = int(args[args.index("--from") + 1]) if "--from" in args else None
    count = int(args[args.index("--count") + 1]) if "--count" in args else None
    records = load(args[0])
    cmds = decode_all(records, show_data)
    if want_record is not None:
        cmds = [c for c in cmds if c["rec"] == want_record]
    if first is not None or count is not None:
        lo = first or 0
        hi = lo + count if count is not None else None
        cmds = [c for c in cmds if c["idx"] >= lo and (hi is None or c["idx"] < hi)]
    if "--summary" in args:
        show_summary(cmds, records)
    elif "--launches" in args:
        show_launches(cmds, show_data)
    else:
        show_default(cmds, records, show_data)


if __name__ == "__main__":
    main()
