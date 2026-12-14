"""Core recompilation driver and worker tasks (safe to import under Windows spawn / python -I)."""
import array
import bisect
import collections
import concurrent.futures
import contextlib
import glob
import io
import os
import sys
import time
import types
import zlib

from . import analysis, emit, nso
from .wonder_realtime import patch_wonder_realtime

INSNS_PER_FILE = 12000
REF_BASE = 0x4000000000  # where --base addresses are measured from (NX_BASE of the reference layout)

_W_CACHE = {}


def _pack_entries(entries):
    arr = array.array("Q", sorted(entries))
    return arr.tobytes()


def _unpack_entries(entries_bytes):
    arr = array.array("Q")
    arr.frombytes(entries_bytes)
    return set(arr)


def _chunk_header(name, base, dynamic_base, called_addrs, minimal_decls):
    if not minimal_decls:
        return '#include "funcs.h"\n\n'
    parts = ["#include <nx/cpu.h>\n\n"]
    if dynamic_base:
        parts.append(f"extern uint64_t nx_base_{name};\n#undef NXB\n#define NXB nx_base_{name}\n\n")
    else:
        parts.append(f"#undef NXB\n#define NXB (NX_BASE + {base - REF_BASE:#x}ull)\n\n")
    for addr in sorted(called_addrs):
        parts.append(f"void {name}_{addr:08X}(nx::CPU& c);\n")
    parts.append("\n")
    return "".join(parts)


@contextlib.contextmanager
def open_if_changed(path):
    """Like open(path, "w"), but leaves the file (and its timestamp) alone when the text is the same, so a rebuild
    after regenerating compiles only the files that changed."""
    buf = io.StringIO()
    yield buf
    text = buf.getvalue()
    try:
        with open(path) as f:
            if f.read() == text:
                return
    except OSError:
        pass
    with open(path, "w") as f:
        f.write(text)


def cstr(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def emit_chunk_task(task):
    (out_path, prefix, base, dynamic_base, emit_comments, minimal_decls,
     entries_bytes, setjmp_addrs, func_slices, chunk_jt) = task
    key = (prefix, len(entries_bytes), zlib.crc32(entries_bytes), frozenset(setjmp_addrs), emit_comments)
    cached = _W_CACHE.get(key)
    if cached is None:
        entries = _unpack_entries(entries_bytes)
        emitter = emit.Emitter.from_worker(entries, setjmp_addrs, prefix=prefix, emit_comments=emit_comments)
        _W_CACHE.clear()
        _W_CACHE[key] = emitter
    else:
        emitter = cached
    emitter.handled = 0
    emitter.unhandled.clear()

    bodies = []
    chunk_called = set()
    for start, end, code, lsda in func_slices:
        f = types.SimpleNamespace(start=start, end=end)
        bodies.append(emitter.function(f, code=code, jt=chunk_jt, lsda=lsda))
        chunk_called.update(emitter.called)

    hdr = _chunk_header(prefix, base, dynamic_base, chunk_called, minimal_decls)
    with open_if_changed(out_path) as out:
        out.write(hdr)
        out.write("\n\n".join(bodies))
        out.write("\n")
    return os.path.basename(out_path), len(func_slices), emitter.handled, dict(emitter.unhandled)


def write_table(path, m, an, e, name, base, dynamic_base=False):
    with open_if_changed(path) as out:
        out.write('#include "funcs.h"\n#include <nx/module.h>\n\n')
        if dynamic_base:
            out.write(f"uint64_t nx_base_{name} = 0;\n\n")
        out.write("static const nx::FuncEntry funcs[] = {\n")
        for f in an.functions:
            out.write(f"    {{{f.start:#x}, {e.fn(f.start)}}},\n")
        out.write("};\n\n")
        out.write("static const nx::Reloc relocs[] = {\n")
        for r in m.relocs:
            out.write(f"    {{{r.offset:#x}, {r.type}, {r.sym}, {r.addend}ll}},\n")
        out.write("};\n\n")
        out.write("static const nx::Symbol symbols[] = {\n")
        for s in m.symbols:
            out.write(f"    {{{cstr(s.name)}, {s.value:#x}, {s.size}, {s.type}, {s.bind}, {int(s.imported)}}},\n")
        out.write("};\n\n")
        ia = ", ".join(f"{a:#x}" for a in m.init_array + [0])
        fa = ", ".join(f"{a:#x}" for a in m.fini_array + [0])
        out.write(f"static const uint64_t init_array[] = {{{ia}}};\n")
        out.write(f"static const uint64_t fini_array[] = {{{fa}}};\n\n")
        out.write(f"extern const nx::ModuleInfo nx_module_{name} = {{\n")
        out.write(f"    {cstr(name)}, NX_BASE + {base - REF_BASE:#x}ull,\n")
        out.write(f"    {m.text[0]:#x}, {m.text[1]:#x}, {m.ro[0]:#x}, {m.ro[1]:#x}, "
                  f"{m.data[0]:#x}, {m.data[1]:#x}, {m.bss[0]:#x}, {m.bss[1]:#x},\n")
        out.write(f"    funcs, {len(an.functions)},\n")
        out.write(f"    relocs, {len(m.relocs)},\n")
        out.write(f"    symbols, {len(m.symbols)},\n")
        out.write(f"    init_array, {len(m.init_array)}, fini_array, {len(m.fini_array)},\n")
        out.write(f"    {getattr(m, 'frame_step_offset', 0):#x},\n")
        out.write("};\n")


def analyze_module_to_chunks(nso_path, out_dir, name="main", base=REF_BASE, dynamic_base=False, only=None,
                             wonder_realtime=False, insns_per_file=INSNS_PER_FILE, emit_comments=True,
                             minimal_decls=False, log=print):
    t = time.time()
    m = nso.load(nso_path, name)
    if wonder_realtime:
        if name != "main":
            raise ValueError("--wonder-realtime applies only to the main module")
        patch_wonder_realtime(m)
    an = analysis.analyze(m, log=log or (lambda *a: None))
    if log:
        log(f"analysis: {len(an.functions)} functions, {len(an.jump_tables)} jump tables ({time.time() - t:.1f}s)")

    os.makedirs(out_dir, exist_ok=True)
    e = emit.Emitter(an, prefix=name, emit_comments=emit_comments)
    funcs = an.functions
    if only:
        want = {int(x, 16) for x in only}
        funcs = [f for f in funcs if f.start in want]

    with open_if_changed(os.path.join(out_dir, "funcs.h")) as h:
        # --base is an address in the reference layout (modules at 0x40_0000_0000); the build's NX_BASE (nx/cpu.h,
        # per host) moves all modules together, so the same generated code serves every platform.
        if dynamic_base:
            h.write(f"#pragma once\n#include <nx/cpu.h>\n\nextern uint64_t nx_base_{name};\n#undef NXB\n#define NXB nx_base_{name}\n\n")
        else:
            h.write(f"#pragma once\n#include <nx/cpu.h>\n\n#undef NXB\n#define NXB (NX_BASE + {base - REF_BASE:#x}ull)\n\n")
        for f in an.functions:
            h.write(f"void {e.fn(f.start)}(nx::CPU& c);\n")

    write_table(os.path.join(out_dir, "table.cpp"), m, an, e, name, base, dynamic_base=dynamic_base)

    entries_bytes = _pack_entries(e.entries)
    setjmp_addrs = e.setjmp_addrs
    jt = an.jump_tables
    jt_keys = sorted(jt)

    chunks = []
    cur, cur_n = [], 0
    for k, f in enumerate(funcs):
        cur.append(f)
        cur_n += (f.end - f.start) // 4
        if cur_n >= insns_per_file or k == len(funcs) - 1:
            chunks.append(cur)
            cur, cur_n = [], 0

    img = m.image
    files = []
    chunk_tasks = []
    for idx, ch in enumerate(chunks):
        fname = f"code_{idx:03d}.cpp"
        files.append(fname)
        func_slices = [(f.start, f.end, bytes(img[f.start:f.end]), an.lsda_sites.get(f.start)) for f in ch]
        chunk_jt = {}
        if jt_keys:
            for f in ch:
                j = bisect.bisect_left(jt_keys, f.start)
                while j < len(jt_keys) and jt_keys[j] < f.end:
                    addr = jt_keys[j]
                    chunk_jt[addr] = jt[addr]
                    j += 1
        chunk_tasks.append((
            os.path.join(out_dir, fname),
            name,
            base,
            dynamic_base,
            emit_comments,
            minimal_decls,
            entries_bytes,
            setjmp_addrs,
            func_slices,
            chunk_jt,
        ))

    return {
        "name": name,
        "out_dir": out_dir,
        "files": files,
        "num_funcs": len(funcs),
        "num_jt": len(an.jump_tables),
        "num_unresolved_br": len(an.unresolved_br),
        "chunk_tasks": chunk_tasks,
    }


def finalize_module_report(out_dir, files, num_funcs, num_jt, num_unresolved_br, handled, unhandled_counter):
    want = set(files)
    try:
        for fn in os.listdir(out_dir):
            if fn.startswith("code_") and fn.endswith(".cpp") and fn not in want:
                try:
                    os.remove(os.path.join(out_dir, fn))
                except OSError:
                    pass
    except OSError:
        pass

    with open(os.path.join(out_dir, "report.txt"), "w") as out:
        out.write(f"functions {num_funcs}, handled {handled}, unhandled {sum(unhandled_counter.values())}\n")
        out.write(f"jump tables {num_jt}, unresolved br (indirect tail calls) {num_unresolved_br}\n\n")
        for mn, n in unhandled_counter.most_common():
            out.write(f"{n:8} {mn}\n")


def recompile(nso_path, out_dir, name="main", base=REF_BASE, dynamic_base=False, only=None,
              wonder_realtime=False, insns_per_file=INSNS_PER_FILE, jobs=1,
              emit_comments=True, minimal_decls=False, log=print):
    t = time.time()
    info = analyze_module_to_chunks(
        nso_path, out_dir, name=name, base=base, dynamic_base=dynamic_base, only=only,
        wonder_realtime=wonder_realtime, insns_per_file=insns_per_file,
        emit_comments=emit_comments, minimal_decls=minimal_decls, log=log,
    )
    tasks = info["chunk_tasks"]
    handled = 0
    unhandled = collections.Counter()
    emitted_funcs = 0
    next_log = 0
    num_funcs = info["num_funcs"]

    if jobs > 1 and len(tasks) > 1:
        with concurrent.futures.ProcessPoolExecutor(max_workers=min(jobs, len(tasks))) as pool:
            for _, nf, h, uh in pool.map(emit_chunk_task, tasks):
                handled += h
                unhandled.update(uh)
                emitted_funcs += nf
                if log and (emitted_funcs >= next_log or emitted_funcs == num_funcs):
                    log(f"  emitted {emitted_funcs}/{num_funcs} functions ({time.time() - t:.0f}s)")
                    next_log = emitted_funcs + 4000
    else:
        for task in tasks:
            _, nf, h, uh = emit_chunk_task(task)
            handled += h
            unhandled.update(uh)
            emitted_funcs += nf
            if log and (emitted_funcs >= next_log or emitted_funcs == num_funcs):
                log(f"  emitted {emitted_funcs}/{num_funcs} functions ({time.time() - t:.0f}s)")
                next_log = emitted_funcs + 4000

    finalize_module_report(
        out_dir, info["files"], num_funcs, info["num_jt"], info["num_unresolved_br"], handled, unhandled
    )
    if log:
        log(f"done: {len(info['files'])} files, handled {handled}, unhandled {sum(unhandled.values())} "
            f"({time.time() - t:.0f}s)")
        for mn, n in unhandled.most_common(30):
            log(f"  {n:7} {mn}")
    return info


def init_lift_worker(kit_root):
    if kit_root not in sys.path:
        sys.path.insert(0, kit_root)
    os.environ.pop("NX_TRACE_SP", None)


def worker_analyze_exefs(args):
    kit_root, nso_path, out_dir, name, base_hex, insns_per_file = args
    if kit_root not in sys.path:
        sys.path.insert(0, kit_root)
    return analyze_module_to_chunks(
        nso_path,
        out_dir,
        name=name,
        base=int(base_hex, 0),
        dynamic_base=False,
        insns_per_file=insns_per_file,
        emit_comments=False,
        minimal_decls=True,
        log=None,
    )


def worker_lift_nro(args):
    kit_root, stem, nro_path, out_dir, insns_per_file = args
    if kit_root not in sys.path:
        sys.path.insert(0, kit_root)
    if os.path.isfile(os.path.join(out_dir, "table.cpp")) and glob.glob(os.path.join(glob.escape(out_dir), "code_*.cpp")):
        return stem
    recompile(
        nro_path,
        out_dir,
        name=f"nro_{stem}",
        base=0x4008000000,
        dynamic_base=True,
        insns_per_file=insns_per_file,
        jobs=1,
        emit_comments=False,
        minimal_decls=True,
        log=None,
    )
    return stem
