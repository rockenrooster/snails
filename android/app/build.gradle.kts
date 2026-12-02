plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

// The three original Palm files ship as APK assets, untouched; the runtime parses them itself.
val gameFiles = listOf("Snails480x320.prc", "SnailsCDataDB480.pdb", "SnailsDDataDB480x320.pdb")
val syncAssets = tasks.register<Copy>("syncGameAssets") {
    from(rootProject.file("..")) { include(gameFiles) }
    into(layout.buildDirectory.dir("generated/assets"))
}

android {
    namespace = "com.mogul.snails"
    compileSdk = 35
    ndkVersion = "27.2.12479018"

    defaultConfig {
        applicationId = "com.mogul.snails"
        minSdk = 26
        targetSdk = 35
        versionCode = 3
        versionName = "2.0"
        ndk {
            abiFilters += listOf("arm64-v8a", "armeabi-v7a", "x86_64")
        }
        externalNativeBuild {
            cmake {
                // CMake treats backslashes as escapes, so pass a POSIX-style path.
                val coreDir = rootProject.file("../core").canonicalFile.invariantSeparatorsPath
                arguments += listOf("-DANDROID_STL=c++_static", "-DCORE_DIR=$coreDir")
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    sourceSets["main"].assets.srcDir(layout.buildDirectory.dir("generated/assets"))

    buildTypes {
        debug {
            // The interpreter is the whole game: build the native code optimised in debug too.
            externalNativeBuild { cmake { arguments += "-DCMAKE_BUILD_TYPE=Release" } }
        }
        release {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName("debug")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions {
        jvmTarget = "17"
    }
}

tasks.named("preBuild") { dependsOn(syncAssets) }
