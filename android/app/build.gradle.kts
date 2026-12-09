plugins { id("com.android.application") }

android {
    namespace = "ch.plum.fc2recomp"
    compileSdk = 35
    ndkVersion = "27.3.13750724"   // the NDK tools/build_android_so.sh uses; AGP strips libfc2recomp.so with it
    buildToolsVersion = "35.0.0"
    defaultConfig {
        applicationId = "ch.plum.fc2recomp"
        minSdk = 29
        targetSdk = 35
        versionCode = 12
        versionName = "0.1.11"
        ndk { abiFilters += "arm64-v8a" }
    }
    // libfc2recomp.so (runtime + lifted game code) is prebuilt locally with the
    // NDK from the user's own FarCry2.exe; see port/RECOMP_STATUS.md.
    packaging {
        jniLibs {
            useLegacyPackaging = true
            keepDebugSymbols += "**/libvulkan_turnip.so"
        }
    }
    buildTypes {
        getByName("debug") { isDebuggable = true }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}
