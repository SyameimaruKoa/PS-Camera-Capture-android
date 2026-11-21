package com.syameimarukoa.pscam_recorder

import android.Manifest
import android.content.BroadcastReceiver
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.ServiceConnection
import android.content.pm.PackageManager
import android.graphics.SurfaceTexture
import android.media.MediaCodec
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Bundle
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.view.Surface
import android.view.TextureView
import androidx.appcompat.app.AppCompatActivity
import androidx.core.app.ActivityCompat
import androidx.core.content.ContextCompat
import com.google.android.material.button.MaterialButtonToggleGroup
import com.syameimarukoa.pscam_recorder.databinding.ActivityMainBinding
import com.topjohnwu.superuser.ipc.RootService
import java.io.File
import java.net.HttpURLConnection
import java.net.URL

class MainActivity : AppCompatActivity() {

    private lateinit var binding: ActivityMainBinding
    private val handler = Handler(Looper.getMainLooper())
    private var mode = 0
    private var connected = false
    private var captureService: ICaptureService? = null
    private var pendingSurface: Surface? = null

    private val commandReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            when (intent.action) {
                ACTION_CONNECT -> Thread { connectCamera() }.start()
            }
        }
    }

    private val firmwareUrl =
        "https://raw.githubusercontent.com/psxdev/OrbisEyeCam/master/bin/firmware.bin"

    private val connection = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName?, service: IBinder?) {
            captureService = ICaptureService.Stub.asInterface(service)
            pendingSurface?.let { surface ->
                Thread { captureService?.setPreviewSurface(surface) }.start()
            }
            updateStatus("Root service connected")
        }

        override fun onServiceDisconnected(name: ComponentName?) {
            captureService = null
            connected = false
            updateStatus("Root service disconnected")
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)

        requestCameraPermissionIfNeeded()
        RootService.bind(Intent(this, RootCaptureService::class.java), connection)
        ContextCompat.registerReceiver(
            this,
            commandReceiver,
            IntentFilter().apply {
                addAction(ACTION_CONNECT)
            },
            ContextCompat.RECEIVER_EXPORTED
        )

        binding.previewView.surfaceTextureListener =
            object : TextureView.SurfaceTextureListener {
                override fun onSurfaceTextureAvailable(
                    texture: SurfaceTexture,
                    width: Int,
                    height: Int
                ) {
                    pendingSurface = Surface(texture)
                    Thread { captureService?.setPreviewSurface(pendingSurface) }.start()
                }

                override fun onSurfaceTextureSizeChanged(
                    texture: SurfaceTexture,
                    width: Int,
                    height: Int
                ) = Unit

                override fun onSurfaceTextureDestroyed(texture: SurfaceTexture): Boolean {
                    pendingSurface = null
                    Thread { captureService?.setPreviewSurface(null) }.start()
                    return true
                }

                override fun onSurfaceTextureUpdated(texture: SurfaceTexture) = Unit
            }

        binding.modeGroup.addOnButtonCheckedListener { _: MaterialButtonToggleGroup, _, isChecked ->
            if (!isChecked) return@addOnButtonCheckedListener
            mode = when (binding.modeGroup.checkedButtonId) {
                R.id.mode0 -> 0
                R.id.mode1 -> 1
                R.id.mode2 -> 2
                else -> 0
            }
            updateStatus("Mode selected: $mode")
        }

        binding.connectButton.setOnClickListener { Thread { connectCamera() }.start() }
        binding.dumpButton.setOnClickListener { Thread { dumpFrames() }.start() }
        binding.stopButton.setOnClickListener {
            updateStatus("Dump is synchronous; use the stop button after it finishes")
        }

        updateStatus("Binding root service...")
        logVideoEncoders()
        probeVideoEncoder()
    }

    private fun probeVideoEncoder() {
        for (mime in listOf("video/hevc", "video/avc")) {
            for (variant in listOf("minimal", "no-color", "720p")) {
                try {
                    val size = if (variant == "720p") Pair(1280, 720) else Pair(2560, 800)
                    val format = MediaFormat.createVideoFormat(mime, size.first, size.second)
                    format.setInteger(MediaFormat.KEY_BIT_RATE, 8000000)
                    if (variant != "minimal") {
                        format.setInteger(MediaFormat.KEY_FRAME_RATE, 60)
                    }
                    if (variant == "no-color") {
                        format.setInteger(MediaFormat.KEY_COLOR_FORMAT, 2130708361)
                    }
                    val codec = MediaCodec.createEncoderByType(mime)
                    codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
                    android.util.Log.i("PSCamRecorder", "java configure OK $mime $variant")
                    codec.release()
                } catch (exception: Exception) {
                    android.util.Log.i(
                        "PSCamRecorder",
                        "java configure FAIL $mime $variant ${exception.message}"
                    )
                }
            }
        }
    }

    private fun logVideoEncoders() {
        val list = MediaCodecList(MediaCodecList.ALL_CODECS)
        for (info in list.codecInfos) {
            if (!info.isEncoder) continue
            for (type in info.supportedTypes) {
                if (!type.startsWith("video/")) continue
                val capabilities = info.getCapabilitiesForType(type)
                val formats = capabilities.colorFormats.joinToString(",")
                val videoCaps = capabilities.videoCapabilities
                val rates = try {
                    videoCaps?.getSupportedFrameRatesFor(2560, 800)?.toString() ?: "none"
                } catch (exception: Exception) {
                    "unsupported"
                }
                val bitrate = videoCaps?.bitrateRange?.toString() ?: "none"
                android.util.Log.i(
                    "PSCamRecorder",
                    "encoder ${info.name} $type formats=$formats rates2560x800=$rates bitrate=$bitrate"
                )
            }
        }
    }

    override fun onDestroy() {
        unregisterReceiver(commandReceiver)
        RootService.unbind(connection)
        super.onDestroy()
    }

    private fun requestCameraPermissionIfNeeded() {
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA) !=
            PackageManager.PERMISSION_GRANTED
        ) {
            ActivityCompat.requestPermissions(this, arrayOf(Manifest.permission.CAMERA), 2001)
        }
    }

    private fun connectCamera() {
        val service = captureService ?: run {
            updateStatus("Root service not connected")
            return
        }
        updateStatus("Ensuring firmware...")
        val firmware = File(filesDir, "firmware.bin")
        if (!ensureFirmware(firmware)) {
            updateStatus("Firmware download failed")
            return
        }
        val result = try {
            service.uploadFirmware(firmware.absolutePath)
        } catch (exception: Exception) {
            updateStatus("Firmware IPC failed: ${exception.message}")
            return
        }
        if (result == 0 || result == -4) {
            connected = true
            updateStatus("Camera ready, mode $mode (upload=$result)")
        } else {
            updateStatus("Firmware upload failed: $result")
        }
    }

    private fun dumpFrames() {
        val service = captureService ?: run {
            updateStatus("Root service not connected")
            return
        }
        if (!connected) {
            updateStatus("Connect camera first")
            return
        }
        val directory = getExternalFilesDir(null) ?: filesDir
        val output = File(directory, "capture_${mode}.mp4")
        val written = try {
            service.dumpFrames(output.absolutePath, mode, 60)
        } catch (exception: Exception) {
            updateStatus("Dump IPC failed: ${exception.message}")
            return
        }
        if (written < 0) {
            updateStatus("Dump failed: $written")
        } else {
            updateStatus("Dumped $written bytes to ${output.absolutePath}")
        }
    }

    private fun ensureFirmware(target: File): Boolean {
        if (target.exists() && target.length() == 68032L) {
            return true
        }
        return try {
            val connection = URL(firmwareUrl).openConnection() as HttpURLConnection
            connection.connectTimeout = 10000
            connection.readTimeout = 30000
            connection.inputStream.use { input ->
                target.outputStream().use { output -> input.copyTo(output) }
            }
            target.length() == 68032L
        } catch (exception: Exception) {
            false
        }
    }

    private fun updateStatus(message: String) {
        handler.post { binding.statusText.text = message }
    }

    companion object {
        const val ACTION_CONNECT = "com.syameimarukoa.pscam_recorder.CONNECT"
        const val ACTION_RECORD = "com.syameimarukoa.pscam_recorder.RECORD"
    }
}
