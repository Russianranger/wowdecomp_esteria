#!/usr/bin/env python3
"""Find and neutralize ARM64 epilog descriptions that cover a call, in a linked PE image.

MSVC's ARM64 shrink wrapping can restore callee-saved registers right before a call and describe that restore as
an epilog scope ending in `end` (`ret`), although the instruction in the `ret` slot is the call. An unwinder looks
a caller's frame up at its call instruction (the return address - 4, for a frame unwound to a call: Windows and
Wine both do), finds itself in that epilog with only the `ret` left, takes lr as the return address and makes no
progress. Windows raises STATUS_BAD_FUNCTION_TABLE; Wine loops forever. A Lua error (an unwinding longjmp) or a
C++ exception thrown through such a frame never arrives: the Esteria client froze at its first add-on Lua error.

Such a description is wrong where unwinding a call inside it, the way Wine's unwinder does (dlls/ntdll/unwind.c:
skip the epilog instructions before the call, run the rest), does not restore lr: the frame then returns to the call
itself. This rewrites those descriptions so the unwinder uses the frame's body codes at the call, which are right
there: whatever was restored before the call, the saved values are still in their slots.

- .xdata epilog scopes (E=0): the bad scope takes the next good scope's place (or moves past the function), which
  keeps the scope list sorted and the record's size.
- A single epilog at the end (E=1) or packed data with an epilog at the end (Flag 1): no epilog is described any
  more (E=0 without scopes; packed Flag 2, "no prolog or epilog", same frame).

Prints what it finds; with --fix it patches the image in place (and its PE checksum, when it has one). With
--check it exits 1 when it finds any.
"""

import argparse
import struct
import sys

# Unwind code lengths in bytes, by first byte (the table Wine's unwinder uses).
CODE_LENGTHS = [1] * 0xC0 + [2] * 0x20 + [4, 1, 2, 1, 1, 1, 1, 3, 1, 1, 1, 1, 1, 1, 1, 1,
                                          1, 1, 1, 1, 1, 1, 1, 1, 2, 3, 4, 5, 1, 1, 1, 1]
END = 0xE4
END_C = 0xE5
ARM64 = 0xAA64


def is_call(word):
    # BL, BLR, BLRAA/BLRAAZ/BLRAB/BLRABZ.
    return ((word & 0xFC000000) == 0x94000000 or (word & 0xFFFFFC1F) == 0xD63F0000 or
            (word & 0xFEFFF800) == 0xD63F0800)


class Image:
    def __init__(self, data):
        self.data = data
        header = struct.unpack_from("<I", data, 0x3C)[0]

        if data[header:header + 4] != b"PE\0\0":
            raise ValueError("not a PE image")

        self.machine, count, _, _, _, optional_size, _ = struct.unpack_from("<HHIIIHH", data, header + 4)
        optional = header + 24

        if struct.unpack_from("<H", data, optional)[0] != 0x20B:
            raise ValueError("not a PE32+ image")

        self.checksum_at = optional + 64
        directories = struct.unpack_from("<I", data, optional + 108)[0]
        self.exceptions = struct.unpack_from("<II", data, optional + 112 + 8 * 3) if directories > 3 else (0, 0)
        self.sections = []

        for index in range(count):
            at = optional + optional_size + 40 * index
            virtual_size, address, raw_size, raw_at = struct.unpack_from("<IIII", data, at + 8)
            self.sections.append((address, max(virtual_size, raw_size), raw_at, raw_size))

    def offset(self, rva, size=4):
        for section in [self.last] + self.sections if hasattr(self, "last") else self.sections:
            address, span, raw_at, raw_size = section

            if address <= rva and rva + size <= address + min(span, raw_size):
                self.last = section
                return raw_at + rva - address
        return None

    def word(self, rva):
        at = self.offset(rva)
        return None if at is None else struct.unpack_from("<I", self.data, at)[0]

    def update_checksum(self):
        if not struct.unpack_from("<I", self.data, self.checksum_at)[0]:
            return
        struct.pack_into("<I", self.data, self.checksum_at, 0)
        total = 0
        padded = bytes(self.data) + (b"\0" if len(self.data) % 2 else b"")

        for (value,) in struct.iter_unpack("<H", padded):
            total += value
            total = (total & 0xFFFF) + (total >> 16)

        total = (total & 0xFFFF) + (total >> 16)
        struct.pack_into("<I", self.data, self.checksum_at, (total + len(self.data)) & 0xFFFFFFFF)


def sequence(codes, index):
    """Instructions an unwind code sequence describes from `index`, and the code that ends it."""
    count = 0

    while index < len(codes):
        code = codes[index]

        if code in (END, END_C):
            return count, code

        if (code & 0xF8) != 0xE8:  # custom stack frame codes describe no instruction
            count += 1

        index += CODE_LENGTHS[code]

    return count, None


def restores_lr(codes, index, skip):
    """Whether running the codes from `index`, after skipping `skip` of them, restores lr (Wine's
    process_unwind_codes); if not, an unwind ending there returns to lr as it is."""
    while index < len(codes) and skip:
        if codes[index] == END:
            break
        index += CODE_LENGTHS[codes[index]]
        skip -= 1

    while index < len(codes):
        code = codes[index]
        second = codes[index + 1] if index + 1 < len(codes) else 0

        if code == END:
            return False
        if 0x40 <= code <= 0xBF or 0xD6 <= code <= 0xD7:  # save_fplr(_x), save_lrpair
            return True
        if 0xC8 <= code <= 0xCF and 20 + (((code & 3) << 2) | (second >> 6)) == 30:  # save_regp(_x) up to x30
            return True
        if 0xD0 <= code <= 0xD3 and 19 + (((code & 3) << 2) | (second >> 6)) == 30:  # save_reg x30
            return True
        if 0xD4 <= code <= 0xD5 and 19 + (((code & 1) << 3) | (second >> 5)) == 30:  # save_reg_x x30
            return True
        if code == 0xE7 and not (codes[index + 2] if index + 2 < len(codes) else 0) & 0xC0 and \
                (second & 0x1F) + (1 if second & 0x40 else 0) >= 30:  # save_any_reg covering x30
            return True
        if 0xE8 <= code <= 0xEB:  # trap/machine frame, context: the pc comes from the frame
            return True

        index += CODE_LENGTHS[code]

    return False


def packed_restores_lr(unwind, skip):
    """The same for packed data (Flag 1) unwound `skip` instructions into its end epilog, step by step as Wine's
    unwind_packed_data emulates it."""
    reg_f, reg_i, cr, frame = (unwind >> 13) & 7, (unwind >> 16) & 0xF, (unwind >> 21) & 3, (unwind >> 23) & 0x1FF
    home = (unwind >> 20) & 1
    int_size = reg_i * 8 + (8 if cr == 1 else 0)
    fp_size = reg_f * 8 + (8 if reg_f else 0)
    local = frame * 16 - ((int_size + fp_size + 64 * home + 0xF) & ~0xF)

    if not skip:
        return True  # the whole frame, as in the body

    position = [0]

    def step():
        position[0] += 1
        return position[0] - 1 >= skip

    restored = False

    if cr in (2, 3):
        step()  # mov x29, sp
        restored = step()  # stp x29, lr
        if local > 512:
            step()  # sub sp, sp, #local
            if local > 4088:
                step()
    elif local:
        step()
        if local > 4088:
            step()

    if fp_size:
        if reg_f % 2 == 0:
            step()
        for _ in range((reg_f + 1) // 2):
            step()

    if reg_i % 2 or cr == 1:
        restored = (step() and cr == 1) or restored

    return restored


def calls_in(image, begin, first, last, length):
    """Positions (instruction indexes in a function or fragment) of calls among first..last."""
    found = []

    for position in range(max(first, 0), min(last, length - 1) + 1):
        word = image.word(begin + 4 * position)

        if word is not None and is_call(word):
            found.append(position)

    return found


class Xdata:
    def __init__(self, image, rva):
        at = image.offset(rva, 8)

        if at is None:
            raise ValueError("xdata outside the image")

        self.rva = rva
        self.at = at
        header = struct.unpack_from("<I", image.data, at)[0]
        self.length = header & 0x3FFFF
        self.version = (header >> 18) & 3
        self.single = (header >> 21) & 1
        self.epilogs = (header >> 22) & 0x1F
        words = (header >> 27) & 0x1F
        self.extended = self.epilogs == 0 and words == 0
        scopes_at = at + 4

        if self.extended:
            second = struct.unpack_from("<I", image.data, at + 4)[0]
            self.epilogs = second & 0xFFFF
            words = (second >> 16) & 0xFF
            scopes_at += 4

        self.scopes_at = scopes_at
        self.scopes = [] if self.single else list(struct.unpack_from("<%dI" % self.epilogs, image.data, scopes_at))
        codes_at = scopes_at + (0 if self.single else 4 * self.epilogs)
        self.codes = bytes(image.data[codes_at:codes_at + 4 * words])


def check_xdata(image, begin, xdata):
    """(bad scope indexes, whether a single end epilog is bad, the first bad call) for one function or fragment."""
    bad = set()
    bad_single = False
    first_call = None

    if xdata.single:
        count, _ = sequence(xdata.codes, xdata.epilogs)
        start = xdata.length - (count + 1)

        for call in calls_in(image, begin, start, xdata.length - 1, xdata.length):
            if not restores_lr(xdata.codes, xdata.epilogs, call - start):
                bad_single = True
                first_call = call if first_call is None else first_call
    else:
        for index, scope in enumerate(xdata.scopes):
            start = scope & 0x3FFFF
            count, _ = sequence(xdata.codes, scope >> 22)

            for call in calls_in(image, begin, start, start + count, xdata.length):
                if not restores_lr(xdata.codes, scope >> 22, call - start):
                    bad.add(index)
                    first_call = call if first_call is None else first_call

    return bad, bad_single, first_call


def packed_epilog_length(unwind):
    # The same epilog length Wine computes for packed data (Flag 1), plus the ret.
    reg_f, reg_i, home, cr, frame = (unwind >> 13) & 7, (unwind >> 16) & 0xF, (unwind >> 20) & 1, \
        (unwind >> 21) & 3, (unwind >> 23) & 0x1FF
    int_size = reg_i * 8 + (8 if cr == 1 else 0)
    fp_size = reg_f * 8 + (8 if reg_f else 0)
    saved = (int_size + fp_size + 64 * home + 0xF) & ~0xF
    local = frame * 16 - saved
    length = (int_size + 8) // 16 + (fp_size + 8) // 16

    if cr == 2:
        length += 1
    if cr in (2, 3):
        length += 2
    if cr in (0, 1) or local > 512:
        length += (1 if local else 0) + (1 if local > 4088 else 0)

    return length + 4 * home + 1


def scan(image, fix, report, limit=40):
    exceptions_rva, exceptions_size = image.exceptions
    table = image.offset(exceptions_rva, max(exceptions_size, 8)) if exceptions_size else None
    stats = {"entries": 0, "xdata": 0, "scopes": 0, "bad scopes": 0, "bad single": 0, "bad packed": 0}

    if table is None:
        return stats

    records = {}
    shown = 0

    for index in range(exceptions_size // 8):
        begin, unwind = struct.unpack_from("<II", image.data, table + 8 * index)
        stats["entries"] += 1
        flag = unwind & 3

        if flag == 1:
            length = (unwind >> 2) & 0x7FF
            epilog = packed_epilog_length(unwind)
            calls = [call for call in calls_in(image, begin, length - epilog, length - 1, length)
                     if not packed_restores_lr(unwind, call - (length - epilog))]

            if calls:
                stats["bad packed"] += 1
                if shown < limit:
                    report("packed %08X at %08X: its end epilog covers the call at +%d without restoring lr" %
                           (unwind, begin, 4 * calls[0]))
                    shown += 1
                if fix:
                    struct.pack_into("<I", image.data, table + 8 * index + 4, (unwind & ~3) | 2)
            continue

        if flag != 0:
            continue

        try:
            xdata = records.get(unwind) or Xdata(image, unwind)
        except (ValueError, struct.error):
            continue

        if xdata.version != 0:
            continue

        if unwind not in records:
            records[unwind] = xdata
            xdata.bad = set()
            xdata.bad_single = False
            stats["xdata"] += 1
            stats["scopes"] += len(xdata.scopes)

        bad, bad_single, first_call = check_xdata(image, begin, xdata)

        for scope in sorted(bad - xdata.bad):
            if shown < limit:
                word = xdata.scopes[scope]
                count, _ = sequence(xdata.codes, word >> 22)
                report("xdata %08X (function %08X): epilog scope %d at +%d (%d instruction(s)) covers the call at "
                       "+%d without restoring lr" % (unwind, begin, scope, 4 * (word & 0x3FFFF), count, 4 * first_call))
                shown += 1

        if bad_single and not xdata.bad_single and shown < limit:
            report("xdata %08X (function %08X): its single end epilog covers the call at +%d without restoring lr" %
                   (unwind, begin, 4 * first_call))
            shown += 1

        xdata.bad |= bad
        xdata.bad_single |= bad_single

    for xdata in records.values():
        stats["bad scopes"] += len(xdata.bad)
        stats["bad single"] += 1 if xdata.bad_single else 0

        if not fix:
            continue

        if xdata.bad:
            # From the last scope down: a bad scope takes the next good one's place, or moves past the function.
            replacement = (xdata.scopes[-1] & ~0x3FFFF) | xdata.length

            for scope in reversed(range(len(xdata.scopes))):
                if scope in xdata.bad:
                    struct.pack_into("<I", image.data, xdata.scopes_at + 4 * scope, replacement)
                else:
                    replacement = xdata.scopes[scope]

        if xdata.bad_single:
            # E=0 with no epilog scopes; the codes stay where they are (an E=1 record has no scope words).
            header = struct.unpack_from("<I", image.data, xdata.at)[0] & ~(1 << 21)

            if xdata.extended:
                second = struct.unpack_from("<I", image.data, xdata.at + 4)[0] & ~0xFFFF
                struct.pack_into("<I", image.data, xdata.at + 4, second)
            else:
                header &= ~(0x1F << 22)

            struct.pack_into("<I", image.data, xdata.at, header)

    return stats


def main(arguments):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("images", nargs="+")
    parser.add_argument("--fix", action="store_true", help="patch the images in place")
    parser.add_argument("--check", action="store_true", help="exit 1 when any image has such a description")
    options = parser.parse_args(arguments)
    found = 0

    for path in options.images:
        with open(path, "rb") as stream:
            image = Image(bytearray(stream.read()))

        if image.machine != ARM64:
            print("%s: not an ARM64 image (machine %04X), skipped" % (path, image.machine))
            continue

        stats = scan(image, options.fix, lambda line: print("  " + line))
        bad = stats["bad scopes"] + stats["bad single"] + stats["bad packed"]
        found += bad
        print("%s: %d .pdata entries, %d .xdata records with %d epilog scopes; %d epilog scope(s), %d single end "
              "epilog(s) and %d packed record(s) cover a call%s" %
              (path, stats["entries"], stats["xdata"], stats["scopes"], stats["bad scopes"], stats["bad single"],
               stats["bad packed"], " - fixed" if options.fix and bad else ""))

        if options.fix and bad:
            image.update_checksum()

            with open(path, "wb") as stream:
                stream.write(image.data)

    return 1 if options.check and found else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
