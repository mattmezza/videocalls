package com.github.mattmezza.videocalls.android

import android.Manifest
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import okhttp3.OkHttpClient
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import org.json.JSONArray
import org.json.JSONObject
import org.webrtc.EglBase
import org.webrtc.PeerConnection
import org.webrtc.VideoTrack

/** Admission supplied by the host's authenticated backend for each connection. */
class JoinCredentials private constructor(
    internal val signalingUrl: String,
    internal val token: String,
    internal val iceServers: List<PeerConnection.IceServer>,
) {
    companion object {
        fun fromJson(json: JSONObject): JoinCredentials {
            val servers = json.optJSONArray("iceServers") ?: JSONArray()
            val iceServers = List(servers.length()) { index ->
                val item = servers.getJSONObject(index)
                val urls = when (val value = item.opt("urls")) {
                    is JSONArray -> List(value.length()) { value.getString(it) }
                    is String -> listOf(value)
                    else -> emptyList()
                }
                PeerConnection.IceServer.builder(urls)
                    .setUsername(item.optString("username"))
                    .setPassword(item.optString("credential"))
                    .createIceServer()
            }
            return JoinCredentials(json.getString("signalingUrl"), json.getString("token"), iceServers)
        }
    }
}

enum class CallStatus { CONNECTING, CONNECTED, RECONNECTING, FAILED, LEFT }
enum class TrackKind { CAMERA, SCREEN }

data class Participant(val id: String, val audio: Boolean, val camera: Boolean, val screen: Boolean)
data class RemoteVideo(val participantId: String, val kind: TrackKind, val track: VideoTrack)
data class CameraTile(val participantId: String, val height: Int, val pinned: Boolean = false)

data class RoomState(
    val status: CallStatus = CallStatus.CONNECTING,
    val participants: List<Participant> = emptyList(),
    val remoteVideo: List<RemoteVideo> = emptyList(),
    val localCamera: VideoTrack? = null,
    val localScreen: VideoTrack? = null,
    val microphone: Boolean = false,
    val frontCamera: Boolean = true,
    val sharingScreen: Boolean = false,
    val speaker: String? = null,
    val error: String? = null,
    val replaced: Boolean = false,
    val microphoneError: String? = null,
    val audioOutputError: String? = null,
    val cameraBlur: CameraBlur = CameraBlur.OFF,
    val cameraBlurStatus: CameraBlurStatus = CameraBlurStatus.OFF,
    val cameraBlurError: String? = null,
)

/** A headless native call. Create, control, and close the room on Android's main thread. */
class VideocallsRoom(
    context: Context,
    private val origin: String,
    private val getJoinCredentials: suspend () -> JoinCredentials,
    private val microphoneInitially: Boolean = true,
    private val cameraInitially: Boolean = false,
    private val client: OkHttpClient = OkHttpClient(),
    cameraBlurInitially: CameraBlur = CameraBlur.OFF,
) : AutoCloseable {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
    private val app = context.applicationContext
    private val mutableState = MutableStateFlow(RoomState())
    val state = mutableState.asStateFlow()
    private val media = CallMedia(app, ::microphoneFailed, onOutputFailure = {
        scope.launch(Dispatchers.Main) {
            update { copy(audioOutputError = "Audio playback is unavailable. Try changing the audio output.") }
        }
    }, onOutputStarted = {
        scope.launch(Dispatchers.Main) { update { copy(audioOutputError = null) } }
    })
    val eglContext: EglBase.Context get() = media.eglContext
    private var loop: Job? = null
    private var connection: SignalConnection? = null
    private var tiles: List<CameraTile> = emptyList()
    private var hidden = false
    private var screenLease: Job? = null
    private var projection: ProjectionLease? = null
    private var screenRequest: Job? = null
    private var screenRevision = 0
    private var cameraRevision = 0
    private var blurRevision = 0
    private var permissions: Int? = null
    private var isClosed = false

    init {
        require(origin.toHttpUrlOrNull()?.let {
            it.encodedPath == "/" && it.query == null && it.fragment == null && it.username.isEmpty() && it.password.isEmpty()
        } == true) { "Provide the chat application's HTTP origin." }
        if (cameraBlurInitially != CameraBlur.OFF) setCameraBlur(cameraBlurInitially)
    }

    fun start() {
        if (isClosed || loop != null) return
        if (microphoneInitially) setMicrophone(true)
        if (cameraInitially) setCamera(true)
        loop = scope.launch {
            var failures = 0
            var hasConnected = false
            while (failures < 6) {
                var transport: SignalConnection? = null
                try {
                    val credentials = getJoinCredentials()
                    transport = SignalConnection(client, origin, credentials, media, ::onSignal, ::onVideo) {
                        hasConnected = true
                        failures = 0
                        update { copy(status = CallStatus.CONNECTED, error = null) }
                    }
                    connection = transport
                    transport.run()
                } catch (cancelled: CancellationException) {
                    throw cancelled
                } catch (failure: SignalFailure) {
                    if (failure.terminal) {
                        update {
                            copy(status = CallStatus.LEFT, error = failure.message,
                                replaced = failure.code == "session_replaced")
                        }
                        return@launch
                    }
                    update { copy(error = failure.message) }
                } catch (failure: Exception) {
                    update { copy(error = failure.message ?: "Could not connect to the call.") }
                } finally {
                    stopScreenShare()
                    connection = null
                    permissions = null
                    update { copy(remoteVideo = emptyList(), participants = emptyList(), speaker = null) }
                    transport?.close()
                }
                failures++
                if (!hasConnected || failures >= 6) {
                    val error = state.value.error
                    setMicrophone(false)
                    setCamera(false)
                    update { copy(status = CallStatus.FAILED, error = error) }
                    return@launch
                }
                update { copy(status = CallStatus.RECONNECTING) }
                delay((350L shl (failures - 1)).coerceAtMost(10_000L))
            }
        }
    }

    fun setMicrophone(enabled: Boolean) {
        if (isClosed) return
        if (enabled && permissions?.let { it and 1 == 0 } == true) {
            update { copy(microphoneError = "You do not have permission to speak in this call.") }
            return
        }
        if (enabled && app.checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            update { copy(microphoneError = "Allow microphone access in Android settings to use it in a call.") }
            return
        }
        try {
            if (!enabled) connection?.updateMicrophone(null)
            media.setMicrophone(enabled)
            if (enabled) connection?.updateMicrophone()
            publish()
            update { copy(microphoneError = null) }
        } catch (_: Exception) {
            disableFailedMicrophone()
        }
    }

    private fun microphoneFailed() {
        // AudioRecord may report a failure from a native WebRTC thread while setTrack runs.
        scope.launch(Dispatchers.Main) {
            if (!isClosed && media.microphone != null) disableFailedMicrophone()
        }
    }

    private fun disableFailedMicrophone() {
        runCatching { connection?.updateMicrophone(null) }
        media.setMicrophone(false)
        publish()
        update { copy(microphoneError = "The microphone couldn’t start. Check microphone access and try again.") }
    }

    fun setCamera(enabled: Boolean) {
        if (isClosed) return
        if (enabled && permissions?.let { it and 2 == 0 } == true) return
        localMediaChange {
            if (!enabled) connection?.updateCamera(null)
            val revision = ++cameraRevision
            if (!enabled || media.camera == null) applyCameraBlur(state.value.cameraBlur)
            media.setCamera(enabled) { message ->
                scope.launch {
                    if (revision == cameraRevision && !isClosed) {
                        setCamera(false)
                        update { copy(error = message) }
                    }
                }
            }
            if (enabled) connection?.updateCamera(media.camera)
            publish()
        }
    }

    /** Selects the local camera blur. A selected mode publishes video only after GPU processing succeeds. */
    fun setCameraBlur(mode: CameraBlur) {
        if (!isClosed) applyCameraBlur(mode)
    }

    private fun applyCameraBlur(mode: CameraBlur) {
        val revision = ++blurRevision
        media.setCameraBlur(CameraBlurRequest(mode) { status, message ->
            scope.launch {
                if (revision == blurRevision && !isClosed && media.camera != null) {
                    update { copy(cameraBlurStatus = status, cameraBlurError = message) }
                }
            }
        })
        update { copy(cameraBlur = mode, cameraBlurStatus = if (mode == CameraBlur.OFF) CameraBlurStatus.OFF
            else CameraBlurStatus.PENDING, cameraBlurError = null) }
    }

    fun switchCamera() {
        if (isClosed || media.camera == null) return
        val revision = cameraRevision
        media.switchCamera { front, error ->
            scope.launch {
                if (revision != cameraRevision || isClosed) return@launch
                if (error != null) update { copy(error = "Could not switch cameras.") }
                else if (front != null) {
                    media.setFacing(front)
                    update { copy(frontCamera = front) }
                    if (state.value.cameraBlur != CameraBlur.OFF) applyCameraBlur(state.value.cameraBlur)
                }
            }
        }
    }

    fun setVisibleTiles(tiles: List<CameraTile>, hidden: Boolean = false) {
        if (isClosed) return
        this.tiles = tiles.take(10)
        this.hidden = hidden
        sendVisibility()
    }

    /** Pass the successful result from [android.media.projection.MediaProjectionManager.createScreenCaptureIntent]. */
    fun shareScreen(permission: Intent) {
        if (isClosed || screenRequest?.isActive == true || media.screen != null) return
        val transport = connection ?: return
        if (state.value.status != CallStatus.CONNECTED || permissions?.let { it and 4 != 0 } != true) {
            update { copy(error = "Screen sharing is unavailable in this call.") }
            return
        }
        val revision = ++screenRevision
        screenRequest = scope.launch {
            try {
                val service = ProjectionLease.start(app)
                projection = service
                transport.acquireScreen()
                media.startScreen(permission, onProjectionStopped = {
                    scope.launch { if (revision == screenRevision) stopScreenShare() }
                }, onResize = { width, height ->
                    scope.launch { if (revision == screenRevision) media.resizeScreen(width, height) }
                })
                transport.updateScreen(media.screen)
                update { copy(localScreen = media.screen, sharingScreen = true, error = null) }
                screenLease = scope.launch {
                    while (true) {
                        delay(4_000)
                        transport.send("screen", JSONObject().put("action", "renew"))
                    }
                }
            } catch (cancelled: CancellationException) {
                throw cancelled
            } catch (failure: Exception) {
                update { copy(error = failure.message ?: "Could not share your screen.") }
            } finally {
                if (media.screen == null) releaseScreen()
            }
        }
    }

    fun stopScreenShare() {
        screenRevision++
        screenRequest?.cancel()
        screenRequest = null
        releaseScreen()
    }

    private fun releaseScreen() {
        screenLease?.cancel()
        screenLease = null
        connection?.updateScreen(null)
        connection?.send("screen", JSONObject().put("action", "release"))
        update { copy(localScreen = null, sharingScreen = false) }
        media.stopScreen()
        projection?.close()
        projection = null
    }

    private fun localMediaChange(change: () -> Unit) {
        try {
            change()
            update { copy(error = null) }
        } catch (failure: Exception) {
            update { copy(error = failure.message ?: "Could not change call media.") }
        }
    }

    private fun publish() {
        update {
            copy(localCamera = media.camera, frontCamera = media.frontCamera,
                microphone = media.microphone?.enabled() == true)
        }
        connection?.send("publish-state", JSONObject()
            .put("audio", state.value.microphone).put("camera", media.camera != null))
    }

    private fun sendVisibility() {
        val values = JSONArray()
        tiles.forEach { tile ->
            values.put(JSONObject().put("participantId", tile.participantId)
                .put("height", tile.height.coerceAtLeast(1)).put("pinned", tile.pinned))
        }
        connection?.send("visibility", JSONObject().put("tiles", values).put("hidden", hidden))
    }

    private fun onSignal(message: JSONObject) {
        when (message.getString("type")) {
            "joined" -> {
                val granted = message.getInt("permissions")
                permissions = granted
                if (granted and 1 == 0) setMicrophone(false)
                if (granted and 2 == 0) setCamera(false)
                val entries = message.getJSONArray("participants")
                update { copy(participants = List(entries.length()) { entries.getJSONObject(it).participant() }) }
            }
            "offered" -> {
                publish()
                sendVisibility()
            }
            "participant-joined", "participant-updated", "participant-left" -> {
                val person = message.getJSONObject("participant").participant()
                val people = state.value.participants.toMutableList()
                val index = people.indexOfFirst { it.id == person.id }
                if (message.getString("type") == "participant-left") {
                    if (index >= 0) people.removeAt(index)
                } else if (index >= 0) people[index] = person else people.add(person)
                update { copy(participants = people) }
            }
            "speaker" -> update { copy(speaker = message.optionalString("participantId")) }
            "screen-ended" -> stopScreenShare()
            "error" -> update { copy(error = SignalFailure(message.getString("code")).message) }
            "disconnected" -> update { copy(status = CallStatus.RECONNECTING) }
        }
    }

    private fun onVideo(video: List<RemoteVideo>) = update { copy(remoteVideo = video) }

    private fun update(transform: RoomState.() -> RoomState) {
        mutableState.value = mutableState.value.transform()
    }

    override fun close() {
        if (isClosed) return
        isClosed = true
        stopScreenShare()
        val transport = connection
        connection = null
        transport?.close()
        loop?.cancel()
        scope.coroutineContext[Job]?.cancel()
        update { copy(status = CallStatus.LEFT, remoteVideo = emptyList(), localCamera = null,
            localScreen = null, microphone = false, sharingScreen = false,
            cameraBlur = CameraBlur.OFF, cameraBlurStatus = CameraBlurStatus.OFF, cameraBlurError = null) }
        media.close()
    }
}

internal fun JSONObject.optionalString(key: String): String? = if (isNull(key)) null else optString(key).ifBlank { null }

private fun JSONObject.participant() = Participant(getString("id"), optBoolean("audio"),
    optBoolean("camera"), optBoolean("screen"))
