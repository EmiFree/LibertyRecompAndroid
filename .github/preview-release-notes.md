**Test build of this fork.** It installs as a separate app, **Liberty Preview** (`com.libertyrecomp.preview`), next to the regular Liberty Recompiled app, whose installed game and saves stay untouched. The game has to be installed into Liberty Preview once (launcher → **Game** → disc image and Title Update 8 → **Install**). You need your own legally obtained copy of the game; nothing here contains or helps obtain game files.

## What is in this build

- **Crash guards in the physics code.** On 0.5.9.3 the game crashes every 6 to 30 minutes, usually right after a car or a character's ragdoll is launched into the air. The crashes come from stale objects in the physics code's child tables. All eight loads from those tables are now checked (only one was before); a stale child is replaced by the instance itself, as the game does for an instance without children.
- **Entity pool protection.** The pool these physics objects come from no longer takes back an object twice or takes back a dead one, and never hands out a dead one. A double release would give one object to two owners.
- **Collision task sync.** The main thread waits until the collision tasks have really finished before it uses their results or starts new ones, and logs when they had not; three worker threads had been caught working on the same contact manifold at once.
- **More detailed guard logging**, including the code that releases an object twice, to find the root cause.
- Otherwise the same as 0.5.9.3 (Turnip R6, same defaults).

## Known issues

- The root cause is still open: a car or ragdoll may still occasionally be launched. The guards are meant to keep the game from crashing when that happens.
- Tested on one device so far (Retroid Pocket Flip 2, Snapdragon 865). Device requirements are the same as for 0.5.9.3.

## Installing

Open the APK on the device, or with USB debugging on:

```
adb install -r LibertyPreview-@SHORT_SHA@.apk
```

Later preview builds install over this one and keep the game and saves. To take your saves along from the regular app, see [PREVIEW.md](https://github.com/@REPOSITORY@/blob/@TAG@/docs/android/PREVIEW.md#moving-saves-into-liberty-preview).

## Feedback

Start the game with **Play (Debug Log)** and play as usual. If something is launched into the air or the game crashes, please send `debug_logs` and `crash_reports` from `Android/data/com.libertyrecomp.preview/files/` ([how](https://github.com/@REPOSITORY@/blob/@TAG@/docs/android/PREVIEW.md#reporting-a-test)).

Background: [CRASH_INVESTIGATION.md](https://github.com/@REPOSITORY@/blob/@TAG@/docs/android/CRASH_INVESTIGATION.md) · [CHANGELOG.md](https://github.com/@REPOSITORY@/blob/@TAG@/CHANGELOG.md)

Version `@VERSION_NAME@` (version code @VERSION_CODE@). APK SHA-256: `@SHA256@`. Debug symbols for crash reports: `libmain-@SHORT_SHA@.so.zst`.
