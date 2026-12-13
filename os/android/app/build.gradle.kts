// LibertyRecomp Android — :app module.
//
// Gradle never runs CMake. The native side (libmain.so, librexruntime.so,
// the GPU plugins, libSDL3.so, libc++_shared.so) is millions of lines of
// recompiled PowerPC and is built by os/android/scripts/build_native.sh,
// which stages the libraries into src/main/jniLibs and the title resources
// into src/main/assets/Resources. This module only packages them.
//
// The SDL Java classes come from the same SDL3 tree the native library is
// built from: SDLActivity refuses to start when the versions differ.

plugins {
    id("com.android.application")
}

val sdlJavaDir = rootProject.file(
    "../../glue/rexglue-sdk-main/thirdparty/sdl3/android-project/app/src/main/java")

android {
    namespace   = "com.libertyrecomp"
    compileSdk  = 35
    ndkVersion  = "29.0.14206865"

    defaultConfig {
        applicationId = "com.libertyrecomp"
        // 28: ASharedMemory (26) for guest memory and AAudio (27) for audio.
        minSdk        = 29
        targetSdk     = 35
        // CI preview builds pass a growing -PlibertyVersionCode so each one
        // installs as an update of the previous one.
        versionCode   = (project.findProperty("libertyVersionCode") as String?)?.toInt() ?: 18
        versionName   = "0.5.9.3"

        ndk {
            abiFilters += listOf("arm64-v8a")
        }
    }

    sourceSets["main"].java.srcDirs("src/main/java", sdlJavaDir)

    signingConfigs {
        // Preview (test) builds only. This key is in the repository on
        // purpose: every preview APK, whoever builds it, must install over
        // the previous one without uninstalling (which would delete the
        // installed game). It signs nothing but com.libertyrecomp.preview.
        create("preview") {
            storeFile     = rootProject.file("signing/preview.keystore")
            storePassword = "libertypreview"
            keyAlias      = "preview"
            keyPassword   = "libertypreview"
        }
    }

    buildTypes {
        debug {
            isDebuggable    = true
            isJniDebuggable = true
            isMinifyEnabled = false
        }
        release {
            isMinifyEnabled = false
            signingConfig   = signingConfigs.getByName("debug")
        }
        // Test builds (assemblePreview): the release build as a separate app,
        // "Liberty Preview" (com.libertyrecomp.preview), installed next to
        // the regular one with its own data folder.
        create("preview") {
            initWith(getByName("release"))
            applicationIdSuffix = ".preview"
            versionNameSuffix   = "-preview" +
                ((project.findProperty("libertyBuildLabel") as String?)?.let { "+$it" } ?: "")
            signingConfig       = signingConfigs.getByName("preview")
            // Debuggable, so that a frozen game can be inspected from a
            // computer (`adb shell debuggerd -b <pid>` prints every thread's
            // native stack) and run-as works. The native code is unchanged.
            isDebuggable        = true
            isJniDebuggable     = true
            matchingFallbacks  += listOf("release")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    packaging {
        jniLibs {
            // Unpack the libraries into nativeLibraryDir: the runtime finds its
            // GPU plugins by real path next to itself, and a Turnip driver
            // loaded through libadrenotools needs real files as well.
            useLegacyPackaging = true
            // build_native.sh decides what is stripped.
            keepDebugSymbols += "**/*.so"
        }
    }

    lint {
        checkReleaseBuilds = false
        abortOnError = false
    }
}
