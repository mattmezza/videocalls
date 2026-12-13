package com.github.mattmezza.videocalls.android

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.content.pm.ServiceInfo
import android.os.Binder
import android.os.Build
import android.os.IBinder
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlin.coroutines.resume
import kotlin.coroutines.resumeWithException

/** Keeps the Android projection alive while the participant is sharing their screen. */
class ProjectionService : Service() {
    private val binder = Binder()
    override fun onBind(intent: Intent): IBinder = binder

    override fun onCreate() {
        super.onCreate()
        val channel = NotificationChannel("videocalls-sharing", "Screen sharing", NotificationManager.IMPORTANCE_LOW)
        getSystemService(NotificationManager::class.java).createNotificationChannel(channel)
        val notification = Notification.Builder(this, channel.id)
            .setContentTitle("Sharing your screen")
            .setSmallIcon(android.R.drawable.ic_menu_share)
            .setOngoing(true)
            .build()
        if (Build.VERSION.SDK_INT >= 29) {
            startForeground(27081, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION)
        } else {
            startForeground(27081, notification)
        }
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int = START_NOT_STICKY
}

internal class ProjectionLease private constructor(
    private val context: Context,
    private val service: Intent,
    private val connection: ServiceConnection,
) : AutoCloseable {
    private var closed = false

    override fun close() {
        if (closed) return
        closed = true
        context.unbindService(connection)
        context.stopService(service)
    }

    companion object {
        suspend fun start(context: Context): ProjectionLease = suspendCancellableCoroutine { continuation ->
            val intent = Intent(context, ProjectionService::class.java)
            val connection = object : ServiceConnection {
                override fun onServiceConnected(name: ComponentName, binder: IBinder) {
                    if (continuation.isActive) continuation.resume(ProjectionLease(context, intent, this))
                }
                override fun onServiceDisconnected(name: ComponentName) = Unit
            }
            var bound = false
            try {
                context.startForegroundService(intent)
                bound = context.bindService(intent, connection, Context.BIND_AUTO_CREATE)
                check(bound) { "Could not start screen sharing." }
                continuation.invokeOnCancellation {
                    context.unbindService(connection)
                    context.stopService(intent)
                }
            } catch (failure: Exception) {
                if (bound) context.unbindService(connection)
                context.stopService(intent)
                if (continuation.isActive) continuation.resumeWithException(failure)
            }
        }
    }
}
