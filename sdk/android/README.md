# Videocalls for Android

The Android SDK is a headless Kotlin library for Videocalls. It uses native
WebRTC for voice, camera, and screen sharing. Android and browser participants
can join the same room on a Videocalls v0.2.0 deployment. The application
supplies the call UI and keeps the control API key on its backend.

Use JDK 17 or newer, Android SDK 37, and Gradle 9.6. With `sdk/android` as a
standalone project, run `gradle -p sdk/android assembleRelease`. To build it
alongside an app, add the directory as a Gradle library project and declare
`implementation(project(":videocalls"))`. The minimum Android API is 26.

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
