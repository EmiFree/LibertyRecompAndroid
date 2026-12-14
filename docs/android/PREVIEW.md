# Preview builds: testing fixes

Fixes are tested in **preview builds** before they reach a release. A preview build is the
release build of a commit, installed as a **separate app**, **Liberty Preview**
(`com.libertyrecomp.preview`). It runs next to the regular Liberty Recompiled app, which keeps
its installed game and saves untouched.

## Getting a preview build

- **Releases:** builds meant for testing are published as **pre-releases** on the repository's
  Releases page, with notes on what changed. Download `LibertyPreview-<commit>.apk` from the
  release's assets; no GitHub account is needed.
- **Every push** also builds one (workflow
  [`Android APK (preview)`](../../.github/workflows/build-android.yml)): open the **Actions** tab,
  the newest run of **Android APK (preview)** with a green check, and download
  `LibertyPreview-<commit>` under **Artifacts** (a zip with the APK inside; artifacts need a
  GitHub account).

The version name tells which commit a build comes from, for example `0.5.9.3-preview+4218ebc`.
The version code is the commit time in minutes, so a newer commit always installs over an older
one, whether it was built by CI or locally ([BUILDING.md](BUILDING.md#preview-builds)).

All preview builds are signed with the same key
([`os/android/signing/preview.keystore`](../../os/android/signing/preview.keystore), public on
purpose), so each one installs as an update of the previous one and keeps the game and saves.
The key signs nothing but `com.libertyrecomp.preview`.

## Installing

On the device, open the APK and allow installing from that source. Or, with a computer and
USB debugging on (*Developer options > USB debugging*):

```bash
adb install -r LibertyPreview-4218ebc.apk
```

`adb install` reports the reason when Android refuses a package (for example
`INSTALL_FAILED_VERSION_DOWNGRADE`); the installer on the device only says "invalid".

The first time, install the game into Liberty Preview the same way as into the regular app
(launcher > **Game** > disc image and Title Update > **Install**; about 7 GB).

## Moving saves into Liberty Preview

Saves belong to a profile whose ID is random per installation. They live in
`Android/data/<package>/files/LibertyRecomp/saves/<profile ID>/545407F2/00000001/SGTA4xx`, and
the profile ID itself is stored in `saves/liberty_live_identity.bin`. To take saves along, copy
**the whole `saves` folder, including `liberty_live_identity.bin`**.

On Android 11 and newer, `Android/data` of other apps cannot be reached by ordinary file
managers, and on Android 13 MTP shows it empty. Two ways work:

**adb (from any computer):**

```bash
adb pull /sdcard/Android/data/com.libertyrecomp/files/LibertyRecomp/saves ~/LibertySaves
```
```bash
adb shell am force-stop com.libertyrecomp.preview
```
```bash
adb shell "cp -r /sdcard/Android/data/com.libertyrecomp/files/LibertyRecomp/saves/. /sdcard/Android/data/com.libertyrecomp.preview/files/LibertyRecomp/saves/"
```

The first command keeps a backup on the computer.

**On the device:** Shizuku (started through *Developer options > Wireless debugging*) gives a file
manager such as ZArchiver access to `Android/data`. Copy, do not move: leave the original saves
in the regular app.

## Reporting a test

Start the game with **Play (Debug Log)**, play as usual (driving, collisions, firefights) and
note what happened: whether something was launched into the air, whether and when the game
crashed, and whether it ran slower than the regular app.

Then send the logs:

```bash
adb pull /sdcard/Android/data/com.libertyrecomp.preview/files/debug_logs ~/LibertyLogs
```
```bash
adb pull /sdcard/Android/data/com.libertyrecomp.preview/files/crash_reports ~/LibertyLogs
```

**If the image stops**, builds from `aa58cb3` on handle it themselves: after 20 seconds
without a new frame (60 if the game is waiting rather than busy) they end the game with SIGABRT,
and Liberty Preview shows the crash report the next time it opens. Send `crash_reports` then.

**If the game hangs while still drawing** (a loading screen that never ends, for example), the
watchdog does not see it. Don't close the game. Find its process ID (the second column of the line
that ends in `com.libertyrecomp.preview:game`):

```bash
adb shell ps -A | grep -i liberty
```

Then end the frozen game with SIGABRT, using that ID in place of `12345`. Preview builds are
debuggable, so `run-as` may do this without root, and Android writes a tombstone with the native
stack of every thread. (`debuggerd -b` would print the same without ending the game, but it needs
root.)

```bash
adb shell run-as com.libertyrecomp.preview kill -ABRT 12345
```

Open Liberty Preview again: it saves the dump as a crash report (`SIGABRT (SI_USER)`) in
`crash_reports`. Send that folder and `debug_logs`, as above.

`crash_reports` holds a text report and the raw tombstone (`.tombstone.pb`) for every crash; the
tombstone is what [`tombstone_fault.py`](../../os/android/scripts/tombstone_fault.py) reads the
real fault from ([CRASH_INVESTIGATION.md](CRASH_INVESTIGATION.md#method)).
