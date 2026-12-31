plugins { id("com.android.application") }

/* WD_PUBLIC=1: an APK that may be shared, without FSR 4 (AMD's licence is unclear) and the game's own icon */
val isPublic = System.getenv("WD_PUBLIC") == "1"
val isE33 = System.getenv("W64_GAME") == "e33"

android {
    namespace = "ch.plum.wdrecomp"
    compileSdk = 35
    ndkVersion = "27.3.13750724"
    buildToolsVersion = "35.0.0"
    defaultConfig {
        val gameId = if (isE33) "e33" else "ds"
        applicationId = if (isE33) "ch.plum.e33recomp" else "ch.plum.dsrecomp"
        buildConfigField("String", "GAME_ID", "\"$gameId\"")
        manifestPlaceholders["appLabel"] = if (isE33) "Expedition 33" else "Death Stranding"
        /* DS: extract native libs so the bundled Turnip and adrenotools hooks exist as files
         * (vk_driver.cpp loads them from the library directory) */
        manifestPlaceholders["extractLibs"] = "true"
        minSdk = 29
        targetSdk = 35
        versionCode = if (isE33) 1 else 46
        versionName = if (isE33) "0.0.1" else "0.1.39"
        ndk { abiFilters += "arm64-v8a" }
        val isLazy = System.getenv("WD_LAZY_JIT") != "0"
        buildConfigField("boolean", "LAZY_JIT", isLazy.toString())
    }
    buildFeatures { buildConfig = true }
    packaging {
        jniLibs {
            useLegacyPackaging = true
            if (isPublic || isE33) excludes += "**/libmlr_fsr4lite.so"
            if (isE33) excludes += listOf("**/libdsllc.so", "**/libllvm_aot.so", "**/libstub_*.so")
            /* Preserve patchelf-patched .dynstr PT_LOAD alignment on prebuilt Turnip;
             * AGP's llvm-strip shifts .dynstr offset and breaks dlopen on Android 15/16. */
            keepDebugSymbols += "**/libvulkan_turnip.so"
        }
    }
    androidResources {
        noCompress += "bin"
    }
    val ks = System.getenv("WD_KEYSTORE")
    signingConfigs {
        if (ks != null) create("own") {
            storeFile = file(ks)
            storePassword = System.getenv("WD_KEYSTORE_PASSWORD")
            keyAlias = System.getenv("WD_KEY_ALIAS")
            keyPassword = System.getenv("WD_KEY_PASSWORD")
        }
    }
    buildTypes {
        getByName("debug") { isDebuggable = true }
        getByName("release") {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName(if (ks != null) "own" else "debug")
        }
    }
    if (!isPublic && !isE33 && file("src/gameicon/res/drawable-nodpi/ic_game.png").exists())
        for (t in listOf("debug", "release")) sourceSets.getByName(t).res.srcDir("src/gameicon/res")
    if (isE33) for (t in listOf("debug", "release")) sourceSets.getByName(t).res.srcDir("src/e33/res")
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}
