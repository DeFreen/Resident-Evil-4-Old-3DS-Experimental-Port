#!/usr/bin/env python3
"""re4dc 3DS build: the Dreamcast build's own compile / module / link steps, replayed for the 3DS.

The Dreamcast Makefile is the single source of truth for the knobs, the generated headers and the
unit list. port/3ds/configure.sh runs it once with a recording fake toolchain; this script reads the
recorded commands and replays them with clang (ARM11) + ld.lld against devkitARM / libctru, then
packs a .3dsx.

    build.py [compile|modules|link|all] [--only SUBSTR] [-j N]
"""
import argparse, concurrent.futures as cf, json, os, re, shlex, shutil, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
GAME = os.path.join(REPO, "port", "dreamcast", "game")
CFG = json.load(open(os.path.join(HERE, "toolchain.json")))
FAKE = CFG["record_dir"]            # the recorded Dreamcast configure (log.txt, obj/ generated headers)
OUT = CFG["out_dir"]                # 3DS objects and products
DKP = CFG["sysroot"]                # devkitARM / libctru headers and debug-stripped libraries
SHIM = os.path.join(HERE, "include")
KOS3DS = os.path.join(HERE, "kos3ds")

SH_ONLY_FLAGS = {"-m4-single", "-ml", "-mfsrra", "-mfsca", "-matomic-model=soft-gusa", "-ftls-model=local-exec",
                 "-MMD", "-MP", "-g", "-fschedule-insns", "-fsched-pressure", "-fno-ipa-cp-clone",
                 "-fno-tree-loop-distribute-patterns", "-fno-ipa-sra", "-fno-ipa-icf", "-fno-predictive-commoning",
                 "-fno-isolate-erroneous-paths-dereference", "-fpermissive"}

CLANG_COMMON = [
    "--target=armv6k-none-eabi", "-mfloat-abi=hard", "-mfpu=vfpv2", "-mtp=soft", "-mtune=mpcore",
    "-D__3DS__", "-DARM11", "-D_3DS",
    # devkitARM's GCC types 32-bit integers as long; match it so the C++ ABI and the decomp's u32 agree.
    "-U__INT32_TYPE__", "-D__INT32_TYPE__=long int", "-U__UINT32_TYPE__", "-D__UINT32_TYPE__=long unsigned int",
    "-U__INT_LEAST32_TYPE__", "-D__INT_LEAST32_TYPE__=long int",
    "-U__UINT_LEAST32_TYPE__", "-D__UINT_LEAST32_TYPE__=long unsigned int",
    "-nostdinc", "-fno-PIC", "-ffunction-sections", "-fdata-sections", "-fdelayed-template-parsing",
    "-Wno-everything", "-ferror-limit=30",
    # The recovered code reads uninitialised locals on purpose (PPC_REG register variables standing for the
    # PowerPC argument registers, 165 sites): clang treats such a read as undefined and drops the rest of the
    # path (cPlayer::beginEvent fell through into the next function). Zero-initialise every local, and make
    # falling off the end of a non-void function return instead of being unreachable.
    "-ftrivial-auto-var-init=zero", "-ftrivial-auto-var-init-max-size=64", "-fno-strict-return", "-fno-strict-aliasing",
]
# Debug: stack canaries in every function with a local array or address-taken local (RE4DC_SSP=0 turns them off).
if os.environ.get("RE4DC_SSP", "0") != "0":
    CLANG_COMMON += ["-fstack-protector-strong"]

def sysinc(cxx):
    inc = []
    if cxx:
        c = os.path.join(DKP, "devkitARM/arm-none-eabi/include/c++/16.1.0")
        inc += ["-nostdinc++", "-isystem", c, "-isystem", c + "/arm-none-eabi/armv6k/fpu", "-isystem", c + "/backward"]
    g = os.path.join(DKP, "devkitARM/lib/gcc/arm-none-eabi/16.1.0")
    inc += ["-isystem", g + "/include", "-isystem", g + "/include-fixed",
            "-isystem", os.path.join(DKP, "devkitARM/arm-none-eabi/include"),
            "-isystem", os.path.join(DKP, "libctru/include")]
    return inc

def shim_inc():
    return ["-isystem", SHIM + "/override", "-isystem", SHIM + "/kosinc", "-include", SHIM + "/re4dc_3ds_pre.h"]

def obj_path(dc_out):
    rel = os.path.relpath(dc_out, os.path.join(FAKE, "obj"))
    if rel.startswith(".."):
        rel = "x/" + dc_out.strip("/").replace("/", "_")
    return os.path.join(OUT, "obj", rel)

def run(cmd, cwd=None, quiet=False):
    r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if r.returncode and not quiet:
        c = " ".join(shlex.quote(c) for c in cmd)
        sys.stderr.write((c if len(c) < 600 else c[:300] + " ... " + c[-200:]) + "\n" + r.stdout + r.stderr)
    return r

# ---------------------------------------------------------------------------------------------- record
def records():
    for line in open(os.path.join(FAKE, "log.txt")):
        cwd, tool, args = line.rstrip("\n").split("\t", 2)
        yield cwd, tool, shlex.split(args)

def compile_jobs():
    jobs = []
    for cwd, tool, a in records():
        if tool not in ("sh-elf-g++", "sh-elf-gcc") or "-c" not in a:
            continue
        srcs = [x for x in a if x.endswith((".cpp", ".c", ".cc"))]
        if not srcs or "-o" not in a:
            continue
        out = a[a.index("-o") + 1]
        if out == "/dev/null":
            continue
        src = os.path.normpath(os.path.join(cwd, srcs[0]))
        if "/kos/kernel/" in src or "/kosfix/" in src:
            continue  # KOS itself: kos3ds replaces it
        args, i = [], 0
        while i < len(a):
            x = a[i]
            if x in SH_ONLY_FLAGS or (x.startswith("-m") and not x.startswith("-mllvm")) or x.startswith("-Wl"):
                i += 1; continue
            if x in ("-MF", "-MT", "-MQ", "-o"):
                i += 2; continue
            if x == "-isystem" and ("/kos" in a[i + 1] or "koscache" in a[i + 1]):
                i += 2; continue
            if x == "-include" and "koscache" in a[i + 1]:
                i += 2; continue
            if x in ("-O1", "-O2", "-O3", "-Os"):
                x = "-O2"   # v87: the 273 game files the Dreamcast build makes at -O1 are -O2 here (ARM11 profile)
            args.append(x); i += 1
        if os.environ.get("RE4DC_SPCHECK", "0") != "0":
            args = args + ["-finstrument-functions-after-inlining"]
        jobs.append(dict(cwd=cwd, src=src, cxx=tool == "sh-elf-g++", args=args, obj=obj_path(out), dc_obj=out))
    # kos3ds: the 3DS platform layer (kos/: KOS sources reused as they are)
    for sub in ("", "kos"):
        d = os.path.join(KOS3DS, sub)
        for f in sorted(os.listdir(d)):
            if not f.endswith((".c", ".cpp")):
                continue
            cxx = f.endswith(".cpp")
            args = ["-O2", "-std=gnu++20" if cxx else "-std=gnu11", "-I" + os.path.join(GAME, "platform/include"),
                    "-I" + KOS3DS, "-I" + os.path.join(KOS3DS, "kos")]
            if cxx:
                args += ["-fno-exceptions"]
            src = os.path.join(d, f)
            jobs.append(dict(cwd=KOS3DS, src=src, cxx=cxx, args=args + ["-c", src],
                             obj=os.path.join(OUT, "kos3ds", (sub + "_" if sub else "") + f + ".o"), dc_obj=None))
    return jobs

def compile_one(j):
    os.makedirs(os.path.dirname(j["obj"]), exist_ok=True)
    cc = "clang++" if j["cxx"] else "clang"
    cmd = [cc] + CLANG_COMMON + shim_inc() + sysinc(j["cxx"]) + j["args"] + ["-o", j["obj"]]
    if os.path.exists(j["obj"]) and os.path.getmtime(j["obj"]) > newest_input(j):
        return j, 0, ""
    r = subprocess.run(cmd, cwd=j["cwd"], capture_output=True, text=True)
    if r.returncode:
        if os.path.exists(j["obj"]):
            os.remove(j["obj"])
        return j, r.returncode, " ".join(cmd) + "\n" + r.stderr
    return j, 0, ""

_dep_cache = {}
def newest_input(j):
    # A cheap staleness test: the source, the 3DS shim headers and the patched game headers.
    t = os.path.getmtime(j["src"])
    t = max(t, _dep_cache.setdefault("shim", max(os.path.getmtime(os.path.join(dp, f))
                                                   for dp, _, fs in os.walk(SHIM) for f in fs)))
    if "force" in _dep_cache:
        return float("inf")
    return t

def prepare():
    """Generated sources the Dreamcast make writes into the tree (and its clean removes)."""
    for line in open(os.path.join(FAKE, "make.log")):
        if line.startswith("python3 platform/sdk/strip_cw_asm.py"):
            a = shlex.split(line)
            if not os.path.exists(os.path.join(GAME, a[-1])):
                os.makedirs(os.path.join(GAME, os.path.dirname(a[-1])), exist_ok=True)
                subprocess.run(a, cwd=GAME, check=True)

def shaders():
    """kos3ds/shader/*.v.pica -> kos3ds/gen/<name>_shbin.h (picasso, built from devkitPro's sources)."""
    gen = os.path.join(KOS3DS, "gen"); os.makedirs(gen, exist_ok=True)
    sd = os.path.join(KOS3DS, "shader")
    for f in sorted(os.listdir(sd)):
        if not f.endswith(".v.pica"):
            continue
        name = f[:-len(".v.pica")]
        out = os.path.join(gen, name + "_shbin.h")
        src = os.path.join(sd, f)
        if os.path.exists(out) and os.path.getmtime(out) > os.path.getmtime(src):
            continue
        binf = os.path.join(OUT, name + ".shbin")
        os.makedirs(OUT, exist_ok=True)
        subprocess.run([os.path.join(DKP, "picasso"), "-o", binf, src], check=True)
        # render.cpp embeds the shader: drop its object so it is compiled again
        stale = os.path.join(OUT, "kos3ds", "render.cpp.o")
        if os.path.exists(stale): os.remove(stale)
        data = open(binf, "rb").read()
        with open(out, "w") as h:
            h.write("// generated by build.py from shader/%s\n#pragma once\n#include <stdint.h>\n" % f)
            h.write("static const uint8_t %s_shbin[] __attribute__((aligned(4))) = {\n" % name)
            for i in range(0, len(data), 16):
                h.write("  " + ", ".join("0x%02x" % b for b in data[i:i + 16]) + ",\n")
            h.write("};\nstatic const uint32_t %s_shbin_size = %d;\n" % (name, len(data)))

def do_compile(only=None, jobs=8):
    prepare()
    shaders()
    js = [j for j in compile_jobs() if not only or only in j["src"]]
    errlog = os.path.join(OUT, "compile-errors.txt")
    os.makedirs(OUT, exist_ok=True)
    bad = []
    with cf.ThreadPoolExecutor(jobs) as ex:
        for j, rc, err in ex.map(compile_one, js):
            if rc:
                bad.append((j, err))
    with open(errlog, "w") as f:
        for j, err in bad:
            f.write("=== %s\n%s\n" % (j["src"], err))
    print("compile: %d units, %d failed (%s)" % (len(js), len(bad), errlog))
    for j, err in bad[:40]:
        first = next((l for l in err.splitlines() if "error:" in l), "?")
        print("  FAIL %s: %s" % (os.path.relpath(j["src"], REPO), first[:200]))
    return not bad

# ---------------------------------------------------------------------------------------------- modules
def strip_us(sym):
    """A Dreamcast (sh-elf) symbol name -> the ARM one: C symbols lose the leading underscore."""
    return sym[1:] if sym.startswith("_") else sym

def module_state_ld(src_ld, dst_ld, mod):
    """Rewrite a module's state.ld for ARM: names without the sh-elf underscore; an overlay module
    (.ovl_<mod>, read from disc on the Dreamcast) becomes resident like every other module."""
    text = open(src_ld).read()
    text = re.sub(r"\b_(re4dc_mod_\w+)", r"\1", text)
    if ".ovl_" in text:
        m = re.search(r"\.ovl_(\w+)", text)
        name = m.group(1)
        per_link = "_ctors" in text
        state = ["re4dc_mod_%s_%s" % (name, k) for k in ("data", "data_end", "bss", "bss_end", "pristine")]
        lines = ["/* re4dc 3DS: the %s overlay linked resident */" % name, "SECTIONS {",
                 "  .data.re4dc_module.%s : {" % name, "    %s = .;" % state[0], "    *(.data .data.*)",
                 "    %s = .;" % state[1], "  }",
                 "  .bss.re4dc_module.%s (NOLOAD) : {" % name, "    %s = .;" % state[2],
                 "    *(.bss .bss.* COMMON)", "    %s = .;" % state[3], "    . = ALIGN(4);",
                 "    %s = .;" % state[4], "    . += SIZEOF(.data.re4dc_module.%s);" % name, "  }"]
        if per_link:
            lines += ["  .rodata.re4dc_module_ctors.%s : {" % name, "    re4dc_mod_%s_ctors = .;" % name,
                      "    *(.init_array .init_array.* .ctors .ctors.*)", "    LONG(0)", "  }"]
        lines += ["}"]
        text = "\n".join(lines) + "\n"
    open(dst_ld, "w").write(text)

def nm_lists(obj):
    r = run(["llvm-nm", obj], quiet=True)
    defined, undef = set(), set()
    for l in r.stdout.splitlines():
        p = l.split()
        if len(p) == 2 and p[0] == "U":
            undef.add(p[1])
        elif len(p) == 3 and p[1] in "TDBWRVtdbrv" and p[1].isupper():
            defined.add(p[2])
    return defined, undef - defined

def demangle(names):
    names = list(names)
    r = subprocess.run(["llvm-cxxfilt"], input="\n".join(names), capture_output=True, text=True)
    return dict(zip(names, r.stdout.splitlines()))

def aliases_for(undefined, defined, out_ld):
    """gen_aliases.py's decoder for the ARM names (no sh-elf underscore)."""
    sys.path.insert(0, os.path.join(GAME, "tools"))
    import importlib.util
    spec = importlib.util.spec_from_file_location("ga", os.path.join(GAME, "tools", "gen_aliases.py"))
    src = open(os.path.join(GAME, "tools", "gen_aliases.py")).read()
    src = src.split("lines = []")[0]  # the helper functions only
    ns = {"__name__": "ga"}
    import re as _re
    ns["re"] = _re; ns["sys"] = sys
    code = src.replace("undef = [l.strip() for l in open(sys.argv[1]) if l.strip()]", "undef = []")
    code = code.replace("for line in open(sys.argv[2], encoding=\"utf-8\", errors=\"replace\"):", "for line in []:")
    exec(compile(code, "gen_aliases", "exec"), ns)
    dem = demangle(defined)
    pairs = {}
    for m, d in dem.items():
        pairs.setdefault(d, []).append(m)
    lines, unresolved = [], []
    for name in sorted(undefined):
        if name.startswith("_Z"):
            unresolved.append(name); continue
        if name.startswith("_") and name[1:] in defined:     # asm("_name"): the sh-elf spelling of a C symbol
            lines.append("%s = %s;" % (name, name[1:])); continue
        if "_" + name in defined:                             # defined as asm("_name"), referenced plainly
            lines.append("%s = _%s;" % (name, name)); continue
        sig = ns["v2_decode"](name) if "__" in name else None
        target = None
        if sig:
            want = ns["norm"](sig)
            for d, ms in pairs.items():
                if ns["itanium_sig"](d) == want:
                    target = ms[0]; break
            if target is None:
                cand = [ms[0] for d, ms in pairs.items()
                        if ns["itanium_sig"](d).split("(")[0] == want.split("(")[0]
                        and ns["itanium_sig"](d).count(",") == want.count(",")]
                if len(cand) == 1:
                    target = cand[0]
        if target:
            lines.append("%s = %s;" % (name, target))
        else:
            unresolved.append(name)
    with open(out_ld, "w") as f:
        f.write("/* re4dc 3DS: PowerPC link names -> ARM symbols (gen_aliases.py's decoder) */\n")
        f.write("\n".join(lines) + ("\n" if lines else ""))
    return lines, unresolved

def do_modules():
    ok = True
    mods = []
    for cwd, tool, a in records():
        if tool == "sh-elf-ld" and "-r" in a and "-T" in a and a[a.index("-o") + 1].endswith(".o.tmp"):
            mods.append(a)
    keeps = {}
    for cwd, tool, a in records():
        if tool == "sh-elf-objcopy" and any(x == "-G" for x in a):
            out = a[-1]
            keep = [strip_us(a[i + 1]) for i, x in enumerate(a) if x == "-G"]
            redef = [a[i + 1] for i, x in enumerate(a) if x == "--redefine-sym"]
            keeps[out] = (keep, redef)
    os.makedirs(os.path.join(OUT, "obj", "mod"), exist_ok=True)
    for a in mods:
        script = a[a.index("-T") + 1]
        dc_tmp = a[a.index("-o") + 1]
        dc_out = dc_tmp[:-4]
        mod = os.path.basename(dc_out)[:-2]
        objs = [obj_path(x) for x in a if x.endswith(".o") and not x.endswith(".o.tmp")]
        ld = os.path.join(OUT, "obj", "mod", mod + ".state.ld")
        module_state_ld(script, ld, mod)
        tmp = obj_path(dc_out) + ".tmp"
        r = run(["ld.lld", "-r", "-T", ld, "-o", tmp] + objs)
        if r.returncode:
            ok = False; continue
        defined, undef = nm_lists(tmp)
        lines, _ = aliases_for(undef, defined, tmp + ".aliases.ld")
        if lines:
            r = run(["ld.lld", "-r", "-o", tmp + "2", tmp, tmp + ".aliases.ld"])
            if r.returncode:
                ok = False; continue
            os.replace(tmp + "2", tmp)
        keep, redef = keeps.get(dc_out, ([], []))
        cmd = ["llvm-objcopy"]
        for k in keep:
            cmd += ["-G", k]
        for rd in redef:
            o, n = rd.split("=")
            cmd += ["--redefine-sym", "%s=%s" % (strip_us(o), strip_us(n))]
        r = run(cmd + [tmp, obj_path(dc_out)])
        if r.returncode:
            ok = False
    print("modules: %d %s" % (len(mods), "ok" if ok else "FAILED"))
    return ok

# ---------------------------------------------------------------------------------------------- link
def final_link_inputs():
    link = None
    for cwd, tool, a in records():
        if tool == "sh-elf-g++" and "-c" not in a and "-o" in a and a[a.index("-o") + 1].endswith("re4dc-game.elf"):
            link = (cwd, a)
    cwd, a = link
    objs, wraps = [], []
    for x in a:
        if x.endswith(".o") and "coarse_skin_sh4" not in x and not x.endswith("obj/missing.o") and "/kosfix/" not in x and "_sh4.o" not in x:
            objs.append(obj_path(os.path.join(cwd, x)))
        elif x.startswith("-Wl,--wrap="):
            wraps.append(x[4:])
    return objs, wraps

def manual_aliases(out):
    """platform/aliases-manual.ld and platform/ps_alias.ld for ARM names."""
    lines = []
    for f in ("aliases-manual.ld", "ps_alias.ld"):
        p = os.path.join(GAME, "platform", f)
        if not os.path.exists(p):
            continue
        text = re.sub(r"/\*.*?\*/", "", open(p).read(), flags=re.S)
        for m in re.finditer(r"(\S+)\s*=\s*(\S+)\s*;", text):
            lhs, rhs = strip_us(m.group(1)), strip_us(m.group(2))
            if lhs == rhs or lhs in ("memset",):
                continue
            lines.append("%s = %s;" % (lhs, rhs))
    lines += ["_etext = __exidx_start;",                   # the end of code, for the crash screen's scans
              "re4dc_logbuf = re4dc_logring + 32;"]        # mem.cpp LOG_RING_HDR (its asm .set is SH-4 only)
    open(out, "w").write("/* re4dc 3DS: the manual Dreamcast aliases, ARM names */\n" + "\n".join(lines) + "\n")

def libs():
    L = os.path.join(DKP, "libs")
    G = os.path.join(DKP, "devkitARM/lib/gcc/arm-none-eabi/16.1.0/armv6k/fpu")
    A = os.path.join(DKP, "devkitARM/arm-none-eabi/lib/armv6k/fpu")
    head = [os.path.join(A, "3dsx_crt0.o"), os.path.join(G, "crti.o"), os.path.join(G, "crtbegin.o")]
    tail = ["-L" + L, "--start-group", "-lstdc++", "-lm", "-lc", "-lgcc", "-lsysbase", "-lcitro3d", "-lctru", "--end-group",
            os.path.join(G, "crtend.o"), os.path.join(G, "crtn.o")]
    return head, tail

def do_link():
    objs, wraps = final_link_inputs()
    wraps += ["--wrap=re4dc_log", "--wrap=re4dc_halt"]
    # the game's main runs on kos3ds's main thread
    L0 = os.path.join(OUT, "link"); os.makedirs(L0, exist_ok=True)
    mo = os.path.join(OUT, "obj", "src", "game", "main.o")
    m3 = os.path.join(L0, "main-game.o")
    run(["llvm-objcopy", "--redefine-sym", "main=re4dc_game_main", mo, m3])
    objs = [m3 if o == mo else o for o in objs]
    objs += [os.path.join(OUT, "kos3ds", f) for f in sorted(os.listdir(os.path.join(OUT, "kos3ds"))) if f.endswith(".o")]
    objs.append(resident_modules_obj())
    missing_objs = [o for o in objs if not os.path.exists(o)]
    if missing_objs:
        print("link: %d objects missing, e.g. %s" % (len(missing_objs), missing_objs[:5]))
        objs = [o for o in objs if os.path.exists(o)]
    L = os.path.join(OUT, "link"); os.makedirs(L, exist_ok=True)
    manual_aliases(os.path.join(L, "aliases-manual.ld"))
    head, tail = libs()
    script = ["-T", os.path.join(DKP, "3dsx-lld.ld")]
    base = ["ld.lld"] + script + ["--emit-relocs", "--gc-sections", "--no-warn-mismatch"] + wraps
    # pass 1: what is still undefined after the libraries
    defined, undef = set(), set()
    for o in objs:
        d, u = nm_lists(o)
        defined |= d; undef |= u
    lines, unresolved = aliases_for(undef - defined, defined, os.path.join(L, "aliases.ld"))
    r = run(base + ["--unresolved-symbols=ignore-all", "-o", os.path.join(L, "pass1.elf")] + head + objs +
            [os.path.join(L, "aliases-manual.ld"), os.path.join(L, "aliases.ld")] + tail)
    if r.returncode:
        return False
    _, und = nm_lists(os.path.join(L, "pass1.elf"))
    und = sorted(x for x in und if not x.startswith("__real_") or True)
    gen_missing(und, os.path.join(L, "missing.cpp"))
    mobj = os.path.join(L, "missing.o")
    r = run(["clang++"] + CLANG_COMMON + shim_inc() + sysinc(True) +
            ["-O1", "-std=gnu++20", "-I" + os.path.join(GAME, "platform/include"), "-c",
             os.path.join(L, "missing.cpp"), "-o", mobj])
    if r.returncode:
        return False
    elf = os.path.join(OUT, "re4dc-3ds.elf")
    r = run(base + ["-Map", os.path.join(L, "re4dc-3ds.map"), "-o", elf] + head + objs + [mobj,
            os.path.join(L, "aliases-manual.ld"), os.path.join(L, "aliases.ld")] + tail)
    if r.returncode:
        return False
    out = os.path.join(OUT, "re4dc-3ds.3dsx")
    smdh = os.path.join(HERE, "icon", "re4dc.smdh")
    cmd = [os.path.join(DKP, "3dsxtool"), elf, out] + (["--smdh=" + smdh] if os.path.exists(smdh) else [])
    r = run(cmd)
    if r.returncode:
        return False
    print("link: %s (%d bytes); %d stubs for missing symbols (link/missing.cpp)" % (out, os.path.getsize(out), len(und)))
    return True

def resident_modules_obj():
    """The overlay modules (read from disc on the Dreamcast) are linked resident: modules.cpp binds them by name."""
    L = os.path.join(OUT, "link"); os.makedirs(L, exist_ok=True)
    md = os.path.join(OUT, "obj", "mod")
    names = sorted(f[:-9] for f in os.listdir(md) if f.endswith(".state.ld") and
                   "linked resident" in open(os.path.join(md, f)).read())
    src = os.path.join(L, "resident_mods.cpp")
    with open(src, "w") as f:
        f.write("// generated by port/3ds/build.py: the overlay modules linked into the 3DS program\n")
        f.write("struct K3dsResidentModule { const char* name; void (*prolog)(void); void (*epilog)(void);\n"
                "    char *data, *data_end, *bss, *bss_end, *pristine; };\nextern \"C\" {\n")
        for n in names:
            f.write("void %s_prolog(void); void %s_epilog(void);\n" % (n, n))
            f.write("extern char re4dc_mod_%s_data[], re4dc_mod_%s_data_end[], re4dc_mod_%s_bss[], "
                    "re4dc_mod_%s_bss_end[], re4dc_mod_%s_pristine[];\n" % (n, n, n, n, n))
        f.write("extern const K3dsResidentModule k3ds_resident_modules[] = {\n")
        for n in names:
            f.write('    {"%s", %s_prolog, %s_epilog, re4dc_mod_%s_data, re4dc_mod_%s_data_end, re4dc_mod_%s_bss, '
                    're4dc_mod_%s_bss_end, re4dc_mod_%s_pristine},\n' % ((n,) * 8))
        f.write("    {0, 0, 0, 0, 0, 0, 0, 0}\n};\n}\n")
    obj = os.path.join(L, "resident_mods.o")
    run(["clang++"] + CLANG_COMMON + ["-O1", "-std=gnu++20", "-c", src, "-o", obj])
    return obj

def gen_missing(names, out):
    with open(out, "w") as f:
        f.write("// generated by port/3ds/build.py: symbols nothing defines yet, as loud stubs\n")
        f.write('extern "C" void re4dc_3ds_missing(const char* name);\n')
        for i, n in enumerate(names):
            if n.startswith(("_ZTV", "_ZTI", "_ZTS")):
                f.write('extern "C" unsigned long re4dc_missing_data_%d[64] asm("%s");\n' % (i, n))
                f.write("unsigned long re4dc_missing_data_%d[64];\n" % i)
            else:
                f.write('extern "C" void re4dc_missing_fn_%d(void) asm("%s");\n' % (i, n))
                f.write('void re4dc_missing_fn_%d(void) { re4dc_3ds_missing("%s"); }\n' % (i, n))
    with open(out.replace(".cpp", ".txt"), "w") as f:
        f.write("\n".join(names) + "\n")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("step", nargs="?", default="all")
    ap.add_argument("--only")
    ap.add_argument("-j", type=int, default=os.cpu_count() or 8)
    ap.add_argument("--force", action="store_true")
    o = ap.parse_args()
    if o.force:
        _dep_cache["force"] = 1
    ok = True
    if o.step in ("compile", "all"):
        ok = do_compile(o.only, o.j) and ok
    if o.step in ("modules", "all"):
        ok = do_modules() and ok
    if o.step in ("link", "all"):
        ok = do_link() and ok
    sys.exit(0 if ok else 1)

if __name__ == "__main__":
    main()
