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
                        val written = capture.dumpFrames(output.absolutePath, 0, 60)
                        Log.i("PSCamRecorder", "broadcast dump written=$written path=${output.absolutePath}")
                    } catch (exception: Exception) {
                        Log.e("PSCamRecorder", "broadcast dump failed", exception)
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
