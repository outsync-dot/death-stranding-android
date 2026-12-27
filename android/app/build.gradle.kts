plugins { id("com.android.application") }

/* WD_PUBLIC=1: an APK that may be shared, without FSR 4 (AMD's licence is unclear) and the game's own icon */
val isPublic = System.getenv("WD_PUBLIC") == "1"

android {
    namespace = "ch.plum.wdrecomp"
    compileSdk = 35
    ndkVersion = "27.3.13750724"
    buildToolsVersion = "35.0.0"
    defaultConfig {
        val gameId = "ds"
        applicationId = "ch.plum.dsrecomp"
        buildConfigField("String", "GAME_ID", "\"$gameId\"")
        manifestPlaceholders["appLabel"] = "Death Stranding"
        /* DS: extract native libs so the bundled Turnip and adrenotools hooks exist as files
         * (vk_driver.cpp loads them from the library directory) */
        manifestPlaceholders["extractLibs"] = "true"
        minSdk = 29
        targetSdk = 35
        versionCode = 45
        versionName = "0.1.38"
        ndk { abiFilters += "arm64-v8a" }
        val isLazy = System.getenv("WD_LAZY_JIT") != "0"
        buildConfigField("boolean", "LAZY_JIT", isLazy.toString())
    }
    buildFeatures { buildConfig = true }
    packaging {
        jniLibs {
            useLegacyPackaging = true
            if (isPublic) excludes += "**/libmlr_fsr4lite.so"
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
    if (!isPublic && file("src/gameicon/res/drawable-nodpi/ic_game.png").exists())
        for (t in listOf("debug", "release")) sourceSets.getByName(t).res.srcDir("src/gameicon/res")
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}
