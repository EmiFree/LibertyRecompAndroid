# Changelog

Changes in this fork since the original project's last version,
[0.5.9.3](https://github.com/vaduur/LibertyRecompAndroid) (commit `e6a8b0a`, October 2026). Builds
from this fork install as a separate app, **Liberty Preview**, next to the regular one, and their
version ends in `-preview+<commit>` ([PREVIEW.md](docs/android/PREVIEW.md)).

## Unreleased

### Diagnostics

- **Freeze watchdog:** when the image has not changed for 20 seconds while the main game thread
  keeps a core busy (60 seconds if it is waiting), the game ends itself with SIGABRT, so Android
  records every thread's stack and the launcher shows it as a crash report; no computer needed.
  Freezes during play are described in
  [CRASH_INVESTIGATION.md](docs/android/CRASH_INVESTIGATION.md#freezes).
  `gta4_freeze_watchdog`, `gta4_freeze_watchdog_seconds`. `aa58cb3`.
- The freeze instructions no longer use `debuggerd -b`, which needs root; on the debuggable
  preview build `run-as ... kill -ABRT` records the same stacks. `893cbda`.

## 0.5.9.4 (2026-12-13)

The first release of this fork, focused on one bug: on 0.5.9.3 the game crashed every 6 to 30
minutes, usually right after a car or a character's ragdoll was launched into the air. In testing
on a Retroid Pocket Flip 2 the launches and those crashes are gone with this build. Tested on one
device so far; see [CRASH_INVESTIGATION.md](docs/android/CRASH_INVESTIGATION.md) for what was
changed and what is still open.

### Stability

- **Crashes in the physics code after cars or ragdolls are launched into the air** (mitigated,
  root cause open). Every load of a child object from an instance's child table is now checked:
  eight loads in seven functions (`sub_8297CE78` twice, `sub_8297AF90`, `sub_8297B1B8`,
  `sub_8297B798`, `sub_82998860`, `sub_829C06A0`, `sub_829CB3B8`), where only one was checked
  before. A child that is no longer a live object (misaligned, not writable, or with an
  impossible entry count) is replaced by the instance itself. `4218ebc`, `356a547`.
  Full write-up: [CRASH_INVESTIGATION.md](docs/android/CRASH_INVESTIGATION.md).
- **Entity list walk:** a manifold whose contacts reference a released object (vtable 0) is
  skipped instead of crashing. Preview builds are debuggable for diagnosing freezes. `7408155`.
- **Collision tasks and the main thread:** the main thread waits until the collision tasks have
  really finished before it uses their results, queues new ones or runs its own physics step,
  and logs when they had not (`gta4_collision_task_sync`). Three worker threads were caught
  giving back the same contact manifold at once. `dd6e97d`.
- **The entity pool is protected:** giving back an entity that is not live, already free or
  listed twice (`sub_8296DA90`) is skipped, and an allocation (`sub_82952FD8`) never hands out a
  dead entry; each case is logged with the guest caller. Found from a crash with all child loads
  guarded (12-12 22:13). `9a726de`.
- The stale-object guard logs why it rejected a pointer (reason, first word, entry count, the
  failing link of a pointer chain), to find out which object is freed too early. `356a547`.

### Build and testing

- The APK builds on **Linux** as well as on Windows (Git Bash): `env.sh`, `setup_host_tools.sh`,
  `build_native.sh` and `materialize_symlinks.py` handle both. `ea4a975`.
- **GitHub Actions** builds a test APK on every push, with the unstripped `libmain.so` as a
  second artifact for symbolizing crash reports. A failing step reports its error lines as run
  annotations. `ea4a975`, `b5bf206`.
- **Preview build type:** "Liberty Preview" (`com.libertyrecomp.preview`) installs next to the
  regular app, signed with a shared preview key, with the commit time as version code, so test
  builds update each other without losing the installed game. `ea4a975`, `f5367af`.
- **Pre-releases:** publishing a GitHub release tagged `preview-<commit>` makes the workflow
  build that commit and attach the APK, the symbols and the release text
  ([BUILDING.md](docs/android/BUILDING.md#github-actions)).
- The missing `tools/check_hack_registry.py` no longer stops `build_native.sh`. `ea4a975`.

### Tools and documentation

- `os/android/scripts/tombstone_fault.py` recovers the real fault address and registers of a
  guest crash from a crash report's tombstone.
- New: [CRASH_INVESTIGATION.md](docs/android/CRASH_INVESTIGATION.md),
  [PREVIEW.md](docs/android/PREVIEW.md). Updated: [BUILDING.md](docs/android/BUILDING.md)
  (Linux, GitHub Actions, preview builds), [PORTING.md](docs/android/PORTING.md) (stability).

### Tried and reverted

- `-ffp-model=strict` for the recompiled game code, as the desktop builds use: no effect on the
  physics crashes and slightly slower, so it is off by default again
  (`LIBERTY_ANDROID_STRICT_FP`). `b99ab74`, `356a547`.
