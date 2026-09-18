plugins {
    id("com.android.application")
}

android {
    namespace = "dev.uta.vellum"
    compileSdk = 34
    // NDK r27c
    ndkVersion = "27.2.12479018"

    defaultConfig {
        applicationId = "dev.uta.vellum"
        minSdk = 32
        // Quest 向けの推奨値に合わせて 32 に固定する
        targetSdk = 32
        versionCode = 1
        versionName = "0.1.0"

        ndk {
            abiFilters += listOf("arm64-v8a")
        }

        externalNativeBuild {
            cmake {
                // C++17 は CMakeLists.txt の CMAKE_CXX_STANDARD で指定
                cppFlags += listOf("-Wall")
                // debug ビルドも実機で性能を測るため最適化する（-O0 ではタイル処理が 1 枚 0.4ms かかり受信が詰まる）
                cFlags += listOf("-O2")
                cppFlags += listOf("-O2")
            }
        }
    }

    lint {
        // Quest の推奨に合わせて targetSdk 32 を維持するため、Play ストア向けの targetSdk 期限チェックは無効にする
        disable += "ExpiredTargetSdkVersion"
    }

    buildFeatures {
        prefab = true
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }
}

dependencies {
    // Khronos 公式の OpenXR ローダー（Meta SDK は使わない）
    implementation("org.khronos.openxr:openxr_loader_for_android:1.1.58")
}
