import java.util.Properties
import org.jetbrains.kotlin.gradle.dsl.JvmTarget

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

// Telegram application credentials, the Android counterpart of
// desktop/scripts/telegram.local.bat. Read from android/local.properties, which
// .gitignore excludes, so the owner's application secrets are never committed.
// A missing file is not an error: the app builds and starts, then tells the
// user Telegram is not configured instead of failing in a confusing way.
val nyxoLocalProperties = Properties().apply {
    val file = rootProject.file("local.properties")
    if (file.exists()) file.inputStream().use { load(it) }
}
val telegramApiId: String =
    (nyxoLocalProperties.getProperty("nyxo.telegram.apiId")
        ?: System.getenv("NYXO_TG_API_ID")
        ?: "")
val telegramApiHash: String =
    (nyxoLocalProperties.getProperty("nyxo.telegram.apiHash")
        ?: System.getenv("NYXO_TG_API_HASH")
        ?: "")

android {
    namespace = "com.nyxo.storage"
    compileSdk = 35
    ndkVersion = "27.2.12479018"

    defaultConfig {
        applicationId = "com.nyxo.storage"
        minSdk = 26
        targetSdk = 35
        versionCode = 1
        versionName = "0.1.0"
        testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"

        buildConfigField("String", "NYXO_TG_API_ID", "\"$telegramApiId\"")
        buildConfigField("String", "NYXO_TG_API_HASH", "\"$telegramApiHash\"")

        ndk {
            // arm64-v8a is every Android phone shipped since 2017, and it is
            // the ABI the shipped TDLib prebuilt exists for. Adding x86_64 is
            // only worth doing for an emulator and would double the APK, so the
            // release is single-ABI. prebuilt/tdlib/x86_64/ is where a second
            // build would go if that changes.
            abiFilters += "arm64-v8a"
        }

        externalNativeBuild {
            cmake {
                // TDLib is a large C++ codebase and needs the full C++23 subset
                // the shared core uses.
                arguments += listOf(
                    "-DANDROID_STL=c++_shared",
                    "-DCMAKE_BUILD_TYPE=Release"
                )
                cppFlags += listOf("-std=c++23", "-O2")
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.31.4"
        }
    }

    buildFeatures {
        // Only BuildConfig is used: the UI is built in code, so no view binding
        // and no Compose resource pipeline are involved.
        buildConfig = true
    }

    sourceSets {
        getByName("main") {
            // libtdjson.so is loaded with dlopen at run time. Packaging it as a
            // jniLib (in addition to the CMake IMPORTED target that orders the
            // build) makes the APK always contain it: AGP's CMake link-line
            // scan drops the library when the checkout path contains spaces
            // ("Default Project"), which silently produced an APK without
            // TDLib. Same layout AGP expects: <abi>/libtdjson.so.
            jniLibs.srcDir(rootProject.file("../prebuilt/tdlib"))
        }
    }

    lint {
        // A missing credential is a configuration state the app reports at run
        // time, not a build error, so lint must not fail the release build.
        abortOnError = true
        checkReleaseBuilds = true
        disable += setOf("MissingApplicationIcon")
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlin {
        compilerOptions {
            jvmTarget.set(JvmTarget.JVM_17)
        }
    }

    packaging {
        jniLibs {
            // libtdjson.so is linked against libc++_shared.so and OpenSSL; keep
            // them extractable so dlopen finds them on older Android versions.
            useLegacyPackaging = true
        }
        resources {
            excludes += listOf("/META-INF/{AL2.0,LGPL2.1}")
        }
    }

    buildTypes {
        debug {
            isMinifyEnabled = false
        }
        release {
            isMinifyEnabled = false
            // Signed with the local debug key so the produced APK installs.
            // Not a Play Store upload; the release channel is GitHub Releases.
            signingConfig = signingConfigs.getByName("debug")
        }
    }
}

dependencies {
    // Deliberately minimal: the UI is built in code (NyxoTheme.kt), so no
    // Material components, RecyclerView, ConstraintLayout or view binding are
    // needed. appcompat supplies AppCompatActivity (light/dark handling and the
    // back dispatcher); core-ktx supplies the activity result and lifecycle
    // helpers. Every other dependency would be dead weight in the APK.
    implementation("androidx.appcompat:appcompat:1.7.0")
    implementation("androidx.core:core-ktx:1.13.1")
    // Pins the Kotlin runtime to the version the compiler emits, so the older
    // kotlin-stdlib-jdk7/jdk8 that appcompat drags in cannot duplicate classes.
    implementation(platform("org.jetbrains.kotlin:kotlin-bom:2.0.21"))
    implementation("org.jetbrains.kotlin:kotlin-stdlib:2.0.21")

    testImplementation("junit:junit:4.13.2")
    androidTestImplementation("androidx.test.ext:junit:1.2.1")
    androidTestImplementation("androidx.test:runner:1.6.2")
}
