# Crash investigation: "flying cars" and crashes in the physics code

Status: **no launches and no crashes in testing with 0.5.9.4** (December 2026); tested on one
device, the root cause is not pinned down.

Players reported crashes to the home screen every 6 to 30 minutes of play (about 10 on average)
on 0.5.9.3. Most of them follow a physics blow-up: **a car, or a character's ragdoll, is
suddenly launched into the air**, and the game crashes shortly afterwards. This document records
how the crashes were analysed, what was ruled out, what was changed, and what is still unknown.

Test device: Retroid Pocket Flip 2 (Snapdragon 865 / Adreno 650, Android 13, bundled Turnip).

## Summary

- Every crash is a **SIGSEGV in the recompiled game code**, in the physics update the main game
  thread runs every frame (`sub_82955F60` → `sub_8297CE78` and the functions it calls).
- The faulting pointers are garbage: **small integers used as pointers** (`0x64`, `0xF01`, …)
  or **pointers into the title's read-only data** (entry addresses `0x832FFF40` and `0x832FFEC0`,
  the same values in three crashes). They come from an object's **child table** that still holds
  entries for objects that have been freed and whose memory was reused.
- The game also releases an object that three other objects still reference (seen in the log
  90 seconds before one of the crashes). The physics then runs on reused memory, which explains
  both the launched cars and the crash that follows.
- The pooled objects are most likely **contact manifolds** of collision pairs, and the pool's
  free list was being fed objects twice, from **three worker threads at once**.
- **What 0.5.9.4 does:** every load from a child table is checked (8 sites in 7 functions); the
  pool refuses to take an object back twice or to take back or hand out a dead one; the main
  thread waits until the collision tasks have really finished; and the entity list walk skips a
  manifold whose contacts reference a released object.
- **Result:** with these builds the tester saw no more launched cars, and the last build ran
  without crashes ("runs beautifully"). Two freezes were seen with the build before it. Later
  the same code froze in two different ways and crashed twice at a new site in a collision task
  ([Freezes](#freezes)).
- **Not settled:** exactly how two threads come to work on one manifold. The collision task sync
  never logged a task still running in the one session logged with it, so which change stopped
  the launches is not proven. The guards log enough to follow this up.

## The crashes

| Date | Build | Thread | Crash site | Real fault (guest) |
|---|---|---|---|---|
| 12-07 23:47 | 0.5.9.3 | main | `sub_8297CE78+4068` | read `0x64` |
| 12-08 00:01 | 0.5.9.3 | main | `sub_8297CE78+3080` | read `0xF01` |
| 12-08 00:10 | 0.5.9.3 | main | `sub_8297CE78+3080` | read `0x1BE` |
| 12-10 00:32 | 0.5.9.3 | main | `sub_8297CE78+3080` | read `0xCE6` |
| 12-10 00:43 | 0.5.9.3 | main | `sub_8297CE78+3080` | read `0x1281` |
| 12-10 19:12 | 0.5.9.3 | worker | `sub_8296DB98` ← `sub_829C06A0` | read `0x4A0` |
| 12-10 19:21 | 0.5.9.3 | main | `sub_8297AF90` ← `sub_8297CE78` | read `0x239` |
| 12-10 22:28 | 0.5.9.3 | main | `sub_8296B0E8` ← `sub_8296E638` ← `sub_8297CE78` | write `0x832FFFD0` (read-only) |
| 12-11 00:24 | 0.5.9.3 | main | `sub_829CB030` ← `sub_829CBA90` | write `0x820A631C` (read-only) |
| 12-11 00:39 | 0.5.9.3 | main | `sub_8296B0E8` ← `sub_8296E638` ← `sub_8297CE78` | write `0x832FFF50` (read-only) |
| 12-11 19:31 | 0.5.9.3, safe mode | main | `sub_8296B0E8` ← `sub_8296E638` ← `sub_8297CE78` | – |
| 12-12 14:20 | preview `b99ab74` (strict FP) | main | `sub_8296B0E8` ← `sub_8296E638` ← `sub_8297CE78` | write `0x832FFF50` (read-only) |
| 12-12 16:33 | preview `356a547` | main | `sub_8297CE78`, `gta4_recomp.78.cpp:3781` | read `0xE97` |
| 12-12 22:13 | preview `4218ebc` (all child loads guarded) | worker | `sub_8296DB98` ← `sub_82952FD8` ← `sub_829C06A0` | write `0x4A0` |
| 12-12 22:39 | preview `8adcd37` (pool guarded) | main | `sub_82476E38` ← `sub_82477E30` ← `sub_82477EF0` | read `0x10C` |
| 12-12 23:16 | preview `8adcd37` | main | `sub_8296B760` ← `sub_8296BF78` ← `sub_82476E38` ← `sub_82477E30` | read `0x58` |
| 12-13 14:36 | preview `3b07722` (task sync) | main | `sub_8296B760` ← `sub_8296BF78` ← `sub_82476E38` ← `sub_82477E30` | read `0x58` (vtable 0) |

Offsets in the official 0.5.9.3 APK do not map onto local builds: it was built with a PGO
profile that is not in the repository, so code inside functions is laid out differently. The
last crash came from a local build whose unstripped library was available, so it could be mapped
to a source line exactly.

## Method

### 1. The real fault behind the SIGABRT

A guest crash reaches the crash report as `SIGABRT` with the abort message
`exiting due to SIG_DFL handler for signal 11, ucontext 0x…`: the runtime's signal handler
re-raises the SIGSEGV, ART's sigchain aborts, and the tombstone's registers describe the abort.
The original signal frame is still on the thread's signal stack, and debuggerd dumps 256 bytes
around every register that points into memory. One of those dumps starts at the named ucontext,
which holds the fault address and x0-x8 of the faulting instruction.

[`os/android/scripts/tombstone_fault.py`](../../os/android/scripts/tombstone_fault.py) reads
this out of `crash_reports/crash-DATE.tombstone.pb`:

```bash
python3 os/android/scripts/tombstone_fault.py crash-20261212-163312.tombstone.pb
```

Guest memory is mapped at host `0x100000000`, so host `0x100000E97` is guest address `0xE97`.

### 2. From the native address to the PowerPC instruction

For a build whose unstripped `libmain.so` is at hand (any local build:
`out/build/android-arm64/glue/gta4-recomp/libmain.so`, and CI builds since the symbols artifact
was added, see [BUILDING.md](BUILDING.md#github-actions)), with matching build IDs:

```bash
llvm-symbolizer --obj=libmain.so --inlining --functions=linkage 0x7013cc
```

This gives a line in `glue/rexglue-sdk-main/gta4-recomp/generated/gta4_recomp.N.cpp`. Every
recompiled statement is preceded by the PowerPC instruction it came from as a comment, for
example `// lwz r28,108(r27)`.

### 3. Reading the guest code

The generated code keeps the guest's structure (labels such as `loc_8297D26C`, guest registers),
so loops and data layouts can be followed directly in the C++ files.

## Findings

### The child table

The physics update walks, for each entity, a table of child objects at `instance+648+i*4`
(`instance` is the entity's embedded instance at `entity+48`; the entry count is at
`instance+124`). An inlined getter returns the instance itself when it has no children, and
`table[i]` otherwise. Each child has the instance's layout: it is written at `+52`, `+56`,
`+100` and `+108`, and `sub_8296E638` (called only from this loop) processes up to six 176-byte
vector entries from `+128`, with their count at `+1184`.

Seven functions load children through this getter: both loops of `sub_8297CE78` (one for each
object of a colliding pair), `sub_8297AF90`, `sub_8297B1B8`, `sub_8297B798`, `sub_82998860`,
`sub_829C06A0` and `sub_829CB3B8`. The crash sites above sit in or right after these loads.

The 2026-10 guard (`GTA4_StaleChildGuard`) covered **one** of these eight loads, and only checked
that the child's words at `+100` were readable. Pointers into the title's read-only data passed
that check. The crash of 12-12 16:33 came from the second loop of `sub_8297CE78`
(`lwz r28,108(r27)` with `r27 = 0xE2B`), which had no check at all.

### Garbage of a specific shape

- In `sub_8296B0E8` the entry address (`child+128+i*176`) was `0x832FFF40` or `0x832FFEC0` in
  the three crashes whose tombstones were decoded: the same values each time, in the title's
  read-only data, and `0x80` apart. A child pointer that lands there is most likely an object
  header (a vtable pointer) read as an object pointer after the child's memory was reused by
  another object.
- The small integers are other fields of reused memory.
- A comment in the 2026-10 guard already noted "a collision left small integers in the child
  table" (`child=00000B32`, `00000002`).

### The pool the entities come from

The crash of 12-12 22:13 happened with all eight child-table loads guarded, on a worker thread,
at the same place and the same address as the one of 12-10 19:12. Symbolized against the build:

- `sub_82952FD8(pool, flag)` is the **allocator**: under the pool's critical section
  (`pool+12`) it pops an entity pointer from the pool's free stack (`pool+4` array, `pool+8`
  count) and initializes the entity's instance (`entity+48`) with `sub_8296DB98`. The popped
  pointer was `0x420`, so the initialization wrote to `0x450+80` and faulted at guest `0x4A0`.
- `sub_8296DA90(pool, entity)` is the **release**: under the same lock it pushes the entity back
  when its instance has no children, and otherwise pushes the entity of every child
  (`child - 48`) and zeroes the child count. It checks neither what it pushes nor whether the
  entity is already on the free stack.

So the free stack itself had been fed garbage: a child table entry of `~0x450` was released as
entity `0x420`. And an entity given back twice would be handed out twice, to two owners that then
overwrite each other's instance. That is what the stale child tables look like from the outside,
and it would explain the launches as well. The pool is global; all six allocation sites and
eight release sites go through these two functions.

### Three worker threads on one manifold

Seen with the pool guard (preview `8adcd37`), in the debug logs of 12-12:

- The guard fired 44 times from the same code, `caller=8296E2BC` (`sub_8296E288`, which gives a
  manifold's children back before it adds a contact point), with `duplicate-child` (a child
  listed twice in a table) and `already-free` (an entity given back while on the free stack).
  A few more came from `829C4ADC` and `829C2580`.
- They came in bursts: 32 within 0.4 s, from **three worker threads at once**, mostly about the
  same entity. Two of the three bursts were followed by a crash on the main thread, 38 s and
  0.1 s later; the third session ran on for half an hour.

The pooled entities look like **contact manifolds** of collision pairs: up to six 176-byte
contact points, and child manifolds for composite shapes. A pair owns its manifold, so threads
should never meet on one. Contact points of one pair applied to another would push a car with a
force that belongs elsewhere, which matches the launches.

How the work is split: `sub_829569E0` queues N collision tasks (`sub_82954C48`; each runs
`sub_82954A98`, which takes batches of pairs from a shared index under a spinlock), does work of
its own, and waits for all tasks in `sub_82955D10` (`sub_8285D170`, a wait-all
`WaitForMultipleObjects` on the tasks' events). The batch spinlock, the compare-exchange under it
and the POSIX wait-all were read and look correct. The open question is whether the main thread
or a new round of tasks starts while tasks of the previous round still run, for example because
an event was still signalled from an earlier round.

### With the collision task sync

With preview `3b07722` the player saw **no more launched cars**, but the game **froze twice**
(no logs of those sessions) and crashed once without a launch. The session that was logged has
no `collision-task-sync` line, so the sync never found a task still running in it; whether it
changed anything is not settled yet. In that session a child-table entry `0xE92` stayed in a
table for minutes (the guard caught it every frame), and the crash came from the entity list
walk: `sub_82477E30` processes a child's contact points and `sub_82476E38` calls a virtual method
of an object referenced by a contact, whose vtable read 0, i.e. an object that had been released
and reset while still referenced. Two of the three crashes in that walk are of this kind.

### An object freed while referenced

In the log of the 12-12 14:20 crash, 90 seconds before the crash, the matrix-copy guard in
`sub_8296E480` fired for three different owners (`DC7973A0`, `DC790D40`, `DC792F60`) that all
pointed to the same object `DC2A7C60`, whose pointer chain no longer led to mapped memory. The
address is in the physical-memory range (`0xC0000000`-`0xDFFFFFFF`), which GTA IV uses among
other things for streamed resources (models, fragments, collision bounds). So the object, or
something it points to, was released while three instances still referenced it.

The data so far fits **a lifetime problem with streamed physics data**: a resource is released
while vehicle or ragdoll instances still reference it, the physics runs on reused memory (the
launch), and a garbage pointer ends it (the crash). The safe-mode crash came right after a
burst of streaming reads (723 reads/s against a median of 63 in that session), but bursts of up
to 1000 reads/s earlier in the same session passed without a crash, so this is no more than a
hint. Why the problem shows on Android and not on the console is not known yet. The 2026-10
notes say that changes in thread timing made it more or less frequent.

## Ruled out

| Suspect | How it was tested | Result |
|---|---|---|
| The port's speed shortcuts and gameplay tweaks (frame-wait sleep, streaming changes, guest spinlock spins, renderer shortcuts, …) | Launcher **safe mode** (59 values reset; confirmed in the log) | Crash after 30 min, same site; the player found it more stable (fewer launches) |
| Float math moved across the flush-to-zero switches (Android built without `-ffp-model=strict`, unlike desktop) | Preview `b99ab74` with `-ffp-model=strict` for the game code | Car launched, immediate crash; slightly slower. Strict FP is off again (`LIBERTY_ANDROID_STRICT_FP`) |
| The renderer writing into guest memory late (resolves, queries) | Code review of `gta4_native` | It writes only the completed-frame counter and synchronous texture locks |
| The XMA decoder writing into released buffers | Code review | Release and decode run under the same lock; released contexts are disabled |
| ABA in emulated `lwarx`/`stwcx.` (value-compare CAS) | Scan of all generated code | 48 `lwarx` sites, all simple counters, no lock-free pops |
| Kernel `InterlockedPushEntrySList`/`Pop` | Code review | Push increments the sequence; ABA-safe |
| `RtlEnterCriticalSection` and friends | Code review | Same as Xenia's implementation |

## Changes

| Commit | Change |
|---|---|
| `356a547` | `GTA4_StaleChildGuard` requires a live child: 16-byte aligned, writable through `+1187` (guest page protection), and an entry count of 0..6. Guard logs say why a child or a matrix-copy chain was rejected. |
| `4218ebc` | All eight child-table loads are guarded (`CHILD_SITES` in [`tools/apply_generated_patches.py`](../../glue/rexglue-sdk-main/gta4-recomp/tools/apply_generated_patches.py)). |
| `7408155` | `sub_82477E30` skips a child that fails the child check, or whose contacts to be processed reference a collider or object that is unreadable or has a vtable of 0; the reason and address are logged. Preview builds are debuggable, so a frozen game can be dumped without root with `adb shell run-as com.libertyrecomp.preview kill -ABRT <pid>` (the tombstone then has every thread's stack). |
| `dd6e97d` | **Measurement and fix attempt:** `android_collision_task_sync.cpp` counts queued collision tasks that have not finished. When the wait for them returns, a new round is queued or the main physics step (`sub_82955F60`) starts while some still run, it logs `collision-task-sync: ... with N collision tasks still running; waited X us` and waits for them (at most 200 ms; if that runs out the count is wrong and the sync turns itself off for the session). `gta4_collision_task_sync`, on. |
| `9a726de` | The pool's release (`sub_8296DA90`) and allocation (`sub_82952FD8`) are wrapped. Under the pool's own recursive lock, a release skips entities that are not live, are already on the free stack or are listed twice; an allocation drops a top entry that is not a live entity. Each skip is logged with the guest caller. |

The guards are on by default and can be turned off with `--gta4_stale_object_guard=false`.
When one fires, logcat (and the debug log) gets a line in one of these formats (`reason` is
`misaligned`, `read-only`, `unmapped` or `entry-count`; `failed` names the link of the
pointer chain that did not lead to mapped memory):

```
stale-object-guard: #<n> child-table child=<address> reason=<reason> word0=<first word> entries=<count>
stale-object-guard: #<n> sub_8296E480 owner=<address> object=<address> link=<address> failed=<link> out=<address>
stale-object-guard: #<n> pool-release pool=<address> entity=<address> reason=<reason> caller=<guest address>
stale-object-guard: #<n> pool-allocate pool=<address> entity=<address> reason=dead-entity caller=<guest address>
```

For the pool, `reason` is `dead-entity`, `already-free` (a double release), `dead-child`,
`duplicate-child` or `child-count`; `caller` is the guest return address, i.e. the code that gave
the entity back.

## Freezes

On 14 December 2026 the 0.5.9.4 code (`634095b`, the same native library as the release) froze in
two different ways.

**A loading screen that never ends.** Twice at the same point of one mission, right after a
cutscene began, the game showed the loading screen and never left it. A dump of every thread
(`run-as ... kill -ABRT`, see [PREVIEW.md](PREVIEW.md)) showed:

- the loading-screen thread (`sub_821B5C90`) still drawing it at 30 frames per second;
- the main game thread not blocked: it ran the scripts every frame (`sub_82A76358`, the script
  interpreter, calling natives through `sub_82812260`);
- the worker threads idle, and almost no disk reads (3 to 8 per second).

So a mission script was waiting, frame after frame, for a condition that never came true. No guard
and no `collision-task-sync` line fired in that session. With the same save, the original 0.5.9.3
app passed this point. The test that would tell this fork's changes apart from the rest of the
differences (the separate game install, the build without the original's PGO profile) was not
done: the same point with `--gta4_stale_object_guard=false` and
`--gta4_collision_task_sync=false` in `args.txt`. The cause is open.

**The image stopping during play.** In another mission, during normal play, the image stopped
for good. In the debug log the render thread's statistics end at that moment, while the main game
thread (the busiest thread in the power monitor's list before and after) kept a core busy: it
looped without finishing a frame. The guards had fired 20 minutes earlier in that session
(`child-table ... misaligned`, `pool-release ... dead-entity`, `already-free`,
`duplicate-child`), so the physics data was damaged again. A likely reading, not proven: damage
that crashed 0.5.9.3 now sometimes ends in an endless loop instead. No dump was taken.

**A new crash site.** Two crashes, each after about 50 minutes of play, were in a collision task:
`sub_829546B0`, called by the task body `sub_82954A98`, on its path for a pair of one instance with
itself. The bound it looks up (instance `+4`, the table at `+128`, the index at the collider's
`+8`) was null or had a vtable of 0: again an object freed while collision data referenced it. No
guard covers this site.

**The freeze watchdog** (`aa58cb3`,
[`android_freeze_watchdog.cpp`](../../glue/rexglue-sdk-main/gta4-recomp/src/android/android_freeze_watchdog.cpp))
turns the second kind of freeze into a crash report. It watches the submitted-frame counter of
the title's D3D device, which keeps moving while the game is paused or in the background. When it
has not moved for `gta4_freeze_watchdog_seconds` (20) while the main game thread kept at least
half a core busy, or for three times as long whatever that thread did, the watchdog sends SIGABRT
to the main game thread. Android then records every thread's stack, with the main thread's as the
crashing one, and the launcher shows it as a crash report; no computer is needed. It logs
`freeze-watchdog: no frame for <s> s (frame <n>) while the main game thread (tid <tid>) used <p>%
of a core (a loop|waiting); ...` just before. A gap of several seconds between two of its checks
(Android froze the process, or the device slept) restarts its count. It cannot catch the first
kind: the loading screen keeps drawing frames. `gta4_freeze_watchdog`, on.

## Open questions and next steps

0. **Do the main thread and the collision tasks overlap?** `collision-task-sync` lines in a
   debug log of `dd6e97d` or later answer it: with them, the overlap was real and is now
   prevented; without them (and with the launches still there), the overlap is elsewhere.
1. **Who frees the object?** A `pool-release ... reason=already-free` line names the guest code
   (`caller`) that gives an entity back a second time; that is the first place to read. The other
   guard lines record the stale pointer, its first word and which check failed. Collected over several sessions, they should show which kind of object is
   freed (the first word of a live object is its vtable) and when. That may lead to the code
   that releases it.
2. **Streaming:** check whether the freed objects belong to streamed resources (vehicle fragments,
   ragdoll bounds) and whether their release coincides with streaming bursts.
3. **Reproduction:** a reliable way to trigger the launch (a particular place or kind of
   collision) would make the next steps much faster.
4. **Freezes:** a watchdog crash report of a stopped image shows where the main thread loops. The
   loading screen that never ends needs the test with the guards and the sync turned off, to tell
   whether this fork's changes cause it.

Test builds for this work are described in [PREVIEW.md](PREVIEW.md).
