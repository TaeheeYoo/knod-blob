#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""On gfx12, put an s_wait_alu after every instruction of the preprocessed,
hand-written assembly that writes an SGPR, VCC or EXEC.

gfx12 does not hold an instruction that reads an SGPR until the SALU or VALU
instruction writing it is done; LLVM's AMDGPUWaitSGPRHazards waits for it in
what clang compiles, and this does the same for what is written by hand:
conservatively, after each writer rather than before each reader.  What
clang compiled - the CFN_BODY_ macros, and the routines after a
".set __sgpr_wait_off" - has its own waits and is left alone.

After an s_getpc_b64 the wait goes after the label that follows it, so that
the label is still the address s_getpc_b64 returns; GETPC_TAIL in
common.inc, and the kernel's knod_getpc_tail(), are the bytes it puts
between that address and the add after it.
"""

import argparse
import re
import sys

WAIT = "\ts_wait_alu 0xf19c\n"	# sa_sdst(0) va_sdst(0) va_vcc(0)

# Scalar instructions that write no SGPR: compares, branches, waits and the
# like, and scalar memory, which is waited for by its counter.
SALU_NO_SDST = re.compile(
    r"s_(cmp|bitcmp|cbranch|branch|wait|endpgm|nop|sleep|barrier|icache|"
    r"dcache|sendmsg|setreg|setpc|swappc|load|buffer_load|store|code_end|"
    r"trap|sethalt|setprio|ttracedata|delay_alu|clause|denorm|round|"
    r"prefetch)")
# Vector instructions that write an SGPR: compares, carries, lane reads.
VALU_SDST = re.compile(
    r"v_(cmp|cmpx|add_co|sub_co|subrev_co|addc|subb|readfirstlane|readlane|"
    r"div_scale|mad_u64|mad_i64)")


def writes_sgpr(op):
    if op.startswith("s_"):
        return not SALU_NO_SDST.match(op)
    return bool(VALU_SDST.match(op))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--isa", type=int, required=True)
    ap.add_argument("src")
    args = ap.parse_args()
    with open(args.src) as f:
        lines = f.readlines()
    out = sys.stdout
    if args.isa < 12:
        out.writelines(lines)
        return
    getpc = off = clang = False
    for line in lines:
        code = line.split("//")[0].split(";")[0].strip()
        if code.startswith(".set __sgpr_wait_off"):
            off = True
        if code.startswith(".macro CFN_BODY_"):
            clang = True
        elif clang and code == ".endm":
            clang = False
        if off or clang:
            out.write(line)
            continue
        if getpc and code.endswith(":"):
            out.write(line)
            continue
        if getpc:
            out.write(WAIT)
            getpc = False
        out.write(line)
        if not code or code.startswith((".", "#")) or code.endswith(":"):
            continue
        op = code.split()[0]
        if op == "s_getpc_b64":
            getpc = True
        elif writes_sgpr(op):
            out.write(WAIT)
    if getpc:
        out.write(WAIT)


if __name__ == "__main__":
    main()
