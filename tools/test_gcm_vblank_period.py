#!/usr/bin/env python3
"""Source contract for GCM_VBLANK_PERIOD_NS (the emulated vblank period).

No compiler and no game input: this reads libs/video/cellGcmSys.c and asserts
the shape of the read-once override of the vblank period, the value the cap
keeps between flip completions taken for present. The contract is:

1. the default is the constant every run had before, 16683333 ns (59.94 Hz);
2. the accepted window is 8000000 ns to 100000000 ns, inclusive on both ends;
3. the variable is read one time (getenv + strtoull) and cached, so a take does
   not walk the environment block;
4. no use of the period goes through a bare macro any more: the one call site
   of gcm_flip_complete_taken passes the accessor;
5. an accepted override prints one line at the first use.

Six mutants of the source must be rejected: wrong default, missing lower
bound, macro still used, missing log line, getenv read at every call, and a
value with a trailing tail accepted.

Run: python tools/test_gcm_vblank_period.py
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "libs/video/cellGcmSys.c"

DEFAULT_NS = 16683333
MIN_NS = 8000000
MAX_NS = 100000000
LOG_LINE = 'fprintf(stderr, "[gcm] vblank period %llu ns (GCM_VBLANK_PERIOD_NS)%c"'

TOKEN = re.compile(r"\bGCM_VBLANK_PERIOD_NS\b")
DEFINE = r"#define {name} {value}ull"


def check_number(source, name, want, failures):
    """Assert one #define <name> <value>ull line and read its value back."""
    m = re.search(r"^#define %s (\d+)ull" % name, source, re.M)
    if not m:
        failures.append("missing #define %s" % name)
        return None
    got = int(m.group(1))
    if got != want:
        failures.append("%s is %d, want %d" % (name, got, want))
    return got


def check_source(source):
    """Every rule of the contract; returns the list of violations."""
    bad = []
    check_number(source, "GCM_VBLANK_PERIOD_DEFAULT_NS", DEFAULT_NS, bad)
    check_number(source, "GCM_VBLANK_PERIOD_MIN_NS", MIN_NS, bad)
    check_number(source, "GCM_VBLANK_PERIOD_MAX_NS", MAX_NS, bad)

    # The accessor reads the variable one time and caches the answer.
    fn = re.search(r"static u64 gcm_vblank_period_ns\(void\)\n\{(.*?)\n\}", source, re.S)
    if not fn:
        bad.append("missing static u64 gcm_vblank_period_ns(void)")
    else:
        body = fn.group(1)
        if 'getenv("GCM_VBLANK_PERIOD_NS")' not in body:
            bad.append("accessor does not read GCM_VBLANK_PERIOD_NS")
        if "strtoull(" not in body:
            bad.append("accessor does not parse with strtoull")
        if not re.search(r"if \(!s_vblank_period_ns\)", body):
            bad.append("accessor reads the environment on every call")
        if "GCM_VBLANK_PERIOD_MIN_NS" not in body or "GCM_VBLANK_PERIOD_MAX_NS" not in body:
            bad.append("accessor does not test both bounds")
        elif not re.search(r"v >= GCM_VBLANK_PERIOD_MIN_NS && v <= GCM_VBLANK_PERIOD_MAX_NS", body):
            bad.append("bounds are not inclusive on both ends")
        if "*end == '\\0'" not in body:
            bad.append("accessor accepts a value with a trailing tail")
        if LOG_LINE not in source:
            bad.append("no log line at the first accepted override")

    # No period use through a bare macro: the token may appear only inside a
    # string literal or a comment line, never as a C identifier.
    for line in source.splitlines():
        if not TOKEN.search(line):
            continue
        code = re.sub(r'"[^"]*"', '""', line)
        if TOKEN.search(code) and not re.match(r"\s*(/\*|\*|//|#define GCM_VBLANK_PERIOD_)", line):
            bad.append("bare GCM_VBLANK_PERIOD_NS used as an identifier: %s" % line.strip())

    # The one call site of the take passes the accessor.
    if source.count("gcm_flip_complete_taken(gcm_vblank_period_ns());") != 1:
        bad.append("the take does not pass gcm_vblank_period_ns()")
    return bad


MUTANTS = {  # name: (original, replacement)
    "wrong-default": ("#define GCM_VBLANK_PERIOD_DEFAULT_NS 16683333ull",
                      "#define GCM_VBLANK_PERIOD_DEFAULT_NS 16666667ull"),
    "missing-lower-bound": ("v >= GCM_VBLANK_PERIOD_MIN_NS && v <= GCM_VBLANK_PERIOD_MAX_NS",
                            "v <= GCM_VBLANK_PERIOD_MAX_NS"),
    "macro-still-used": ("gcm_flip_complete_taken(gcm_vblank_period_ns());",
                         "gcm_flip_complete_taken(GCM_VBLANK_PERIOD_NS);"),
    "missing-log-line": ('                fprintf(stderr, "[gcm] vblank period %llu ns (GCM_VBLANK_PERIOD_NS)%c",\n'
                         '                        (unsigned long long)v, 10);\n', ""),
    "getenv-every-call": ("    if (!s_vblank_period_ns) {\n", "    {\n"),
    "accepts-trailing-tail": ("            if (end != e && *end == '\\0' &&\n",
                              "            if (1 &&\n"),
}


def main():
    source = SOURCE.read_text(encoding="utf-8")
    ok = True
    bad = check_source(source)
    for reason in bad:
        print("PRODUCTION REJECTED: " + reason)
    ok = not bad
    print("production source: %s" % ("contract holds" if ok else "CONTRACT VIOLATED"))

    for name, (old, new) in MUTANTS.items():
        assert source.count(old) == 1, "mutant %s: anchor found %d times" % (
            name, source.count(old))
        killed = check_source(source.replace(old, new))
        if killed:
            print("mutant %s: rejected (%s)" % (name, killed[0]))
        else:
            print("mutant %s: SURVIVED" % name)
        ok &= bool(killed)
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
