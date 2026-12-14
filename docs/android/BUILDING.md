# Building the Android APK

The same scripts build the APK on **Windows with Git Bash** and on **Linux (x86-64)**, and
**GitHub Actions** builds a test APK on every push ([below](#github-actions)). macOS is untested.

The generated C++ for the game is checked in, as it is upstream, so building needs no game files.

## Prerequisites

| Tool | Version used |
|---|---|
| Git for Windows (Git Bash) | any recent |
| Python | 3.12 |
| CMake | 3.31 (3.29 or newer is required) |
| Ninja | 1.11 |
| Android Studio | for the SDK, the platform tools and its bundled JDK (`jbr`, JDK 17+) |
| Android SDK platform | 35 |
| **Android NDK** | **r29, `29.0.14206865`** (older NDKs lack `std::jthread` in libc++) |

`os/android/scripts/env.sh` finds the SDK at `%LOCALAPPDATA%\Android\Sdk` and the JDK in
`C:\Program Files\Android\Android Studio\jbr`. Override `ANDROID_HOME`, `ANDROID_NDK`, `NDK_VER` or
`JAVA_HOME` if yours are elsewhere.

## Steps

All commands run in Git Bash from the repository root.

```bash
# 1. Fetch the pinned dependencies and apply the source patches (as upstream)
python tools/setup_repo.py

# 2. Build the Vulkan driver proxy and the libadrenotools hooks (once)
bash os/android/scripts/build_driver_proxy.sh

# 3. Build the game, the runtime and the renderer, and stage them into jniLibs.
#    The first run also downloads DXC and glslang into out/host-tools.
#    STRIP=1 strips the libraries (about a 50 MB APK instead of about 170 MB).
STRIP=1 bash os/android/scripts/build_native.sh

# 4. Package the APK (debug-signed)
rm -f os/android/app/build/outputs/apk/debug/app-debug.apk
bash os/android/scripts/build_apk.sh

# 5. Install on the connected device and start the game
#    (through the launcher with "--ez play true", which presses Play at once)
bash os/android/scripts/install.sh
```

The output is `os/android/app/build/outputs/apk/debug/app-debug.apk`.

Notes:

- The first native build compiles about 90 large generated source files and takes a long time.
  Later builds are incremental.
- **Delete the old APK before step 4.** Gradle's incremental packaging otherwise leaves tens of
  megabytes of dead space in it.
- Leave `STRIP` unset for development builds. Unstripped libraries let `ndk-stack`,
  `os/android/scripts/symbolize.sh` and simpleperf resolve symbols.
- The build type defaults to `RelWithDebInfo` (`BUILD_TYPE=Release` builds into a separate
  folder).
- `-DLIBERTY_ANDROID_PGO=generate` / `=<profile.profdata>` in `build_native.sh`'s configure step
  enables profile-guided optimization (see [PORTING.md](PORTING.md#1-building-for-android)).
- APKs built on different machines are signed with different debug keys. A device then has to
  uninstall the old build before installing the new one, which deletes the game and saves (see
  [INSTALL.md](INSTALL.md#upgrading-to-a-newer-version)). For testing, use the
  [preview build type](#preview-builds) instead: it installs next to the regular app and every
  preview build is signed with the same key.
- `build_native.sh` runs `tools/check_hack_registry.py` when it exists. That checker was never
  committed, so the step is skipped with a note.

## Building on Linux

Tested on Ubuntu 24.04 (x86-64). The steps are the same as above; the differences:

| | Linux |
|---|---|
| Android SDK and NDK | `sdkmanager "ndk;29.0.14206865" "platforms;android-35" "build-tools;34.0.0"`. `env.sh` looks in `~/Android/Sdk`; set `ANDROID_HOME` / `ANDROID_NDK` otherwise. |
| JDK | 17 or newer; `env.sh` takes the one that provides `java` on `PATH` unless `JAVA_HOME` is set. |
| CMake | 3.29 or newer (Ubuntu 24.04 ships 3.28: `pip install 'cmake>=3.31,<4'`), plus Ninja and Python 3. |
| DXC | `setup_host_tools.sh` downloads DXC 1.9 for Linux into `out/host-tools/dxc`. The bundled `dxc-linux` from XenosRecomp loads its `libdxcompiler.so` through `LD_LIBRARY_PATH`, as on macOS. Set `DXC_LINUX_URL` if the GitHub API cannot be reached; any `libdxcompiler.so` 1.9 (for example from the Vulkan SDK) placed in `out/host-tools/dxc/lib` also works. |
| glslang | glslang 16.6.0 for Linux, downloaded into `out/host-tools/glslang`. |
| spirv-val | From the NDK (`shader-tools/linux-x86_64`). |

On Linux and macOS, `env.sh` replaces `cygpath` with a pass-through and `python` with `python3`
where needed. The scripts are run with `bash` (they are not marked executable in the checkout).

A full first build takes about 10 minutes on a 4-core machine; ThinLTO's cache makes later
links fast.

## GitHub Actions

[`.github/workflows/build-android.yml`](../../.github/workflows/build-android.yml) runs on every
push (documentation-only changes excepted) and on demand:

1. Frees disk space on the runner, installs CMake, Ninja, ccache, the NDK and the SDK platform.
2. `python tools/setup_repo.py` fetches the pinned dependencies and applies their patches.
3. `build_driver_proxy.sh`, `STRIP=1 build_native.sh 4` and `build_apk.sh preview`.
4. Uploads two artifacts: `LibertyPreview-<commit>` (the APK) and `libmain-symbols-<commit>`
   (the unstripped `libmain.so`, zstd-compressed, for symbolizing crash reports; see
   [CRASH_INVESTIGATION.md](CRASH_INVESTIGATION.md#2-from-the-native-address-to-the-powerpc-instruction)).

**Releases:** bump `versionName` in `os/android/app/build.gradle.kts`, add a section to
`CHANGELOG.md` and the release text as `.github/release-notes/v<version>.md` (same placeholders
as below), then push a tag `v<version>` at that commit. The workflow builds it and publishes the
release with the APK and the symbols (marked as the latest release).

**Pre-releases:** on the repository's **Releases** page, draft a new release with a new tag
`preview-<commit>` (target: the branch or commit to publish), tick **Set as a pre-release**,
leave the text empty and publish it. The workflow then builds that commit and attaches the APK
and the symbols to the release, and fills in its text from
[`.github/preview-release-notes.md`](../../.github/preview-release-notes.md) (update that file
first; `@SHORT_SHA@`, `@VERSION_CODE@`, `@SHA256@` and the other placeholders are filled in).
Once the workflow is on the default branch, **Actions** → **Android APK (preview)** →
**Run workflow** with **Publish this build as a pre-release** ticked does all of this in one step.

**A release without files:** when a release's own run never happened (for example while Actions
were turned off on the fork), **Run workflow** with its tag in **Attach the build to this
existing release** builds the tag's commit, uploads the APK and the symbols to that release, and
fills in its text if the text is empty or still holds the template's placeholders.

A first build takes about 25 minutes; ccache and the ThinLTO cache are kept between runs. When a
step fails, [`.github/ci-step.sh`](../../.github/ci-step.sh) also turns its error lines and the
end of its output into error annotations of the run, so the cause shows on the run's summary
page and through the check-runs API without opening the full log.

## Preview builds

`build_apk.sh preview` builds the `preview` build type
([`app/build.gradle.kts`](../../os/android/app/build.gradle.kts)): the release build with
application ID `com.libertyrecomp.preview` and the name **Liberty Preview**, so it installs next
to the regular app with its own data folder. Details for testers are in
[PREVIEW.md](PREVIEW.md).

- **Signing:** `os/android/signing/preview.keystore`, kept in the repository on purpose, so that
  every preview APK, whoever builds it, installs over the previous one without uninstalling (which
  would delete the installed game). It signs nothing else.
- **Version:** the version code is the commit time in minutes since 2023-11-14 and the version
  name ends in `-preview+<commit>`. A local build and a CI build of the same commit agree, and a
  newer commit always installs over an older one. `ORG_GRADLE_PROJECT_libertyVersionCode` and
  `ORG_GRADLE_PROJECT_libertyBuildLabel` override them.

## Development helpers

| Script | Purpose |
|---|---|
| `logs.sh` | Follow the game's logcat output (`--dump` saves it, `--pull` also fetches the runtime's log files) |
| `push_args.sh <file>` | Push a settings profile as `args.txt` (`--clear` removes it) |
| `push_install_sources.sh <iso> [<tu>]` | Copy the installation sources to the device and preselect them |
| `live_cvar.sh --name=value ...` | Change settings in the running game |
| `fps.sh [seconds]` | Measure the presented frame rate through SurfaceFlinger |
| `cpu_frame.sh`, `gpu_counters.sh` | CPU and Adreno GPU profiling helpers |
| `symbolize.sh` | Symbolize a native crash backtrace |
| `tombstone_fault.py <crash.tombstone.pb>` | Recover the real fault address and registers of a guest crash from a crash report's tombstone ([CRASH_INVESTIGATION.md](CRASH_INVESTIGATION.md#1-the-real-fault-behind-the-sigabrt)) |

`os/android/android_args/` holds the settings profiles used during development:
`perf.txt` (older handheld profile), `debug.txt` (verbose logging) and `rewrite_off.txt`
(disables the 0.5 renderer CPU changes).
