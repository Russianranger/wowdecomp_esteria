#!/usr/bin/env python3
"""Tests arm64_unwind_fix.py on small ARM64 images built here.

The first case is the shape found in the Esteria client's Lua parser (statement, MSVC 14.52 RelWithDebInfo):
a fragment restores x19/x20, then calls, and describes the restore as an epilog scope ending in `end`.
"""

import os
import struct
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import arm64_unwind_fix as fix  # noqa: E402

RET = 0xD65F03C0
NOP = 0xD503201F
BL = 0x94000010
LDP_FPLR = 0xA8C17BFD   # ldp x29, x30, [sp], #16
ADD_SP = 0x910043FF     # add sp, sp, #16
LDP_X19 = 0xA94153F3    # ldp x19, x20, [sp, #16]
STP_FPLR = 0xA9BF7BFD   # stp x29, x30, [sp, #-16]!
MOV_FP = 0x910003FD     # mov x29, sp
MOV_X0 = 0xAA1303E0     # mov x0, x19

TEXT = 0x1000
RDATA = 0x2000


def words(values):
    return b"".join(struct.pack("<I", value) for value in values)


def image(code, xdata, pdata, checksum=0):
    """An ARM64 PE32+ image: code at 0x1000, xdata then pdata (begin RVA, unwind word pairs) at 0x2000."""
    text = words(code).ljust(0x200, b"\0")
    xdata_bytes = words(xdata)
    pdata_at = RDATA + len(xdata_bytes)
    rdata = (xdata_bytes + b"".join(struct.pack("<II", TEXT + 4 * begin if begin is not None else 0, unwind)
                                    for begin, unwind in pdata)).ljust(0x200, b"\0")
    data = bytearray(0x200)
    data[0:2] = b"MZ"
    struct.pack_into("<I", data, 0x3C, 0x40)
    data[0x40:0x44] = b"PE\0\0"
    struct.pack_into("<HHIIIHH", data, 0x44, fix.ARM64, 2, 0, 0, 0, 0xF0, 0x22)
    optional = 0x58
    struct.pack_into("<H", data, optional, 0x20B)
    struct.pack_into("<I", data, optional + 64, checksum)
    struct.pack_into("<I", data, optional + 108, 16)
    struct.pack_into("<II", data, optional + 112 + 8 * 3, pdata_at, 8 * len(pdata))

    for index, (name, address, raw_at) in enumerate(((b".text", TEXT, 0x200), (b".rdata", RDATA, 0x400))):
        at = optional + 0xF0 + 40 * index
        data[at:at + 8] = name.ljust(8, b"\0")
        struct.pack_into("<IIII", data, at + 8, 0x200, address, 0x200, raw_at)

    return bytearray(bytes(data) + text + rdata)


def xdata_words(data, count, at=RDATA):
    return list(struct.unpack_from("<%dI" % count, data, 0x400 + at - RDATA))


class UnwindFixTests(unittest.TestCase):
    def run_fix(self, data, fix_it=True):
        lines = []
        stats = fix.scan(fix.Image(data), fix_it, lines.append)
        return stats, lines

    def test_scope_ending_on_a_call_takes_the_next_scope(self):
        # Like the client's statement fragment: epilog at +0, restore of x19/x20 at +4 then a call at +5,
        # epilog at +7. Codes: end_c set_fp save_fplr_x alloc_s end | save_regp(x19,x20) end.
        code = [LDP_FPLR, ADD_SP, RET, MOV_X0, LDP_X19, BL, NOP, LDP_FPLR, ADD_SP, RET, NOP, NOP, NOP, NOP, NOP]
        record = [0x10C0000F, 0x00800000, 0x01400004, 0x00800007, 0x0181E1E5, 0xE402C8E4]
        data = image(code, record, [(0, 0)])
        struct.pack_into("<I", data, 0x400 + len(words(record)) + 4, RDATA)
        stats, lines = self.run_fix(data)
        self.assertEqual(stats["bad scopes"], 1, lines)
        self.assertIn("epilog scope 1 at +16", lines[0])
        self.assertEqual(xdata_words(data, 6), [0x10C0000F, 0x00800000, 0x00800007, 0x00800007, 0x0181E1E5,
                                                0xE402C8E4])
        stats, _ = self.run_fix(data)
        self.assertEqual(stats["bad scopes"], 0)

    def test_last_bad_scope_moves_past_the_function(self):
        code = [MOV_X0, LDP_X19, BL, NOP]
        record = [0x10400004, 0x01400001, 0x0181E1E5, 0xE402C8E4]
        data = image(code, record, [(0, 0)])
        struct.pack_into("<I", data, 0x400 + len(words(record)) + 4, RDATA)
        stats, _ = self.run_fix(data)
        self.assertEqual(stats["bad scopes"], 1)
        self.assertEqual(xdata_words(data, 2)[1], 0x01400004)

    def test_correct_epilogs_are_left_alone(self):
        # A scope ending in ret, and one ended by end_c whose "any one instruction" is a call.
        code = [LDP_X19, BL, LDP_FPLR, ADD_SP, RET, LDP_FPLR, ADD_SP, RET]
        # Codes: end_c set_fp save_fplr_x alloc_s end | save_regp end_c set_fp save_fplr_x alloc_s end
        record = [0x20800008, 0x01400000, 0x00800005, 0x0181E1E5, 0xE502C8E4, 0xE40181E1, 0xE3E3E3E3]
        data = image(code, record, [(0, 0)])
        struct.pack_into("<I", data, 0x400 + len(words(record)) + 4, RDATA)
        before = bytes(data)
        stats, lines = self.run_fix(data)
        self.assertEqual(stats["bad scopes"], 0, lines)
        self.assertEqual(bytes(data), before)

    def test_single_end_epilog_over_a_call_is_dropped(self):
        # E=1, epilog codes from index 1 (save_fplr_x, end): the last two instructions, the second a call.
        code = [STP_FPLR, MOV_FP, MOV_X0, BL]
        record = [0x08600004, 0xE3E481E1]
        data = image(code, record, [(0, 0)])
        struct.pack_into("<I", data, 0x400 + len(words(record)) + 4, RDATA)
        stats, _ = self.run_fix(data)
        self.assertEqual(stats["bad single"], 1)
        self.assertEqual(xdata_words(data, 1)[0], 0x08000004)

    def test_packed_end_epilog_over_a_call_becomes_flag_2(self):
        # Flag 1, 6 instructions, CR 3 (fp/lr chained), 16 byte frame: the last 3 instructions are "the epilog".
        packed = 1 | (6 << 2) | (3 << 21) | (1 << 23)
        code = [STP_FPLR, MOV_FP, NOP, MOV_X0, NOP, BL]
        data = image(code, [], [(0, packed)])
        stats, _ = self.run_fix(data)
        self.assertEqual(stats["bad packed"], 1)
        self.assertEqual(struct.unpack_from("<I", data, 0x404)[0], (packed & ~3) | 2)

    def test_call_inside_an_epilog_that_still_restores_lr_is_left_alone(self):
        # Scope at +4: save_regp, save_fplr_x, alloc_s, end; the call at +5 unwinds through save_fplr_x: fine.
        code = [MOV_X0, MOV_X0, MOV_X0, MOV_X0, LDP_X19, BL, LDP_FPLR, ADD_SP, RET]
        # Codes: set_fp save_fplr_x alloc_s end | save_regp save_fplr_x alloc_s end
        record = [0x18400009, 0x01000004, 0xE40181E1, 0x018102C8, 0xE3E3E3E4]
        data = image(code, record, [(0, 0)])
        struct.pack_into("<I", data, 0x400 + len(words(record)) + 4, RDATA)
        before = bytes(data)
        stats, lines = self.run_fix(data)
        self.assertEqual(stats["bad scopes"], 0, lines)
        self.assertEqual(bytes(data), before)

    def test_calls_where_an_end_epilog_begins_are_left_alone(self):
        # The unwinder runs the whole epilog there: the same as the body. Packed: CR 3, 16 byte frame, so its
        # computed epilog is the last 3 instructions; the call is the first of them. E=1: the same with xdata.
        packed = 1 | (6 << 2) | (3 << 21) | (1 << 23)
        data = image([STP_FPLR, MOV_FP, NOP, BL, LDP_FPLR, RET], [], [(0, packed)])
        stats, _ = self.run_fix(data)
        self.assertEqual(stats["bad packed"], 0)
        code = [STP_FPLR, MOV_FP, BL, LDP_FPLR, RET]
        record = [0x08600005, 0xE3E481E1]  # E=1, epilog codes from index 1: save_fplr_x, end
        data = image(code, record, [(0, 0)])
        struct.pack_into("<I", data, 0x400 + len(words(record)) + 4, RDATA)
        stats, _ = self.run_fix(data)
        self.assertEqual(stats["bad single"], 0)

    def test_check_only_changes_nothing(self):
        code = [LDP_FPLR, ADD_SP, RET, MOV_X0, LDP_X19, BL, NOP, LDP_FPLR, ADD_SP, RET, NOP, NOP, NOP, NOP, NOP]
        record = [0x10C0000F, 0x00800000, 0x01400004, 0x00800007, 0x0181E1E5, 0xE402C8E4]
        data = image(code, record, [(0, 0)], checksum=0x1234)
        struct.pack_into("<I", data, 0x400 + len(words(record)) + 4, RDATA)
        before = bytes(data)
        stats, _ = self.run_fix(data, fix_it=False)
        self.assertEqual(stats["bad scopes"], 1)
        self.assertEqual(bytes(data), before)

    def test_checksum_is_recomputed_when_present(self):
        code = [LDP_FPLR, ADD_SP, RET, MOV_X0, LDP_X19, BL, NOP, LDP_FPLR, ADD_SP, RET, NOP, NOP, NOP, NOP, NOP]
        record = [0x10C0000F, 0x00800000, 0x01400004, 0x00800007, 0x0181E1E5, 0xE402C8E4]
        data = image(code, record, [(0, 0)], checksum=0x1234)
        struct.pack_into("<I", data, 0x400 + len(words(record)) + 4, RDATA)
        image_ = fix.Image(data)
        fix.scan(image_, True, lambda line: None)
        image_.update_checksum()
        stored = struct.unpack_from("<I", data, image_.checksum_at)[0]
        self.assertNotEqual(stored, 0x1234)
        image_.update_checksum()
        self.assertEqual(struct.unpack_from("<I", data, image_.checksum_at)[0], stored)


if __name__ == "__main__":
    unittest.main()
