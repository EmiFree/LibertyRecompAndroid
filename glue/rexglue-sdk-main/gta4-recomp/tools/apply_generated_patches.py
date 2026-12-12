"""Applies the hand edits the Android build needs to freshly generated code.
Run after every code generation (idempotent).

  Child tables: a freed child object in an instance's child table crashed the
  game (2026-10-09, sub_8297CE78). Every load of a child from such a table
  (CHILD_SITES below; 2026-12-12: the second loop of sub_8297CE78 and six
  other functions read the same table) is checked by GTA4_StaleChildGuard
  (src/android/android_stale_object_guard.cpp); a stale child is replaced by
  the instance itself, the title's own result for an instance without
  children.

  Memory barriers: code generated before the codegen lowered sync, lwsync,
  eieio and isync (src/codegen/builders/system.cpp) has only their comments.
  Each gets its REX_PPC_* fence (gta4_init.h) on the next line.

usage: apply_generated_patches.py <generated dir>
"""
import glob
import os
import re
import sys

gen = sys.argv[1]
DECL = ('#if defined(__ANDROID__)\n'
        'extern "C" bool GTA4_StaleChildGuard(uint32_t child);\n'
        '#endif\n')
BARRIERS = {"sync": "REX_PPC_SYNC", "lwsync": "REX_PPC_LWSYNC", "eieio": "REX_PPC_EIEIO",
            "isync": "REX_PPC_ISYNC"}
BARRIER_COMMENT = re.compile(r"^\t// (sync|lwsync|eieio|isync)\b[^\n]*\n(?!\tREX_PPC_)", re.M)

fenced = 0
for path in glob.glob(os.path.join(gen, "gta4_recomp.*.cpp")):
    text = open(path, encoding="utf-8").read()
    text, n = BARRIER_COMMENT.subn(lambda m: m.group(0) + "\t%s();\n" % BARRIERS[m.group(1)], text)
    if n:
        open(path, "w", encoding="utf-8", newline="").write(text)
        fenced += n
print(f"memory barriers: {fenced} fences added")

# Every load of a child from an instance's child table (instance+648+i*4,
# entry count at instance+124) is followed by GTA4_StaleChildGuard; a stale
# child is replaced by the instance itself, which is what the title's inlined
# getter returns for an instance without children. The site list: (function,
# register the child is loaded into). The first is the original guard.
CHILD_SITES = [
    ("sub_8297CE78", "r24"),
    ("sub_8297CE78", "r27"),
    ("sub_8297AF90", "r30"),
    ("sub_8297B1B8", "r31"),
    ("sub_8297B798", "r3"),
    ("sub_82998860", "r26"),
    ("sub_829C06A0", "r19"),
    ("sub_829CB3B8", "r31"),
]
REG = r"(?:ctx\.)?r\d+"


def bare(token):
    return token.split(".")[-1]


def site_pattern(dest):
    # `addi rI,rX,162`, `rlwinm rI,rI,2,0,29`, then the load; each register may
    # be in ctx or a local (volatile_as_local makes r10/r11 locals too).
    return re.compile(
        r"\t// addi (r\d+),r\d+,162\n[^\n]*\n\t// rlwinm \1,\1,2,0,29\n[^\n]*\n"
        rf"\t// lwzx {dest},(r\d+),(r\d+)\n"
        rf"\t(({REG})\.u64 = REX_LOAD_U32\(({REG})\.u32 \+ ({REG})\.u32\);)\n")


COMMENT = ("\t// Hand edit (tools/apply_generated_patches.py): a stale child is replaced\n"
           "\t// by the instance itself, as the title's getter returns without children.\n")

files = sorted(glob.glob(os.path.join(gen, "gta4_recomp.*.cpp")))
texts = {path: open(path, encoding="utf-8").read() for path in files}
changed = set()
for function, dest in CHILD_SITES:
    for path in files:
        text = texts[path]
        start = text.find(f"DEFINE_REX_FUNC({function})")
        if start >= 0:
            break
    else:
        sys.exit(f"{function} not found")
    end = text.find("\nDEFINE_REX_FUNC(", start + 1)
    end = len(text) if end < 0 else end
    body = text[start:end]
    if re.search(rf"GTA4_StaleChildGuard\((?:ctx\.)?{dest}\.u32\)", body):
        print(f"{os.path.basename(path)}: {function} {dest} already guarded")
        continue
    matches = list(site_pattern(dest).finditer(body))
    if len(matches) != 1:
        sys.exit(f"{function}: expected one child-table load into {dest}, found {len(matches)}")
    match = matches[0]
    index, load, loaded, lhs, rhs = (match.group(1), match.group(4), match.group(5),
                                     match.group(6), match.group(7))
    base = rhs if bare(lhs) == index else lhs
    if bare(base) == index:
        sys.exit(f"{function}: cannot tell the instance from the index in {load}")
    if bare(loaded) != bare(base):
        guard = ("#if defined(__ANDROID__)\n" + COMMENT +
                 f"\tif (!GTA4_StaleChildGuard({loaded}.u32)) {loaded}.u64 = {base}.u64;\n"
                 "#endif\n")
        body = body[:match.end()] + guard + body[match.end():]
    else:
        # The load overwrites the instance register: keep the instance first.
        guarded = ("#if defined(__ANDROID__)\n"
                   "\t{\n"
                   f"\tconst uint64_t stale_child_instance = {base}.u64;\n"
                   f"\t{load}\n" + COMMENT +
                   f"\tif (!GTA4_StaleChildGuard({loaded}.u32)) {loaded}.u64 = stale_child_instance;\n"
                   "\t}\n"
                   "#else\n"
                   f"\t{load}\n"
                   "#endif\n")
        load_start = match.start(4) - 1  # the tab before the load
        body = body[:load_start] + guarded + body[match.end():]
    text = text[:start] + body + text[end:]
    if "GTA4_StaleChildGuard(uint32_t" not in text:
        first = text.index("\n") + 1  # after #include "gta4_init.h"
        text = text[:first] + DECL + text[first:]
    texts[path] = text
    changed.add(path)
    print(f"{os.path.basename(path)}: {function} {dest} guarded (instance {base})")
for path in changed:
    open(path, "w", encoding="utf-8", newline="").write(texts[path])
