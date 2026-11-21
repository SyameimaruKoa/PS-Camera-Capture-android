package com.syameimarukoa.pscam_recorder

import android.content.BroadcastReceiver
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.os.IBinder
import android.util.Log
import com.topjohnwu.superuser.ipc.RootService
import java.io.File

class CommandReceiver : BroadcastReceiver() {

    override fun onReceive(context: Context, intent: Intent) {
        if (intent.action != ACTION_RECORD) {
            return
        }
        val connection = object : ServiceConnection {
            override fun onServiceConnected(name: ComponentName?, service: IBinder?) {
                val capture = ICaptureService.Stub.asInterface(service)
                Thread {
                    try {
                        val directory = context.getExternalFilesDir(null) ?: context.filesDir
                        val output = File(directory, "capture_0.mp4")
                        val connected = capture.connectCamera(0)
                        if (connected != 0) {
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
                        Log.i("PSCamRecorder", "broadcast recording stopped ${output.absolutePath}")
                    } catch (exception: Exception) {
                        Log.e("PSCamRecorder", "broadcast record failed", exception)
                    } finally {
                        RootService.unbind(this)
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
