import java.util.Properties

plugins {
    alias(libs.plugins.android.application)
    alias(libs.plugins.kotlin.android)
    alias(libs.plugins.kotlin.compose)
}

// Única fuente de versión: el archivo VERSION de la raíz (también la lee CMake).
val appVersion = rootDir.resolve("../VERSION").readText().trim()
val (major, minor, patch) = appVersion.split(".").map { it.toInt() }

// Firma de release: variables de entorno o android/keystore.properties (nunca en git). Sin ellas el
// APK de release sale sin firmar.
val signingFile = rootDir.resolve("keystore.properties")
val signingProps = Properties().apply { if (signingFile.exists()) signingFile.inputStream().use { load(it) } }
fun signingValue(property: String, variable: String): String? =
    System.getenv(variable)?.takeIf { it.isNotBlank() } ?: signingProps.getProperty(property)
val storePath = signingValue("storeFile", "SIDEGLASS_KEYSTORE")

android {
    namespace = "com.twinscreen.app"
    compileSdk = 35

    defaultConfig {
        applicationId = "com.twinscreen.app"
        minSdk = 26
        targetSdk = 35
        versionCode = major * 10000 + minor * 100 + patch
        versionName = appVersion
    }

    signingConfigs {
        if (storePath != null) {
            create("release") {
                storeFile = rootDir.resolve(storePath)
                storePassword = signingValue("storePassword", "SIDEGLASS_KEYSTORE_PASSWORD")
                keyAlias = signingValue("keyAlias", "SIDEGLASS_KEY_ALIAS")
                keyPassword = signingValue("keyPassword", "SIDEGLASS_KEY_PASSWORD")
            }
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            signingConfig = signingConfigs.findByName("release")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }

    buildFeatures {
        compose = true
        buildConfig = true
    }
}

// Los tests leen los vectores y ejecutan el exe del host: si cambian, hay que volver a correrlos en vez
// de dar la tarea por UP-TO-DATE.
tasks.withType<Test>().configureEach {
    inputs.file(rootDir.resolve("../protocol/vectors.txt"))
        .withPropertyName("protocolVectors")
        .withPathSensitivity(PathSensitivity.NONE)
    inputs.files(providers.environmentVariable("SIDEGLASS_INTEROP_EXE").map { listOf(file(it)) }.orElse(emptyList()))
        .withPropertyName("interopExe")
        .withPathSensitivity(PathSensitivity.NONE)
}

dependencies {
    implementation(libs.androidx.core.ktx)
    implementation(libs.androidx.lifecycle.runtime.ktx)
    implementation(libs.androidx.lifecycle.runtime.compose)
    implementation(libs.androidx.lifecycle.viewmodel.compose)
    implementation(libs.androidx.activity.compose)
    implementation(platform(libs.androidx.compose.bom))
    implementation(libs.androidx.ui)
    implementation(libs.androidx.ui.graphics)
    implementation(libs.androidx.ui.tooling.preview)
    implementation(libs.androidx.material3)
    implementation(libs.kotlinx.coroutines.android)
    implementation(libs.play.services.code.scanner)
    testImplementation("junit:junit:4.13.2")
    // Only for tests: decodes the QR that the C++ host generates (protocol/vectors.txt).
    testImplementation(libs.zxing.core)
}
