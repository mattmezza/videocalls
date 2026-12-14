import org.jetbrains.kotlin.gradle.dsl.JvmTarget

plugins {
    id("com.android.library")
    `maven-publish`
}

android {
    namespace = "com.github.mattmezza.videocalls.android"
    compileSdk { version = release(37) }
    ndkVersion = "29.0.14206865"
    defaultConfig {
        minSdk = 26
        consumerProguardFiles("consumer-rules.pro")
    }
    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    publishing { singleVariant("release") }
}

kotlin {
    compilerOptions { jvmTarget = JvmTarget.JVM_17 }
}

dependencies {
    api("io.github.webrtc-sdk:android:150.7871.10")
    api("com.squareup.okhttp3:okhttp:5.3.2")
    api("org.jetbrains.kotlinx:kotlinx-coroutines-android:1.10.2")
    // The camera processor uses the native libraries through LiteRT's C ABI.
    runtimeOnly("com.google.ai.edge.litert:litert:2.3.0")
    runtimeOnly("com.google.ai.edge.litert:litert-gpu:2.3.0")
}

publishing {
    publications {
        create<MavenPublication>("release") {
            groupId = "com.github.mattmezza.videocalls"
            artifactId = "videocalls-android"
            version = providers.gradleProperty("videocallsVersion").getOrElse("0.0.0-dev")
            pom {
                name.set("Videocalls Android SDK")
                description.set("Native Android SDK for self-hosted Videocalls")
                url.set("https://github.com/mattmezza/videocalls")
                licenses {
                    license {
                        name.set("MIT License")
                        url.set("https://opensource.org/license/mit")
                    }
                }
            }
        }
    }
    repositories {
        maven {
            name = "sdk"
            url = uri(layout.buildDirectory.dir("sdk-repository"))
        }
    }
}

afterEvaluate {
    publishing.publications.named<MavenPublication>("release") {
        from(components["release"])
    }
}
