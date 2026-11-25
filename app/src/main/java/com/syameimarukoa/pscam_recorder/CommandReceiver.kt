package com.syameimarukoa.pscam_recorder

import android.content.BroadcastReceiver
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.media.MediaScannerConnection
import android.os.Environment
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.util.Log
import com.topjohnwu.superuser.ipc.RootService
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

class CommandReceiver : BroadcastReceiver() {

    override fun onReceive(context: Context, intent: Intent) {
        if (intent.action != ACTION_RECORD) {
            return
        }
        lateinit var connection: ServiceConnection
        connection = object : ServiceConnection {
            override fun onServiceConnected(name: ComponentName?, service: IBinder?) {
                val capture = ICaptureService.Stub.asInterface(service)
                Thread {
                    try {
                        val timestamp = SimpleDateFormat(
                            "yyyyMMdd_HHmmss", Locale.getDefault()
                        ).format(Date())
                        val directory = File(Environment.getExternalStorageDirectory(), "DCIM/PSCamera")
                        val output = File(directory, "PS3D_$timestamp.mp4")
                        val status = capture.getStatus().split("|")
                        val format = status.getOrNull(2) ?: ""
                        val mode = when {
                            format.contains("@240") -> 2
                            format.contains("@120") -> 1
                            else -> 0
                        }
                        capture.disconnectCamera()
                        val connected = capture.connectCamera(mode)
                        if (connected != 0 && connected != -1) {
                            Log.e("PSCamRecorder", "broadcast connect failed=$connected")
                            return@Thread
                        }
                        val started = capture.startRecording(output.absolutePath)
                        if (started != 0) {
                            Log.e("PSCamRecorder", "broadcast record failed=$started")
                            return@Thread
                        }
                        Thread.sleep(3000)
                        capture.stopRecording()
                        MediaScannerConnection.scanFile(
                            context, arrayOf(output.absolutePath),
                            arrayOf("video/mp4"), null
                        )
                        Log.i("PSCamRecorder", "broadcast recording stopped ${output.absolutePath}")
                    } catch (exception: Exception) {
                        Log.e("PSCamRecorder", "broadcast record failed", exception)
                    } finally {
                        Handler(Looper.getMainLooper()).post {
                            RootService.unbind(connection)
                        }
                    }
                }.start()
            }

            override fun onServiceDisconnected(name: ComponentName?) = Unit
        }
        RootService.bind(Intent(context, RootCaptureService::class.java), connection)
    }

    companion object {
        const val ACTION_RECORD = "com.syameimarukoa.pscam_recorder.RECORD"
    }
}
