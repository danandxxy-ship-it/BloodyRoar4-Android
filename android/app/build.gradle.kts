plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.br4.port"
    compileSdk = 34

    defaultConfig {
        applicationId = "com.br4.port"
        minSdk = 28
        targetSdk = 34
        versionCode = 4
        versionName = "0.4"
        ndk { abiFilters += listOf("arm64-v8a") }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName("debug")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }

    // libps2EntryRunner.so is built outside Gradle (tools\3_compilar.ps1) and copied to jniLibs
    packaging { jniLibs { useLegacyPackaging = false } }
}
