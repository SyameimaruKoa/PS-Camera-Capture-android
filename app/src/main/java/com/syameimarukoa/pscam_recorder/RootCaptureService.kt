package com.syameimarukoa.pscam_recorder

import android.content.Intent
import android.os.IBinder
import android.os.Process
import android.view.Surface
import com.topjohnwu.superuser.ipc.RootService

class RootCaptureService : RootService() {

    private external fun nativeUploadFirmware(path: String): Int
    private external fun nativeConnectCamera(mode: Int): Int
    private external fun nativeDisconnectCamera()
    private external fun nativeStartRecording(path: String): Int
    private external fun nativeStopRecording()
    private external fun nativeGetStatus(): String
    private external fun nativeGetLoad(): String
    private external fun nativeSetPreviewSurface(surface: Surface?)
    private external fun nativeSetPreviewMode(mode: Int, highRate: Boolean)
    private external fun nativeGetImaging(): String
    private external fun nativeSetImaging(
        wbAuto: Int, wbTemp: Int, powerLine: Int, videoGain: Int, micAuto: Int, micGain: Int
    ): Int

    private val binder = object : ICaptureService.Stub() {
        override fun uploadFirmware(path: String): Int = nativeUploadFirmware(path)

        override fun connectCamera(mode: Int): Int = nativeConnectCamera(mode)

        override fun disconnectCamera() = nativeDisconnectCamera()

        override fun startRecording(path: String): Int = nativeStartRecording(path)

        override fun stopRecording() = nativeStopRecording()

        override fun getStatus(): String = nativeGetStatus()

        override fun getLoad(): String = nativeGetLoad()

        override fun setPreviewSurface(surface: Surface?) {
            nativeSetPreviewSurface(surface)
        }

        override fun setPreviewMode(mode: Int, highRate: Boolean) {
            nativeSetPreviewMode(mode, highRate)
        }

        override fun getImaging(): String = nativeGetImaging()

        override fun setImaging(
            wbAuto: Int, wbTemp: Int, powerLine: Int, videoGain: Int, micAuto: Int, micGain: Int
        ): Int = nativeSetImaging(wbAuto, wbTemp, powerLine, videoGain, micAuto, micGain)
    }

    override fun onBind(intent: Intent): IBinder = binder

    companion object {
        init {
            if (Process.myUid() == 0) {
                System.loadLibrary("pscam_jni")
            }
        }
    }
}
