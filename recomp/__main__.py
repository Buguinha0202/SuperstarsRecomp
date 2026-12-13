"""Recompile an NSO module to C++.

Usage: python -m recomp <module.nso> <out dir> --name main --base 0x4000000000 [--only 0xADDR ...]

Writes (all symbols are prefixed with the module name, so several modules link into one program):
  funcs.h         NXB (the module's load address) and declarations of every recompiled function
  table.cpp       nx::ModuleInfo: guest offset -> function, relocations, symbols, init arrays, segments
  code_NNN.cpp    the functions, split into translation units
  report.txt      coverage: unhandled instructions, unresolved indirect branches
"""
import argparse

from .recompiler import (  # noqa: F401
    INSNS_PER_FILE,
    REF_BASE,
    analyze_module_to_chunks,
    emit_chunk_task,
    finalize_module_report,
    open_if_changed,
    recompile,
    write_table,
)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("nso")
    ap.add_argument("out")
    ap.add_argument("--name", default="main")
    ap.add_argument("--base", default="0x4000000000")
    ap.add_argument("--dynamic-base", action="store_true",
                    help="use runtime variable nx_base_<name> instead of compile-time NXB constant (for NROs)")
    ap.add_argument("--only", nargs="*", default=None, help="only these function addresses (debug)")
    ap.add_argument("--wonder-realtime", action="store_true",
                    help="patch Wonder 1.0.0 / 1.2.1's frame-step calculation for real-time simulation")
    ap.add_argument("--insns-per-file", type=int, default=INSNS_PER_FILE)
    ap.add_argument("--jobs", type=int, default=1)
    ap.add_argument("--no-comments", action="store_true")
    ap.add_argument("--minimal-decls", action="store_true")
    args = ap.parse_args()
    base = int(args.base, 0)
    if args.wonder_realtime and args.name != "main":
        ap.error("--wonder-realtime applies only to the main module")
    recompile(
        args.nso, args.out, name=args.name, base=base, dynamic_base=args.dynamic_base, only=args.only,
        wonder_realtime=args.wonder_realtime, insns_per_file=args.insns_per_file, jobs=max(1, args.jobs),
        emit_comments=not args.no_comments, minimal_decls=args.minimal_decls, log=print,
    )


if __name__ == "__main__":
    main()
