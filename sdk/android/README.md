# Videocalls for Android

The Android SDK is a headless Kotlin library for Videocalls. It uses native
WebRTC for voice, camera, and screen sharing. Android and browser participants
can join the same room on a Videocalls v0.2.0 or newer deployment. The application
supplies the call UI and keeps the control API key on its backend.

## Use the release

Extract the [v0.3.0 Android SDK archive](https://github.com/mattmezza/videocalls/releases/download/v0.3.0/videocalls-android-sdk-v0.3.0.zip)
into `vendor/videocalls-android-sdk` in your app's Gradle root. Add the SDK
repository alongside your existing repositories in `settings.gradle.kts`.

```kotlin
dependencyResolutionManagement {
    repositories {
        google()
        mavenCentral()
        maven { url = uri(rootDir.resolve("vendor/videocalls-android-sdk/maven")) }
    }
}
```

Add the dependency to your Android app module.

```kotlin
dependencies {
    implementation("com.github.mattmezza.videocalls:videocalls-android:0.3.0")
}
```

The Maven metadata resolves WebRTC, LiteRT, and the other runtime libraries
from Google Maven and Maven Central. The minimum Android API is 26.

## Build from source

Use JDK 17 or newer, Android SDK 37, Gradle 9.6, NDK `29.0.14206865`, and
CMake `3.22.1`. With `sdk/android` as a
standalone project, run `gradle -p sdk/android assembleRelease`. To build it
alongside an app, add the directory as a Gradle library project and declare
`implementation(project(":videocalls"))`. To generate the Maven repository
under `sdk/android/build/sdk-repository`, run
`gradle -p sdk/android -PvideocallsVersion=0.3.0 publishReleasePublicationToSdkRepository`.

## Join a call

Request `RECORD_AUDIO` and `CAMERA` from the activity before enabling those
tracks. Calls can join with both disabled. Specify the app's exact HTTP origin,
including its port when nondefault. It must match the media node's `origin`.
The application makes an authenticated request to its backend for every join
or reconnection and passes the admission JSON to `JoinCredentials.fromJson`.

```kotlin
val room = VideocallsRoom(context, origin = "https://chat.example.com",
    getJoinCredentials = { JoinCredentials.fromJson(joinFromBackend(callId)) },
    microphoneInitially = microphoneAllowed,
    cameraInitially = false)
room.start()
```

Observe `room.state` to render status, participants, and tracks. For camera
and screen video, use the room's `eglContext` to initialize a WebRTC
`SurfaceViewRenderer` and attach it with `track.addSink(renderer)`. Detach the
renderer and release it when the track or UI changes. Use `setVisibleTiles()`
for visible camera tiles. Android handles remote audio playout. The host app
controls its audio route with `AudioManager`.

## Camera background blur

Call `room.setCameraBlur(CameraBlur.PORTRAIT)` for a softer blur or
`room.setCameraBlur(CameraBlur.STANDARD)` for a stronger blur. Both modes keep
the detected person sharp. `CameraBlur.OFF` restores the original camera
frames. Set `cameraBlurInitially = CameraBlur.PORTRAIT` when constructing the
room to start with blur selected. The effect applies to `state.localCamera`
and the outgoing camera track, including when switching cameras.

Observe `state.cameraBlurStatus` for `PENDING`, `ACTIVE`, or `UNAVAILABLE`.
While a blur mode is selected, the camera publishes processed frames once the
effect is `ACTIVE`. If GPU processing fails, the last frame may remain visible
and `state.cameraBlurError` describes the failure. The app can let the user
retry the effect, explicitly select `OFF`, or turn the camera off.

Camera blur requires a hardware OpenGL ES 3.1 renderer and a compatible LiteRT GPU backend. The
bundled MediaPipe model runs on the device. Camera frames and masks stay in
GPU memory through segmentation and compositing.

## Screen sharing

Launch `MediaProjectionManager.createScreenCaptureIntent()` from the UI. Pass
the successful result intent to `room.shareScreen()`. That starts the SDK's
foreground service for the projection. Android and the media node can stop
sharing independently. Use `room.close()` to release the socket and capture on
the main thread when the room leaves the app. The host app is still responsible
for updating its own call presence.

Verify an integration with two independent accounts using Android and a
browser against the same deployment. Check two-way audio and camera, both
screen-sharing directions, leaving, reconnecting, host termination, the
listen-only permission path, and a TURN relay from a separate network.
