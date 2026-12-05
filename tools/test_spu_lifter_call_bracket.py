#!/usr/bin/env python3
"""Self-check: an SPU call bracket publishes its return pc for the whole call.

The interpreter stops at ctx->drain_ret_pc when a callee's return lands
mid-function. A bracket that set it only inside spu_drain_call left it stale
while the callee ran from the call itself, and the interpreter ran on through
the caller (Resistance 3: a job's loop nested a host frame per iteration until
the depth guard halted the SPU). runtime/spu/tests covers the runtime side.

Zero means no boundary in the runtime. A call at the last word of the local
store returns to address zero, so its bracket publishes SPU_LS_SIZE instead.

Run: python tools/test_spu_lifter_call_bracket.py
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from spu_disasm import disassemble_spu  # noqa: E402
from spu_lifter import SPULifter  # noqa: E402

BASE = 0x1000
END = 0x3FFF8   # the last three words of the local store
CODE = bytes.fromhex(
    "33000100"   # +0x00 brsl $r0, +0x08
    "35200180"   # +0x04 bisl $r0, $r3
    "35000000"   # +0x08 bi $r0
)

PUBLISH = "ctx->drain_ret_pc = _rp ? _rp : SPU_LS_SIZE;"
RESTORE = "ctx->drain_ret_pc = _dr;"


def brackets(base: int, reloc: bool) -> list:
    insns = disassemble_spu(CODE, base)
    lifter = SPULifter()
    lifter.reloc = reloc
    return [ln for ln in lifter.lift_function(insns, base, base + len(CODE)).body_lines
            if "spu_drain_call" in ln]


def check(lines: list, ret: int, call: str, reloc: bool = False) -> None:
    line = next((ln for ln in lines if call in ln), None)
    assert line, f"no bracket calling {call!r} in:\n" + "\n".join(lines)
    # A relocatable lift (--reloc) publishes the return pc of the copy that runs.
    pc = f"((0x{ret:X}u + (uint32_t)ctx->reloc_delta) & 0x3FFFFu)" if reloc else f"0x{ret:X}"
    value = f"const uint32_t _rp = {pc};"
    assert value in line, f"bracket does not read its return pc {pc}: {line}"
    assert PUBLISH in line, f"bracket does not publish its return pc: {line}"
    assert line.index(value) < line.index(PUBLISH) < line.index(call), (
        f"return pc not published before the call: {line}")
    assert RESTORE in line and line.index(RESTORE) > line.index("spu_drain_call"), (
        f"outer return pc not restored after the drain: {line}")


def main() -> int:
    for reloc in (False, True):
        lines = brackets(BASE, reloc)
        check(lines, 0x1004, "spu_func_00001008(ctx)", reloc)
        check(lines, 0x1008, "spu_indirect_branch(ctx)", reloc)
        # A call at the last word returns to LS zero. Zero means no boundary.
        check(brackets(END, reloc), 0, "spu_indirect_branch(ctx)", reloc)
    print("ok: brsl and bisl brackets publish their return pc for the whole call "
          "(--reloc: the copy's); a return to LS zero publishes SPU_LS_SIZE")
    return 0


if __name__ == "__main__":
    sys.exit(main())
