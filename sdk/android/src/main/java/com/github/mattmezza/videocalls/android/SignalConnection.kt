package com.github.mattmezza.videocalls.android

import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Job
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.withTimeoutOrNull
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.Response
import okhttp3.WebSocket
import okhttp3.WebSocketListener
import org.json.JSONObject
import org.webrtc.AudioTrack
import org.webrtc.DataChannel
import org.webrtc.IceCandidate
import org.webrtc.MediaConstraints
import org.webrtc.MediaStream
import org.webrtc.MediaStreamTrack.MediaType
import org.webrtc.PeerConnection
import org.webrtc.RtpParameters
import org.webrtc.RtpSender
import org.webrtc.RtpTransceiver
import org.webrtc.RtpTransceiver.RtpTransceiverDirection.RECV_ONLY
import org.webrtc.RtpTransceiver.RtpTransceiverDirection.SEND_ONLY
import org.webrtc.SdpObserver
import org.webrtc.SessionDescription
import org.webrtc.VideoTrack
import java.net.URI
import kotlin.coroutines.resume
import kotlin.coroutines.resumeWithException

class SignalFailure(val code: String, message: String = signalMessage(code)) : Exception(message) {
    internal val terminal = code in setOf("room_ended", "participant_removed", "session_replaced")
}

private fun signalMessage(code: String): String = when (code) {
    "room_at_capacity" -> "This call is full."
    "room_waiting", "control_unavailable" -> "The call service is unavailable. Try again shortly."
    "room_closed", "room_ended" -> "The call has ended."
    "participant_removed" -> "The host removed you from the call."
    "session_replaced" -> "You joined this call from another device."
    "join_unauthorized" -> "Your access to the call could not be confirmed."
    "presenter_already_sharing" -> "Someone else is already sharing their screen."
    "screen_not_permitted" -> "You do not have permission to share your screen."
    "signaling_unavailable", "signaling_closed" -> "Could not connect to the call service."
    "media_transport_failed" -> "The media connection was lost."
    "unsupported_offer_or_media_capacity", "invalid_negotiation" -> "Could not negotiate the call's media connection."
    else -> "The call could not complete this action."
}

internal class SignalConnection(
    client: OkHttpClient,
    origin: String,
    credentials: JoinCredentials,
    private val media: CallMedia,
    private val onSignal: (JSONObject) -> Unit,
    private val onVideo: (List<RemoteVideo>) -> Unit,
    private val onConnected: () -> Unit,
) {
    private sealed interface Event {
        data object Open : Event
        data class Message(val value: String) : Event
        data class State(val value: PeerConnection.PeerConnectionState) : Event
        data class Candidate(val value: IceCandidate) : Event
        data class Error(val code: String) : Event
    }

    private data class Subscription(val participant: String, val kind: TrackKind)

    private val events = Channel<Event>(128)
    private val configuration = PeerConnection.RTCConfiguration(credentials.iceServers).apply {
        sdpSemantics = PeerConnection.SdpSemantics.UNIFIED_PLAN
        bundlePolicy = PeerConnection.BundlePolicy.MAXBUNDLE
    }
    private val peer = checkNotNull(media.factory.createPeerConnection(configuration, object : PeerConnection.Observer {
        override fun onConnectionChange(newState: PeerConnection.PeerConnectionState) = enqueue(Event.State(newState))
        override fun onIceCandidate(candidate: IceCandidate) = enqueue(Event.Candidate(candidate))
        override fun onSignalingChange(newState: PeerConnection.SignalingState) = Unit
        override fun onIceConnectionChange(newState: PeerConnection.IceConnectionState) = Unit
        override fun onIceConnectionReceivingChange(receiving: Boolean) = Unit
        override fun onIceGatheringChange(newState: PeerConnection.IceGatheringState) = Unit
        override fun onIceCandidatesRemoved(candidates: Array<out IceCandidate>) = Unit
        override fun onAddStream(stream: MediaStream) = Unit
        override fun onRemoveStream(stream: MediaStream) = Unit
        override fun onDataChannel(channel: DataChannel) = channel.dispose()
        override fun onRenegotiationNeeded() = Unit
    })) { "Could not start WebRTC." }
    private val receiving = mutableListOf<RtpTransceiver>()
    private val subscriptions = linkedMapOf<String, Subscription>()
    private var microphone: RtpSender? = null
    private var camera: RtpSender? = null
    private var screen: RtpSender? = null
    private var screenAcquired: CompletableDeferred<Unit>? = null
    private var offered = false
    private var answered = false
    private var recording = false
    private var connected = false
    private var closed = false
    private val socket: WebSocket
    private val token = credentials.token

    init {
        try {
            val url = URI(credentials.signalingUrl)
            require(url.scheme == "wss" || (url.scheme == "ws" && url.host in setOf("localhost", "127.0.0.1", "[::1]"))) {
                "Call signaling requires a secure WebSocket."
            }
            require(!url.host.isNullOrBlank() && url.userInfo == null && url.fragment == null && token.isNotBlank()) {
                "The call service returned invalid credentials."
            }
            val request = Request.Builder().url(credentials.signalingUrl).header("Origin", origin).build()
            socket = client.newBuilder().followRedirects(false).followSslRedirects(false).build()
                .newWebSocket(request, object : WebSocketListener() {
                    override fun onOpen(webSocket: WebSocket, response: Response) = enqueue(Event.Open)
                    override fun onMessage(webSocket: WebSocket, text: String) = enqueue(Event.Message(text))
                    override fun onClosing(webSocket: WebSocket, code: Int, reason: String) {
                        webSocket.close(code, null)
                        enqueue(Event.Error("signaling_closed"))
                    }
                    override fun onFailure(webSocket: WebSocket, t: Throwable, response: Response?) =
                        enqueue(Event.Error("signaling_unavailable"))
                })
        } catch (failure: Exception) {
            peer.dispose()
            throw failure
        }
    }

    private fun enqueue(event: Event) {
        if (events.trySend(event).isFailure) events.close(SignalFailure("signaling_unavailable"))
    }

    suspend fun run() = coroutineScope {
        var disconnectTimer: Job? = null
        suspend fun process() {
            when (val event = events.receive()) {
                Event.Open -> send("join", JSONObject().put("token", token))
                is Event.Message -> receive(JSONObject(event.value))
                is Event.Candidate -> if (offered) send("candidate", JSONObject().put("candidate", JSONObject()
                    .put("candidate", event.value.sdp).put("sdpMid", event.value.sdpMid)
                    .put("sdpMLineIndex", event.value.sdpMLineIndex)))
                is Event.Error -> throw SignalFailure(event.code)
                is Event.State -> when (event.value) {
                    PeerConnection.PeerConnectionState.CONNECTED -> {
                        disconnectTimer?.cancel()
                        if (!connected || disconnectTimer != null) onConnected()
                        disconnectTimer = null
                        connected = true
                    }
                    PeerConnection.PeerConnectionState.DISCONNECTED -> if (connected && disconnectTimer == null) {
                        onSignal(JSONObject().put("type", "disconnected"))
                        disconnectTimer = launch {
                            delay(4_000)
                            enqueue(Event.Error("media_transport_failed"))
                        }
                    }
                    PeerConnection.PeerConnectionState.FAILED, PeerConnection.PeerConnectionState.CLOSED ->
                        throw SignalFailure("media_transport_failed")
                    else -> Unit
                }
            }
        }
        if (withTimeoutOrNull(23_000) { while (!connected) process(); true } != true) {
            throw SignalFailure("connect_timeout", "The call service did not connect in time.")
        }
        while (true) process()
    }

    private suspend fun receive(message: JSONObject) {
        when (message.getString("type")) {
            "joined" -> {
                onSignal(message)
                offer()
                onSignal(JSONObject().put("type", "offered"))
            }
            "answer" -> {
                peer.setDescription(SessionDescription(SessionDescription.Type.ANSWER, message.getString("sdp")), false)
                answered = true
                emitVideo()
            }
            "candidate" -> {
                val mid = message.getString("sdpMid")
                check(peer.addIceCandidate(IceCandidate(mid, 0, message.getString("candidate")))) {
                    "Could not apply the call server's media address."
                }
            }
            "subscription" -> {
                val mid = message.getString("mid")
                val participant = message.optionalString("participantId")
                val kind = when (message.optString("kind")) {
                    "camera" -> TrackKind.CAMERA
                    "screen" -> TrackKind.SCREEN
                    else -> return
                }
                if (participant == null) subscriptions.remove(mid)
                else subscriptions[mid] = Subscription(participant, kind)
                if (answered) emitVideo()
            }
            "camera-demand" -> setCameraDemand(message.optInt("mask"))
            "screen-acquired" -> screenAcquired?.complete(Unit)
            "error" -> {
                val failure = SignalFailure(message.getString("code"))
                if (message.optBoolean("fatal")) throw failure
                if (failure.code.startsWith("screen_") || failure.code == "presenter_already_sharing") {
                    screenAcquired?.completeExceptionally(failure)
                }
                onSignal(message)
            }
            else -> onSignal(message)
        }
    }

    private suspend fun offer() {
        check(!offered) { "The call service attempted to renegotiate this connection." }
        val layers = listOf(encoding("l", 5.0, 150_000, 15), encoding("m", 2.0, 350_000, 24),
            encoding("h", 1.0, 650_000, 30))
        microphone = add(MediaType.MEDIA_TYPE_AUDIO, true).sender
        updateMicrophone()
        camera = add(MediaType.MEDIA_TYPE_VIDEO, true, layers).sender
        updateCamera(media.camera)
        screen = add(MediaType.MEDIA_TYPE_VIDEO, true, listOf(encoding(null, 1.0, 2_000_000, 15))).sender
        repeat(10) { receiving.add(add(MediaType.MEDIA_TYPE_AUDIO, false)) }
        repeat(11) { receiving.add(add(MediaType.MEDIA_TYPE_VIDEO, false)) }
        val offer = peer.createOffer()
        peer.setDescription(offer, true)
        offered = send("offer", JSONObject().put("sdp", offer.description).put("demand", true))
        check(offered) { "Could not send the call's media offer." }
    }

    private fun add(type: MediaType, sending: Boolean, encodings: List<RtpParameters.Encoding> = emptyList()): RtpTransceiver {
        val init = RtpTransceiver.RtpTransceiverInit(if (sending) SEND_ONLY else RECV_ONLY, emptyList(), encodings)
        val transceiver = checkNotNull(peer.addTransceiver(type, init))
        val codec = if (type == MediaType.MEDIA_TYPE_AUDIO) "opus" else "VP8"
        val capabilities = if (sending) media.factory.getRtpSenderCapabilities(type) else media.factory.getRtpReceiverCapabilities(type)
        val codecs = capabilities.codecs.filter { it.name.equals(codec, ignoreCase = true) }
        check(codecs.isNotEmpty()) { "This device could not provide the $codec codec." }
        transceiver.setCodecPreferences(codecs)
        return transceiver
    }

    private fun encoding(rid: String?, scale: Double, bitrate: Int, rate: Int) =
        RtpParameters.Encoding(rid, true, scale).apply {
            maxBitrateBps = bitrate
            maxFramerate = rate
        }

    private fun setCameraDemand(mask: Int) {
        val sender = camera ?: return
        val parameters = sender.parameters ?: return
        parameters.encodings.forEachIndexed { index, encoding -> encoding.active = mask and (1 shl index) != 0 }
        sender.setParameters(parameters)
    }

    private fun emitVideo() {
        onVideo(receiving.mapNotNull { transceiver ->
            val subscription = subscriptions[transceiver.mid] ?: return@mapNotNull null
            val track = transceiver.receiver.track() as? VideoTrack ?: return@mapNotNull null
            RemoteVideo(subscription.participant, subscription.kind, track)
        })
    }

    suspend fun acquireScreen() {
        val acquired = CompletableDeferred<Unit>()
        screenAcquired = acquired
        try {
            check(send("screen", JSONObject().put("action", "acquire"))) { "Could not share your screen." }
            if (withTimeoutOrNull(4_000) { acquired.await(); true } != true) {
                throw SignalFailure("screen_timeout", "The call service did not confirm screen sharing.")
            }
        } finally {
            screenAcquired = null
        }
    }

    fun updateMicrophone(track: AudioTrack? = media.microphone) {
        val sender = microphone ?: return
        val enable = track != null
        if (enable && !recording) {
            // Negotiation can initialize the ADM while muted. Starting it with hardware
            // disabled lets the native StopRecording clear that initialization before unmute.
            peer.setAudioRecording(true)
        }
        if (!enable || !recording) {
            peer.setAudioRecording(false)
            media.allowRecording(enable)
        }
        check(sender.setTrack(track, false)) { "Could not set the microphone track." }
        if (enable && !recording) peer.setAudioRecording(true)
        recording = enable
    }
    fun updateCamera(track: VideoTrack?) { camera?.setTrack(track, false) }
    fun updateScreen(track: VideoTrack?) { screen?.setTrack(track, false) }

    fun send(type: String, payload: JSONObject): Boolean = !closed && socket.send(payload.put("type", type).toString())

    fun close() {
        if (closed) return
        closed = true
        events.cancel()
        socket.close(1000, null)
        peer.dispose()
        media.allowRecording(false)
    }
}

private suspend fun PeerConnection.createOffer() = suspendCancellableCoroutine { continuation ->
    createOffer(object : SdpCallbacks() {
        override fun onCreateSuccess(sdp: SessionDescription) = continuation.resume(sdp)
        override fun onCreateFailure(error: String) = continuation.resumeWithException(SignalFailure("invalid_negotiation"))
    }, MediaConstraints())
}

private suspend fun PeerConnection.setDescription(sdp: SessionDescription, local: Boolean) =
    suspendCancellableCoroutine { continuation ->
        val callbacks = object : SdpCallbacks() {
            override fun onSetSuccess() = continuation.resume(Unit)
            override fun onSetFailure(error: String) = continuation.resumeWithException(SignalFailure("invalid_negotiation"))
        }
        if (local) setLocalDescription(callbacks, sdp) else setRemoteDescription(callbacks, sdp)
    }

private open class SdpCallbacks : SdpObserver {
    override fun onCreateSuccess(sdp: SessionDescription) = Unit
    override fun onSetSuccess() = Unit
    override fun onCreateFailure(error: String) = Unit
    override fun onSetFailure(error: String) = Unit
}
