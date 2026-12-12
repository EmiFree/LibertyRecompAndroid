#!/usr/bin/env python3
"""Recover the real fault from a crash report's tombstone.

usage: tombstone_fault.py <crash-DATE.tombstone.pb> [--threads] [--maps]

A guest crash on Android reaches the tombstone as SIGABRT ("exiting due to
SIG_DFL handler for signal 11, ucontext 0x..."): the runtime's signal
handler re-raises the SIGSEGV, ART's sigchain aborts, and the tombstone's
registers and signal info describe the abort, not the fault. The original
signal frame is still on the thread's signal stack, though, and debuggerd
dumps 256 bytes around every register that points into memory. One of
those dumps (usually x22's) starts at the ucontext the abort message names,
which holds mcontext.fault_address and x0-x8 of the faulting instruction.

This prints the abort message, the crashing thread's backtrace, and from
that dump the fault address and x0-x8, each placed in its memory mapping.
Guest memory is the xenia_memory mapping at 0x100000000: a host address
there is guest address (host - 0x100000000) for the virtual range.

Only the Python standard library is used (the protobuf is decoded by hand
after system/core/debuggerd/proto/tombstone.proto).
"""
import re
import struct
import sys

GUEST_BASE = 0x100000000


def varint(data, i):
    result = shift = 0
    while True:
        byte = data[i]
        i += 1
        result |= (byte & 0x7F) << shift
        shift += 7
        if not byte & 0x80:
            return result, i


def fields(data):
    i, out = 0, []
    while i < len(data):
        key, i = varint(data, i)
        number, wire = key >> 3, key & 7
        if wire == 0:
            value, i = varint(data, i)
        elif wire == 1:
            value = struct.unpack_from("<Q", data, i)[0]
            i += 8
        elif wire == 5:
            value = struct.unpack_from("<I", data, i)[0]
            i += 4
        elif wire == 2:
            length, i = varint(data, i)
            value = data[i:i + length]
            i += length
        else:
            raise ValueError(f"unsupported wire type {wire}")
        out.append((number, value))
    return out


def get(fs, number):
    return [value for n, value in fs if n == number]


def first(fs, number, default=None):
    values = get(fs, number)
    return values[0] if values else default


def text(value):
    return value.decode("utf-8", "replace") if isinstance(value, bytes) else ""


def main(argv):
    if len(argv) < 2:
        print(__doc__.strip().split("\n\n")[0])
        return 2
    data = open(argv[1], "rb").read()
    show_threads = "--threads" in argv
    show_maps = "--maps" in argv
    tomb = fields(data)

    # Tombstone: 5 pid, 6 tid, 10 signal_info, 14 abort_message, 16 threads
    # (map<uint32, Thread>), 17 memory_mappings.
    tid = first(tomb, 6, 0)
    abort_message = text(first(tomb, 14, b""))
    signal = fields(first(tomb, 10, b""))
    print(f"pid {first(tomb, 5)} tid {tid} signal {first(signal, 1)} {text(first(signal, 2, b''))}")
    print(f"abort message: {abort_message}")

    maps = []
    for entry in get(tomb, 17):
        m = fields(entry)
        maps.append((first(m, 1, 0), first(m, 2, 0), first(m, 3, 0), text(first(m, 7, b"")),
                     bool(first(m, 4)), bool(first(m, 5)), bool(first(m, 6))))

    def where(address):
        for begin, end, offset, name, r, w, x in maps:
            if begin <= address < end:
                perms = ("r" if r else "-") + ("w" if w else "-") + ("x" if x else "-")
                guest = ""
                if "xenia_memory" in name and GUEST_BASE <= address < GUEST_BASE + 0x100000000:
                    guest = f" guest {address - GUEST_BASE:#010x}"
                return f"{name or '[anon]'}+{address - begin + offset:#x} ({perms}){guest}"
        return "unmapped"

    if show_maps:
        print("== guest mappings")
        for begin, end, offset, name, r, w, x in maps:
            if "xenia_memory" in name:
                perms = ("r" if r else "-") + ("w" if w else "-") + ("x" if x else "-")
                print(f"  {begin:012x}-{end:012x} {perms} off {offset:#x}")

    memory = {}
    for entry in get(tomb, 16):
        e = fields(entry)
        key, thread = first(e, 1, 0), fields(first(e, 2, b""))
        # Thread: 2 name, 3 registers, 4 current_backtrace, 5 memory_dump.
        if key != tid and not show_threads:
            continue
        print(f"== thread {key} {text(first(thread, 2, b''))}")
        for frame in get(thread, 4):
            f = fields(frame)
            # BacktraceFrame: 1 rel_pc, 4 function_name, 5 function_offset, 6 file_name.
            name = text(first(f, 4, b""))
            print(f"  pc {first(f, 1, 0):08x}  {text(first(f, 6, b'')).split('/')[-1]}"
                  f"{f' ({name}+{first(f, 5, 0)})' if name else ''}")
        if key == tid:
            for dump in get(thread, 5):
                d = fields(dump)
                # MemoryDump: 3 begin_address, 4 memory.
                begin, blob = first(d, 3, 0), first(d, 4, b"")
                for k, byte in enumerate(blob):
                    memory[begin + k] = byte

    def read64(address):
        if all(address + k in memory for k in range(8)):
            return struct.unpack("<Q", bytes(memory[address + k] for k in range(8)))[0]
        return None

    match = re.search(r"ucontext 0x([0-9a-f]+)", abort_message)
    if not match:
        print("no ucontext in the abort message: the tombstone's own registers are the fault's")
        return 0
    ucontext = int(match.group(1), 16)
    # arm64 rt_sigframe: siginfo (128 bytes), then ucontext; in the ucontext,
    # uc_mcontext starts at +176: fault_address, regs[31], sp, pc, pstate.
    mcontext = ucontext + 176
    fault = read64(mcontext)
    if fault is None:
        print(f"the ucontext at {ucontext:#x} is not in the tombstone's memory dumps")
        return 1
    print(f"== original fault (from the ucontext at {ucontext:#x})")
    print(f"  fault address {fault:#014x}  {where(fault)}")
    for register in range(31):
        value = read64(mcontext + 8 + 8 * register)
        if value is None:
            break
        print(f"  x{register:<2} {value:016x}  {where(value)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
